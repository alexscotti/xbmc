/*
 *  Copyright (C) 2025 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <atomic>
#include <chrono>
#include <gbm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <atomic>
#include <memory>
#include <unistd.h>
#include <utility>
#include <vector>

#include "rendering/RenderSystemTypes.h"
#include "threads/CriticalSection.h"
#include "utils/HDRCapabilities.h"
#include "windowing/Resolution.h"

struct drm_fb
{
  uint32_t fb_id;
  uint32_t format;
};

class CAMLGBMUtils
{
public:
  CAMLGBMUtils(int fd);
  struct gbm_device *GetDevice() const { return m_device.get(); }
  struct gbm_surface *GetSurface() const { return m_surface.get(); }
  bool CreateSurface(int width, int height, uint32_t format);
  uint32_t GetFBId() { return m_drm_fb->fb_id; }
  bool LockFrontBuffer(int fd);
private:
  struct drm_fb* GetFBFromBo(int fd, struct gbm_bo* bo);

  struct GbmDeviceDeleter
  {
    void operator()(struct gbm_device* d) const noexcept
    {
      if (d)
        gbm_device_destroy(d);
    }
  };

  struct GbmSurfaceDeleter
  {
    void operator()(struct gbm_surface* s) const noexcept
    {
      if (s)
        gbm_surface_destroy(s);
    }
  };

  struct CGBMSurfaceBuffer
  {
    CGBMSurfaceBuffer(struct gbm_surface* surface)
      : m_surface(surface), m_bo(gbm_surface_lock_front_buffer(surface))
    {
    }
    ~CGBMSurfaceBuffer()
    {
      if (m_surface && m_bo)
        gbm_surface_release_buffer(m_surface, m_bo);
    }
    struct gbm_bo* Get() const { return m_bo; }
  private:
    struct gbm_surface* m_surface{nullptr};
    struct gbm_bo* m_bo{nullptr};
  };

  uint32_t m_format;
  std::unique_ptr<struct gbm_device, GbmDeviceDeleter> m_device{nullptr};
  std::unique_ptr<struct gbm_surface, GbmSurfaceDeleter> m_surface{nullptr};
  std::unique_ptr<CGBMSurfaceBuffer> m_buffer{nullptr};
  struct drm_fb* m_drm_fb{nullptr};
};

class CAMLDRMUtils
{
public:
  CAMLDRMUtils();
  virtual ~CAMLDRMUtils();

  int aml_get_drmDevice_handle() const { return m_fd; }
  // under the lock: HotplugEvent frees and rebuilds m_crtc on the main thread
  uint32_t aml_get_drmDevice_crtc_id()
  {
    std::unique_lock<CCriticalSection> lock(m_drmSection);
    return CrtcIdForProperties();
  }
  int aml_get_drmDevice_crtc_index() const { return m_crtcIndex; }
  void aml_init_drmDevice();
  void aml_drmDevice_vsync();
  std::string aml_get_drmDevice_mode();
  std::string aml_get_drmDevice_modes();
  bool aml_set_drmDevice_mode(const RESOLUTION_INFO &res, std::string mode,
    const RenderStereoMode stereo_mode, std::string framebuffer_name, bool force_mode_switch,
    bool hotplug_mode_switch);
  int aml_get_drmProperty(std::string name,
                          unsigned int obj_type,
                          void* data = nullptr,
                          int* data_len = nullptr);
  void aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value);
  void aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value);
  int aml_get_drmDevice_modes_count(drmModeConnection *connection);
  std::string aml_get_drmDevice_preferred_mode();
  bool aml_set_drmDevice_active(std::string mode, int fractional_rate,
    const RenderStereoMode stereo_mode, bool active);
  bool aml_get_drmDevice_connected() const { return m_connection == DRM_MODE_CONNECTED; }
  // the CRTC to read and write properties on, connected or not (0: none)
  uint32_t CrtcIdForProperties() const;
  bool aml_output_wire_stale();
  void FlipPage(uint32_t fb_id);

  void SetInFenceFd(int fd) { if (m_inFenceFd != -1) close(m_inFenceFd); m_inFenceFd = fd; }
  int TakeOutFenceFd()
  {
    int fd{-1};
    return std::exchange(m_outFenceFd, fd);
  }
  int GetOutFenceFd() const { return m_outFenceFd; }
private:
  void CleanAndClose();
  void aml_init_drmDevice_display();
  void aml_set_framebuffer_resolution(unsigned int width,
                                      unsigned int height,
                                      std::string framebuffer_name);
  int aml_get_drmDevice();
  int get_drmProp(unsigned int id,
                  std::string name,
                  unsigned int obj_type,
                  void* data = nullptr,
                  int* data_len = nullptr);
  void apply_dv_wire_format();
  bool leaving_dv_wire() const;
  // Source direct: the HDMI colour space for a mode (see the .cpp), and the
  // props that carry it in a commit. true when Source direct decides the wire.
  bool source_direct_wire(const std::string& mode, unsigned int& cs, unsigned int& bd) const;
  void add_source_direct_wire(const std::string& mode, drmModeAtomicReqPtr req);
  void apply_source_direct_wire(const std::string& mode);
  void set_drmProp(unsigned int id, std::string name,
    unsigned int obj_type, unsigned int value, drmModeAtomicReqPtr req);
  bool SupportsFormat(drmModePlane *plane, uint32_t format);
  int m_fd{-1};
  // The last mode set left the link in a DV tunnel format: TV-led (RGB/444
  // 8-bit) or player-led/LLDV (YUV422 12-bit). Either one has to be handed back
  // to the kernel on the way out - see leaving_dv_wire().
  bool m_wireDvTunnel{false};
  // The last commit forced the colour space for Source direct, so turning it
  // off (or a mode it cannot have) hands the decision back to the kernel.
  bool m_wireSourceDirect{false};
  // The mode set last goes out as frame packed 3D (source_direct_wire)
  bool m_framePacked{false};
  // aml_set_drmDevice_active committed a mode (false: the mode was already set)
  bool m_modeCommitted{false};
  int m_width;
  int m_height;
  int m_ScreenWidth;
  int m_ScreenHeight;
  CCriticalSection m_drmSection;

  drmModeResPtr m_resources{nullptr};
  drmModeConnectorPtr m_connector{nullptr};
  drmModeConnection m_connection{DRM_MODE_DISCONNECTED};
  drmModeEncoderPtr m_encoder{nullptr};
  drmModeCrtcPtr m_crtc{nullptr};
  //! index of m_crtc in the device's CRTC list
  std::atomic<int> m_crtcIndex{0};
  drmModeCrtcPtr m_orig_crtc{nullptr};
  drmModePlanePtr m_plane{nullptr};

  int m_inFenceFd{-1};
  int m_outFenceFd{-1};
};

class CAMLDisplay
{
public:
  CAMLDisplay();

  void aml_refresh_display_caps();
  int aml_get_Device_handle() const { return m_amlDRMUtils->aml_get_drmDevice_handle(); }
  uint32_t aml_get_Device_crtc_id() const { return m_amlDRMUtils->aml_get_drmDevice_crtc_id(); }
  int aml_get_crtc_index() const { return m_amlDRMUtils->aml_get_drmDevice_crtc_index(); }
  void aml_init_drmDevice() { m_amlDRMUtils->aml_init_drmDevice(); }
  void aml_drmDevice_vsync() { m_amlDRMUtils->aml_drmDevice_vsync(); };
  bool aml_get_display_connected() const { return m_amlDRMUtils->aml_get_drmDevice_connected(); }
  bool set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
    const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch);
  void handle_display_stereo_mode(const RenderStereoMode stereo_mode);
  void sync_stereo_mode_with_hw();
  bool set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
    bool force_mode_switch, bool hotplug_mode_switch);
  int aml_get_display_modes_count(drmModeConnection *connection) const
    { return m_amlDRMUtils->aml_get_drmDevice_modes_count(connection); }
  std::string aml_get_preferred_mode();
  bool aml_get_native_resolution(RESOLUTION_INFO *res);
  bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions);
  int aml_get_drmProperty(std::string name,
                          unsigned int obj_type,
                          void* data = nullptr,
                          int* data_len = nullptr) const
  {
    return m_amlDRMUtils->aml_get_drmProperty(name, obj_type, data, data_len);
  }
  void aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value)
    { m_amlDRMUtils->aml_set_drmProperty(name, obj_type, value); }
  void aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value)
    { m_amlDRMUtils->aml_set_drmProperty(name, obj_type, value); }
  void FlipPage(uint32_t fb_id) { m_amlDRMUtils->FlipPage(fb_id); }
  bool aml_output_wire_stale() { return m_amlDRMUtils->aml_output_wire_stale(); }
  bool aml_set_drmDevice_active(bool active) const
    { return m_amlDRMUtils->aml_set_drmDevice_active(
      m_amlDRMUtils->aml_get_drmDevice_mode(),
      m_amlDRMUtils->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR),
      m_stereo_mode, active); }
  void SetInFenceFd(int fd) { m_amlDRMUtils->SetInFenceFd(fd); }
  int TakeOutFenceFd() const { return m_amlDRMUtils->TakeOutFenceFd(); }
  //! Out-fence of the last flip, still owned by the display
  int GetOutFenceFd() const { return m_amlDRMUtils->GetOutFenceFd(); }
  bool GetHotPlug() { bool ret = m_bHotPlug; m_bHotPlug = false; return ret; }
  void SetHotPlug() { m_bHotPlug = true; }

  CHDRCapabilities GetHDRCaps() const { return m_hdr_caps; }
  bool aml_display_support_dv() const
    { return m_hdr_caps.SupportsDolbyVision() != DolbyVisionFormat::DOLBYVISION_TYPE_NONE; }
  bool aml_display_support_3d() const { return m_support_3d; }
  // the display offers a 2160-line mode; kept across a disconnect like the HDR caps
  bool aml_display_support_uhd() const { return m_support_uhd; }
private:
  std::unique_ptr<CAMLDRMUtils> m_amlDRMUtils;
  bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res);
  bool m_bHotPlug = false;
  RenderStereoMode m_stereo_mode;
  // when frame-packed 3D was last left; every mode set shortly after it
  // sets the HDMI phy up again (see set_native_resolution)
  std::chrono::steady_clock::time_point m_left_3d_at{};
  // bumped by every mode set; the delayed phy setup after leaving 3D runs
  // only if no mode set came after the one that scheduled it
  std::shared_ptr<std::atomic<unsigned>> m_mode_set_gen{std::make_shared<std::atomic<unsigned>>(0)};
  CHDRCapabilities m_hdr_caps;
  bool m_is_widescreen = false;
  bool m_support_3d = false;
  bool m_support_uhd = false;
};
