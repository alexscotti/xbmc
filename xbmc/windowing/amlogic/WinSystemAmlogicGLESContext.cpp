/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <chrono>

#include "VideoSyncAML.h"
#include "WinSystemAmlogicGLESContext.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h"
#include "platform/linux/SysfsPath.h"
#include "ServiceBroker.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "messaging/ApplicationMessenger.h"
#include "rendering/gles/GuiCompositeShaderGLES.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/MathUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "threads/SingleLock.h"
#include "windowing/GraphicContext.h"
#include "windowing/WindowSystemFactory.h"

using namespace KODI;
using namespace KODI::WINDOWING::AML;
using namespace std::chrono_literals;

namespace
{
// a frame is picked while the previous flip is pending, and a flip goes live at the vsync after
// its commit
constexpr float PRESENT_DEPTH_REFRESHES = 2.0f;
} // namespace

CWinSystemAmlogicGLESContext::CWinSystemAmlogicGLESContext()
: m_pGLContext(new CEGLContextUtils(EGL_PLATFORM_GBM_MESA, "EGL_EXT_platform_base"))
{
}

void CWinSystemAmlogicGLESContext::Register()
{
  KODI::WINDOWING::CWindowSystemFactory::RegisterWindowSystem(CreateWinSystem, "aml");
}

std::unique_ptr<CWinSystemBase> CWinSystemAmlogicGLESContext::CreateWinSystem()
{
  return std::make_unique<CWinSystemAmlogicGLESContext>();
}

