/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "RenderManager.h"

/* to use the same as player */
#include "../VideoPlayer/DVDClock.h"
#include "RenderFactory.h"
#include "RenderFlags.h"
#include "ServiceBroker.h"
#include "application/Application.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "guilib/GUIComponent.h"
#include "guilib/StereoscopicsManager.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/capture/CaptureBlit.h"
#include "rendering/capture/CaptureMetadata.h"
#include "rendering/capture/CaptureService.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#include "threads/Thread.h"
#if defined(HAS_LIBAMCODEC)
#include "utils/AMLUtils.h"
#else
// non-AML builds: the AML display hooks used below compile to no-ops so this
// cross-platform file stays buildable/upstreamable (review finding F11)
static inline void aml_dv_set_subtitles_visible(bool) {}
static inline bool aml_video_started() { return true; }
static inline bool aml_disc_mode_hold() { return false; }
static inline bool aml_disc_mode_anchored() { return true; }
static inline void aml_set_disc_mode_anchored(bool) {}
#endif
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <cmath>
#include <memory>
#include <typeinfo>
#include <mutex>

using namespace std::chrono_literals;

namespace
{
// the video start delay the player assumes for a renderer that cannot report its release lead
constexpr double UNKNOWN_RELEASE_LEAD_MS = 100.0;

// Disc-session mode hold: keep the incumbent display RESOLUTION (no HDMI
// re-clock for a menu's resolution - strict sinks re-train on every re-clock),
// but adopt the CONTENT'S refresh rate. Holding the GUI's 60Hz over a disc's
// 23.976 menu-domain bumpers plays 24p at 60Hz = judder; choosing the content
// refresh at the incumbent resolution (e.g. 1080p24hz) gives native cadence
// with only the session's single, small refresh switch - no per-segment and no
// per-resolution re-clock. Falls back to the incumbent mode UNCHANGED when the
// content fps is unknown, or when no same-resolution mode matches the content
// rate (refresh whitelist) - so the hold can never itself cause a resolution
// re-clock, the strict-sink protection it exists for.
RESOLUTION ChooseHeldResolution(float fps, RESOLUTION incumbent, bool is3D, int width, int height)
{
  if (fps <= 0.0f)
    return incumbent;

  // ANCHOR THE SESSION ON THE DISC, NOT ON THE GUI.
  //
  // At the first video segment the "incumbent" is still the GUI's own mode, which
  // carries no information about the disc. Holding against it pins every
  // menu-domain segment to a resolution the disc may not use at all, and defers the
  // disc's real resolution switch to the first segment the hold is off for - the
  // feature - where it re-clocks HDMI on top of playback that has already started.
  // Measured on Superman UHD: all four segments are 3840x2160, yet the session was
  // held at 1920x1080 for 31.8s and then took a 1080p24 -> 2160p24 modeset 1.5s
  // into the movie, stalling video for 1.4s (the decoder stops being handed buffers
  // across a modeset) while audio ran on - the user sees a late picture over
  // running sound. And because the held mode still adopts the content REFRESH, the
  // hold had already spent a 1080p60 -> 1080p24 re-clock at the menu: it ADDED a
  // re-lock rather than saving one, which is the opposite of its purpose.
  //
  // So let the first segment choose from its own content and anchor there; every
  // later held segment holds against that. On a disc whose segments share a
  // resolution - the normal case - the session then costs exactly one re-clock,
  // taken on the first bumper where nothing is playing yet, and the feature's mode
  // string is unchanged so it takes no modeset at all.
  //
  // Deliberately NOT re-evaluated per segment: that would restore the per-segment
  // resolution thrash the hold exists to prevent. Anchor once, then hold.
  if (!aml_disc_mode_anchored())
  {
    if (width <= 0 || height <= 0)
      return incumbent; // dimensions not known yet - do not anchor on a guess
    aml_set_disc_mode_anchored(true);
    const RESOLUTION anchored = CResolutionUtils::ChooseBestResolution(fps, width, height, is3D);
    CLog::Log(LOGINFO, "ChooseHeldResolution - disc session mode hold: anchoring the session on "
                       "the first segment's own resolution ({}x{})", width, height);
    return anchored;
  }

  CLog::Log(LOGDEBUG, "ChooseHeldResolution - disc session mode hold: incumbent resolution at "
                      "content refresh");
  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const RESOLUTION_INFO cur = gfx.GetResInfo(incumbent);
  const RESOLUTION best =
      CResolutionUtils::ChooseBestResolution(fps, cur.iScreenWidth, cur.iScreenHeight, is3D);
  const RESOLUTION_INFO bestInfo = gfx.GetResInfo(best);
  if (bestInfo.iScreenWidth == cur.iScreenWidth && bestInfo.iScreenHeight == cur.iScreenHeight)
    return best;
  return incumbent;
}
} // namespace

class CRenderManager::CPresentThread : public CThread
{
public:
  explicit CPresentThread(CRenderManager& renderManager)
    : CThread("VideoPresent"),
      m_renderManager(renderManager)
  {
  }

protected:
  void Process() override
  {
    SetPriority(ThreadPriority::ABOVE_NORMAL);
    // every step ends in WaitVsync(), which returns false once stopped
    while (m_renderManager.m_pRenderer->WaitVsync())
      m_renderManager.PresentFromVsync();
  }

private:
  CRenderManager& m_renderManager;
};

void CRenderManager::CClockSync::Reset()
{
  m_error = 0;
  m_errCount = 0;
  m_syncOffset = 0;
  m_enabled = false;
  m_phasePeriod = 0;
  m_displayPeriod = 0;
}

CRenderManager::CRenderManager(CDVDClock &clock, IRenderMsg *player) :
  m_dvdClock(clock),
  m_playerPort(player)
{
  m_render_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout;
  m_clockSync.Reset();
}

CRenderManager::~CRenderManager()
{
  std::unique_lock threadLock(m_presentThreadLock);
  StopPresentThread();
  // UnInit normally ended the session already; this covers a manager torn down
  // without it, as the renderer's own destructor used to.
  if (m_pRenderer)
    m_pRenderer->EndRenderSession();
  delete m_pRenderer;
}

void CRenderManager::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->GetVideoRect(source, dest, view);
}

float CRenderManager::GetAspectRatio() const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetAspectRatio();
  else
    return 1.0f;
}

unsigned int CRenderManager::GetOrientation() const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetOrientation();
  else
    return 0;
}

void CRenderManager::SetVideoSettings(const CVideoSettings& settings)
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
  {
    m_pRenderer->SetVideoSettings(settings);
  }
}

