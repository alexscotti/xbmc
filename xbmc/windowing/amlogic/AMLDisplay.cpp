/*
 *  Copyright (C) 2025 Team CoreELEC
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */
#include <drm_fourcc.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <amcodec/codec.h>
#include <chrono>
#include <cstdlib>
#include <thread>

#include "AMLDisplay.h"
#include "filesystem/SpecialProtocol.h"
#include "platform/linux/SysfsPath.h"
#include "linux/fb.h"
#include "rendering/RenderSystem.h"
#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "utils/RegExp.h"
#include "utils/StringUtils.h"
#include "windowing/GraphicContext.h"

namespace
{
constexpr float FractionalRate(float rate)
{
  return rate / 1.001f;
}
} // unnamed namespace

void FbDestroyCallback(gbm_bo* bo, void* data)
{
  drm_fb* fb = static_cast<drm_fb*>(data);

  if (fb->fb_id > 0)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - removing framebuffer: {}", __FUNCTION__, fb->fb_id);
    int drm_fd = gbm_device_get_fd(gbm_bo_get_device(bo));
    drmModeRmFB(drm_fd, fb->fb_id);
  }

  delete fb;
}

CAMLGBMUtils::CAMLGBMUtils(int fd)
{
  m_device.reset(gbm_create_device(fd));
  if (!m_device)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create GBM device", __FUNCTION__);
    throw std::runtime_error("failed to create GBM device");
  }
}

bool CAMLGBMUtils::CreateSurface(int width, int height, uint32_t format)
{
  m_buffer.reset();
  m_drm_fb = nullptr;

  uint64_t modifier = DRM_FORMAT_MOD_LINEAR;

  // First try modifier-aware surface
  m_surface.reset(gbm_surface_create_with_modifiers(GetDevice(),
                                                    width,
                                                    height,
                                                    format,
                                                    &modifier,
                                                    1));

  // Fallback to legacy create if modifiers are not supported
  if (!m_surface)
  {
    m_surface.reset(gbm_surface_create(GetDevice(),
                                       width,
                                       height,
                                       format,
                                       GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING));
  }

  if (!m_surface)
  {
    CLog::Log(LOGERROR, "CAMLGBMUtils::{} - failed to create surface: {}", __FUNCTION__,
              strerror(errno));
    return false;
  }

  CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - created surface with size {}x{}", __FUNCTION__, width,
            height);

  m_format = format;

  return true;
}

struct drm_fb* CAMLGBMUtils::GetFBFromBo(int fd, struct gbm_bo* bo)
{
  {
    struct drm_fb* fb = static_cast<drm_fb*>(gbm_bo_get_user_data(bo));
    if (fb)
    {
      if (fb->format == m_format)
        return fb;
      else
        FbDestroyCallback(bo, gbm_bo_get_user_data(bo));
    }
  }

  struct drm_fb* fb = new drm_fb;
  fb->format = m_format;

  uint32_t width, height, handles[4] = {0}, strides[4] = {0}, offsets[4] = {0};

  uint64_t modifiers[4] = {0};

  width = gbm_bo_get_width(bo);
  height = gbm_bo_get_height(bo);

  for (int i = 0; i < gbm_bo_get_plane_count(bo); i++)
  {
    handles[i] = gbm_bo_get_handle_for_plane(bo, i).u32;
    strides[i] = gbm_bo_get_stride_for_plane(bo, i);
    offsets[i] = gbm_bo_get_offset(bo, i);
    modifiers[i] = gbm_bo_get_modifier(bo);
  }

  uint32_t flags = 0;

  if (modifiers[0] && modifiers[0] != DRM_FORMAT_MOD_INVALID)
    flags |= DRM_MODE_FB_MODIFIERS;

  int ret = drmModeAddFB2WithModifiers(fd, width, height, fb->format, handles, strides, offsets,
                                       modifiers, &fb->fb_id, flags);

  if (ret < 0)
  {
    ret = drmModeAddFB2(fd, width, height, fb->format, handles, strides, offsets, &fb->fb_id,
                        flags);

    if (ret < 0)
    {
      delete (fb);
      CLog::Log(LOGDEBUG, "CAMLGBMUtils::{} - failed to add framebuffer: {} ({})", __FUNCTION__,
                strerror(errno), errno);
      return nullptr;
    }
  }

  gbm_bo_set_user_data(bo, fb, FbDestroyCallback);

  return fb;
}

bool CAMLGBMUtils::LockFrontBuffer(int fd)
{
  m_drm_fb = nullptr;
  if (gbm_surface_has_free_buffers(GetSurface()))
  {
    m_buffer.reset(new CGBMSurfaceBuffer(GetSurface()));
    if (m_buffer->Get())
      m_drm_fb = GetFBFromBo(fd, m_buffer->Get());
  }

  return m_drm_fb != nullptr;
}

CAMLDRMUtils::CAMLDRMUtils()
{
  // get drmDevice
  m_fd = aml_get_drmDevice();
  if (m_fd < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - could not get drmDevice", __FUNCTION__);
    throw std::runtime_error("could not get drmDevice");
  }

  /* caps need to be set before allocating connectors, encoders, crtcs, and planes */
  int ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to set universal planes capability: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to set universal planes capability");
  }

  ret = drmSetClientCap(m_fd, DRM_CLIENT_CAP_ATOMIC, 1);
  if (ret)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to enable DRM client cap of drmDevice: {}",
              __FUNCTION__, strerror(errno));
    throw std::runtime_error("failed to enable DRM client cap");
  }

  aml_init_drmDevice();
}

CAMLDRMUtils::~CAMLDRMUtils()
{
  if (m_orig_crtc)
  {
    drmModeSetCrtc(m_fd, m_orig_crtc->crtc_id, m_orig_crtc->buffer_id,
                   m_orig_crtc->x, m_orig_crtc->y, m_resources->connectors,
                   1, &m_orig_crtc->mode);
  }

  drmDropMaster(m_fd);

  CleanAndClose();

  if (m_fd > 0)
    close(m_fd);
}

void CAMLDRMUtils::CleanAndClose()
{
  if (m_resources)
  {
    drmModeFreeResources(m_resources);
    m_resources = nullptr;
  }

  if (m_connector)
  {
    drmModeFreeConnector(m_connector);
    m_connector = nullptr;
  }

  if (m_encoder)
  {
    drmModeFreeEncoder(m_encoder);
    m_encoder = nullptr;
  }

  if (m_crtc)
  {
    drmModeFreeCrtc(m_crtc);
    m_crtc = nullptr;
  }

  if (m_orig_crtc)
  {
    free(m_orig_crtc);
    m_orig_crtc = nullptr;
  }

  if (m_plane)
  {
    drmModeFreePlane(m_plane);
    m_plane = nullptr;
  }

  m_connection = DRM_MODE_DISCONNECTED;
}

uint32_t CAMLDRMUtils::CrtcIdForProperties() const
{
  if (m_crtc)
    return m_crtc->crtc_id;
  // One CRTC on these SoCs; the forced mode switch takes crtcs[0] the same way
  if (m_resources && m_resources->count_crtcs > 0)
    return m_resources->crtcs[0];
  return 0;
}