bool CWinSystemAmlogicGLESContext::InitWindowSystem()
{
  if (!CWinSystemAmlogic::InitWindowSystem())
  {
    return false;
  }

  if (!m_pGLContext->CreatePlatformDisplay(m_amlGBMUtils->GetDevice(), m_amlGBMUtils->GetDevice()))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (!m_pGLContext->InitializeDisplay(EGL_OPENGL_ES_API))
  {
    m_pGLContext->Destroy();
    return false;
  }

  EGLint renderableType{EGL_OPENGL_ES3_BIT};
  if (!m_pGLContext->ChooseConfig(renderableType))
  {
    renderableType = EGL_OPENGL_ES2_BIT;
    if (!m_pGLContext->ChooseConfig(renderableType))
    {
      m_pGLContext->Destroy();
      return false;
    }
  }

  CEGLAttributesVec contextAttribs;
  contextAttribs.Add({{EGL_CONTEXT_CLIENT_VERSION, (renderableType == EGL_OPENGL_ES3_BIT) ? 3 : 2}});

  if (!m_pGLContext->CreateContext(contextAttribs))
  {
    m_pGLContext->Destroy();
    return false;
  }

  if (CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_ANDROID_native_fence_sync") &&
      CEGLUtils::HasExtension(GetEGLDisplay(), "EGL_KHR_fence_sync"))
  {
    m_eglFence = std::make_unique<KODI::UTILS::EGL::CEGLFence>(GetEGLDisplay());
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindowSystem()
{
  if (IsPresentationReady())
  {
    SetPresentationReady(false);
    m_amlDisplay->aml_set_drmDevice_active(false);
  }

  m_pGLContext->DestroyContext();
  m_pGLContext->Destroy();
  return CWinSystemAmlogic::DestroyWindowSystem();
}

bool CWinSystemAmlogicGLESContext::CreateNewWindow(const std::string& name,
                                               bool fullScreen,
                                               RESOLUTION_INFO& res)
{
  RESOLUTION_INFO current_resolution;
  current_resolution.iWidth = current_resolution.iHeight = 0;
  const RenderStereoMode stereo_mode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();

  // check for frac_rate_policy change
  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  int cur_fractional_rate = m_amlDisplay->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR);

  bool nativeGUI = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);

  StreamHdrType hdrType = CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType();
  bool force_mode_switch_by_hdr = (m_hdrType != hdrType);
  bool force_mode_switch_by_stereo_mode = (m_stereo_mode != stereo_mode);
  bool force_mode_switch_by_fractional_rate = (cur_fractional_rate != fractional_rate);
  bool force_mode_switch_by_hotplug = m_amlDisplay->GetHotPlug();
  bool force_mode_switch_by_wire = m_amlDisplay->aml_output_wire_stale();

  // get current used resolution
  if (!m_amlDisplay->aml_get_native_resolution(&current_resolution))
  {
    CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext::{}: failed to receive current resolution", __FUNCTION__);
    SetPresentationReady(false);
    return false;
  }

  const std::string new_hdrStr = CStreamDetails::HdrTypeToString(hdrType);
  const std::string old_hdrStr = CStreamDetails::HdrTypeToString(m_hdrType);
  CLog::Log(LOGDEBUG,
            "CWinSystemAmlogicGLESContext::{}: "
            "m_bWindowCreated: {}, "
            "hdrType: {}({}), "
            "force mode switch by - hdr: {}, frac rate: {}, stereo mode: {}, hotplug: {}, wire: {}",
            __FUNCTION__, m_bWindowCreated, new_hdrStr.empty() ? "none" : new_hdrStr,
            old_hdrStr.empty() ? "none" : old_hdrStr, force_mode_switch_by_hdr,
            force_mode_switch_by_fractional_rate, force_mode_switch_by_stereo_mode,
            force_mode_switch_by_hotplug, force_mode_switch_by_wire);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "cur: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    current_resolution.iWidth, current_resolution.iHeight, current_resolution.iScreenWidth, current_resolution.iScreenHeight,
    current_resolution.fRefreshRate, current_resolution.dwFlags, m_nativeGUI);
  CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: "
    "res: iWidth: {:04d}, iHeight: {:04d}, iScreenWidth: {:04d}, iScreenHeight: {:04d}, fRefreshRate: {:02.2f}, dwFlags: {:02x}, nativeGUI: {}",
    __FUNCTION__,
    res.iWidth, res.iHeight, res.iScreenWidth, res.iScreenHeight, res.fRefreshRate, res.dwFlags, nativeGUI);

  // check if mode switch is needed
  if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth &&
      current_resolution.iScreenHeight == res.iScreenHeight && m_bFullScreen == fullScreen &&
      current_resolution.fRefreshRate == res.fRefreshRate &&
      (current_resolution.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
          (res.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
      m_bWindowCreated && nativeGUI == m_nativeGUI && !force_mode_switch_by_hdr &&
      !force_mode_switch_by_hotplug && !force_mode_switch_by_fractional_rate &&
      !force_mode_switch_by_stereo_mode && !force_mode_switch_by_wire)
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: No need to create a new window", __FUNCTION__);
    aml_dv_engage_pending_disc_session(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
    return true;
  }

  // An HDR type change (or a stale DV wire) at an unchanged mode needs the HDMI
  // link re-decided and nothing else: the mode string is the same, so the DRM
  // mode set is a no-op ("mode ... is already set") apart from the wire
  // handling, and the GBM/EGL surface would be rebuilt identical. But the full
  // path below tells every display resource the display is lost first, and
  // CVideoPlayer pauses video, audio and the clock until the surface is back:
  // ~0.4s of a held picture at every DV engage, then a 10-frame jump as the
  // video catches up (10 Cloverfield Lane's Paramount logo on an AM9 Pro,
  // 2026-10-23). So update the link in place, without losing the display.
  const bool same_mode =
      m_bWindowCreated && m_bFullScreen == fullScreen && nativeGUI == m_nativeGUI &&
      current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth &&
      current_resolution.iScreenHeight == res.iScreenHeight &&
      MathUtils::FloatEquals(current_resolution.fRefreshRate, res.fRefreshRate, 0.06f) &&
      (current_resolution.dwFlags & D3DPRESENTFLAG_MODEMASK) ==
          (res.dwFlags & D3DPRESENTFLAG_MODEMASK);
  // While the display reads as disconnected there is no mode to set: the DRM
  // mode set is skipped ("connector of drmDevice is not connected") and the
  // current mode reads as a placeholder, so the comparison above fails and the
  // full rebuild below ran for nothing - ~210ms of a held picture right as a
  // film launched from the gui starts, because the gui's HDFury input switch
  // drops HPD at that moment (10 Cloverfield Lane on an AM9 Pro, 2026-10-23).
  // The reconnect that follows runs this again with the hotplug flag and does
  // the mode set and the wire, so only record what changed.
  if (m_bWindowCreated && !m_amlDisplay->aml_get_display_connected() &&
      !force_mode_switch_by_hotplug)
  {
    CLog::Log(LOGINFO, "CWinSystemAmlogicGLESContext::{}: display not connected - leaving "
              "the window as it is until the reconnect", __FUNCTION__);
    m_hdrType = hdrType;
    return true;
  }

  // The same in-place update serves a reconnect at an unchanged mode: what it
  // needs is the mode set (the connector came back with the CRTC off) and the
  // DV wire, not a new surface. The surface teardown was ~220ms of held picture
  // after every reconnect during playback. A reconnect still tells the display
  // resources the display was lost and is back - the audio output re-checks its
  // passthrough on that - and marks presentation ready again, which the
  // reconnect handler cleared.
  if (same_mode &&
      (force_mode_switch_by_hdr || force_mode_switch_by_wire || force_mode_switch_by_hotplug) &&
      !force_mode_switch_by_fractional_rate && !force_mode_switch_by_stereo_mode)
  {
    CLog::Log(LOGINFO, "CWinSystemAmlogicGLESContext::{}: {} at an unchanged mode - "
              "updating the HDMI link in place", __FUNCTION__,
              force_mode_switch_by_hotplug ? "reconnect"
              : force_mode_switch_by_hdr   ? "HDR type change"
                                           : "stale DV wire");
    m_hdrType = hdrType;
    if (force_mode_switch_by_hotplug)
    {
      std::unique_lock<CCriticalSection> lock(m_resourceSection);
      for (IDispResource* resource : m_resources)
        resource->OnLostDisplay();
    }
    m_amlDisplay->set_native_resolution(res, m_framebuffer_name, stereo_mode, true,
                                        force_mode_switch_by_hotplug);
    aml_dv_engage_pending_disc_session(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
    if (force_mode_switch_by_hotplug)
    {
      std::unique_lock<CCriticalSection> lock(m_resourceSection);
      for (IDispResource* resource : m_resources)
        resource->OnResetDisplay();
    }
    // Repaint the GUI as the full path does after a new surface. The GUI only
    // redraws what is dirty, and nothing is dirty after a reconnect, so the last
    // frame flipped before it stayed on the OSD plane over the video: the Home
    // screen with its busy spinner for the whole of 10 Cloverfield Lane's logo
    // when launched from the gui (the HDFury input switch is the reconnect).
    if (force_mode_switch_by_hotplug)
      m_guiRepaintFrames = 3;
    if (m_amlDisplay->aml_get_display_connected())
      SetPresentationReady(true);
    return true;
  }

  // destroy old window, then create a new one
  DestroyWindow();

  // check if a forced mode switch is required
  if (force_mode_switch_by_hotplug)
  {
    m_force_mode_switch = true;
    m_hotplug_mode_switch = true;
  }
  else if (force_mode_switch_by_stereo_mode)
  {
    m_force_mode_switch = true;
  }
  else
  if (current_resolution.iWidth == res.iWidth && current_resolution.iHeight == res.iHeight &&
      current_resolution.iScreenWidth == res.iScreenWidth && current_resolution.iScreenHeight == res.iScreenHeight &&
      MathUtils::FloatEquals(current_resolution.fRefreshRate, res.fRefreshRate, 0.06f))
  {
    // same resolution, check frac rate and other parameter
    if (force_mode_switch_by_fractional_rate || force_mode_switch_by_hdr ||
        force_mode_switch_by_wire)
      m_force_mode_switch = true;
  }

  if (m_force_mode_switch)
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{}: force mode switch", __FUNCTION__);

  // refresh backup data
  m_hdrType = hdrType;
  m_stereo_mode = stereo_mode;
  m_bFullScreen = fullScreen;
  m_nativeGUI = nativeGUI;

  if (!CWinSystemAmlogic::CreateNewWindow(name, fullScreen, res))
  {
    return false;
  }

  // the disc-session DV engage waits for this mode set, so the sink locks once
  aml_dv_engage_pending_disc_session(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);

  uint32_t format = m_pGLContext->GetConfigAttrib(EGL_NATIVE_VISUAL_ID);
  if (!m_amlGBMUtils->CreateSurface(res.iWidth, res.iHeight, format))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create GBM surface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->CreatePlatformSurface(
          m_amlGBMUtils->GetSurface(),
          reinterpret_cast<EGLNativeWindowType>(m_amlGBMUtils->GetSurface())))
  {
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext::{} - failed to create CreatePlatformSurface", __FUNCTION__);
    DestroyWindow();
    return false;
  }

  if (!m_pGLContext->BindContext())
  {
    DestroyWindow();
    return false;
  }

  // The new surface has no cached OSD frame for the dirty-driven GUI skip to
  // keep on screen.
  m_guiRepaintFrames = 3;

  if (!m_delayDispReset)
  {
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
      (*i)->OnResetDisplay();
  }

  if (m_amlDisplay->aml_get_display_connected())
    SetPresentationReady(true);

  return true;
}