bool CRenderManager::Configure(const VideoPicture& picture, float fps, unsigned int orientation, int buffers)
{

  if (m_amdv_wait_delay == -1)
    m_amdv_wait_delay = aml_amdv_wait(picture.hdrType);

  // check if something has changed
  {
    std::unique_lock lock(m_statelock);

    if (!m_bRenderGUI)
      return true;

    if (m_pRenderer != nullptr && m_picture.IsSameParams(picture) && m_orientation == orientation &&
        m_NumberBuffers == buffers && !m_pRenderer->ConfigChanged(picture))
    {
      if (m_fps != fps)
      {
        CLog::Log(LOGDEBUG, "CRenderManager::Configure - framerate changed from {:4.2f} to {:4.2f}",
                  m_fps, fps);
        m_fps = fps;
        m_pRenderer->SetFps(fps);
        m_bTriggerUpdateResolution = true;
        // Clear stale vsync/late-frame state from the old framerate; CheckEnableClockSync() will recalibrate on the next FrameMove on the main thread.
        m_clockSync.Reset();
        m_dvdClock.SetVsyncAdjust(0);
        m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
        m_lateframes = -1;
      }
      return true;
    }
  }

  const std::string hdrStr = CStreamDetails::HdrTypeToString(picture.hdrType);
  CLog::Log(LOGDEBUG,
            "CRenderManager::Configure - change configuration. {}x{}. display: {}x{}. framerate: "
            "{:4.2f}. hdrType: {}.",
            picture.iWidth, picture.iHeight, picture.iDisplayWidth, picture.iDisplayHeight, fps,
            hdrStr.empty() ? "none" : hdrStr);

  // make sure any queued frame was fully presented
  {
    std::unique_lock lock(m_presentlock);
    XbmcThreads::EndTime<> endtime(5000ms);
    m_forceNext = true;
    while (m_presentstep != PRESENT_IDLE)
    {
      if(endtime.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for state");
        m_forceNext = false;
        return false;
      }
      m_presentevent.wait(lock, endtime.GetTimeLeft());
    }
    m_forceNext = false;
  }

  {
    std::unique_lock lock(m_statelock);
    m_picture.SetParams(picture);
    m_fps = fps;
    m_orientation = orientation;
    m_NumberBuffers  = buffers;
    m_renderState = STATE_CONFIGURING;
    m_stateEvent.Reset();
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
    m_pConfigPicture = std::make_unique<VideoPicture>();
    m_pConfigPicture->CopyRef(picture);

    std::unique_lock lock2(m_presentlock);
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (!m_stateEvent.Wait(std::chrono::seconds(m_render_timeout)))
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for configure");
    std::unique_lock lock(m_statelock);
    return false;
  }

  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED)
  {
    CLog::Log(LOGWARNING, "CRenderManager::Configure - failed to configure");
    return false;
  }

  return true;
}

bool CRenderManager::HasVisibleOverlay() const
{
  // the GUI's source is written under m_presentlock by the render thread and
  // this is called from the GUI and process threads. Copy it under the lock,
  // then ask the overlay renderer without holding it (the overlay renderer
  // takes its own lock; never nest the two).
  int source;
  {
    std::unique_lock lock(m_presentlock);
    source = GuiSource();
  }
  return m_overlays.HasVisibleOverlay(source);
}

bool CRenderManager::HasOverlayPixels() const
{
  int source;
  {
    std::unique_lock lock(m_presentlock);
    source = GuiSource();
  }
  return m_overlays.HasOverlayPixels(source);
}

bool CRenderManager::Configure()
{
  // lock all interfaces
  std::unique_lock lock(m_statelock);
  std::unique_lock lock2(m_presentlock);
  std::unique_lock lock3(m_datalock);

  if (m_pRenderer)
  {
    m_pRenderer->PrepareForReconfigure();
    // A new segment gets a new renderer. When it is the same kind, the process-
    // wide display state the old one set up (the Amlogic GUI HDR regime) is
    // carried over and the new renderer's Configure adjusts it; only a change
    // of kind - e.g. a software-decoded segment falling back to the GLES
    // renderer - must release it first, or the new renderer would paint into
    // a regime it knows nothing about.
    CBaseRenderer* old = m_pRenderer;
    m_pRenderer = nullptr;
    CreateRenderer();
    if (!m_pRenderer || typeid(*m_pRenderer) != typeid(*old))
      old->EndRenderSession();
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);
    delete old;
  }

  if (!m_pRenderer)
  {
    CreateRenderer();
    if (!m_pRenderer)
      return false;
  }

  m_pRenderer->SetVideoSettings(m_playerPort->GetVideoSettings());
  bool result = m_pRenderer->Configure(*m_pConfigPicture, m_fps, m_orientation);
  if (result)
  {
    CRenderInfo info = m_pRenderer->GetRenderInfo();
    int renderbuffers = info.max_buffer_size;
    m_QueueSize = renderbuffers;
    if (m_NumberBuffers > 0)
      m_QueueSize = std::min(m_NumberBuffers, renderbuffers);

    if(m_QueueSize < 2)
    {
      m_QueueSize = 2;
      CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small ({}, {}, {})",
                m_QueueSize, renderbuffers, m_NumberBuffers);
    }

    m_pRenderer->SetBufferSize(m_QueueSize);
    m_pRenderer->Update();

    m_playerPort->UpdateRenderInfo(info);
    m_playerPort->UpdateGuiRender(true);
    m_playerPort->UpdateVideoRender(m_pRenderer->VideoBypassesFramebuffer());

    m_queued.clear();
    m_discard.clear();
    m_free.clear();
    m_startSource = -1;
    m_startShowsAlone = false;
    m_presentsource = -1;
    m_presentsourcePast = -1;
    m_guiPresentSource = -1;
    m_planeSource = -1;
    m_offTimelineSource = -1;
    for (int i = 0; i < m_QueueSize; i++)
      m_free.push_back(i);

    m_bRenderGUI = true;
    m_videostarted = std::chrono::steady_clock::now();
    m_bTriggerUpdateResolution = true;
    m_presentstep = PRESENT_IDLE;
    m_presentpts = DVD_NOPTS_VALUE;
    m_lateframes = -1;
    m_presentevent.notifyAll();
    m_renderedDebugOverlay = false;
    m_renderDebug = false;
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
    m_overlays.Reset();
    OVERLAY::MarkDirty();
    m_overlays.SetStereoMode(m_picture.stereoMode);
    UpdateLatencyTweak();

    m_renderState = STATE_CONFIGURED;

    CLog::Log(LOGDEBUG, "CRenderManager::Configure - {}", m_QueueSize);
  }
  else
    m_renderState = STATE_UNCONFIGURED;

  m_pConfigPicture.reset();

  if (!result)
    m_stateEvent.Set();
  m_playerPort->VideoParamsChange();
  return result;
}

bool CRenderManager::IsConfigured() const
{
  std::unique_lock lock(m_statelock);
  if (m_renderState == STATE_CONFIGURED)
    return true;
  else
    return false;
}

void CRenderManager::ShowVideo(bool enable)
{
  m_showVideo = enable;
  if (!enable)
    DiscardBuffer();
}

void CRenderManager::FrameWait(std::chrono::milliseconds duration)
{
  XbmcThreads::EndTime<> timeout{duration};
  std::unique_lock lock(m_presentlock);
  while(m_presentstep == PRESENT_IDLE && !timeout.IsTimePast())
    m_presentevent.wait(lock, timeout.GetTimeLeft());
}

bool CRenderManager::IsPresenting()
{
  if (!IsConfigured())
    return false;

  std::unique_lock lock(m_presentlock);
  if (!m_presentTimer.IsTimePast())
    return true;
  else
    return false;
}