void CAMLDRMUtils::aml_init_drmDevice()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  CleanAndClose();

  // get resources of drmDevice
  m_resources = drmModeGetResources(m_fd);
  if (!m_resources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get resources of drmDevice");
  }

  // get connector of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - devices have {:d} connector(s)", __FUNCTION__,
    m_resources->count_connectors);

  for (int i = 0; i < m_resources->count_connectors; i++)
  {
    m_connector = drmModeGetConnector(m_fd, m_resources->connectors[i]);

    if (m_connector == NULL)
      continue;

    // connector state as always connected but encoder_id == 0 if not connected
    m_connection = (m_connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED);

    if (m_connector->connector_type == DRM_MODE_CONNECTOR_HDMIA)
      break;

    drmModeFreeConnector(m_connector);
    m_connector = NULL;
  }
  if (!m_connector)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get connector of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get connector of drmDevice");
  }

  // check if connector of drmDevice is connected
  if (!aml_get_drmDevice_connected())
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

  drmModePlaneResPtr planeResources = drmModeGetPlaneResources(m_fd);
  if (!planeResources)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get plane resources of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get plane resources of drmDevice");
  }

  for (uint32_t i = 0; i < planeResources->count_planes; i++)
  {
    m_plane = drmModeGetPlane(m_fd, planeResources->planes[i]);

    if (m_plane == NULL)
      continue;

    if (get_drmProp(m_plane->plane_id, "type", DRM_MODE_OBJECT_PLANE) == DRM_PLANE_TYPE_PRIMARY)
      break;

    drmModeFreePlane(m_plane);
    m_plane = NULL;
  }
  drmModeFreePlaneResources(planeResources);
  if (!m_plane)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get primary plane of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get primary plane of drmDevice");
  }

  if (aml_get_drmDevice_connected())
    aml_init_drmDevice_display();
}

void CAMLDRMUtils::aml_init_drmDevice_display()
{
  // get encoder of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector[{:d}] is connected with {:d} encoder(s)", __FUNCTION__,
    m_connector->connector_id, m_connector->count_encoders);

  for (int i = 0; i < m_connector->count_encoders; i++)
  {
    m_encoder = drmModeGetEncoder(m_fd, m_connector->encoders[i]);

    if (m_encoder == NULL)
      continue;

    if (m_encoder->encoder_id == m_connector->encoder_id)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using encoder {}", __FUNCTION__, m_encoder->encoder_id);
      break;
    }
    else
    {
      drmModeFreeEncoder(m_encoder);
      m_encoder = NULL;
    }
  }
  if (!m_encoder)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get encoder of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get encoder of drmDevice");
  }

  // get crtc of drmDevice
  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - check {:d} crtc(s)", __FUNCTION__, m_resources->count_crtcs);

  for (int i = 0; i < m_resources->count_crtcs; i++)
  {
    m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[i]);

    if (m_crtc == NULL)
      continue;

    if (m_encoder->possible_crtcs & (1 << i) && m_crtc->crtc_id == m_encoder->crtc_id)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using crtc {}", __FUNCTION__, m_crtc->crtc_id);
      m_crtcIndex = i;
      break;
    }
    else
    {
      drmModeFreeCrtc(m_crtc);
      m_crtc = NULL;
    }
  }
  if (!m_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get crtc of drmDevice");
  }

  m_orig_crtc = static_cast<drmModeCrtcPtr>(malloc(sizeof(drmModeCrtc)));
  if (!m_orig_crtc)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to create backup of current crtc of drmDevice", __FUNCTION__);
    CleanAndClose();
    throw std::runtime_error("failed to get create backup of current crtc of drmDevice");
  }
  memcpy(m_orig_crtc, m_crtc, sizeof(drmModeCrtc));

  drmSetMaster(m_fd);
}

void CAMLDRMUtils::aml_set_framebuffer_resolution(unsigned int width,
                                                  unsigned int height,
                                                  std::string framebuffer_name)
{
  int fd0;
  std::string framebuffer = "/dev/" + framebuffer_name;

  if ((fd0 = open(framebuffer.c_str(), O_RDWR)) >= 0)
  {
    struct fb_var_screeninfo vinfo;

    if (ioctl(fd0, FBIOGET_VSCREENINFO, &vinfo) == 0)
    {
      if (width != vinfo.xres || height != vinfo.yres)
      {
        vinfo.xres = width;
        vinfo.yres = height;
        vinfo.xres_virtual = width;
        vinfo.yres_virtual = height * 2;
        vinfo.bits_per_pixel = 32;
        vinfo.activate = FB_ACTIVATE_ALL;
        ioctl(fd0, FBIOPUT_VSCREENINFO, &vinfo);
      }
    }
    close(fd0);
  }
}

void CAMLDRMUtils::aml_drmDevice_vsync()
{
  if (m_fd != -1 && aml_get_drmDevice_connected())
  {
    drmVBlank vbl = {};
    vbl.request.type = DRM_VBLANK_RELATIVE;
    vbl.request.sequence = 1;
    drmWaitVBlank(m_fd, &vbl);
  }
}

// get drmDevice
int CAMLDRMUtils::aml_get_drmDevice()
{
  int fd = -1;
  int numDevices = drmGetDevices2(0, nullptr, 0);
  if (numDevices <= 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - no drm devices found: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - drm devices found: {:d}", __FUNCTION__, numDevices);

  std::vector<drmDevicePtr> devices(numDevices);

  int ret = drmGetDevices2(0, devices.data(), devices.size());
  if (ret < 0)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - drmGetDevices2 return an error: ({})", __FUNCTION__,
              strerror(errno));
    return fd;
  }

  for (const auto device : devices)
  {
    if (!(device->available_nodes & 1 << DRM_NODE_PRIMARY))
      continue;

    if (fd >= 0)
      close(fd);

    fd = open(device->nodes[DRM_NODE_PRIMARY], O_RDWR | O_CLOEXEC);
    if (fd < 0)
      continue;

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - using DRM device {}", __FUNCTION__, device->nodes[DRM_NODE_PRIMARY]);

    break;
  }

  drmFreeDevices(devices.data(), devices.size());

  return fd;
}

// get current mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode = "";
  std::string default_mode = "dummy_l";

  if (!aml_get_drmDevice_connected())
  {
    mode.assign(default_mode);
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected, use default mode '{}'", __FUNCTION__, mode);
    return mode;
  }

  mode = static_cast<std::string>(m_crtc->mode.name);

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - current mode: {}", __FUNCTION__, mode);

  return mode;
}

// get all modes of current connected device
std::string CAMLDRMUtils::aml_get_drmDevice_modes(void)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string modes ="";

  if (!m_connector)
    return modes;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    std::string mode = static_cast<std::string>(m_connector->modes[i].name);
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode[{:d}]: {}", __FUNCTION__, i, mode);
    modes += mode + "\n";
  }

  return modes;
}