bool CWinSystemAmlogicGLESContext::DestroyWindow()
{
  m_pGLContext->DestroySurface();
  return CWinSystemAmlogic::DestroyWindow();
}

bool CWinSystemAmlogicGLESContext::ResizeWindow(int newWidth, int newHeight, int newLeft, int newTop)
{
  CRenderSystemGLES::ResetRenderSystem(newWidth, newHeight);
  return true;
}

bool CWinSystemAmlogicGLESContext::SetFullScreen(bool fullScreen, RESOLUTION_INFO& res, bool blankOtherDisplays)
{
  if (!CreateNewWindow("", fullScreen, res))
    return false;

  CRenderSystemGLES::ResetRenderSystem(res.iWidth, res.iHeight);
  return true;
}

void CWinSystemAmlogicGLESContext::SetVSyncImpl(bool enable)
{
  if (!m_pGLContext->SetVSync(enable))
  {
    CLog::Log(LOGERROR, "{},Could not set egl vsync", __FUNCTION__);
  }
}

// The link against the Dolby Vision form going out, looked at from the render
// loop. The decoder makes this check as it takes frames (CAMLCodec::CheckDvWire),
// so a paused film had none: a TV-led / player-led change made while paused
// was followed by the kernel and not by the link, unless a hot-plug happened
// to re-decide it (seen 2027-01-01: standard Dolby Vision's packet over the
// 4:2:2 12-bit link until play went on). Here a link that has not fitted for
// three looks a second apart (the decoder's own check has had its turn by
// then) is re-trained the same way; then nothing for ten seconds.
static void CheckDvWireWhileIdle()
{
  static std::chrono::steady_clock::time_point next;
  static int misfits = 0;

  const auto now = std::chrono::steady_clock::now();
  if (now < next)
    return;
  next = now + std::chrono::seconds(1);

  if (!aml_dv_core_outputs_dv() || !aml_dv_wire_format_mismatch())
  {
    misfits = 0;
    return;
  }
  if (++misfits < 3)
    return;
  misfits = 0;

  const RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  CLog::Log(LOGINFO, "CheckDvWireWhileIdle: the DV core outputs DV over a link that does not "
            "fit it and no frame is being decoded - requesting a window update to re-train it");
  CServiceBroker::GetAppMessenger()->PostMsg(TMSG_SETVIDEORESOLUTION, res, 1);
  next = now + std::chrono::seconds(10);
}