void CRenderManager::FrameMove()
{
  bool firstFrame = false;
  UpdateDisplayFps();

  {
    std::unique_lock lock(m_statelock);
    if (m_renderState == STATE_UNCONFIGURED)
    {
      lock.unlock();
      // No video configured. A disc can still show a screen with no playlist
      // (BD-J); keep its presentation-time composition current for Render().
      // No display-mode decision without a picture: the first Configure()
      // triggers the resolution update again.
      m_overlays.PrepareOverlays(-1);
      return;
    }
  }

  UpdateResolution();

  {
    std::unique_lock lock(m_statelock);

    if (m_renderState == STATE_UNCONFIGURED)
    {
      UpdateDisplayPeriod(m_displayFps);
      return;
    }
    else if (m_renderState == STATE_CONFIGURING)
    {
      lock.unlock();
      std::unique_lock threadLock(m_presentThreadLock);
      lock.lock();
      if (m_renderState != STATE_CONFIGURING)
        return;
      lock.unlock();
      StopPresentThread();
      if (!Configure())
        return;
      StartPresentThread();
      // the release lead a waiter reads depends on whether the vsync presenter runs
      m_stateEvent.Set();
      threadLock.unlock();
      firstFrame = true;
      FrameWait(50ms);
    }

    if (!m_presenting)
      CheckEnableClockSync();
  }
  {
    std::unique_lock lock2(m_presentlock);

    if (m_presenting)
    {
      m_guiPresentSource = m_planeSource;
    }
    else
    {
      PrepareNextStep();

      // release all previous
      for (std::deque<int>::iterator it = m_discard.begin(); it != m_discard.end(); )
      {
        // renderer may want to keep the frame for postprocessing
        if (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI)
        {
          m_pRenderer->ReleaseBuffer(*it);
          m_overlays.Release(*it);
          m_free.push_back(*it);
          it = m_discard.erase(it);
        }
        else
          ++it;
      }
    }

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
    m_bRenderGUI = true;
  }

  m_playerPort->UpdateGuiRender(IsGuiLayer() || !m_pRenderer->VideoBypassesFramebuffer() ||
                                firstFrame);

  // Run libass for the current PTS and cache the output for ConvertLibass
  // to use during the render pass. PrepareOverlays MarkDirty's on libass
  // changes and on PGS/DVB/SPU arrival/disappearance.
  m_overlays.PrepareOverlays(GuiSource());
}

void CRenderManager::PrepareNextStep()
{
  if (m_queued.empty())
  {
    m_presentstep = PRESENT_IDLE;
  }
  else
  {
    m_presentTimer.Set(1000ms);
  }

  if (m_presentstep == PRESENT_READY)
    PrepareNextRender();

  if (m_presentstep == PRESENT_FLIP)
  {
    m_presentstep = PRESENT_FRAME;
    m_presentevent.notifyAll();
  }
}

void CRenderManager::StartPresentThread()
{
  if (m_presentThread || !m_pRenderer || !m_pRenderer->StartVsyncPresent())
  {
    m_dvdClock.SetVsyncAdjust(0);
    return;
  }

  m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
  m_presentThread = std::make_unique<CPresentThread>(*this);
  m_presenting = true;
  m_presentThread->Create();
}

void CRenderManager::StopPresentThread()
{
  if (!m_presentThread)
    return;

  m_presenting = false;
  m_pRenderer->StopVsyncPresent();
  m_presentThread->StopThread(true);
  m_presentThread.reset();
  m_dvdClock.SetVsyncAdjust(0);
}

void CRenderManager::PresentFromVsync()
{
  std::unique_lock lock(m_statelock);
  // no frame goes out on the old mode while the render loop switches it
  if (m_renderState != STATE_CONFIGURED || m_switching)
    return;

  CheckEnableClockSync();

  std::unique_lock lock2(m_presentlock);
  const int planeSource = m_planeSource;
  // by vsync RDMA a frame queued now goes live a vsync after a GUI flip made now
  m_planeSource = m_presentsource;
  m_releaseClockTaken = false;
  PrepareNextStep();
  const bool released = m_presentstep == PRESENT_FRAME;

  // frames go back to the plane in the order it handed them out, so skipped ones go first
  for (int idx : m_discard)
  {
    if (!m_pRenderer->NeedBuffer(idx) || !m_bRenderGUI)
      m_pRenderer->ReleaseBuffer(idx);
  }

  if (m_presentstep == PRESENT_FRAME)
  {
    const bool presented = m_pRenderer->PresentFrame(m_presentsource);
    if (presented && m_presentsource == m_startSource)
      m_startShowsAlone = m_pRenderer->IsProgressiveFrame(m_presentsource);
    // no new picture, or nothing shown yet: pair at once
    if (!presented || m_planeSource == -1)
      m_planeSource = m_presentsource;
    m_presentstep = m_queued.empty() ? PRESENT_IDLE : PRESENT_READY;
  }

  if (m_planeSource != planeSource && m_planeSource >= 0 && m_planeSource != m_offTimelineSource)
    m_offTimelineSource = -1;

  // the render loop still draws the overlays of its frame; WaitForBuffer
  // releases those of a free slot before it is reused
  for (auto it = m_discard.begin(); it != m_discard.end();)
  {
    if (*it != m_guiPresentSource && *it != m_planeSource &&
        (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI))
    {
      m_free.push_back(*it);
      it = m_discard.erase(it);
    }
    else
      ++it;
  }

  // a step is followed by a vsync or a timeout within the liveness bound
  const CBaseRenderer::VsyncPresentWake wake = m_pRenderer->GetVsyncPresentWake();
  if (m_clockSync.m_enabled && wake != CBaseRenderer::VsyncPresentWake::STEP)
  {
    // a picture of the lattice gives the same phase at any vsync, so a vsync that releases
    // nothing reads it only to restart
    const int phaseId = m_dvdClock.GetVsyncPhase().GetVsyncPhaseId();
    const bool restart = released || !m_queued.empty();
    if (released || phaseId == -1 || (phaseId == 0 && restart))
    {
      int source = -1;
      if (released)
        source = m_presentsource;
      else if (!m_queued.empty())
        source = m_queued.front();
      else if (m_planeSource >= 0 && m_planeSource != m_offTimelineSource)
        source = m_planeSource;
      // only a vsync wake knows the picture on screen
      const double pts = source >= 0 && wake == CBaseRenderer::VsyncPresentWake::VSYNC
                             ? m_Queue[source].pts
                             : DVD_NOPTS_VALUE;

      int epoch = m_releaseClockEpoch;
      double clock = m_releaseClock;
      double latency = m_displayLatency;
      if (!m_releaseClockTaken)
      {
        double vsyncAdjust = 0.0;
        clock = GetVsyncEdgeClock(epoch, vsyncAdjust) + vsyncAdjust;
        latency = CalcDisplayLatency(source);
      }

      m_clockSync.m_syncOffset = m_dvdClock.GetVsyncPhase().ApplyVsyncPhaseReading(
          pts != DVD_NOPTS_VALUE ? clock + latency - pts : DVD_NOPTS_VALUE, epoch, restart,
          source >= 0);
    }
  }

  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  m_presentevent.notifyAll();
}

double CRenderManager::GetVsyncEdgeClock(int& epoch, double& vsyncAdjust)
{
  double speed = 0.0;
  double clock = m_dvdClock.GetClock(epoch, vsyncAdjust, speed);
  const auto clockTime = std::chrono::steady_clock::now();

  // the edge is the latest vsync at or before the read on the lattice of the last published
  // vblank, which can follow the read or be the one before; an older one is not on it
  std::chrono::steady_clock::time_point vblank;
  if (speed != 0 && aml_display_last_vblank(vblank))
  {
    const double period = DVD_TIME_BASE / m_displayFps;
    const double late = std::chrono::duration<double>(clockTime - vblank).count() * DVD_TIME_BASE;
    if (late < 2 * period)
      clock -= (late - period * std::floor(late / period)) * speed;
  }
  return clock;
}