// set mode of drmDevice
bool CAMLDRMUtils::aml_set_drmDevice_mode(const RESOLUTION_INFO &res, std::string mode,
  const RenderStereoMode stereo_mode, std::string framebuffer_name, bool force_mode_switch,
  bool hotplug_mode_switch)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  const bool _hotplug_mode_switch = hotplug_mode_switch && m_connector && m_connector->count_modes > 1;
  const bool _force_mode_switch = force_mode_switch || _hotplug_mode_switch;

  m_width = res.iWidth;
  m_height = res.iHeight;
  m_ScreenWidth = res.iScreenWidth;
  m_ScreenHeight = stereo_mode == RenderStereoMode::HARDWAREBASED ? res.iHeight : res.iScreenHeight;

  if (_force_mode_switch)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {} (forced mode switch)", __FUNCTION__, mode.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  if (!aml_get_drmDevice_connected() && !_hotplug_mode_switch)
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);
    ret = true;
    return ret;
  }

  if (!m_crtc && _force_mode_switch)
  {
    if (m_resources && m_resources->count_crtcs > 0)
    {
      m_crtc = drmModeGetCrtc(m_fd, m_resources->crtcs[0]);
      m_crtcIndex = 0;
    }

    if (!m_crtc)
    {
      CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get CRTC for forced mode switch", __FUNCTION__);
      if (_force_mode_switch)
        set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);
      aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);
      return false;
    }
  }

  // Leaving a DV tunnel: the kernel carries colorformat/bitdepth forward in the
  // connector state (meson_hdmitx_atomic_duplicate_state) and, on this commit,
  // would only re-test the stale attr and keep it - meson_hdmitx_decide_color_attr
  // never runs while the carried-over attr is merely SUPPORTED by the new mode.
  // RESERVED6 is the one value that forces the re-decide, and it settles both the
  // colour space and the bit depth. Needed for BOTH tunnel formats: TV-led leaves
  // 8-bit behind, player-led leaves 12-bit YUV422, and an SDR/HDR10 return happily
  // accepts either.
  if (leaving_dv_wire())
  {
    // linux/hdmi.h enum hdmi_colorspace - not exported to userspace headers here
    constexpr unsigned int HDMI_CS_RESERVED6 = 6;
    CLog::Log(LOGINFO, "CAMLDRMUtils::{} - leaving the DV link, letting the kernel "
              "decide the native format again", __FUNCTION__);
    set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR,
                HDMI_CS_RESERVED6, NULL);
  }

  int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
  ret = aml_set_drmDevice_active(mode, fractional_rate, stereo_mode, true);

  if (ret && _hotplug_mode_switch)
  {
    drmModeConnectorPtr connector = drmModeGetConnector(m_fd, m_connector->connector_id);
    if (connector)
    {
      m_connection = connector->encoder_id ? DRM_MODE_CONNECTED : DRM_MODE_DISCONNECTED;
      drmModeFreeConnector(connector);
    }
  }

  if (ret)
  {
    // apply_dv_wire_format() re-trains the link itself when the DV tunnel format is
    // missing, so skip the plain UPDATE then rather than re-train twice.
    if (_force_mode_switch && !aml_dv_wire_format_mismatch())
      set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);

    apply_dv_wire_format();
    if (!m_modeCommitted)
      apply_source_direct_wire(mode);
    // Either tunnel format counts: the leaving path has to hand the wire back
    // whether we pinned it to 8-bit (TV-led) or to 12-bit YUV422 (player-led).
    m_wireDvTunnel = aml_dv_core_outputs_dv();

    aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);

    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - finished set drmDevice mode", __FUNCTION__);
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode", __FUNCTION__);

  return ret;
}

int CAMLDRMUtils::get_drmProp(
    unsigned int id, std::string name, unsigned int obj_type, void* data, int* data_len)
{
  int ret = -1;
  unsigned int i;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return ret;

  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return ret;
  }

  for (i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (data && data_len && (prop->flags & DRM_MODE_PROP_BLOB))
      {
        drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(m_fd, props->prop_values[i]);

        if (!blob)
        {
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get blob data for property '{}'",
                    __FUNCTION__, prop->name);
          drmModeFreeProperty(prop);
          break;
        }

        int copy_len = static_cast<int>(blob->length);
        if (copy_len > *data_len)
        {
          CLog::Log(LOGWARNING,
                    "CAMLDRMUtils::{} - blob property '{}' truncated, "
                    "blob size: {}, buffer size: {}",
                    __FUNCTION__, prop->name, blob->length, *data_len);
          copy_len = *data_len;
        }

        memcpy(data, blob->data, copy_len);
        *data_len = static_cast<int>(blob->length);
        ret = static_cast<int>(blob->id);

        CLog::Log(LOGDEBUG,
                  "CAMLDRMUtils::{} - get blob property '{}', "
                  "blob id: {}, length: {}",
                  __FUNCTION__, prop->name, blob->id, blob->length);

        drmModeFreePropertyBlob(blob);
      }
      else
      {
        ret = (int)props->prop_values[i];
        CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - get property '{}', value: {:d}",
                  __FUNCTION__, prop->name, ret);
      }

      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
  return ret;
}

// Put the HDMI wire into the format the Dolby Vision tunnel needs.
//
// The DRM mode string carries resolution and refresh rate only. Colour space and
// bit depth are decided by the kernel's meson_hdmitx_decide_color_attr(), which
// is reached from atomic_mode_set - and that only runs when DRM sees a genuine
// mode change. A DV stream starting at the refresh rate the GUI already uses
// commits an identical mode blob, so atomic_mode_set never runs: atomic_check
// computes the right attr, validates it, and throws it away. The link keeps the
// GUI's 422,12bit while hdmitx sets the AVI InfoFrame to RGB DV-Std, so the sink
// gets a Dolby VSIF over a 12-bit 422 link and shows black - decode and DV core
// both perfectly healthy. Deterministic from a cold boot, where the GUI comes up
// 422,12bit (measured on an AM9 Pro 2026-08-30).
//
// Rather than force a modeset for it - which is exactly the re-clock the BD-J
// black fix exists to prevent - use the connector properties the kernel provides
// for this: writing color_depth sets its color_force flag, so the attr we ask for
// is applied verbatim, and UPDATE makes it take effect without a mode change.
// TV-led DV tunnels as YUV444 8-bit, LLDV as YUV422 12-bit.
void CAMLDRMUtils::apply_dv_wire_format()
{
  if (!aml_dv_wire_format_mismatch())
    return;

  // linux/hdmi.h enum hdmi_colorspace - not exported to userspace headers here
  constexpr unsigned int HDMI_CS_YUV422 = 1;
  constexpr unsigned int HDMI_CS_YUV444 = 2;

  const bool player_led = aml_dv_wire_format_is_lldv();
  const unsigned int cs = player_led ? HDMI_CS_YUV422 : HDMI_CS_YUV444;
  const unsigned int bd = player_led ? 12 : 8;

  CLog::Log(LOGINFO, "CAMLDRMUtils::{} - DV output needs a {} link, applying it via "
            "the connector colour properties", __FUNCTION__,
            player_led ? "YUV422 12-bit" : "YUV444 8-bit");

  // One commit, not three. Each set_drmProp(..., NULL) is its own implicit atomic
  // commit, and each one makes the kernel re-decide the link: three decides in
  // ~130ms with the DV core dropping to SDR8 and back between them (VSIF
  // signal_sdr toggles the sink sees). Measured on an AM9 Pro at the start of 10
  // Cloverfield Lane's Paramount logo: the picture held ~0.4s and then jumped 10
  // frames, and this was half of the hold. Batched, the kernel sees colour space,
  // depth (color_force) and UPDATE in one connector state and decides once.
  bool committed = false;
  if (drmModeAtomicReqPtr req = drmModeAtomicAlloc())
  {
    set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR, cs, req);
    set_drmProp(m_connector->connector_id, "color_depth", DRM_MODE_OBJECT_CONNECTOR, bd, req);
    set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, req);
    // Non-blocking: this runs on the render thread, and the blocking commit
    // held it for 125ms while the kernel re-trained the link (measured on the
    // AM9 Pro at the Paramount logo of 10 Cloverfield Lane): the renderer then
    // woke up behind its clock and dropped 4 frames to catch up - a freeze and
    // a jump on screen. The re-train is a signal change the sink sees either
    // way; non-blocking, the frames keep their timing through it. A refused
    // non-blocking modeset (EBUSY with a commit still in flight) falls back to
    // the blocking one.
    int res = drmModeAtomicCommit(m_fd, req,
                                  DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_NONBLOCK, NULL);
    if (res != 0)
    {
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - non-blocking colour commit refused ({}), "
                "committing blocking", __FUNCTION__, res);
      res = drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
    }
    committed = (res == 0);
    drmModeAtomicFree(req);
  }
  if (committed)
    return;

  // The batched commit was refused: the three separate writes always worked.
  CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - batched colour commit refused, applying the "
            "properties one by one", __FUNCTION__);
  set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR, cs, NULL);
  set_drmProp(m_connector->connector_id, "color_depth", DRM_MODE_OBJECT_CONNECTOR, bd, NULL);
  set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, NULL);
}