void CWinSystemAmlogicGLESContext::PresentRender(bool rendered, bool videoLayer)
{
  if (IsHotplugPending() || !IsPresentationReady())
  {
    KODI::TIME::Sleep(10ms);
    return;
  }

  if (m_guiRepaintFrames > 0)
    CServiceBroker::GetGUI()->GetWindowManager().MarkDirty();

  aml_dv_led_retry();
  CheckDvWireWhileIdle();

  // Dolby Vision: is anything of ours over the film? A menu or the seek bar
  // (visible controls), a subtitle or another overlay of the player's, or a
  // film that does not fill the screen (AMLUtils, aml_dv_gui_on).
  {
    const bool windowed = !CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo();
    const bool controls = CServiceBroker::GetGUI()->GetWindowManager().HasVisibleControls();
    const auto appPlayer = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
    const bool overlay = appPlayer && appPlayer->HasOverlayPixels();
    static int said = -1;
    const int now = (windowed ? 1 : 0) | (controls ? 2 : 0) | (overlay ? 4 : 0);
    if (now != said)
    {
      said = now;
      CLog::Log(LOGDEBUG, "PresentRender: over the film: not full screen {}, visible controls {}, "
                "player overlay {}", windowed, controls, overlay);
    }
    aml_dv_gui_on(windowed || controls || overlay);
  }

  SetVSync(true);
  if (rendered)
  {
#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_amlDisplay->TakeOutFenceFd();
      if (fd != -1)
      {
        m_eglFence->CreateKMSFence(fd);
        m_eglFence->WaitSyncGPU();
      }

      m_eglFence->CreateGPUFence();
    }
#endif

    // Ignore errors - eglSwapBuffers() sometimes fails during modeswaps on AML,
    // there is probably nothing we can do about it
    m_pGLContext->TrySwapBuffers();

#if defined(EGL_ANDROID_native_fence_sync) && defined(EGL_KHR_fence_sync)
    if (m_eglFence)
    {
      int fd = m_eglFence->FlushFence();
      m_amlDisplay->SetInFenceFd(fd);

      m_eglFence->WaitSyncCPU();
    }
#endif

    if (m_amlGBMUtils && m_amlGBMUtils->LockFrontBuffer(m_amlDisplay->aml_get_Device_handle()))
    {
      // this flip latches no earlier than the vsync after the last step: pace on the next one
      m_presentStepSeen = CAMLCodec::PresentSteps();
      m_amlDisplay->FlipPage(m_amlGBMUtils->GetFBId());
      if (m_guiRepaintFrames > 0)
        m_guiRepaintFrames--;
    }
  }
  else if (!videoLayer)
  {
    m_amlDisplay->aml_drmDevice_vsync();
  }

  // video frames reach the plane from the vsync thread, so the loop paces on its steps; while
  // it has no vsync, a loop that did not flip waits for the vblank as it does without video
  if (!CAMLCodec::WaitPresentStep(m_presentStepSeen,
                                  rendered ? m_amlDisplay->GetOutFenceFd() : -1) &&
      !rendered && videoLayer)
    m_amlDisplay->aml_drmDevice_vsync();

  if (m_delayDispReset && m_dispResetTimer.IsTimePast())
  {
    m_delayDispReset = false;
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
      (*i)->OnResetDisplay();
    // the player clock runs again: pick now, not a vsync later
    CAMLCodec::RequestVsyncStep();
  }
}