void CRenderManager::PreInit()
{
  {
    std::unique_lock lock(m_statelock);
    if (m_renderState != STATE_UNCONFIGURED)
      return;
  }

  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_PREINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to preinit", __FUNCTION__);
    }
  }

  std::unique_lock lock(m_statelock);

  if (!m_pRenderer)
  {
    CreateRenderer();
  }

  UpdateLatencyTweak();

  m_QueueSize   = 2;
  m_QueueSkip   = 0;
  m_presentstep = PRESENT_IDLE;
  m_bRenderGUI = true;

  m_initEvent.Set();
}

void CRenderManager::UnInit()
{
  if (!CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    m_initEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_UNINIT);
    if (!m_initEvent.Wait(2000ms))
    {
      CLog::Log(LOGERROR, "{} - timed out waiting for renderer to uninit", __FUNCTION__);
    }
  }

  std::unique_lock threadLock(m_presentThreadLock);
  StopPresentThread();

  std::unique_lock lock(m_statelock);

  m_overlays.UnInit();
  // UnInit empties the overlay render buffers but, unlike Flush(), does not
  // repaint - so a subtitle/menu on screen at stop lingers on the cached Amlogic
  // OSD front buffer until an unrelated redraw. Force one repaint (process thread
  // only, like Flush()) so the emptied overlay plane is re-composited at stop.
  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
    OVERLAY::MarkDirty();
  m_debugRenderer.Dispose();

  m_captureBlit.reset();
  if (m_pRenderer)
    m_pRenderer->EndRenderSession();
  DeleteRenderer();

  m_renderState = STATE_UNCONFIGURED;
  m_clockSync.Reset();
  m_dvdClock.GetVsyncPhase().SetPhasePeriod(0);
  m_picture.Reset();
  m_bRenderGUI = false;
  CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);

  m_initEvent.Set();
}

bool CRenderManager::Flush(bool wait, bool saveBuffers)
{
  if (!m_pRenderer)
    return true;

  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    CLog::Log(LOGDEBUG, "{} - flushing renderer", __FUNCTION__);

// fix deadlock on Windows only when is enabled 'Sync playback to display'
#ifndef TARGET_WINDOWS
    CSingleExit exitlock(CServiceBroker::GetWinSystem()->GetGfxContext());
#endif

    std::unique_lock lock(m_statelock);
    std::unique_lock lock2(m_presentlock);
    std::unique_lock lock3(m_datalock);

    if (m_pRenderer)
    {
      m_overlays.Flush();
      m_debugRenderer.Flush();
      // Flushing the overlay buffers removes the composited subtitle/menu
      // bitmaps, but the Amlogic GUI keeps scanning out the cached OSD front
      // buffer until something dirties it - so a subtitle or menu overlay that
      // was on screen at a stop/flush lingers over the (now black or changed)
      // video until an unrelated redraw. Force one repaint so the emptied
      // overlay plane is re-composited and swapped. Safe: this branch runs on
      // the render/process thread (IsProcessThread guard above), the only
      // thread allowed to touch the dirty-region tracker.
      OVERLAY::MarkDirty();

      if (!m_pRenderer->Flush(saveBuffers))
      {
        m_queued.clear();
        m_discard.clear();
        m_free.clear();
        m_startSource = -1;
        m_startShowsAlone = false;
        m_presentsource = -1;
        m_presentsourcePast = -1;
        m_guiPresentSource = -1;
        m_planeSource = -1;
        m_offTimelineSource = -1;
        m_presentstep = PRESENT_IDLE;
        for (int i = 0; i < m_QueueSize; i++)
          m_free.push_back(i);
      }

      m_flushEvent.Set();
    }
  }
  else
  {
    m_flushEvent.Reset();
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_RENDERER_FLUSH);
    if (wait)
    {
      if (!m_flushEvent.Wait(1000ms))
      {
        CLog::Log(LOGERROR, "{} - timed out waiting for renderer to flush", __FUNCTION__);
        return false;
      }
      else
        return true;
    }
  }
  return true;
}

void CRenderManager::CreateRenderer()
{
  if (!m_pRenderer)
  {
    CVideoBuffer *buffer = nullptr;
    if (m_pConfigPicture)
      buffer = m_pConfigPicture->videoBuffer;

    auto renderers = VIDEOPLAYER::CRendererFactory::GetRenderers();
    for (auto &id : renderers)
    {
      if (id == "default")
        continue;

      m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer(id, buffer);
      if (m_pRenderer)
      {
        return;
      }
    }
    m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer("default", buffer);
  }
}

void CRenderManager::DeleteRenderer()
{
  if (m_pRenderer)
  {
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);

    delete m_pRenderer;
    m_pRenderer = NULL;
  }
}

bool CRenderManager::CompositeVideoCapture(KODI::RENDERING::CAPTURE::CaptureResult& result)
{
  std::unique_lock lock(m_statelock);
  if (m_renderState != STATE_CONFIGURED || !m_pRenderer)
    return true;

  return m_pRenderer->CompositeVideoCapture(result);
}

void CRenderManager::ServiceVideoCaptures()
{
  using namespace KODI::RENDERING::CAPTURE;

  const auto captureService = CServiceBroker::GetCaptureService();
  if (!captureService)
    return;

  const auto requests = captureService->TakeActive(CaptureContent::VIDEO);
  if (requests.empty())
    return;

  // the renderer does not draw video into the framebuffer, so the copy-back
  // below would capture the GUI (if any) instead of the video; fail the request
  if (m_pRenderer->VideoBypassesFramebuffer())
  {
    for (const auto& request : requests)
    {
      CaptureResult result;
      if (m_pRenderer->CaptureVideoFrame(request->spec, result))
        captureService->Complete(request, std::move(result));
      else
        captureService->Fail(request);
    }
    return;
  }

  CRect src;
  CRect dst;
  CRect view;
  m_pRenderer->GetVideoRect(src, dst, view);

  // zoom modes push destRect past the output; the copy is clamped to the
  // visible region, so native-size targets must be sized from it too
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  CRect visible{dst};
  visible.Intersect(
      CRect(0.0f, 0.0f, static_cast<float>(gfx.GetWidth()), static_cast<float>(gfx.GetHeight())));

  if (!m_captureBlit)
    m_captureBlit = std::make_unique<CCaptureBlit>();

  for (const auto& request : requests)
  {
    const unsigned int width =
        request->spec.width ? request->spec.width : static_cast<unsigned int>(visible.Width());
    const unsigned int height =
        request->spec.height ? request->spec.height : static_cast<unsigned int>(visible.Height());

    CaptureResult result;
    if (m_captureBlit->Blit(visible, width, height, request->spec.format) &&
        m_captureBlit->Read(result))
    {
      result.color = GetOutputColorMetadata(*CServiceBroker::GetWinSystem());
      // the presented PQ is the content's during passthrough, so carry its
      // mastering metadata verbatim: the source peak an SDR tonemap needs.
      // NOTE: m_picture, not m_pConfigPicture, which Configure() has already
      // reset by the time this frame reaches CONFIGURED.
      result.hasDisplayMetadata = m_picture.hasDisplayMetadata;
      result.displayMetadata = m_picture.displayMetadata;
      result.hasLightMetadata = m_picture.hasLightMetadata;
      result.lightMetadata = m_picture.lightMetadata;
      result.content = CaptureContent::VIDEO; // this tap delivers video-only
      captureService->Complete(request, std::move(result));
    }
    else
      captureService->Fail(request);
  }
}

void CRenderManager::SetViewMode(int iViewMode)
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->SetViewMode(iViewMode);
  m_playerPort->VideoParamsChange();
}

