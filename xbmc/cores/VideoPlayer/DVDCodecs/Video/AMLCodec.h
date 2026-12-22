/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDVideoCodec.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "cores/IPlayer.h"
#include "windowing/Resolution.h"
#include "rendering/RenderSystem.h"
#include "utils/BitstreamConverter.h"
#include "utils/Geometry.h"

#include <deque>
#include <mutex>
#include <atomic>

typedef struct am_private_t am_private_t;

class DllLibAmCodec;

class PosixFile;
typedef std::shared_ptr<PosixFile> PosixFilePtr;

class CProcessInfo;

struct vpp_pq_ctrl_s {
	unsigned int length;
	union {
		void *ptr;/*point to pq_ctrl_s*/
		long long ptr_length;
	};
};

struct pq_ctrl_s {
	unsigned char sharpness0_en;
	unsigned char sharpness1_en;
	unsigned char dnlp_en;
	unsigned char cm_en;
	unsigned char vadj1_en;
	unsigned char vd1_ctrst_en;
	unsigned char vadj2_en;
	unsigned char post_ctrst_en;
	unsigned char wb_en;
	unsigned char gamma_en;
	unsigned char lc_en;
	unsigned char black_ext_en;
	unsigned char chroma_cor_en;
	unsigned char reserved;
};

#define _VE_CM  'C'
#define AMVECM_IOC_S_PQ_CTRL  _IOW(_VE_CM, 0x69, struct vpp_pq_ctrl_s)
#define AMVECM_IOC_G_PQ_CTRL  _IOR(_VE_CM, 0x6a, struct vpp_pq_ctrl_s)

#define AMLVIDEO_IOC_GET_VFQ     _IOR('V', 0x01, int)

class CAMLCodec
{
public:
  CAMLCodec(CProcessInfo &processInfo);
  virtual ~CAMLCodec();

  bool          OpenDecoder(CDVDStreamInfo &hints, bool doviIsFEL, bool isDualStream = false);
  bool          Enable_vadj1();
  void          CloseDecoder();
  void          Abort();
  void          Reset();

  bool          AddData(uint8_t *pData, size_t size, double dts, double pts);
  int           AddHDR10PData(uint8_t *pData, size_t iSize);
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture* pVideoPicture);

  //! @brief Keep the tiny-IDR padding gate in step with CBitstreamConverter's.
  //! The converter can only recognise a full enhancement layer once it has
  //! parsed an RPU carrying one, which may be long after OpenDecoder copied the
  //! flag. If the converter starts appending filler while this side still thinks
  //! it does not, the idle-input threshold is short by exactly the filler size
  //! and a benign park falls through to a decoder flush.
  void          SetFelIdrPadding(bool enabled) { m_felIdrPadding = enabled; }
  // an RPU of THIS stream said FEL (CBitstreamConverter::GetDoviFELSeen)
  void          SetFelSeen(bool seen) { m_felSeen = seen; }

  void          SetSpeed(int speed);
  void          SetDrain(bool drain){m_drain = drain;};
  void          SetVideoRect(const CRect &SrcRect, const CRect &DestRect);
  void          SetFramePackingBlank(int blank);
  void          SetVideoRate(int videoRate);
  uint64_t      GetOMXPts() const { return m_cur_pts; }
  uint32_t      GetBufferIndex() const { return m_bufferIndex; };
  bool          IsProgressive() const { return m_progressive; }
  float         GetBufferLevel(int new_chunk, int &data_len, int &free_len, int &size);
  static float  OMXPtsToSeconds(int omxpts);
  static int    OMXDurationToNs(int duration);
  int           GetAmlDuration() const;
  int           ReleaseFrame(const uint32_t index, bool bDrop = false,
                             uint32_t sessionGen = UINT32_MAX);
  // decode-session generation, bumped at every OpenDecoder: buffers carry
  // the generation they were decoded in, and ReleaseFrame refuses to QBUF a
  // previous session's index into the new v4l session (VC_REOPEN made
  // mid-stream close/open a recurring runtime path - review finding F7)
  uint32_t      GetSessionGeneration() const { return m_sessionGen.load(); }
  bool          IsOpen() const { return m_opened; }
  bool          IsRealtimeStream() const { return m_processInfo.IsRealtimeStream(); }
  double        GetPresentHold(uint32_t index);

  static int    PollFrame();
  static void   SetPollDevice(int device);

  enum class VsyncWake
  {
    VSYNC,
    STEP,
    TIMEOUT,
    NO_DEVICE,
    HANDOVER,
    INTERRUPTED,
    STOPPED,
  };
  //! Waits for the next amvideo vsync, interruptible by StopVsyncWait(),
  //! RequestVsyncStep() and a poll device change. Only one thread may wait while armed.
  //! After VSYNC, STEP or TIMEOUT the caller may pick until its next call, and a device
  //! change waits for that; a vsync that comes with a device change is HANDOVER, no pick.
  //! NO_DEVICE comes at once when the device goes, then once per bound without one.
  static VsyncWake PollVsync();
  //! Clears a vsync flag latched since the last wait; true if one was set
  static bool   ConsumeVsyncFlag();
  static bool   ArmVsyncWait();
  //! Ends the current or next wait with STEP; dropped without a poll device or in a change
  static void   RequestVsyncStep();
  static void   StopVsyncWait();
  //! Signals the end of a vsync thread step; `vsync` if it followed a real vsync
  static void   PublishPresentStep(bool vsync);
  //! Marks that the vsync thread queued a shown frame; PollVsync refuses a STEP until the
  //! next vsync (or timeout) so one vsync never gets two frames
  static void   NotePresented();
  static uint64_t PresentSteps();
  //! Waits for `fenceFd`, the out-fence of the GUI flip just issued (-1 for none), and for a
  //! step after `seen`. False while the vsync thread runs without a vsync to pace on (no poll
  //! device, missed vsyncs): the caller then waits for the vblank itself
  static bool   WaitPresentStep(uint64_t& seen, int fenceFd);

