/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "threads/Thread.h"

#include <cstdint>
#include <map>

/*
 * The Symphony layer: lets ONE external, non-DRM-master client (the Symphony
 * GUI) show its frames on an overlay OSD plane above Kodi's own GUI plane.
 *
 * The client renders into GBM buffers itself and, for every frame, sends the
 * buffer's dma-buf fd over a unix SEQPACKET socket. This thread imports it
 * (PRIME handle + framebuffer, cached per buffer), puts it on the overlay
 * plane with drmModeSetPlane - Kodi is the DRM master, so it can - and
 * acknowledges, after which the client may reuse its previous buffer.
 *
 * The layer is never shown while Kodi plays video: the video plane sits under
 * both OSD planes, and the client's frames would cover the film.
 */
class CSymphonyLayer : public CThread
{
public:
  CSymphonyLayer(int drmFd, uint32_t crtcId);
  ~CSymphonyLayer() override;

  static constexpr const char* SOCKET_PATH = "/run/symphony-layer.sock";

  struct Msg
  {
    uint32_t magic; // 'SYML'
    uint32_t op; // OP_*
    uint32_t width, height, stride, offset, fourcc;
    uint32_t pad;
    uint64_t modifier;
  };
  enum : uint32_t
  {
    MAGIC = 0x4C4D5953,
    OP_PRESENT = 1,
    OP_HIDE = 2,
    OP_SHOW = 3,
  };

protected:
  void Process() override;

private:
  bool FindPlane();
  void ServeClient(int client);
  uint32_t Present(const Msg& m, int bufFd);
  bool ApplyPlane();
  void DisablePlane();
  void DropBuffers();
  bool PlayingVideo() const;

  int m_drmFd;
  uint32_t m_crtcId;
  uint32_t m_planeId{0};
  int m_listen{-1};
  std::map<uint32_t, uint32_t> m_fbByHandle; // GEM handle -> fb id
  uint32_t m_curFb{0};
  uint32_t m_curW{0}, m_curH{0};
  bool m_onScreen{false};
  bool m_clientHidden{false};
};