// No picture presented: a disc screen with no playlist behind it, or the gap
// between a new video's Configure() and its first frame. A real player shows
// the disc's graphics over black here, so draw the presentation-time
// composition over the full screen (the fullscreen window has already cleared
// to black). Nothing else in the video path applies without a picture.
void CRenderManager::RenderWithoutPicture(bool gui, bool configured)
{
  CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
  auto& gfx = winSystem->GetGfxContext();

  // the fullscreen video window owns this; a GUI video control (a skin's
  // preview) must not get the disc's full-screen graphics
  if (!gfx.IsFullScreenVideo())
    return;

  CRect view(0, 0, static_cast<float>(gfx.GetWidth()), static_cast<float>(gfx.GetHeight()));

  if (!gui)
  {
    // the HDR composite only exists once a renderer is configured
    if (configured && m_overlays.HasHDROverlays(-1))
    {
      m_overlays.SetVideoRect(view, view, view);
      const bool offscreen = winSystem->BeginHdrOverlayRender();
      m_overlays.RenderHDROverlays(-1);
      if (offscreen)
        winSystem->EndHdrOverlayRender(true);
    }
    else if (configured)
    {
      // nothing HDR this frame: the composite must not keep sampling the
      // last one (as the picture path does)
      winSystem->EndHdrOverlayRender(false);
    }
    return;
  }

  m_overlays.SetVideoRect(view, view, view);
  m_overlays.Render(-1);
}

void CRenderManager::Render(bool clear, DWORD flags, DWORD alpha, bool gui)
{
  CSingleExit exitLock(CServiceBroker::GetWinSystem()->GetGfxContext());

  {
    std::unique_lock lock(m_statelock);
    if (GuiSource() == -1 || (m_renderState != STATE_CONFIGURED))
    {
      const bool configured = m_renderState == STATE_CONFIGURED;
      lock.unlock();
      RenderWithoutPicture(gui, configured);
      return;
    }
  }

  if (!gui && m_pRenderer->IsGuiLayer())
    return;

  bool presented = false;
  if (!gui || m_pRenderer->IsGuiLayer())
  {
    SPresent& m = m_Queue[GuiSource()];

    if( m.presentmethod == PRESENT_METHOD_BOB )
      PresentFields(clear, flags, alpha);
    else if( m.presentmethod == PRESENT_METHOD_BLEND )
      PresentBlend(clear, flags, alpha);
    else
      PresentSingle(clear, flags, alpha);

    presented = true;
  }

  // the just-presented region is video-only: OSD, GUI and subtitles come later
  if (presented)
    ServiceVideoCaptures();

  if (presented && !gui)
  {
    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);

    // Off-screen when the platform composites them (see BeginHdrOverlayRender),
    // straight onto the back buffer otherwise.
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
    if (m_overlays.HasHDROverlays(GuiSource()))
    {
      const bool offscreen = winSystem->BeginHdrOverlayRender();
      m_overlays.RenderHDROverlays(GuiSource());
      if (offscreen)
        winSystem->EndHdrOverlayRender(true);
    }
    else
      winSystem->EndHdrOverlayRender(false);
  }

  // Under the HDR GUI composite the video pass draws onto the PQ back buffer that
  // the GUI is composited over, so only HDR overlays belong there; the GUI pass
  // still renders the debug overlay into the FBO.
  if (gui || (m_renderDebug && !CServiceBroker::GetWinSystem()->IsHdrComposite()))
  {
    if (!m_pRenderer->IsGuiLayer())
      m_pRenderer->Update();

    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    m_overlays.SetVideoRect(src, dst, view);
    m_overlays.Render(GuiSource());

    // DV L5 "osdst": report whether a subtitle/overlay is actually painted this
    // frame - per-frame accurate (forced subs + in-window regular subs only, NOT
    // mere track enablement), so the DV L5 path un-masks the letterbox bars only
    // while text is really on screen. See CBitstreamConverter::processDoviRpu.
    aml_dv_set_subtitles_visible(m_overlays.HasVisibleOverlay(m_presentsource));

    if (m_renderDebug)
    {
      if (m_renderDebugVideo)
      {
        DEBUG_INFO_VIDEO video = m_pRenderer->GetDebugInfo(GuiSource());
        DEBUG_INFO_RENDER render = CServiceBroker::GetWinSystem()->GetDebugInfo();

        m_debugRenderer.SetInfo(video, render);
      }
      else
      {
        DEBUG_INFO_PLAYER info;

        m_playerPort->GetDebugInfo(info.audio, info.video, info.player);
        info.readahead = m_playerPort->GetReadAheadDebugInfo();

        double refreshrate, clockspeed;
        int missedvblanks;
        info.vsync = StringUtils::Format("VSyncOff: {:.1f} latency: {:.3f}  ",
                                         m_clockSync.m_syncOffset / 1000,
                                         DVD_TIME_TO_MSEC(m_displayLatency) / 1000.0f);
        if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
        {
          info.vsync += StringUtils::Format("VSync: refresh:{:.3f} missed:{} speed:{:.3f}%",
                                            refreshrate, missedvblanks, clockspeed * 100);
        }

        m_debugRenderer.SetInfo(info);
      }

      m_debugRenderer.Render(src, dst, view);

      m_debugTimer.Set(1000ms);
      m_renderedDebugOverlay = true;
    }
  }

  if (m_presenting)
    return;

  const SPresent& m = m_Queue[m_presentsource];

  {
    std::unique_lock lock(m_presentlock);

    if (m_presentstep == PRESENT_FRAME)
    {
      if (m.presentmethod == PRESENT_METHOD_BOB)
        m_presentstep = PRESENT_FRAME2;
      else
        m_presentstep = PRESENT_IDLE;
    }
    else if (m_presentstep == PRESENT_FRAME2)
      m_presentstep = PRESENT_IDLE;

    if (m_presentstep == PRESENT_IDLE)
    {
      if (!m_queued.empty())
        m_presentstep = PRESENT_READY;
    }

    m_presentevent.notifyAll();
  }
}

bool CRenderManager::IsGuiLayer()
{
  {
    std::unique_lock lock(m_statelock);

    if (!m_pRenderer)
      return false;

    int index = GuiSource();
    if (index == -1)
      index = 0;
    if ((m_pRenderer->IsGuiLayer() && IsPresenting()) || m_renderedDebugOverlay ||
        m_overlays.HasVisibleOverlay(index))
      return true;

    if (m_renderDebug && m_debugTimer.IsTimePast())
      return true;
  }
  return false;
}

/* simple present method */
void CRenderManager::PresentSingle(bool clear, DWORD flags, DWORD alpha)
{
  const int source = GuiSource();
  // the vsync thread owns the past frame while presenting; that renderer draws no video here
  const int past = m_presenting ? -1 : m_presentsourcePast;
  const SPresent& m = m_Queue[source];

  if (m.presentfield == FS_BOT)
    m_pRenderer->RenderUpdate(source, past, clear, flags | RENDER_FLAG_BOT, alpha);
  else if (m.presentfield == FS_TOP)
    m_pRenderer->RenderUpdate(source, past, clear, flags | RENDER_FLAG_TOP, alpha);
  else
    m_pRenderer->RenderUpdate(source, past, clear, flags, alpha);
}

/* new simpler method of handling interlaced material, *
 * we just render the two fields right after each other */
void CRenderManager::PresentFields(bool clear, DWORD flags, DWORD alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if(m_presentstep == PRESENT_FRAME)
  {
    if( m.presentfield == FS_BOT)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD0, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD0, alpha);
  }
  else
  {
    if( m.presentfield == FS_TOP)
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_FIELD1, alpha);
    else
      m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_FIELD1, alpha);
  }
}