private:
  void          ShowMainVideo(const bool show);
  void          SetVideoZoom(const float zoom);
  void          SetVideoContrast(const int contrast);
  void          SetVideoBrightness(const int brightness);
  void          SetVideoSaturation(const int saturation);
  bool          OpenAmlVideo(const CDVDStreamInfo &hints);
  void          CloseAmlVideo();
  std::string   GetVfmMap(const std::string &name);
  void          SetVfmMap(const std::string &name, const std::string &map);
  int           DequeueBuffer();
  unsigned int  GetDecoderVideoRate();
  std::string   GetHDRStaticMetadata(bool dv_enable);

  struct DequeuedFrame
  {
    uint32_t index{0};
    uint64_t pts{0};
    bool deinterlaced{false};
    bool released{false};
    bool drop{false};
    // set only in m_lastQueued
    double hold{0.0};
  };

  DllLibAmCodec   *m_dll;
  std::atomic<bool> m_opened;
  bool             m_drain = false;
  am_private_t    *am_private;
  CDVDStreamInfo   m_hints;
  int              m_speed;
  uint64_t         m_cur_pts;
  uint64_t         m_last_pts;
  uint32_t         m_bufferIndex;
  bool             m_progressive{false};

  CRect            m_dst_rect;
  CRect            m_display_rect;

  int              m_view_mode = -1;
  RenderStereoMode m_guiStereoMode = RenderStereoMode::OFF;
  RenderStereoView m_guiStereoView = RenderStereoView::OFF;
  float            m_zoom = -1.0f;
  int              m_contrast = -1;
  int              m_brightness = -1;
  bool             m_vadj1_enabled = false;
  RESOLUTION       m_video_res = RES_INVALID;

  static const unsigned int STATE_PREFILLED  = 1;
  static const unsigned int STATE_HASPTS     = 2;

  unsigned int m_state;

  PosixFilePtr     m_amlVideoFile;
  std::mutex       m_amlVideoFileMutex;
  std::atomic<uint32_t> m_sessionGen{0};
  std::deque<DequeuedFrame> m_dequeuedFrames;
  //! Under m_amlVideoFileMutex: the frame queued last without a drop, with the hold it added
  DequeuedFrame m_lastQueued;
  std::string      m_defaultVfmMap;

  static std::atomic_flag  m_pollSync;
  static int m_pollDevice;
  // Packets AddData still searches for an in-band SPS when the extradata held
  // none, so the chroma location is known before the decoder gets the stream.
  static constexpr int CHROMA_LOC_MAX_PACKETS = 32;
  std::atomic<int> m_chromaLocPackets{0};
  static double m_ttd;
  CProcessInfo &m_processInfo;
  int m_decoder_timeout;
  // steady_clock, not system_clock: this is only ever differenced against
  // itself to time the decoder-stall timeout, which a wall-clock step would
  // trip (or suppress) with no decoder involvement at all.
  std::chrono::time_point<std::chrono::steady_clock> m_tp_last_frame;

  bool            m_buffer_level_ready;
  float           m_minimum_buffer_level;
  // Running average of the bytes in one access unit, from AddData. In stream
  // mode the running floor is a share of the stream buffer (10% = 1.5 MB),
  // which is ~7 access units of a 40 Mbit/s UHD title but ~30 s of a near-
  // static one (an overture card, a black title, ~400 kbit/s) - more than the
  // player ever reads ahead, so the gate opened only through the starve probe
  // and the picture stalled 1-5 s at a time. The floor is capped at
  // FLOOR_ACCESS_UNITS of these, so it stays a cushion of access units.
  float           m_auBytesAvg = 0.0f;
  // stream-buffer data_len at the previous GetPicture call: the parked
  // stall clock only engages while this is UNCHANGED (idle input); a
  // changing value with no frames out is a consume-without-output wedge
  int             m_park_last_data_len{-1};
  // Dual-stream (BL+EL) DV opened in stream dec_mode: skip the stream-buffer
  // fill gate in AddData. Covers disc playitems AND file-played BL+EL m2ts
  // rips - both are fed in short segments that can EOS below any fill
  // threshold, wedging the gate in a starve/reopen loop.
  bool            m_skipBufferFillGate = false;
  // Once the decoder has been given data but the fill gate has still not opened
  // and no frame has come out for a while, dequeue anyway - a short segment can
  // decode a picture and never reach the gate, stranding it in the v4l queue.
  bool            m_starve_bypass = false;
  // the last picture dequeued came out only because input stopped (starve
  // probe): a still or a segment tail, possibly the only picture there is
  bool            m_no_data_since_reset = true;
  // Starve-probe clock: wall time since the fill gate was last open or input
  // last arrived. New input also releases the probe latch (m_starve_bypass).
  std::chrono::steady_clock::time_point m_probe_idle_start{};
  std::chrono::steady_clock::time_point m_probe_last_poll{};
  uint64_t        m_probe_input_seq = 0;
  uint64_t        m_probe_seen_seq = 0;
  // Profile-7 FEL: CBitstreamConverter pads a tiny IDR access unit with filler
  // data so it clears the parser's fetch quantum. That deliberately pushes a
  // parked still ABOVE the idle-input threshold below, which would turn a
  // benign park into a decoder flush - so the threshold moves with the pad.
  bool            m_felIdrPadding = false;

  // Profile-7 FEL guard: a FEL title whose enhancement layer stops decoding
  // plays on as base layer alone - a different, wrong picture. Stop instead.
  // See CheckFelEnhancementLayer.
  void CheckFelEnhancementLayer();
  void ResetFelGuard();
  std::chrono::steady_clock::time_point m_felGuardStart{};
  std::chrono::steady_clock::time_point m_felGuardLastPoll{};
  int64_t         m_felGuardBl0 = -1;
  int64_t         m_felGuardEl0 = -1;

  // DV wire guard: the HDMI link must be in the DV tunnel format whenever the DV
  // core is outputting DV. See CheckDvWire.
  void CheckDvWire();
  std::chrono::steady_clock::time_point m_dvWireNextCheck{};
  // Source direct format re-applies this stream (CheckDvWire): three, then stop
  // asking, so a link that will not take it can never become a re-train loop.
  int m_sdWireTries = 0;
  // This stream opened on the native DV branch (a DV display): it must reach the
  // sink as DV. See CheckDvWire.
  bool            m_dvNativeWanted = false;
  int             m_dvReengageTries = 0;
  bool            m_felGuardTripped = false;
  // This decoder was opened on a Dolby Vision profile 7 stream that should
  // play as DV (device and display support it, not disabled by the user).
  // The FEL flag alone is not enough: CProcessInfo latches it for the life of
  // the player, which Kodi reuses across files, so it can still say FEL on a
  // stream that is not Dolby Vision at all (21 Jump Street's HDR10 intro).
  bool            m_felGuardEligible = false;
  bool            m_felSeen = false;

  // Set by a flush so a write loop in progress gives up. Written from the
  // player thread, read by the video thread.
  std::atomic_bool m_abort{false};

  // How long a codec write has been failing, so it can be reset periodically
  // and the packet finally given up on.
  bool m_wrFailActive = false;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailStart;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailLastReset;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailLastWarn;
  // The idle-input park deliberately returns VC_BUFFER forever rather than
  // flushing a healthy session. That silence is right for playback and wrong
  // for diagnosis: a park that never ends looks exactly like a frozen picture
  // with nothing in the log. Report one, and its recovery.
  std::chrono::steady_clock::time_point m_park_start{};
  bool            m_park_reported = false;
  // the stuck tail of a drained FEL stream got its one push (see PadDrainedFelTail)
  bool            m_drainTailPadded = false;
  void            PadDrainedFelTail(int data_len);
};