// Clear the OSD/overlay plane to opaque black at playback teardown. On this
// dual-plane box the OSD/GBM plane keeps scanning out its cached front buffer
// until a real cleared present swaps in (see the compositing notes above); when
// a BD menu / subtitle overlay is still up at stop, the overlay renderer is
// destroyed and no normal render pass overdraws those pixels, so the stale menu
// lingers. Present a genuine cleared buffer through the vetted PresentRender
// path (guarded LockFrontBuffer + fence handshake), once per buffer in the
// swap chain, paced on vblank so each NONBLOCK atomic commit settles before the
// next buffer is reused. Caller guarantees the rendering thread + current
// context.
void CWinSystemAmlogicGLESContext::ClearOverlayPlane()
{
  if (!m_pGLContext || !m_amlGBMUtils)
    return;

  // Bind the default framebuffer: on a DV/HDR (composite) disc the GUI FBO may
  // still be bound, and a raw glClear would clear that offscreen texture rather
  // than the back buffer that is presented.
  if (m_guiFbo.IsValid() && m_guiFbo.IsBound())
    m_guiFbo.EndRender();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDisable(GL_SCISSOR_TEST);

  // Opaque black: makes the OSD plane itself black regardless of the amvideo
  // plane teardown (a transparent clear would let residual video show through).
  // black is 0 in every transfer function, so this is correct on the PQ
  // composite plane too, without running the composite shader.
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);

  for (int i = 0; i < 3; i++)
  {
    glClear(GL_COLOR_BUFFER_BIT);
    PresentRender(true, false);
    m_amlDisplay->aml_drmDevice_vsync();
  }

  m_guiFboClean = true;
}

