/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "SymphonyVisible.h"

#include "ServiceBroker.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIMessage.h"
#include "guilib/GUIMessageIDs.h"
#include "guilib/GUIWindow.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/WindowIDs.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/log.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace SYMPHONY
{
namespace
{
constexpr float MIN_SHARE = 0.2f;
constexpr auto CHECK_EVERY = std::chrono::milliseconds(250);

std::mutex g_lock;
VisibleArea g_area;
std::chrono::steady_clock::time_point g_checked{};
struct timespec g_mtime{};
off_t g_size{-1};

std::string g_paired;

// PAIRED_PATH's first line, or nothing
std::string ReadPaired()
{
  char text[64] = {};
  FILE* f = fopen(PAIRED_PATH, "r");
  if (!f)
    return "";
  const size_t n = fread(text, 1, sizeof(text) - 1, f);
  fclose(f);
  std::string s(text, n);
  const size_t end = s.find_first_of("\r\n");
  if (end != std::string::npos)
    s.erase(end);
  return s;
}

VisibleArea ReadFile()
{
  struct stat st;
  if (stat(VISIBLE_PATH, &st) != 0)
  {
    g_size = -1;
    return {};
  }
  if (st.st_size == g_size && st.st_mtim.tv_sec == g_mtime.tv_sec &&
      st.st_mtim.tv_nsec == g_mtime.tv_nsec)
    return g_area;
  g_size = st.st_size;
  g_mtime = st.st_mtim;

  char text[128] = {};
  FILE* f = fopen(VISIBLE_PATH, "r");
  if (!f)
    return {};
  const size_t n = fread(text, 1, sizeof(text) - 1, f);
  fclose(f);
  text[n] = 0;
  return ParseVisibleArea(text);
}
} // namespace

bool Paired()
{
  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  return (!settings || settings->GetBool(CSettings::SETTING_VIDEOPLAYER_SYMPHONYVP)) &&
         access(PAIRED_PATH, F_OK) == 0;
}

VisibleArea ParseVisibleArea(const char* text)
{
  VisibleArea a;
  float x, y, w, h;
  if (!text || sscanf(text, "%f %f %f %f", &x, &y, &w, &h) != 4)
    return a;
  if (!(x >= 0.0f && y >= 0.0f && w >= MIN_SHARE && h >= MIN_SHARE && x + w <= 1.0005f &&
        y + h <= 1.0005f))
    return a;
  a.x = x;
  a.y = y;
  a.width = std::min(w, 1.0f - x);
  a.height = std::min(h, 1.0f - y);
  return a;
}

VisibleArea GetVisibleArea()
{
  std::unique_lock lock(g_lock);
  const auto now = std::chrono::steady_clock::now();
  if (now - g_checked < CHECK_EVERY)
    return g_area;
  g_checked = now;

  VisibleArea area;
  std::string paired;
  const auto settingsComponent = CServiceBroker::GetSettingsComponent();
  const auto settings = settingsComponent ? settingsComponent->GetSettings() : nullptr;
  if (!settings || settings->GetBool(CSettings::SETTING_VIDEOPLAYER_SYMPHONYVP))
  {
    area = ReadFile();
    paired = ReadPaired();
  }
  else
    g_size = -1; // read again when the setting comes back on

  if (paired != g_paired)
  {
    CGUIComponent* gui = CServiceBroker::GetGUI();
    CGUIWindow* home = gui ? gui->GetWindowManager().GetWindow(WINDOW_HOME) : nullptr;
    if (home)
    {
      home->SetProperty(PAIRED_PROPERTY, paired);
      g_paired = paired;
      CLog::Log(LOGINFO, "Symphony: {}", paired.empty() ? "no longer feeds a video processor"
                                                        : "feeds the video processor " + paired);
    }
  }

  if (!(area == g_area))
  {
    g_area = area;
    lock.unlock();
    CLog::Log(LOGINFO, "Symphony: the part of the frame that is seen: {:.4f} {:.4f} {:.4f} {:.4f}",
              area.x, area.y, area.width, area.height);
    // The GUI's scale has changed, as it does with the resolution: the fonts
    // are made for a scale, so they are loaded again and the windows told
    // (queued: this runs inside a window's own processing).
    CGUIComponent* gui = CServiceBroker::GetGUI();
    if (gui)
    {
      CGUIMessage msg(GUI_MSG_NOTIFY_ALL, 0, 0, GUI_MSG_WINDOW_RESIZE);
      gui->GetWindowManager().SendThreadMessage(msg);
      gui->GetWindowManager().MarkDirty();
    }
  }
  return area;
}

float LayoutWidenFor(const VisibleArea& area)
{
  if (area.width <= 0.0f || area.height <= 0.0f)
    return 1.0f;
  return std::clamp(area.width / area.height, 1.0f, LAYOUT_WIDEN_MAX);
}

float LayoutWiden()
{
  return LayoutWidenFor(GetVisibleArea());
}

void FitInto(float& x, float& y, float& w, float& h, float ax, float ay, float aw, float ah)
{
  if (w <= 0.0f || h <= 0.0f || aw <= 0.0f || ah <= 0.0f)
    return;
  if (x >= ax && y >= ay && x + w <= ax + aw && y + h <= ay + ah)
    return;
  const float k = std::min({1.0f, aw / w, ah / h});
  w *= k;
  h *= k;
  x = ax + (aw - w) * 0.5f;
  y = ay + (ah - h) * 0.5f;
}

float MoveInto(float lo, float hi, float areaLo, float areaHi, float margin)
{
  const float size = hi - lo;
  if (size > areaHi - areaLo - 2.0f * margin)
    return (areaLo + areaHi - size) * 0.5f - lo;
  if (hi > areaHi - margin)
    return areaHi - margin - hi;
  if (lo < areaLo + margin)
    return areaLo + margin - lo;
  return 0.0f;
}
} // namespace SYMPHONY
