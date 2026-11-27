/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "SymphonyLayer.h"

#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "utils/log.h"

#include <cerrno>
#include <cstring>

#include <drm_fourcc.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

CSymphonyLayer::CSymphonyLayer(int drmFd, uint32_t crtcId)
  : CThread("SymphonyLayer"), m_drmFd(drmFd), m_crtcId(crtcId)
{
}

CSymphonyLayer::~CSymphonyLayer()
{
  StopThread(true);
}

bool CSymphonyLayer::FindPlane()
{
  drmModeRes* res = drmModeGetResources(m_drmFd);
  drmModePlaneRes* pres = drmModeGetPlaneResources(m_drmFd);
  if (!res || !pres)
  {
    drmModeFreeResources(res);
    drmModeFreePlaneResources(pres);
    return false;
  }
  int crtcIndex = -1;
  for (int i = 0; i < res->count_crtcs; i++)
    if (res->crtcs[i] == m_crtcId)
      crtcIndex = i;

  // The first OVERLAY plane that can sit on our CRTC (osd1 on the S6; osd0 is
  // Kodi's primary, the video planes are not RGB).
  for (uint32_t i = 0; i < pres->count_planes && !m_planeId && crtcIndex >= 0; i++)
  {
    drmModePlane* p = drmModeGetPlane(m_drmFd, pres->planes[i]);
    if (!p)
      continue;
    bool overlay = false;
    drmModeObjectProperties* props =
        drmModeObjectGetProperties(m_drmFd, p->plane_id, DRM_MODE_OBJECT_PLANE);
    for (uint32_t j = 0; props && j < props->count_props; j++)
    {
      drmModePropertyRes* prop = drmModeGetProperty(m_drmFd, props->props[j]);
      if (prop && !strcmp(prop->name, "type") && props->prop_values[j] == DRM_PLANE_TYPE_OVERLAY)
        overlay = true;
      drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    bool argb = false;
    for (uint32_t f = 0; f < p->count_formats; f++)
      if (p->formats[f] == DRM_FORMAT_ABGR8888 || p->formats[f] == DRM_FORMAT_ARGB8888)
        argb = true;
    if (overlay && argb && (p->possible_crtcs & (1u << crtcIndex)))
      m_planeId = p->plane_id;
    drmModeFreePlane(p);
  }
  drmModeFreePlaneResources(pres);
  drmModeFreeResources(res);
  return m_planeId != 0;
}

bool CSymphonyLayer::PlayingVideo() const
{
  const auto appPlayer = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
  return appPlayer && appPlayer->IsPlayingVideo();
}

bool CSymphonyLayer::ApplyPlane()
{
  if (!m_curFb)
    return false;
  drmModeCrtc* crtc = drmModeGetCrtc(m_drmFd, m_crtcId);
  if (!crtc || !crtc->mode_valid)
  {
    drmModeFreeCrtc(crtc);
    return false;
  }
  const uint32_t dw = crtc->mode.hdisplay, dh = crtc->mode.vdisplay;
  drmModeFreeCrtc(crtc);
  int ret = drmModeSetPlane(m_drmFd, m_planeId, m_crtcId, m_curFb, 0, 0, 0, dw, dh, 0, 0,
                            m_curW << 16, m_curH << 16);
  if (ret)
  {
    CLog::Log(LOGWARNING, "SymphonyLayer: SetPlane failed: {}", strerror(-ret));
    return false;
  }
  m_onScreen = true;
  return true;
}

void CSymphonyLayer::DisablePlane()
{
  if (m_onScreen)
    drmModeSetPlane(m_drmFd, m_planeId, m_crtcId, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  m_onScreen = false;
}

void CSymphonyLayer::DropBuffers()
{
  DisablePlane();
  for (auto& [handle, fb] : m_fbByHandle)
  {
    drmModeRmFB(m_drmFd, fb);
    drmCloseBufferHandle(m_drmFd, handle);
  }
  m_fbByHandle.clear();
  m_curFb = 0;
}

uint32_t CSymphonyLayer::Present(const Msg& m, int bufFd)
{
  uint32_t handle = 0;
  if (drmPrimeFDToHandle(m_drmFd, bufFd, &handle))
    return 1;
  auto it = m_fbByHandle.find(handle);
  uint32_t fb = 0;
  if (it != m_fbByHandle.end())
    fb = it->second;
  else
  {
    uint32_t handles[4] = {handle}, pitches[4] = {m.stride}, offsets[4] = {m.offset};
    if (drmModeAddFB2(m_drmFd, m.width, m.height, m.fourcc, handles, pitches, offsets, &fb, 0))
    {
      CLog::Log(LOGWARNING, "SymphonyLayer: AddFB2 {}x{} failed: {}", m.width, m.height,
                strerror(errno));
      return 2;
    }
    m_fbByHandle[handle] = fb;
    CLog::Log(LOGINFO, "SymphonyLayer: imported buffer {}x{} as fb {}", m.width, m.height, fb);
  }
  m_curFb = fb;
  m_curW = m.width;
  m_curH = m.height;
  if (!m_clientHidden && !PlayingVideo())
    ApplyPlane();
  return 0;
}

void CSymphonyLayer::ServeClient(int client)
{
  CLog::Log(LOGINFO, "SymphonyLayer: client connected");
  while (!m_bStop)
  {
    struct pollfd pfd = {client, POLLIN, 0};
    int pr = poll(&pfd, 1, 250);
    // Every tick: the layer follows Kodi's player. A film starting hides it;
    // the film ending brings back the client's last frame. Also re-applies
    // after a modeset (Kodi's SetCrtc on a mode change drops overlay planes).
    if (PlayingVideo() || m_clientHidden)
      DisablePlane();
    else if (m_curFb)
    {
      drmModePlane* p = drmModeGetPlane(m_drmFd, m_planeId);
      const bool shown = p && p->fb_id == m_curFb;
      drmModeFreePlane(p);
      if (!shown)
        ApplyPlane();
    }
    if (pr <= 0)
      continue;
    if (pfd.revents & (POLLHUP | POLLERR))
      break;

    Msg m{};
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec iov = {&m, sizeof(m)};
    struct msghdr mh{};
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = cbuf;
    mh.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(client, &mh, 0);
    if (n <= 0)
      break;
    int bufFd = -1;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS)
        memcpy(&bufFd, CMSG_DATA(c), sizeof(int));
    uint32_t status = 3;
    if (n == sizeof(m) && m.magic == MAGIC)
    {
      if (m.op == OP_PRESENT && bufFd >= 0)
        status = Present(m, bufFd);
      else if (m.op == OP_HIDE)
      {
        m_clientHidden = true;
        DisablePlane();
        status = 0;
      }
      else if (m.op == OP_SHOW)
      {
        m_clientHidden = false;
        status = 0;
      }
    }
    if (bufFd >= 0)
      close(bufFd);
    if (send(client, &status, sizeof(status), MSG_NOSIGNAL) != sizeof(status))
      break;
  }
  DropBuffers();
  m_clientHidden = false;
  CLog::Log(LOGINFO, "SymphonyLayer: client gone");
}

void CSymphonyLayer::Process()
{
  if (!FindPlane())
  {
    CLog::Log(LOGWARNING, "SymphonyLayer: no overlay plane for crtc {}", m_crtcId);
    return;
  }
  m_listen = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  struct sockaddr_un a{};
  a.sun_family = AF_UNIX;
  strncpy(a.sun_path, SOCKET_PATH, sizeof(a.sun_path) - 1);
  unlink(SOCKET_PATH);
  if (m_listen < 0 || bind(m_listen, reinterpret_cast<sockaddr*>(&a), sizeof(a)) ||
      listen(m_listen, 1))
  {
    CLog::Log(LOGERROR, "SymphonyLayer: cannot listen on {}: {}", SOCKET_PATH, strerror(errno));
    if (m_listen >= 0)
      close(m_listen);
    return;
  }
  chmod(SOCKET_PATH, 0600);
  CLog::Log(LOGINFO, "SymphonyLayer: plane {} on crtc {}, listening on {}", m_planeId, m_crtcId,
            SOCKET_PATH);
  while (!m_bStop)
  {
    struct pollfd pfd = {m_listen, POLLIN, 0};
    if (poll(&pfd, 1, 500) <= 0)
      continue;
    int c = accept4(m_listen, nullptr, nullptr, SOCK_CLOEXEC);
    if (c < 0)
      continue;
    ServeClient(c);
    close(c);
  }
  close(m_listen);
  unlink(SOCKET_PATH);
}