// A disc session holding DV keeps the sink's Dolby VSIF latched across its segment
// swaps, so the wire must stay in the tunnel format for as long as it holds.
// Source direct (videoplayer.sourcedirect): no chroma processing the HDMI
// link does not force. A 4:2:0 source goes out as 4:2:0 where HDMI defines it
// (2160p above 30Hz - hdmitx_mode_validate_y420_vic) and the sink lists it;
// everywhere else as 4:2:2 12-bit, the least the link allows, so the sink or a
// video processor does the horizontal upsampling. The kernel's own choice is
// 4:4:4 (or 4:2:2 before 4:2:0 at 2160p50/60). A Colour subsampling the user
// forced wins, and Dolby Vision keeps its tunnel format (the kernel forces it).
// The chroma formatter is told to repeat rather than interpolate
// (common_drivers 9017, chroma_passthrough) and the link's own 4:2:2 / 4:2:0
// conversion to take one pixel of each pair (9026, chroma_dnsmp_h), so the
// sink gets the source's samples. Values: linux/hdmi.h enum hdmi_colorspace.
bool CAMLDRMUtils::source_direct_wire(const std::string& mode, unsigned int& cs,
                                      unsigned int& bd) const
{
  return aml_source_direct_format(mode, m_framePacked, cs, bd);
}

// chroma_passthrough for a colour space of source_direct_wire: 4:2:0 repeats
// both ways, 4:2:2 across, and 4:4:4 (3D into a SymphonyVP) is interpolated, as
// the link then carries every sample.
static unsigned int chroma_passthrough_for(unsigned int cs)
{
  return cs == 3 ? 3 : cs == 2 ? 0 : 1;
}

static const char* wire_name(unsigned int cs)
{
  return cs == 3 ? "YUV420" : cs == 2 ? "YUV444" : "YUV422";
}

static void set_chroma_passthrough(unsigned int value)
{
  CSysfsPath param{"/sys/module/aml_media/parameters/chroma_passthrough"};
  if (param.Exists())
    param.Set(std::to_string(value));
  // The link's 4:2:2 / 4:2:0 conversion then takes pixel 0 of each pair
  // (common_drivers 9026, chroma_dnsmp_h): the chip's "average" is not the
  // mean of two equal samples - chroma columns alternating 400 / 624 reached
  // a capture as 456 / 568, and as 400 / 624 with pixel 0 (AM9 Pro, 4:2:2
  // 12-bit). 2 is the chip's own setting.
  CSysfsPath dnsmp{"/sys/module/aml_media/parameters/chroma_dnsmp_h"};
  if (dnsmp.Exists())
    dnsmp.Set(std::to_string((value & 1) ? 0 : 2));
}

void CAMLDRMUtils::add_source_direct_wire(const std::string& mode, drmModeAtomicReqPtr req)
{
  constexpr unsigned int HDMI_CS_RESERVED6 = 6;
  unsigned int cs = 0;
  unsigned int bd = 0;
  if (source_direct_wire(mode, cs, bd))
  {
    CLog::Log(LOGINFO, "CAMLDRMUtils::{} - source direct: {} as {} {}-bit", __FUNCTION__, mode,
              wire_name(cs), bd);
    set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR, cs, req);
    set_drmProp(m_connector->connector_id, "color_depth", DRM_MODE_OBJECT_CONNECTOR, bd, req);
    set_chroma_passthrough(chroma_passthrough_for(cs));
    m_wireSourceDirect = true;
  }
  else
  {
    if (m_wireSourceDirect && !aml_dv_core_outputs_dv())
    {
      CLog::Log(LOGINFO, "CAMLDRMUtils::{} - source direct off for {}: the kernel decides "
                "the format again", __FUNCTION__, mode);
      set_drmProp(m_connector->connector_id, "color_space", DRM_MODE_OBJECT_CONNECTOR,
                  HDMI_CS_RESERVED6, req);
    }
    set_chroma_passthrough(0);
    m_wireSourceDirect = false;
  }
}

// The mode was already set, so no commit carried the format: commit it alone,
// and only when the link is not carrying it already (each commit re-trains).
void CAMLDRMUtils::apply_source_direct_wire(const std::string& mode)
{
  unsigned int cs = 0;
  unsigned int bd = 0;
  const bool wanted = source_direct_wire(mode, cs, bd);
  if (!wanted && !m_wireSourceDirect)
    return;
  if (wanted)
  {
    CSysfsPath config{"/sys/class/amhdmitx/amhdmitx0/config"};
    const std::string cfg = config.Exists() ? config.Get<std::string>().value_or("") : "";
    const std::string want = std::string("Colourspace: ") + wire_name(cs);
    if (cfg.find(want) != std::string::npos)
    {
      set_chroma_passthrough(chroma_passthrough_for(cs));
      m_wireSourceDirect = true;
      return;
    }
  }
  if (drmModeAtomicReqPtr req = drmModeAtomicAlloc())
  {
    add_source_direct_wire(mode, req);
    set_drmProp(m_connector->connector_id, "UPDATE", DRM_MODE_OBJECT_CONNECTOR, 1, req);
    if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) != 0)
      CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - the source direct format commit was refused",
                __FUNCTION__);
    drmModeAtomicFree(req);
  }
}

bool CAMLDRMUtils::leaving_dv_wire() const
{
  return m_wireDvTunnel && !aml_dv_disc_engaged() && aml_dv_core_leaves_native_wire();
}

// True when the HDMI wire no longer fits the output (a live VS10 switch changes the
// output without a mode change), so the next window update must force a mode set.
// Into DV only when the kernel really outputs it: a forced DV request it refuses
// (HDR10+ to an HDR10+ sink, a non-DV sink) must not pin the link to 8-bit.
//
// A disc session holding DV stands down only the LEAVING half (leaving_dv_wire()
// checks it): forcing the wire native under a held session could leave the sink a
// latched Dolby VSIF over the wrong link. The INTO-DV half must still run under the
// session, because a wire that does not match a DV core that is outputting DV is
// already a broken picture, and re-training it is the only fix. It happens when a
// mode set lands while the core is out of DV - an HDMI reconnect (the HDFury or AVR
// coming up after playback started) on a disc's non-DV opening clip: the kernel
// decides the native 444 10-bit, the later DV segments re-engage under the session
// with no mode change, and every one was then sent as LLDV over a 10-bit 444 link -
// raised blacks and a purple cast for the rest of the disc (10 Cloverfield Lane on an
// AM9 Pro, 2026-10-22). The check is false whenever the wire already fits, so a
// healthy session's segment swaps still take no re-train.
bool CAMLDRMUtils::aml_output_wire_stale()
{
  if (aml_dv_core_outputs_dv() && aml_dv_wire_format_mismatch())
    return true;
  return leaving_dv_wire();
}

void CAMLDRMUtils::set_drmProp(unsigned int id, std::string name,
  unsigned int obj_type, unsigned int value, drmModeAtomicReqPtr req)
{
  unsigned int i;
  int res;
  drmModeObjectPropertiesPtr props = NULL;

  if (!id)
    return;

  props = drmModeObjectGetProperties(m_fd, id, obj_type);
  if (!props)
  {
    CLog::Log(LOGERROR, "CAMLDRMUtils::{} - failed to get properties", __FUNCTION__);
    return;
  }

  for(i = 0; i < props->count_props; i++)
  {
    drmModePropertyPtr prop = drmModeGetProperty(m_fd, props->props[i]);

    if (!prop)
      continue;

    if (StringUtils::EqualsNoCase(prop->name, name))
    {
      if (req == NULL)
      {
        if ((res = drmModeObjectSetProperty(m_fd, id, obj_type, props->props[i], value)) != 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to set property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }
      else
      {
        if ((res = drmModeAtomicAddProperty(req, id, props->props[i], value)) < 0)
          CLog::Log(LOGERROR, "CAMLDRMUtils::{} - unable to add property '{}', value: {:d}, res: {:d}", __FUNCTION__, prop->name, value, res);
      }

      CLog::Log(LOGDEBUG, LOGWINDOWING, "CAMLDRMUtils::{} - set property '{}', value: {:d}", __FUNCTION__, prop->name, value);
      drmModeFreeProperty(prop);
      break;
    }

    drmModeFreeProperty(prop);
  }

  drmModeFreeObjectProperties(props);
}

// get a property
int CAMLDRMUtils::aml_get_drmProperty(std::string name,
                                      unsigned int obj_type,
                                      void* data,
                                      int* data_len)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int ret = -1;
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        ret = get_drmProp(id, name, obj_type, data, data_len);
        return ret;
      case DRM_MODE_OBJECT_CRTC:
        // as aml_set_drmProperty: the CRTC's properties are readable whatever
        // the sink does, and m_crtc is gone while disconnected
        if ((id = CrtcIdForProperties()) != 0)
          ret = get_drmProp(id, name, obj_type, data, data_len);
        return ret;
      default:
        return ret;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return ret;
  }

  ret = get_drmProp(id, name, obj_type, data, data_len);

  return ret;
}