// GUI HDR/DV compositing. The GUI/OSD is rendered into an sRGB FBO, then a
// single full-screen pass transforms it sRGB -> BT.709->BT.2020 -> ST2084 PQ
// (CGuiCompositeShaderGLES) into the OSD plane back buffer. This does the
// transfer/gamut/PQ conversion ONCE, post-blend, so anti-aliased and
// translucent GUI edges blend correctly in sRGB rather than in PQ space (the
// per-primitive shader encode did the latter -> aliased menu text). Ported
// from CWinSystemGbmGLESContext; Amlogic has no Kodi-managed DRM planes but is
// structurally dual-plane - the OSD/GBM plane is alpha-composited over the
// separate amvideo hardware plane by the VPP - so the GBM D2P branches are
// taken unconditionally here.
float CWinSystemAmlogicGLESContext::GetDisplayLatency()
{
  return PRESENT_DEPTH_REFRESHES / m_gfxContext->GetFPS() * 1000.0f;
}

bool CWinSystemAmlogicGLESContext::SetGuiCompositing(int colorTransfer)
{
  m_guiCompositing = (colorTransfer != 0);

  if (m_guiCompositing)
  {
    if (!m_compositeShader)
    {
      std::string defines;
      if (UseLimitedColor())
        defines += "#define KODI_LIMITED_RANGE 1\n";
      m_compositeShader = std::make_unique<CGuiCompositeShaderGLES>(defines);
      if (!m_compositeShader->CompileAndLink())
      {
        CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to compile GUI composite shader");
        m_compositeShader.reset();
        m_guiCompositing = false;
        return false;
      }
    }

    // GUI reference white follows videoscreen.guipeakluminance instead of the
    // composite's hardcoded 203 nits, so the setting is a working brightness
    // control here too and means the same thing as on the per-primitive path.
    // At the shipped default this is ~199 nits, i.e. a <2% change from before.
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(GetGuiSdrPeakLuminance()));
    m_compositeShader->SetSdrPeak(peak);

    if (!m_compositeShader->CreateLUTs(colorTransfer))
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to create LUTs");
      m_compositeShader.reset();
      m_guiCompositing = false;
      return false;
    }
    m_guiCompositeTransfer = colorTransfer;
    m_guiCompositePeak = peak;
  }
  else
  {
    m_guiFbo.Cleanup();
    m_guiFboWidth = 0;
    m_guiFboHeight = 0;
    m_hdrFbo.Cleanup();
    m_hdrFboWidth = 0;
    m_hdrFboHeight = 0;
    m_hdrFboHasContent = false;
    m_hdrFboUnavailable = false;
    m_compositeShader.reset();
  }

  return m_guiCompositing;
}

