/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

/*
 * Symphony: the part of this box's output frame that is seen.
 *
 * A SymphonyVP video processor between the box and the display crops and
 * places the picture for the screen (a 16:9 frame zoomed to the width of a
 * 2.40 screen loses its top and bottom), so what Kodi draws near the frame's
 * edges - a subtitle in a black bar, the seek bar - can land off the screen.
 * The processor says which part of the frame it shows; the box's pairing
 * service (symphony-vppair) writes it to VISIBLE_PATH as "x y width height",
 * shares of the frame, each time it changes, and removes the file when the
 * box no longer feeds a processor.
 *
 * Nothing here talks to the network: no file means the whole frame.
 */
namespace SYMPHONY
{
constexpr const char* VISIBLE_PATH = "/run/symphony-vp/visible";

// While the box feeds a processor the service also keeps PAIRED_PATH: one line,
// the processor's name for people. It is shown to skins as the home window's
// property PAIRED_PROPERTY (empty when not paired), so a skin can say so, and
// can leave out arrangements of its own for a cropped picture.
constexpr const char* PAIRED_PATH = "/run/symphony-vp/paired";
constexpr const char* PAIRED_PROPERTY = "SymphonyVP";

/*!
 * \brief Does this box feed a processor now (PAIRED_PATH is there)?
 *
 * Not while the setting videoplayer.symphonyvp is off.
 */
bool Paired();

struct VisibleArea
{
  float x{0.0f};
  float y{0.0f};
  float width{1.0f};
  float height{1.0f};

  bool Whole() const { return x <= 0.0f && y <= 0.0f && width >= 1.0f && height >= 1.0f; }
  bool operator==(const VisibleArea& o) const
  {
    return x == o.x && y == o.y && width == o.width && height == o.height;
  }
};

/*!
 * \brief Parse VISIBLE_PATH's text
 * \return the area, or the whole frame for text that is not four shares
 *         making a rectangle inside the frame at least a fifth of it each way
 */
VisibleArea ParseVisibleArea(const char* text);

/*!
 * \brief The part of the output frame that is seen now
 *
 * Cheap: the file is looked at four times a second at most. The whole frame
 * while the setting videoplayer.symphonyvp is off. When the area changes the
 * GUI is marked for a redraw.
 */
VisibleArea GetVisibleArea();

/*!
 * \brief How many times wider than the skin's own shape a window is laid out
 *
 * A band shorter than the frame but as wide holds a skin of the frame's shape
 * only when that is shrunk both ways, which leaves the band's sides empty. The
 * window is laid out as wide as the band instead (a 16:9 skin of 1920 is laid
 * out at about 2580 in a 2.39 band), as skins are for a 21:9 display: what is
 * anchored to a side or sized in percent follows, and nothing is stretched.
 * Never narrower than the skin (1), and at most LAYOUT_WIDEN_MAX.
 */
constexpr float LAYOUT_WIDEN_MAX = 2.25f; // a 4:1 band of a 16:9 frame
float LayoutWidenFor(const VisibleArea& area);

/*!
 * \brief LayoutWidenFor the area seen now
 */
float LayoutWiden();

/*!
 * \brief A rectangle moved, and shrunk when it must be, to lie inside another
 * \param x,y,w,h the rectangle (in and out); shrunk on both sides alike
 * \param ax,ay,aw,ah the area
 *
 * One that already lies inside is left where it is; else it is centred.
 */
void FitInto(float& x, float& y, float& w, float& h, float ax, float ay, float aw, float ah);

/*!
 * \brief How far to move a box so it lies inside an area with a margin
 *
 * A box larger than the area less its margins is centred on the area.
 */
float MoveInto(float lo, float hi, float areaLo, float areaHi, float margin);
} // namespace SYMPHONY