// set a property
void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, unsigned int value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  unsigned int id = 0;

  if (!aml_get_drmDevice_connected())
  {
    CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - connector of drmDevice is not connected", __FUNCTION__);

    switch (obj_type) {
      case DRM_MODE_OBJECT_CONNECTOR:
        if (m_connector)
          id = m_connector->connector_id;
        set_drmProp(id, name, obj_type, value, NULL);
        return;
      case DRM_MODE_OBJECT_CRTC:
        // The CRTC is there whatever the sink is doing, and the DV core's
        // per-stream setup lives on it (dv_enable, dv_ll_policy, dv_mode,
        // dv_policy). Dropping those while HPD is low - the ~1s the HDFury
        // takes to switch to this box as a film starts from the gui - opened
        // 10 Cloverfield Lane's dual-layer DV logo with the core not set up
        // for it, and the decoder wedged (no frame for 5s, three times).
        //
        // m_crtc is no help here: the connector only reads as disconnected
        // after aml_init_drmDevice() ran with HPD low, and that freed m_crtc
        // and skipped the display init, so the CRTC is found by id instead.
        if (const uint32_t crtcId = CrtcIdForProperties())
        {
          CLog::Log(LOGINFO, "CAMLDRMUtils::{} - applying CRTC property '{}' = {} while "
                    "disconnected", __FUNCTION__, name, value);
          set_drmProp(crtcId, name, obj_type, value, NULL);
        }
        else
          CLog::Log(LOGWARNING, "CAMLDRMUtils::{} - no CRTC for property '{}' = {}",
                    __FUNCTION__, name, value);
        return;
      default:
        return;
    }
  }

  switch (obj_type) {
    case DRM_MODE_OBJECT_CRTC:
      if (m_crtc)
        id = m_crtc->crtc_id;
      break;
    case DRM_MODE_OBJECT_CONNECTOR:
      if (m_connector)
        id = m_connector->connector_id;
      break;
    case DRM_MODE_OBJECT_ENCODER:
      if (m_encoder)
        id = m_encoder->encoder_id;
      break;
    default:
      return;
  }

  set_drmProp(id, name, obj_type, value, NULL);
}

void CAMLDRMUtils::aml_set_drmProperty(std::string name, unsigned int obj_type, std::string value)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  uint32_t mode_blobid = 0;

  // No disconnected check of its own: the numeric setter below applies a CRTC
  // property while HPD is low and drops only what needs a sink. Dropping here
  // lost the codec's dv_debug enable_fel/enable_mel in the same window.
  if (drmModeCreatePropertyBlob(m_fd, value.c_str(), value.size(), &mode_blobid))
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
    return;
  }

  aml_set_drmProperty(name, obj_type, mode_blobid);
}

// get modes count and status if current device is connected
int CAMLDRMUtils::aml_get_drmDevice_modes_count(drmModeConnection *connection)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  int mode_count = 0;

  if (connection)
    *connection = m_connection;

  if (!m_connector)
    return 0;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  mode_count = m_connector->count_modes;

  return mode_count;
}

// get preferred mode of drmDevice
std::string CAMLDRMUtils::aml_get_drmDevice_preferred_mode()
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  std::string mode, modes = "";

  if (!aml_get_drmDevice_connected())
    return mode;

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - connector have {:d} modes", __FUNCTION__, m_connector->count_modes);
  for (int i = 0; i < m_connector->count_modes; i++)
  {
    if (m_connector->modes[i].type & DRM_MODE_TYPE_PREFERRED)
    {
      mode.assign(m_connector->modes[i].name);
      break;
    }
  }

  CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

bool CAMLDRMUtils::aml_set_drmDevice_active(std::string mode, int fractional_rate,
  const RenderStereoMode stereo_mode, bool active)
{
  std::unique_lock<CCriticalSection> lock(m_drmSection);
  bool ret = false;
  m_framePacked = stereo_mode == RenderStereoMode::HARDWAREBASED;
  drmModeModeInfoPtr drmDevicemode = NULL;
  drmModeModeInfo syntheticMode = {};

  // Re-modeset when the mode STRING changes, or when only its rate does: the
  // 23.976 and 24.000 (59.94/60, 29.97/30) modes share a name and differ only
  // in FRAC_RATE_POLICY, which goes out only with a modeset. Gated on the
  // string alone, a film whose rate differed from the mode already live at
  // that name (a Blu-ray's 24.000 intro or menu, then its 23.976 feature) kept
  // the old clock - a repeated or dropped frame every ~42 s for the whole film.
  // The re-clock at such a change costs a link re-train; the owner chose that
  // over the cadence error (2026-11-15). A forced modeset at an unchanged name
  // AND rate is still not done: that is the BD-J menu-entry black (Superman)
  // the string gate was written for.
  const int live_fractional_rate =
      m_connector ? get_drmProp(m_connector->connector_id, "FRAC_RATE_POLICY",
                                DRM_MODE_OBJECT_CONNECTOR)
                  : -1;
  const bool mode_string_changed = !StringUtils::EqualsNoCase(aml_get_drmDevice_mode(), mode);
  const bool fractional_rate_changed =
      live_fractional_rate >= 0 && live_fractional_rate != fractional_rate;
  const bool mode_switch_required = mode_string_changed || fractional_rate_changed;
  if (!mode_string_changed && fractional_rate_changed)
    CLog::Log(LOGINFO, "CAMLDRMUtils::{} - {} re-clocked: frac rate policy {} -> {}",
              __FUNCTION__, mode, live_fractional_rate, fractional_rate);

  if (mode_switch_required)
  {
    for (int i = 0; i < m_connector->count_modes; i++)
    {
      std::string connector_mode = static_cast<std::string>(m_connector->modes[i].name);
      if (StringUtils::EqualsNoCase(connector_mode, mode))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - use mode[{:d}]: {}", __FUNCTION__, i, connector_mode);
        drmDevicemode = &m_connector->modes[i];
        break;
      }
    }
  }

  if (drmDevicemode && stereo_mode == RenderStereoMode::HARDWAREBASED)
  {
    syntheticMode = *drmDevicemode;
    syntheticMode.clock       *= 2;
    syntheticMode.vdisplay    += syntheticMode.vtotal;
    syntheticMode.vsync_start += syntheticMode.vtotal;
    syntheticMode.vsync_end   += syntheticMode.vtotal;
    syntheticMode.vtotal      *= 2;
    drmDevicemode = &syntheticMode;
  }

  m_modeCommitted = false;
  if (!mode_switch_required)
  {
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - mode {} is already set", __FUNCTION__, mode);
    return true;
  }

  if (drmDevicemode != NULL)
  {
    uint32_t mode_blobid = 0;
    drmModeAtomicReqPtr req = drmModeAtomicAlloc();

    if (req)
    {
      set_drmProp(m_connector->connector_id, "CRTC_ID", DRM_MODE_OBJECT_CONNECTOR, m_crtc->crtc_id, req);
      set_drmProp(m_connector->connector_id, "FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR, fractional_rate, req);

      if (drmModeCreatePropertyBlob(m_fd, drmDevicemode, sizeof(*drmDevicemode), &mode_blobid))
      {
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to create mode property blob", __FUNCTION__);
        drmModeAtomicFree(req);
        return false;
      }

      set_drmProp(m_crtc->crtc_id, "MODE_ID", DRM_MODE_OBJECT_CRTC, mode_blobid, req);
      set_drmProp(m_crtc->crtc_id, "ACTIVE", DRM_MODE_OBJECT_CRTC, active ? 1 : 0, req);
      // Source direct's colour space rides the mode commit: one link train.
      add_source_direct_wire(mode, req);

      ret = (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL) == 0);
      if (!ret)
        CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to set drmDevice mode: {}", __FUNCTION__, drmDevicemode->name);
      else
      {
        m_crtc->mode = *drmDevicemode;
        m_modeCommitted = true;
      }

      drmModeAtomicFree(req);
      drmModeDestroyPropertyBlob(m_fd, mode_blobid);
    }
    else
      CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to allocate atomic request", __FUNCTION__);
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to find mode {}", __FUNCTION__, mode);

  return ret;
}