bool CWinSystemAmlogicGLESContext::BeginRender()
{
  if (!CRenderSystemGLES::BeginRender())
    return false;

  // The HDR overlay FBO holds content only for the frame whose video pass drew
  // it (EndHdrOverlayRender sets this again). Without the reset, a window with
  // no video pass - the user backing out to a skin window without a
  // videowindow, or RenderWithoutPicture returning early - kept compositing the
  // last subtitle/menu frame under the GUI until playback stopped.
  m_hdrFboHasContent = false;

  // CApplication::Render runs the video pass (RenderEx) before the GUI here. HDR
  // overlays go to their own FBO when it can be created (BeginHdrOverlayRender)
  // and fall back to this back buffer otherwise. Clear before that pass rather
  // than after it, or the composite would present a fallback draw wiped - and
  // letterbox areas would keep stale swap-chain content otherwise.
  if (m_guiCompositing)
  {
    // the scissor box still holds whatever the previous frame's GUI left
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::BeginGuiComposite(bool guiWillRender)
{
  if (!m_guiCompositing)
    return false;

  m_guiWillRender = guiWillRender;

  int width = m_nWidth;
  int height = m_nHeight;

  // create or recreate FBO if size changed
  if (!m_guiFbo.IsValid() || m_guiFboWidth != width || m_guiFboHeight != height)
  {
    m_guiFbo.Cleanup();

    if (!m_guiFbo.Initialize())
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to initialize GUI FBO");
      return false;
    }

    if (!m_guiFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA))
    {
      CLog::Log(LOGERROR, "CWinSystemAmlogicGLESContext: failed to create GUI FBO texture {}x{}",
                width, height);
      m_guiFbo.Cleanup();
      return false;
    }

    if (GetEnabledFrontToBackRendering() && !m_guiFbo.AttachDepthBuffer(width, height))
    {
      CLog::Log(LOGERROR,
                "CWinSystemAmlogicGLESContext: failed to attach depth buffer to GUI FBO {}x{}",
                width, height);
      m_guiFbo.Cleanup();
      return false;
    }

    m_guiFboWidth = width;
    m_guiFboHeight = height;
    m_guiFboClean = false; // fresh FBO is undefined, force a clear
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext: created GUI FBO {}x{}", width, height);
  }

  // GUI render skipped this frame: leave the FBO bind/clear out. The prior
  // sRGB GUI content is implicitly preserved and the cached composited OSD
  // front buffer keeps being scanned out (PresentRender skips the swap).
  if (!guiWillRender)
    return true;

  // Pick up a live guipeakluminance change so GUI brightness can be dialled in
  // while a disc is playing, rather than only at the next stream start. One
  // settings read per composited frame - cheaper than the per-primitive path,
  // which already reads it on every shader enable (CGLESShader::OnEnabled) - and
  // the LUT is rebuilt only when the value actually moves.
  if (m_compositeShader)
  {
    const float peak(CGuiCompositeShaderGLES::PeakFromPQCode(GetGuiSdrPeakLuminance()));
    if (peak != m_guiCompositePeak)
    {
      m_compositeShader->SetSdrPeak(peak);
      if (!m_compositeShader->CreateLUTs(m_guiCompositeTransfer))
      {
        // CreateLUTs commits only on success, so the previous LUTs are still
        // live and the GUI keeps rendering correctly at the old reference white.
        // Put the shader's peak back in step with them, but still record the
        // requested value so a failed rebuild is not retried on every frame.
        CLog::Log(LOGWARNING, "CWinSystemAmlogicGLESContext: GUI peak luminance change "
                              "rejected, keeping the previous reference white");
        m_compositeShader->SetSdrPeak(m_guiCompositePeak);
      }
      m_guiCompositePeak = peak;
    }
  }

  if (!m_guiFbo.BeginRender())
    return false;

  // Clear only when the FBO holds stale content; idle frames are already clean.
  if (!m_guiFboClean)
  {
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    m_guiFboClean = true;
  }

  return true;
}

bool CWinSystemAmlogicGLESContext::BeginHdrOverlayRender()
{
  if (!m_guiCompositing)
    return false;

  const int width = m_nWidth;
  const int height = m_nHeight;
  if (!m_hdrFbo.IsValid() || m_hdrFboWidth != width || m_hdrFboHeight != height)
  {
    m_hdrFbo.Cleanup();
    if (!m_hdrFbo.Initialize() ||
        !m_hdrFbo.CreateAndBindToTexture(GL_TEXTURE_2D, width, height, GL_RGBA))
    {
      CLog::Log(LOGERROR,
                "CWinSystemAmlogicGLESContext: failed to create HDR overlay FBO {}x{}, "
                "drawing HDR overlays onto the back buffer",
                width, height);
      m_hdrFbo.Cleanup();
      m_hdrFboWidth = 0;
      m_hdrFboHeight = 0;
      m_hdrFboHasContent = false;
      m_hdrFboUnavailable = true;
      return false;
    }
    m_hdrFboWidth = width;
    m_hdrFboHeight = height;
    CLog::Log(LOGDEBUG, "CWinSystemAmlogicGLESContext: created HDR overlay FBO {}x{}", width,
              height);
  }

  if (!m_hdrFbo.BeginRender())
  {
    m_hdrFboUnavailable = true;
    return false;
  }
  m_hdrFboUnavailable = false;

  // the scissor box still holds whatever the previous frame's GUI left
  glDisable(GL_SCISSOR_TEST);
  glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glEnable(GL_SCISSOR_TEST);
  return true;
}

void CWinSystemAmlogicGLESContext::EndHdrOverlayRender(bool drawn)
{
  // drawn == true only ever follows a successful BeginHdrOverlayRender
  if (drawn)
    m_hdrFbo.EndRender();
  m_hdrFboHasContent = drawn && m_hdrFbo.IsValid();
}

void CWinSystemAmlogicGLESContext::EndGuiComposite()
{
  if (m_guiWillRender)
    m_guiFbo.EndRender();
}