void CRenderManager::PresentBlend(bool clear, DWORD flags, DWORD alpha)
{
  const SPresent& m = m_Queue[m_presentsource];

  if( m.presentfield == FS_BOT )
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_BOT | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_TOP, alpha / 2);
  }
  else
  {
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, clear, flags | RENDER_FLAG_TOP | RENDER_FLAG_NOOSD, alpha);
    m_pRenderer->RenderUpdate(m_presentsource, m_presentsourcePast, false, flags | RENDER_FLAG_BOT, alpha / 2);
  }
}

void CRenderManager::UpdateLatencyTweak()
{
  float fps = CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
  const RESOLUTION_INFO res = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
  const bool isHDREnabled = CServiceBroker::GetWinSystem()->GetOSHDRStatus() == HDR_STATUS::HDR_ON;
  const bool isHDRUsed = isHDREnabled && (m_picture.hdrType != StreamHdrType::HDR_TYPE_NONE);

  float refresh = fps;
  if (CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution() == RES_WINDOW)
    refresh = 0; // No idea about refresh rate when windowed, just get the default latency
  m_latencyTweak = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          refresh, isHDRUsed, res.iScreenHeight));

  CLog::Log(LOGDEBUG, "CRenderManager::UpdateLatencyTweak - got latency tweak of {:.1f}ms with a refresh rate of {:.3f}Hz and resolution of {:d}, HDR used: {}",
    m_latencyTweak.load(), refresh, res.iScreenHeight, isHDRUsed);
}

void CRenderManager::UpdateDisplayFps()
{
  const RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  if (res == m_displayFpsResolution && !m_displayFpsStale)
    return;

  m_displayFpsResolution = res;
  m_displayFps = static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS());
  m_displayFpsStale = false;
}

void CRenderManager::UpdateDisplayPeriod(double displayFps)
{
  const double displayPeriod = DVD_TIME_BASE / displayFps;
  if (m_clockSync.m_enabled || displayPeriod != m_clockSync.m_displayPeriod)
    m_dvdClock.GetVsyncPhase().SetPeriods(0, displayPeriod, false);
  m_clockSync.m_enabled = false;
  m_clockSync.m_displayPeriod = displayPeriod;
}

void CRenderManager::UpdateResolution()
{
  if (m_bTriggerUpdateResolution)
  {
    if (CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() && CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot())
    {
      if (m_amdv_wait_delay == -1)
        return;

      if (m_amdv_wait_delay > 0)
      {
        m_amdv_wait_delay--;
        return;
      }
      else if (IsSwitchGateOpen())
      {
        const RenderStereoMode user_stereo_mode =
          CServiceBroker::GetGUI()->GetStereoscopicsManager().GetStereoModeByUser();
        STEREOSCOPIC_PLAYBACK_MODE playbackMode =
          static_cast<STEREOSCOPIC_PLAYBACK_MODE>(CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
        if (!m_picture.stereoMode.empty() && m_picture.stereoMode != "mono" &&
            playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
            user_stereo_mode == RenderStereoMode::UNDEFINED)
          m_bTriggerUpdateResolution = false;

        if (m_bTriggerUpdateResolution)
        {
          {
            // a vsync step already past its m_switching test finishes its queue first
            std::unique_lock lock(m_statelock);
            m_switching = true;
          }
          // Whether we may CHOOSE a different display mode. Separate from whether
          // the window update runs at all: on Amlogic the HDMI colour attributes
          // for a Dolby Vision engage or release are decided inside
          // CreateNewWindow (aml_output_wire_stale -> apply_dv_wire_format /
          // the RESERVED6 hand-back), and skipping the update entirely because
          // the user does not want refresh-rate switching left the link on the
          // GUI's own format with the DV core already engaged. Measured on an
          // AM9 Pro 2026-09-19 with videoplayer.adjustrefreshrate = Off: a live
          // VS10 switch to DV put the core in IPT_TUNNEL while the wire stayed
          // 12-bit YUV422 and the sink's EOTF never left SDR - no DV signal at
          // all - and the leaving path was equally inert. Reported from the
          // field as "DV-Std with 10-bit RGB instead of the 8-bit RGB tunnel",
          // which is the same fault on a sink that negotiates further.
          const bool mayChooseMode =
              CResolutionUtils::AdjustRefreshRate() != ADJUST_REFRESHRATE_OFF &&
              m_fps > 0.0f;

          // Keeping the incumbent resolution makes this a no-op for everyone
          // else: CreateNewWindow still returns "no need to create a new window"
          // unless something genuinely changed - the HDR type, the stereo mode,
          // or a stale DV wire - so refresh-rate switching stays off for the
          // people who asked for it off.
          // Disc-session mode hold: a menu-domain segment holds the INCUMBENT
          // RESOLUTION instead of re-clocking HDMI for the menu's resolution
          // (strict sinks drop signal and re-train on every re-clock; menus
          // tolerate a one-time refresh switch, a resolution re-lock per
          // segment they don't). The held mode still adopts the content's
          // REFRESH so 23.976 bumpers play at native cadence. See
          // ChooseHeldResolution for the session anchor.
          const bool held = mayChooseMode && aml_disc_mode_hold();
          RESOLUTION res =
              !mayChooseMode
                  ? CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution()
                  : (aml_disc_mode_hold()
                         ? ChooseHeldResolution(
                               m_fps,
                               CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution(),
                               !m_picture.stereoMode.empty(), m_picture.iWidth, m_picture.iHeight)
                         : CResolutionUtils::ChooseBestResolution(
                               m_fps, m_picture.iWidth, m_picture.iHeight,
                               !m_picture.stereoMode.empty()));
          // A segment that chose its own resolution - the feature, when the
          // disc started there (a resume, or a title started directly) - is
          // the session's anchor too: otherwise the first menu opened later
          // anchors on the menu's own resolution (1080p on a UHD disc) and the
          // session pays a re-clock down and another back up. Cleared at player
          // teardown, so plain file playback is unaffected.
          if (mayChooseMode && !held && m_picture.iWidth > 0 && m_picture.iHeight > 0)
            aml_set_disc_mode_anchored(true);
          CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);
          CServiceBroker::GetWinSystem()->GetGfxContext().SetVideoResolution(res, false);
          UpdateDisplayFps();
          UpdateLatencyTweak();
          if (m_pRenderer)
            m_pRenderer->Update();
          std::unique_lock lock(m_statelock);
          m_switching = false;
          if (m_presenting)
            m_pRenderer->WakeVsyncPresent();
        }
        m_bTriggerUpdateResolution = false;
        m_playerPort->VideoParamsChange();
      }
    }
  }
}

bool CRenderManager::IsSwitchGateOpen() const
{
  return !CServiceBroker::GetDataCacheCore().IsVideoHwDecoder() || aml_video_started() ||
         std::chrono::steady_clock::now() - m_videostarted > std::chrono::seconds(m_render_timeout);
}

void CRenderManager::TriggerUpdateResolution(float fps, int width, int height, std::string &stereomode)
{
  if (width)
  {
    m_fps = fps;
    m_picture.iWidth = width;
    m_picture.iHeight = height;
    m_picture.stereoMode = stereomode;
  }
  {
    std::unique_lock lock(m_statelock);
    m_videostarted = std::chrono::steady_clock::now();
  }
  m_bTriggerUpdateResolution = true;
}

void CRenderManager::ToggleDebug()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = false;
}