bool CAMLDRMUtils::SupportsFormat(drmModePlane *plane, uint32_t format)
{
  for (uint32_t i = 0; i < plane->count_formats; i++)
    if (plane->formats[i] == format)
      return true;

  return false;
}

void CAMLDRMUtils::FlipPage(uint32_t fb_id)
{
  if (!aml_get_drmDevice_connected())
    return;

  if (!m_plane || !m_crtc)
    return;

  drmModeAtomicReqPtr req = drmModeAtomicAlloc();
  if (!req)
    return;

  set_drmProp(m_plane->plane_id, "FB_ID", DRM_MODE_OBJECT_PLANE , fb_id, req);
  set_drmProp(m_plane->plane_id, "CRTC_ID", DRM_MODE_OBJECT_PLANE , m_crtc->crtc_id, req);
  set_drmProp(m_plane->plane_id, "SRC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "SRC_W", DRM_MODE_OBJECT_PLANE , m_width << 16, req);
  set_drmProp(m_plane->plane_id, "SRC_H", DRM_MODE_OBJECT_PLANE , m_height << 16, req);
  set_drmProp(m_plane->plane_id, "CRTC_X", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_Y", DRM_MODE_OBJECT_PLANE , 0, req);
  set_drmProp(m_plane->plane_id, "CRTC_W", DRM_MODE_OBJECT_PLANE , m_ScreenWidth, req);
  set_drmProp(m_plane->plane_id, "CRTC_H", DRM_MODE_OBJECT_PLANE , m_ScreenHeight, req);

  if (m_inFenceFd != -1)
  {
    set_drmProp(m_crtc->crtc_id, "OUT_FENCE_PTR", DRM_MODE_OBJECT_CRTC , reinterpret_cast<uint64_t>(&m_outFenceFd), req);
    set_drmProp(m_plane->plane_id, "IN_FENCE_FD", DRM_MODE_OBJECT_PLANE , m_inFenceFd, req);
  }

  if (drmModeAtomicCommit(m_fd, req, DRM_MODE_ATOMIC_NONBLOCK, NULL))
    CLog::Log(LOGDEBUG, "CAMLDRMUtils::{} - failed to make drmDevice atomic commit", __FUNCTION__);

  if (m_inFenceFd != -1)
  {
    close(m_inFenceFd);
    m_inFenceFd = -1;
  }

  drmModeAtomicFree(req);
}

CAMLDisplay::CAMLDisplay()
:  m_amlDRMUtils(new CAMLDRMUtils)
,  m_stereo_mode(RenderStereoMode::UNDEFINED)
{
}

void CAMLDisplay::aml_refresh_display_caps()
{
  // built locally so a stream opening during the update cannot see empty caps
  // refresh HDR capabilities
  CHDRCapabilities caps;
  int hdr_cap = m_amlDRMUtils->aml_get_drmProperty("hdr_cap", DRM_MODE_OBJECT_CONNECTOR);
  int dv_cap = m_amlDRMUtils->aml_get_drmProperty("dv_cap", DRM_MODE_OBJECT_CONNECTOR);

  hdr_cap = hdr_cap < 0 ? 0 : hdr_cap;
  dv_cap = dv_cap < 0 ? 0 : dv_cap;

  // A disconnected sink has no capabilities to read, and an HDMI reconnect is
  // exactly when this runs: the HDFury drops HPD for ~1s each time it switches
  // to this box's input, which the gui does as a film starts. Taking the empty
  // read as the truth told a stream opening in that window "display does not
  // support DV" - 10 Cloverfield Lane's Paramount logo, launched from the gui,
  // opened its dual-layer DV decoder for a non-DV display, which wedged it
  // (no frame for 5s, three times in a row; AM9 Pro, 2026-10-23). Keep what
  // the sink last reported until it is connected again; the reconnect's own
  // refresh then reads the real capabilities, of a different sink as well.
  if (!aml_get_display_connected() && hdr_cap == 0 && dv_cap == 0)
  {
    CLog::Log(LOGINFO, "CAMLDisplay::{} - display not connected, keeping its last reported "
              "capabilities (DV {})", __FUNCTION__,
              aml_display_support_dv() ? "supported" : "not supported");
    return;
  }

  if (hdr_cap & (HDR10_CAP | SMPTE_ST_2084_CAP))
    caps.SetHDR10();

  if (hdr_cap & HDR10_PLUS_CAP)
    caps.SetHDR10Plus();

  if (hdr_cap & HLG_CAP)
    caps.SetHLG();

  // refresh DV capability
  if (dv_cap)
    caps.SetDolbyVision();

  if (dv_cap & DV_2160p60Hz)
    caps.SetDolbyVision4k60();

  if (dv_cap & DV_RGB_444_8BIT)
    caps.SetDolbyVisionTVLED();

  if (dv_cap & LL_YCbCr_422_12BIT)
    caps.SetDolbyVisionPlayerLED();

  m_hdr_caps = caps;

  // refresh display widescreen
  bool is_widescreen = true;
  CSysfsPath edid{"/sys/class/amhdmitx/amhdmitx0/edid"};

  if (edid.Exists())
  {
    std::string valstr = edid.Get<std::string>().value_or("");
    size_t pos = valstr.find("Physical size(mm):");
    if (pos != std::string::npos)
    {
      int width_mm = 0, height_mm = 0;
      sscanf(valstr.c_str() + pos, "Physical size(mm): %d x %d", &width_mm, &height_mm);
      if (width_mm > 0 && height_mm > 0)
      {
          float ratio = static_cast<float>(width_mm) / height_mm;
          // 16:9 range (with some tolerance)
          is_widescreen = (ratio > 1.65f) ? 1 : 0;
          CLog::Log(LOGDEBUG, "AMLUtils: display {} wide screen ({}x{}mm)",
            is_widescreen ? "is" : "is not", width_mm, height_mm);
      }
    }
  }

  m_is_widescreen = is_widescreen;

  // refresh 3D capability
  bool support_3d = false;
  CSysfsPath amhdmitx0_support_3d{"/sys/class/amhdmitx/amhdmitx0/support_3d"};
  if (amhdmitx0_support_3d.Exists())
    support_3d = amhdmitx0_support_3d.Get<int>().value_or(0);

  m_support_3d = support_3d;

  // refresh UHD resolution: the EDID's mode list, read from the transmitter.
  // Kodi's resolution list is rebuilt from the same source but is empty or
  // partial while a reconnect is in progress, and a Blu-ray opened in that
  // window reported a non-UHD display to the disc (PSR26 bit 0) - 10 Cloverfield
  // Lane then plays its two-minute "UHD player required" warning and a menu clip
  // that goes black (2026-12-18). An empty read keeps the last answer.
  CSysfsPath disp_cap{"/sys/class/amhdmitx/amhdmitx0/disp_cap"};
  if (disp_cap.Exists())
  {
    const std::string modes = disp_cap.Get<std::string>().value_or("");
    if (!modes.empty())
      m_support_uhd = modes.find("2160p") != std::string::npos ||
                      modes.find("smpte") != std::string::npos;
  }
}

bool CAMLDisplay::set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  const RenderStereoMode stereo_mode, bool force_mode_switch, bool hotplug_mode_switch)
{
  bool result = false;

  // Before anything reads m_stereo_mode: the first mode set of a session
  // whose transmitter is still frame packed (a Kodi restart under a 3D
  // title - the remote's Stop) must count as leaving 3D below, and the cache
  // starts UNDEFINED, which the leaving test deliberately ignores. Seeding
  // inside handle_display_stereo_mode came too late for that.
  sync_stereo_mode_with_hw();

  if (aml_get_cpufamily_id() < AML_T7)
  {
    handle_display_stereo_mode(stereo_mode);
    result = set_display_resolution(res, framebuffer_name, force_mode_switch, hotplug_mode_switch);
    if (stereo_mode != RenderStereoMode::OFF)
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);
  }
  else
  {
    // Leaving frame packing can leave the HDMI transmitter sending nothing.
    // On an AM9 Pro (S6), stopping a 3D film changes mode two or three times
    // within ~250 ms (2160p24 still in 3dfp - the kernel applies "3doff"
    // asynchronously - then 2160p24 10 bit, then the GUI's 1080p24); the
    // transmitter logs its phy enabled each time, but after the last change
    // the HDFury saw no signal (tx0tmds 0) and the screen stayed black until
    // /sys/class/amhdmitx/amhdmitx0/phy was written by hand, which brought
    // the picture straight back - twice, by hand. Writing it once after the
    // first change was not enough (Avatar: The Way of Water 3D, 1 in 23):
    // the next change came 60 ms later and the link was lost again. So for
    // every mode set within 10 s of leaving 3D, set the phy up again after
    // it - each one is then followed by a fresh phy setup.
    if (m_stereo_mode != RenderStereoMode::OFF && m_stereo_mode != RenderStereoMode::UNDEFINED &&
        stereo_mode == RenderStereoMode::OFF)
      m_left_3d_at = std::chrono::steady_clock::now();
    const bool after_3d =
        m_left_3d_at != std::chrono::steady_clock::time_point{} &&
        std::chrono::steady_clock::now() - m_left_3d_at < std::chrono::seconds(10);
    if (stereo_mode == RenderStereoMode::HARDWAREBASED ||
        stereo_mode == RenderStereoMode::OFF)
      handle_display_stereo_mode(stereo_mode);
    const unsigned gen = ++(*m_mode_set_gen);
    result = set_display_resolution(res, framebuffer_name, force_mode_switch, hotplug_mode_switch);
    if (after_3d && stereo_mode == RenderStereoMode::OFF)
    {
      CLog::Log(LOGINFO, "CAMLDisplay::{}: mode set {} after leaving 3D - setting the HDMI phy up again",
                __FUNCTION__, res.strId);
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);
      // Done right after the last mode set this did not always recover the
      // link (Avatar 3D Atmos and Alice in Wonderland 3D, build 43): the
      // same write by hand 15 s or a minute later always did. So set the
      // phy up once more 3 s after the LAST mode set out of 3D - a later
      // mode set (gen moved on) takes over.
      auto gen_now = m_mode_set_gen;
      std::thread([gen_now, gen, id = res.strId] {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        if (gen_now->load() != gen)
          return;
        CLog::Log(LOGINFO, "CAMLDisplay: 3 s after mode set {} out of 3D - setting the HDMI phy up again", id);
        CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);
      }).detach();
    }
    if (stereo_mode != RenderStereoMode::HARDWAREBASED &&
        stereo_mode != RenderStereoMode::OFF)
      handle_display_stereo_mode(stereo_mode);
  }

  return result;
}