// CompositeGui is the last GL operation in the frame (called just before the
// swap). GL state is not restored afterward; the next frame sets its own.
void CWinSystemAmlogicGLESContext::CompositeGui()
{
  if (!m_guiFbo.IsValid() || !m_guiFbo.IsBound() || !m_compositeShader)
    return;

  // m_guiFboClean tracks whether the FBO is empty AND the cached OSD front
  // buffer is valid; only update it when the GUI actually rendered this frame.
  if (m_guiWillRender)
  {
    const bool guiEmpty = (GetGUIElementCount() == 0);
    m_guiFboClean = guiEmpty;
    if (guiEmpty)
      return;
  }
  else if (m_guiFboClean)
  {
    return;
  }

  // GUI didn't re-render: the cached composited PQ frame is still in the OSD
  // plane front buffer. Skip the shader pass entirely; PresentRender skips the
  // swap (hasRendered==false) and the display HW keeps scanning it out while
  // the amvideo plane updates independently.
  if (!m_guiWillRender)
    return;

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, m_guiFbo.Texture());

  glEnable(GL_BLEND);

  // The OSD plane is alpha-composited over the amvideo plane by the VPP. The
  // default blend also multiplies the stored alpha (leaving src.a^2); the
  // hardware composite then reads that squared alpha and translucent GUI
  // pixels render at the wrong opacity. Composite the stored alpha "over"
  // (src.a + dst.a * (1 - src.a)) instead: the back buffer is cleared to 0, so
  // this is exactly src.a except under HDR overlays already drawn by the video
  // pass, which keep their coverage.
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

  // orthographic projection (screen coords, Y-down)
  float w = static_cast<float>(m_guiFboWidth);
  float h = static_cast<float>(m_guiFboHeight);

  GLfloat proj[16] = {2.0f / w, 0, 0, 0, 0, -2.0f / h, 0, 0, 0, 0, -1, 0, -1.0f, 1.0f, 0, 1};

  m_compositeShader->SetProjection(proj);
  m_compositeShader->SetHdrTexture(m_hdrFboHasContent ? m_hdrFbo.Texture() : 0);
  m_compositeShader->Enable();

  GLint posLoc = m_compositeShader->GetPosLoc();
  GLint texLoc = m_compositeShader->GetTexLoc();

  GLfloat vert[4][2] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
  GLfloat tex[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
  GLubyte idx[4] = {0, 1, 3, 2};

  glVertexAttribPointer(posLoc, 2, GL_FLOAT, GL_FALSE, 0, vert);
  glVertexAttribPointer(texLoc, 2, GL_FLOAT, GL_FALSE, 0, tex);
  glEnableVertexAttribArray(posLoc);
  glEnableVertexAttribArray(texLoc);

  glDrawElements(GL_TRIANGLE_STRIP, 4, GL_UNSIGNED_BYTE, idx);

  glDisableVertexAttribArray(posLoc);
  glDisableVertexAttribArray(texLoc);

  m_compositeShader->Disable();
}

EGLDisplay CWinSystemAmlogicGLESContext::GetEGLDisplay() const
{
  return m_pGLContext->GetEGLDisplay();
}

EGLSurface CWinSystemAmlogicGLESContext::GetEGLSurface() const
{
  return m_pGLContext->GetEGLSurface();
}

EGLContext CWinSystemAmlogicGLESContext::GetEGLContext() const
{
  return m_pGLContext->GetEGLContext();
}

EGLConfig  CWinSystemAmlogicGLESContext::GetEGLConfig() const
{
  return m_pGLContext->GetEGLConfig();
}

std::unique_ptr<CVideoSync> CWinSystemAmlogicGLESContext::GetVideoSync(CVideoReferenceClock *clock)
{
  std::unique_ptr<CVideoSync> pVSync(new CVideoSyncAML(clock));
  return pVSync;
}

bool CWinSystemAmlogicGLESContext::SupportsStereo(const RenderStereoMode mode) const
{
  if (m_amlDisplay->aml_display_support_3d() &&
      mode == RenderStereoMode::HARDWAREBASED) {
    // yes, we support hardware based MVC decoding
    return true;
  }

  return CRenderSystemGLES::SupportsStereo(mode);
}