void CRenderManager::ToggleDebugVideo()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = true;
}

void CRenderManager::SetSubtitleVerticalPosition(int value, bool save)
{
  m_overlays.SetSubtitleVerticalPosition(value, save);
}

bool CRenderManager::AddVideoPicture(const VideoPicture& picture, volatile std::atomic_bool& bStop, EINTERLACEMETHOD deintMethod, bool wait)
{
  std::unique_lock lock(m_presentlock);

  if (m_free.empty())
    return false;

  int index = m_free.front();

  {
    std::unique_lock lock(m_datalock);
    if (!m_pRenderer)
      return false;

    m_pRenderer->AddVideoPicture(picture, index);
  }


  // set fieldsync if picture is interlaced
  EFIELDSYNC displayField = FS_NONE;
  if (picture.iFlags & DVP_FLAG_INTERLACED)
  {
    if (deintMethod != EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE)
    {
      if (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST)
        displayField = FS_TOP;
      else
        displayField = FS_BOT;
    }
  }

  EPRESENTMETHOD presentmethod = PRESENT_METHOD_SINGLE;
  if (deintMethod == VS_INTERLACEMETHOD_NONE)
  {
    presentmethod = PRESENT_METHOD_SINGLE;
    displayField = FS_NONE;
  }
  else
  {
    if (displayField == FS_NONE)
      presentmethod = PRESENT_METHOD_SINGLE;
    else
    {
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        presentmethod = PRESENT_METHOD_BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        presentmethod = PRESENT_METHOD_BOB;
      else
      {
        if (!m_pRenderer->WantsDoublePass())
          presentmethod = PRESENT_METHOD_SINGLE;
        else
          presentmethod = PRESENT_METHOD_BOB;
      }
    }
  }


  SPresent& m = m_Queue[index];
  m.presentfield = displayField;
  m.presentmethod = presentmethod;
  m.pts = picture.pts;
  m_queued.push_back(m_free.front());
  m_free.pop_front();
  m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());

  // signal to any waiters to check state
  if (m_presentstep == PRESENT_IDLE)
  {
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (wait)
  {
    m_startSource = index;
    m_startShowsAlone = false;
    m_forceNext = true;
    XbmcThreads::EndTime<> endtime(200ms);
    while (m_presentstep == PRESENT_READY)
    {
      m_presentevent.wait(lock, 20ms);
      if(endtime.IsTimePast() || bStop)
      {
        if (!bStop)
        {
          CLog::Log(LOGWARNING, "CRenderManager::AddVideoPicture - timeout waiting for render");
        }
        break;
      }
    }
    m_forceNext = false;
  }

  return true;
}

void CRenderManager::AddOverlay(std::shared_ptr<CDVDOverlay> o, double pts, int depth)
{
  int idx;
  {
    std::unique_lock lock(m_presentlock);
    if (m_free.empty())
      return;
    idx = m_free.front();
  }
  std::unique_lock lock(m_datalock);
  m_overlays.AddOverlay(std::move(o), pts, idx, depth);
}

bool CRenderManager::Supports(ERENDERFEATURE feature) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(feature);
  else
    return false;
}

bool CRenderManager::Supports(ESCALINGMETHOD method) const
{
  std::unique_lock lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(method);
  else
    return false;
}

int CRenderManager::WaitForBuffer(volatile std::atomic_bool& bStop,
                                  std::chrono::milliseconds timeout)
{
  std::unique_lock lock(m_presentlock);

  // check if gui is active and discard buffer if not
  // this keeps videoplayer going
  if (!m_bRenderGUI || !g_application.GetRenderGUI())
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
    {
      int idx = m_queued.front();
      presenttime = m_Queue[idx].pts;
    }
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    m_presentevent.wait(lock, sleeptime);
    DiscardBuffer();
    return 0;
  }

  XbmcThreads::EndTime<> endtime{timeout};
  while(m_free.empty())
  {
    m_presentevent.wait(lock, std::min(50ms, timeout));
    if (endtime.IsTimePast() || bStop)
    {
      return -1;
    }
  }

  const int level = m_queued.size() + m_discard.size();
  const int index = m_free.front();
  // the vsync thread never waits behind the overlay lock
  if (m_presenting)
    lock.unlock();

  // make sure overlay buffer is released, this won't happen on AddOverlay
  m_overlays.Release(index);

  // return buffer level
  return level;
}

void CRenderManager::PrepareNextRender()
{
  if (m_queued.empty())
  {
    CLog::Log(LOGERROR, "CRenderManager::PrepareNextRender - asked to prepare with nothing available");
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
    return;
  }

  if (!m_showVideo && !m_forceNext)
    return;

  // a phase shift can move the clock, so it goes before the clock of the release is taken;
  // a commit is taken first, so the delays set before it are applied before it is passed on
  const bool commit = m_videoDelayCommit.exchange(false);
  const int videoDelay = m_videoDelay;
  if (videoDelay != m_appliedVideoDelay)
  {
    m_dvdClock.GetVsyncPhase().ShiftVsyncPhase(DVD_MSEC_TO_TIME(videoDelay - m_appliedVideoDelay));
    m_appliedVideoDelay = videoDelay;
  }
  if (commit)
    m_dvdClock.GetVsyncPhase().CommitVsyncShift();

  double vsyncAdjust = 0.0;
  const double frameOnScreen = m_presenting ? GetVsyncEdgeClock(m_releaseClockEpoch, vsyncAdjust)
                                            : m_dvdClock.GetClock(m_releaseClockEpoch, vsyncAdjust);
  m_releaseClock = frameOnScreen + vsyncAdjust;
  m_releaseClockTaken = true;
  const double frametime =
      1.0 / static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) *
      DVD_TIME_BASE;

  m_displayLatency = CalcDisplayLatency(m_queued.front());

  // While the clock is paused, frameOnScreen does not advance, so adding the display
  // latency would pick a frame ahead of the one actually shown. That only holds for
  // renderers that draw the video into our framebuffer and re-pick every refresh.
  // Renderers that hand frames to a hardware plane queue (VideoBypassesFramebuffer)
  // cannot take a released frame back: frames released without the latency during an
  // internal pause (caching, display reset) keep that lead and video stays ahead of audio.
  const bool isPaused =
      m_dvdClock.IsPaused() && !(m_pRenderer && m_pRenderer->VideoBypassesFramebuffer());
  double renderPts = frameOnScreen;
  if (!isPaused)
    renderPts += m_displayLatency;

  const double nextFramePts =
      m_dvdClock.GetClockSpeed() < 0 ? renderPts : m_Queue[m_queued.front()].pts;

  if (m_clockSync.m_enabled && !m_presenting)
  {
    double err = fmod(renderPts - nextFramePts, frametime);
    m_clockSync.m_error += err;
    m_clockSync.m_errCount ++;
    if (m_clockSync.m_errCount > 30)
    {
      const double average = m_clockSync.m_error / m_clockSync.m_errCount;
      m_clockSync.m_syncOffset = average;
      m_clockSync.m_error = 0;
      m_clockSync.m_errCount = 0;

      m_dvdClock.SetVsyncAdjust(-average);
    }
    if (!isPaused)
      renderPts += frametime / 2 - m_clockSync.m_syncOffset;
  }
  else if (m_clockSync.m_enabled)
  {
    // the vsync thread reads the phase at the vsync that releases a picture; another thread can
    // fold it into the clock or drop it, so the release takes it with its clock
    if (!isPaused)
      renderPts += m_clockSync.m_phasePeriod / 2 + vsyncAdjust;
  }
  else
  {
    // the vsync thread leaves the phase to CheckEnableClockSync, which can hold it pending
    if (!m_presenting)
      m_dvdClock.SetVsyncAdjust(0);
    // with no lock to the display, release at the nearest vsync
    if (!isPaused)
      renderPts += frametime / 2;
  }

  CLog::LogFC(LOGDEBUG, LOGAVTIMING,
              "frameOnScreen: {:.3f} renderPts: {:.3f} nextFramePts: {:.3f} -> diff: {:.3f}  render: {:d} "
              "forceNext: {:d}",
              frameOnScreen / DVD_TIME_BASE, renderPts / DVD_TIME_BASE, nextFramePts / DVD_TIME_BASE,
              (renderPts - nextFramePts) / DVD_TIME_BASE, renderPts >= nextFramePts, m_forceNext);

  bool combined = false;
  if (m_presentsourcePast >= 0)
  {
    m_discard.push_back(m_presentsourcePast);
    m_presentsourcePast = -1;
    combined = true;
  }

  if (renderPts >= nextFramePts || m_forceNext)
  {
    // see if any future queued frames are already due
    auto iter = m_queued.begin();
    int idx = *iter;
    int lateframes = 0;

    while (iter != m_queued.end())
    {
      // the slot for rendering in time is [pts .. (pts + frametime)]
      // renderer/drivers have internal queues, being slightly late here does not mean that
      // we are really late. The likelihood that we recover decreases the greater m_lateframes
      // get. Skipping a frame is easier than having decoder dropping one (lateframes > 10)
      double x = (m_lateframes <= 6) ? 0.98 : 0;
      if (renderPts < m_Queue[*iter].pts + x * frametime)
        break;
      lateframes++;
      idx = *iter;
      ++iter;
    }

    // skip late frames
    while (m_queued.front() != idx)
    {
      m_presentsourcePast = m_queued.front();
      m_queued.pop_front();

      if (m_presentsourcePast >= 0)
      {
        m_discard.push_back(m_presentsourcePast);
        m_QueueSkip++;
        m_presentsourcePast = -1;
      }
    }

    if (m_displayReset)
    {
      m_QueueSkip = 0;
      m_lateframes = 0;
      m_displayReset = false;
    }

    if (lateframes)
      m_lateframes += lateframes;
    else
      m_lateframes = 0;

    m_presentstep = PRESENT_FLIP;
    if (m_presentsource != -1)
      m_discard.push_back(m_presentsource);
    m_presentsource = idx;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency;
    m_presentevent.notifyAll();

    m_playerPort->UpdateRenderBuffers(m_queued.size(), m_discard.size(), m_free.size());
  }
  else if (!combined && !m_presenting && renderPts > (nextFramePts - frametime))
  {
    m_lateframes = 0;
    m_presentstep = PRESENT_FLIP;
    m_presentsourcePast = m_presentsource;
    m_presentsource = m_queued.front();
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - m_displayLatency - frametime / 2;
    m_presentevent.notifyAll();
  }
}