void CAMLDisplay::sync_stereo_mode_with_hw()
{
  // Read the KERNEL's mode every time, not just when the cache is undefined.
  //
  // m_stereo_mode was assigned in exactly two places - seeded here when
  // UNDEFINED, and set after a successful write below - so after the first
  // read the cache was authoritative forever and nothing could notice it
  // drifting from the hardware. It drifts: the kernel applies "3doff"
  // ASYNCHRONOUSLY (see set_native_resolution), so a 3D title torn down while
  // the next one is already opening can leave the transmitter in 3dfp after
  // Kodi believes it wrote OFF. The next call then sees m_stereo_mode == OFF,
  // skips the write, and the display stays frame packed.
  //
  // Measured on the AM9 Pro under open/teardown churn: 16 of 68 cycles ended
  // with "1080P23.975 3D-FP" on the wire while a 2D film played - A Safe
  // Place 1971, Dredd, The Shape of Water, The Patriot, Moonage Daydream
  // (2026-10-17). A 2D film in frame-packed geometry is wrong video, and when
  // the geometry lands on a 4K mode (vout 3840x2160 -> 3840x4410) the link
  // drops and nothing recovers it - not even writing the phy, because it is
  // the geometry that is wrong, not the link.
  //
  // One sysfs read per mode set is nothing against that.
  {
    CSysfsPath _kernel_stereo_mode{"/sys/class/amhdmitx/amhdmitx0/stereo_mode"};
    if (_kernel_stereo_mode.Exists())
    {
      const RenderStereoMode on_hw = static_cast<RenderStereoMode>(
          _kernel_stereo_mode.Get<int>().value_or(static_cast<int>(RenderStereoMode::UNDEFINED)));
      // Seed first, and quietly. UNDEFINED is 999, so an unseeded cache
      // "disagrees" with every real hardware value and the warning below
      // fired on the very first mode set of a session - "cached stereo mode
      // 999 but the transmitter is in 0" - which reads like drift and is not.
      // The warning has to mean drift and nothing else, or it cannot be used
      // as evidence that drift happened.
      if (m_stereo_mode == RenderStereoMode::UNDEFINED)
      {
        m_stereo_mode = on_hw;
      }
      else if (on_hw != RenderStereoMode::UNDEFINED && on_hw != m_stereo_mode)
      {
        CLog::Log(LOGWARNING,
                  "CAMLDisplay::{}: cached stereo mode {} but the transmitter is in {} - "
                  "trusting the hardware",
                  __FUNCTION__, static_cast<int>(m_stereo_mode), static_cast<int>(on_hw));
        m_stereo_mode = on_hw;
      }
    }
  }

}

void CAMLDisplay::handle_display_stereo_mode(const RenderStereoMode stereo_mode)
{
  // m_stereo_mode was brought in line with the transmitter by
  // sync_stereo_mode_with_hw() at the top of set_native_resolution.
  if (m_stereo_mode != stereo_mode)
  {
    std::string command = "3doff";
    switch (stereo_mode)
    {
      case RenderStereoMode::SPLIT_VERTICAL:
        command = "3dlr";
        break;
      case RenderStereoMode::SPLIT_HORIZONTAL:
        command = "3dtb";
        break;
      case RenderStereoMode::HARDWAREBASED:
        command = "3dfp";
        break;
      default:
        // nothing - command is already initialised to "3doff"
        break;
    }

    CLog::Log(LOGDEBUG, "CAMLDisplay::{} setting new mode: {}", __FUNCTION__, command);
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/config", command);
    m_stereo_mode = stereo_mode;
  }
}

bool CAMLDisplay::set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  bool force_mode_switch, bool hotplug_mode_switch)
{
  std::string mode = res.strId.c_str();
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  std::string mode_options;

  if (_mode.size() > 1)
  {
    mode = _mode[0];
    unsigned int i = 1;
    while(i < (_mode.size() - 1))
    {
      if (i > 1)
        mode_options.append(" ");
      mode_options.append(_mode[i]);
      i++;
    }
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {} ({})", __FUNCTION__, mode.c_str(), mode_options.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "CAMLDisplay::{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  return m_amlDRMUtils->aml_set_drmDevice_mode(
      res, mode, m_stereo_mode, framebuffer_name, force_mode_switch, hotplug_mode_switch);
}

std::string CAMLDisplay::aml_get_preferred_mode()
{
  std::string mode = "";

  CSysfsPath cmdline{"/proc/cmdline"};
  if (cmdline.Exists())
  {
    std::vector<std::string> cmdlinestr = StringUtils::Split(cmdline.Get<std::string>().value_or(""), " ");

    for (std::vector<std::string>::const_reverse_iterator item = cmdlinestr.rbegin(); item != cmdlinestr.rend(); ++item)
    {
      std::vector<std::string> itemstr = StringUtils::Split(*item, "=");
      if (itemstr.size() == 2)
      {
        std::string key = itemstr.front();
        std::string value = itemstr.back();
        if (StringUtils::EqualsNoCase(key, "vout"))
        {
          std::vector<std::string> vout = StringUtils::Split(value, ",");
          if (vout.size() > 0)
          {
            mode.assign(vout.front());
            break;
          }
        }
      }
    }
  }

  if (mode.empty())
    mode = m_amlDRMUtils->aml_get_drmDevice_preferred_mode();

  CLog::Log(LOGDEBUG, "CAMLDisplay::{} - preferred mode: {}", __FUNCTION__, mode);

  return mode;
}

bool CAMLDisplay::aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res)
{
  int width = 0, height = 0, rrate = 60;
  char smode[2] = { 0 };

  if (!res)
    return false;

  res->iWidth = 0;
  res->iHeight= 0;

  if(!mode)
    return false;

  const bool nativeGui = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  std::string fromMode = mode;
  StringUtils::Trim(fromMode);
  // strips, for example, 720p* to 720p
  // the * indicate the 'native' mode of the display
  if (StringUtils::EndsWith(fromMode, "*"))
    fromMode.erase(fromMode.size() - 1);

  if (sscanf(fromMode.c_str(), "%dx%dp%dhz", &width, &height, &rrate) == 3)
  {
    *smode = 'p';
  }
  else if (sscanf(fromMode.c_str(), "%d%1[ip]%dhz", &height, smode, &rrate) >= 2)
  {
    switch (height)
    {
      case 480:
      case 576:
        width = 720;
        break;
      case 720:
        width = 1280;
        break;
      case 1080:
        width = 1920;
        break;
      case 2160:
        width = 3840;
        break;
    }
  }
  else if (sscanf(fromMode.c_str(), "%dcvbs", &height) == 1)
  {
    width = 720;
    *smode = 'i';
    rrate = (height == 576) ? 50 : 60;
  }
  else if (sscanf(fromMode.c_str(), "4k2k%d", &rrate) == 1)
  {
    width = 3840;
    height = 2160;
    *smode = 'p';
  }
  else if (StringUtils::EqualsNoCase(fromMode, "dummy_l"))
  {
    width = 1920;
    height = 1080;
    rrate = 60;
    *smode = 'p';
  }
  else
  {
    return false;
  }

  res->iWidth  = std::min(nativeGui ? width  : (width  <= 1920 ? width  : width  / 2), 3840);
  res->iHeight = std::min(nativeGui ? height : (height <= 1080 ? height : height / 2), 2160);
  res->iScreenWidth = width;
  res->iScreenHeight = height;
  res->dwFlags = (*smode == 'p') ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;

  switch (rrate)
  {
    case 23:
    case 29:
    case 59:
      res->fRefreshRate = FractionalRate(rrate + 1);
      break;
    default:
      res->fRefreshRate = (float)rrate;
      break;
  }

  res->bFullScreen   = true;
  res->iSubtitles    = (int)(0.965 * res->iHeight);
  res->fPixelRatio   = 1.0f;

  // Fix pixel ratio when 4:3 resolution is used on wide screen
  const float res_ratio = static_cast<float>(res->iScreenWidth) / res->iScreenHeight;
  if (res_ratio < 1.65f && m_is_widescreen)
    res->fPixelRatio = (16.0f / 9.0f) / res_ratio;

  res->strId         = fromMode;
  res->strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res->iScreenWidth, res->iScreenHeight, res->fRefreshRate,
    res->dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");

  if (fromMode.find("FramePacking") != std::string::npos)
  {
    res->iBlanking   = res->iScreenHeight == 1080 ? 45 : 30;
    res->dwFlags |= D3DPRESENTFLAG_MODE3DFP;
  }

  if (fromMode.find("TopBottom") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DTB;

  if (fromMode.find("SidebySide") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DSBS;

  return res->iWidth > 0 && res->iHeight> 0;
}

bool CAMLDisplay::aml_get_native_resolution(RESOLUTION_INFO *res)
{
  std::string mode = m_amlDRMUtils->aml_get_drmDevice_mode();
  bool result = aml_mode_to_resolution(mode.c_str(), res);

  if (m_amlDRMUtils->aml_get_drmProperty("FRAC_RATE_POLICY", DRM_MODE_OBJECT_CONNECTOR) == 1)
    res->fRefreshRate = FractionalRate(res->fRefreshRate);

  return result;
}

bool CAMLDisplay::aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions)
{
  std::string valstr, addstr;

  valstr = m_amlDRMUtils->aml_get_drmDevice_modes();

  CSysfsPath vesa{"/flash/vesa.enable"};
  if (vesa.Exists())
  {
    CSysfsPath vesa_cap{"/sys/class/amhdmitx/amhdmitx0/vesa_cap"};
    if (vesa_cap.Exists())
    {
      addstr = vesa_cap.Get<std::string>().value_or("");
      valstr += "\n" + addstr;
    }
  }

  if (aml_display_support_3d())
  {
    CSysfsPath user_dcapfile_3d{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap_3d")};
    if (!user_dcapfile_3d.Exists())
    {
      CSysfsPath dcapfile3d{"/sys/class/amhdmitx/amhdmitx0/disp_cap_3d"};
      if (dcapfile3d.Exists())
      {
        addstr = dcapfile3d.Get<std::string>().value_or("");
        valstr += "\n" + addstr;
      }
    }
    else
      valstr = user_dcapfile_3d.Get<std::string>().value_or("");
  }


  std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");

  resolutions.clear();
  RESOLUTION_INFO res;
  for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
  {
    if (((StringUtils::StartsWith(i->c_str(), "4k2k")) && (aml_support_h264_4k2k() > AML_NO_H264_4K2K)) || !(StringUtils::StartsWith(i->c_str(), "4k2k")))
    {
      if (aml_mode_to_resolution(i->c_str(), &res))
      {
        // skip 'dummy_l' resolution when HDMI is connected
        if (StringUtils::EqualsNoCase(i->c_str(), "dummy_l") && resolutions.size() > 0)
          continue;
        else
          resolutions.push_back(res);

        // Add fractional frame rates: 23.976, 29.97 and 59.94 Hz
        switch ((int)res.fRefreshRate)
        {
          case 24:
          case 30:
          case 60:
            res.fRefreshRate = FractionalRate(res.fRefreshRate);
            res.strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res.iScreenWidth, res.iScreenHeight, res.fRefreshRate,
              res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");
            resolutions.push_back(res);
            break;
        }
      }
    }
  }
  return resolutions.size() > 0;
}