double CRenderManager::CalcReleaseLead(int index)
{
  const int presentLatency = m_pRenderer->GetPresentLatency();
  const double displayLatency =
      presentLatency >= 0
          ? presentLatency * 1000.0 / m_displayFps + m_pRenderer->GetPresentHold(index)
          : static_cast<double>(
                CServiceBroker::GetWinSystem()->GetGfxContext().GetDisplayLatency());

  return m_latencyTweak + displayLatency;
}

double CRenderManager::CalcDisplayLatency(int index)
{
  return DVD_MSEC_TO_TIME(
      CalcReleaseLead(index) - m_appliedVideoDelay -
      static_cast<double>(CServiceBroker::GetWinSystem()->GetFrameLatencyAdjustment()));
}

bool CRenderManager::IsRefreshSwitchPending() const
{
  const CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  return m_bTriggerUpdateResolution && gfx.IsFullScreenVideo() && gfx.IsFullScreenRoot() &&
         m_fps > 0.0f &&
         CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
             CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF;
}

std::optional<double> CRenderManager::GetReleaseLead()
{
  std::unique_lock lock(m_statelock);

  if (m_renderState != STATE_CONFIGURED || !m_pRenderer || m_pRenderer->GetPresentLatency() < 0)
    return UNKNOWN_RELEASE_LEAD_MS;

  // no lead until the display mode of a pending refresh switch is applied. A start picture the
  // kernel took and reported as a frame opens the switch's gate by itself; any other start
  // switches after the pictures the clock releases
  const bool switchPending = IsRefreshSwitchPending();
  const bool gateOpen = switchPending && IsSwitchGateOpen();

  std::unique_lock lock2(m_presentlock);
  if ((switchPending && (m_startShowsAlone || gateOpen)) || m_switching || m_displayFpsStale)
    return {};

  return CalcReleaseLead(m_startSource);
}

void CRenderManager::DiscardBuffer()
{
  std::unique_lock lock2(m_presentlock);

  m_startSource = -1;
  m_startShowsAlone = false;
  while(!m_queued.empty())
  {
    m_discard.push_back(m_queued.front());
    m_queued.pop_front();
  }
  m_offTimelineSource = m_presentsource;

  if(m_presentstep == PRESENT_READY)
    m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
}

bool CRenderManager::GetStats(int &lateframes, double &pts, int &queued, int &discard)
{
  std::unique_lock lock(m_presentlock);
  lateframes = m_lateframes / 10;
  pts = m_presentpts;
  queued = m_queued.size();
  discard  = m_discard.size();
  return true;
}

void CRenderManager::CheckEnableClockSync()
{
  std::unique_lock lock(m_statelock);

  // refresh rate can be a multiple of video fps
  double diff = 1.0;
  int framesPerVsync = 1;
  const double displayFps = m_displayFps;

  if (m_fps != 0)
  {
    double fps = static_cast<double>(m_fps);
    double refreshrate, clockspeed;
    int missedvblanks;
    if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
    {
      fps *= clockspeed;
    }
    framesPerVsync = std::max(1, static_cast<int>(std::round(fps / displayFps)));

    diff = displayFps / fps;
    if (diff < 1.0)
      diff = 1.0 / diff;

    // Calculate distance from nearest integer proportion
    diff = std::abs(std::round(diff) - diff);
  }

  if (diff < 0.0005)
  {
    double phasePeriod = DVD_TIME_BASE / displayFps;
    if (m_presenting)
      phasePeriod /= framesPerVsync;
    if (!m_clockSync.m_enabled || phasePeriod != m_clockSync.m_phasePeriod)
    {
      // a phase read on another grid or before clock sync was on does not hold
      if (m_presenting)
      {
        m_clockSync.m_syncOffset = 0;
        m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
      }
      // the clock keeps the periods from a change to the next one or a reset
      m_dvdClock.GetVsyncPhase().SetPeriods(m_presenting ? phasePeriod : 0, phasePeriod, true);
    }
    m_clockSync.m_enabled = true;
    m_clockSync.m_phasePeriod = phasePeriod;
  }
  else
  {
    UpdateDisplayPeriod(displayFps);
    // a start sync waits for the refresh rate that the pending switch sets
    if (m_presenting && IsRefreshSwitchPending())
      m_dvdClock.GetVsyncPhase().SetVsyncPhasePending();
    else
      m_dvdClock.SetVsyncAdjust(0);
  }

  m_playerPort->UpdateClockSync(m_clockSync.m_enabled);
}
