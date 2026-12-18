/* Copyright (C) 2025 TigerVNC contributors
 *
 *  This is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This software is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this software; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 *  USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include "MonitorWindow.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/fl_draw.H>

#include <core/string.h>

#include "ActivityLog.h"
#include "Image.h"
#include "SessionManager.h"

using namespace vncmcp;

// How often the window looks at the sessions. A frame is only pulled when a
// session reports a new update, so this caps the redraw rate rather than being
// a constant cost, and twelve a second is plenty to follow an agent without
// taking bandwidth away from the test.
static const double kRefreshInterval = 1.0 / 12.0;

// How many refreshes pass before the session list is rewritten. Rewriting a
// browser disturbs its scroll position, so it is not done every frame.
static const int kSessionScanTicks = 6;

// How long an interaction marker stays on the picture.
static const int64_t kMarkerLifetimeMs = 4000;

// The one line height of the log, and the caption strip of the screen view.
static const int kLogLineHeight = 14;
static const int kCaptionHeight = 18;

// The chrome of the window: the border around everything, the toolbar, and the
// two draggable dividers.
static const int kMargin = 4;
static const int kToolbarHeight = 22;
static const int kToolbarGap = 4;
static const int kSplitterWidth = 7;

// What the dividers refuse to be dragged past. A pane that can vanish entirely
// is what the buttons next to the toolbar are for, not an accident.
static const int kMinListWidth = 120;
static const int kMinLogHeight = 40;

// How wide a window has to be before there is room for the status line as well
// as the buttons.
static const int kMinStatusWidth = 140;

// The width of each toolbar button. These are numbers rather than the widgets'
// own widths, because FLTK scales a window's children when the window is
// resized, so asking a widget how wide it is answers with whatever the last
// resize left it at, and the toolbar creeps smaller every time the window is
// dragged.
static const int kClearLogWidth = 86;
static const int kVerboseWidth = 104;
static const int kDrawCursorWidth = 118;
static const int kShowListWidth = 100;
static const int kShowLogWidth = 70;
static const int kShowStatusWidth = 92;

// A dark grey that is not one of the FLTK 1.3 named colours.
static inline Fl_Color darkGrey(int v)
{
  return fl_rgb_color((uchar)v, (uchar)v, (uchar)v);
}

// A string that fits in |width| pixels at the current font, with an ellipsis
// when it does not fit whole. Anything drawn inside a pane has to reckon with
// the pane being narrower than the text.
static std::string fitText(const std::string& text, int width)
{
  if (width <= 12)
    return std::string();

  if (fl_width(text.c_str()) <= width)
    return text;

  const char* ellipsis = "...";
  int ellipsisWidth = (int)fl_width(ellipsis);

  std::string fitted = text;

  while (!fitted.empty() &&
         fl_width(fitted.c_str()) + ellipsisWidth > width)
    fitted.erase(fitted.size() - 1);

  return fitted + ellipsis;
}

/* ================================================================== *
 * The framebuffer pane                                               *
 * ================================================================== */

// The zoom levels Ctrl+Wheel walks through. Zero is not a percentage but "fit
// the pane", which is where a monitor window wants to start.
static const int kZoomLevels[] = { 0, 25, 33, 50, 67, 75, 100, 150, 200, 300, 400 };

// Fitting enlarges by whole pixels up to this much, because an exact multiple
// of the source is the only enlargement that says nothing false about pixels.
static const int kMaxFitUpscale = 4;

// How far one wheel notch moves the picture, in screen pixels.
static const int kScrollStep = 48;

// Which of the three shades an interaction marker is drawn in, and zero once it
// has faded out.
static int markerBand(const Session::Marker& marker)
{
  if (!marker.valid)
    return -1;

  int64_t age = epochMs() - marker.timeMs;

  if (age > kMarkerLifetimeMs)
    return 0;
  if (age < 1500)
    return 3;
  if (age < 3000)
    return 2;

  return 1;
}

// One frame's worth of the mapping between the remote screen and this widget:
// which part of the desktop is drawn, at what size, and where it lands.
struct Placement {
  double scale;

  int srcX;
  int srcY;
  int srcW;
  int srcH;

  int dstX;
  int dstY;
  int dstW;
  int dstH;
};

// The picture.
//
// Draws one session's framebuffer, fitted to the pane by default. Shrinking uses
// an area averaging filter, so a desktop bigger than the window is still
// readable instead of a half of everything thrown away, and enlarging by whole
// pixels stays exactly the desktop it came from. Ctrl+Wheel picks an explicit
// zoom, the wheel scrolls a picture that is bigger than the pane, and double
// clicking goes back to fitted.
//
// Only the visible part of the framebuffer is ever copied and scaled, which is
// what keeps a 2560 x 1440 desktop at 400% costing the window rather than
// several hundred megabytes, and the result is cached, so a redraw that is only
// there because a marker faded does no resampling at all.
class ScreenView : public Fl_Widget {
public:
  ScreenView(int x, int y, int w, int h)
    : Fl_Widget(x, y, w, h),
      haveFrame_(false),
      frameRevision_(0),
      cacheRevision_(0),
      cacheSrcX_(-1),
      cacheSrcY_(-1),
      cacheSrcW_(-1),
      cacheSrcH_(-1),
      marker_(),
      drawnBand_(-1),
      pointerValid_(false),
      pointerX_(0),
      pointerY_(0),
      screenWidth_(0),
      screenHeight_(0),
      zoom_(0),
      scrollX_(0),
      scrollY_(0)
  {
    box(FL_DOWN_BOX);
    color(darkGrey(24));
  }

  void setFrame(const Image& frame)
  {
    frame_ = frame;
    haveFrame_ = !frame_.empty();
    frameRevision_++;

    clampScroll();
    damage(FL_DAMAGE_ALL);
  }

  void clearFrame()
  {
    frame_ = Image();
    haveFrame_ = false;
    scrollX_ = 0;
    scrollY_ = 0;

    damage(FL_DAMAGE_ALL);
  }

  bool hasFrame() const { return haveFrame_; }

  void setMarker(const Session::Marker& marker)
  {
    marker_ = marker;
  }

  void setPointer(int x, int y)
  {
    pointerValid_ = true;
    pointerX_ = x;
    pointerY_ = y;
  }

  void setScreenSize(int w, int h)
  {
    screenWidth_ = w;
    screenHeight_ = h;
  }

  void setCaption(const std::string& text)
  {
    caption_ = text;
  }

  void setMessage(const std::string& text)
  {
    message_ = text;
    damage(FL_DAMAGE_ALL);
  }

  // Called on the window's timer. A fading marker is the only thing here that
  // needs a redraw while the remote screen is perfectly still, and only when it
  // changes shade.
  void tick()
  {
    if (markerBand(marker_) != drawnBand_)
      damage(FL_DAMAGE_ALL);
  }

protected:
  int handle(int event) override
  {
    switch (event) {
    case FL_ENTER:
      return 1;

    case FL_MOUSEWHEEL:
      {
        const int dx = Fl::event_dx();
        const int dy = Fl::event_dy();

        if ((dx == 0) && (dy == 0))
          return 1;

        // Zooming with the wheel alone would be a trap for anybody trying to
        // scroll, so it is Ctrl+Wheel, and the plain wheel only reaches for the
        // zoom when there is nothing left to scroll.
        if (Fl::event_ctrl() || !scrollable())
          zoomAt(Fl::event_x(), Fl::event_y(), (dy != 0) ? (dy < 0) : (dx > 0));
        else
          scrollBy(dx, dy);

        return 1;
      }

    case FL_PUSH:
      // Double clicking goes back and forth between the whole desktop and the
      // desktop at the size its pixels are. FLTK reports a multiple click on the
      // press rather than as an event of its own, and event_clicks() counts the
      // clicks before this one.
      if (Fl::event_clicks() == 1) {
        setZoom(zoom_ == 100 ? 0 : 100);
        return 1;
      }
      return Fl_Widget::handle(event);

    default:
      return Fl_Widget::handle(event);
    }
  }

public:
  // Public, as in Fl_Widget, because the window is what lays this pane out.
  void resize(int x, int y, int w, int h) override
  {
    Fl_Widget::resize(x, y, w, h);

    clampScroll();
  }

protected:
  void draw() override
  {
    fl_color(darkGrey(24));
    fl_rectf(x(), y(), w(), h());

    if (!haveFrame_) {
      drawMessage();
      return;
    }

    Placement p = place(currentScale(), scrollX_, scrollY_);

    if (!cacheMatches(p)) {
      Image visible = cropImage(frame_, p.srcX, p.srcY, p.srcW, p.srcH);

      if (!visible.empty())
        scaled_ = scaleImage(visible, p.dstW, p.dstH);
      else
        scaled_ = Image();

      cacheRevision_ = frameRevision_;
      cacheSrcX_ = p.srcX;
      cacheSrcY_ = p.srcY;
      cacheSrcW_ = p.srcW;
      cacheSrcH_ = p.srcH;
      cacheDstW_ = scaled_.width;
      cacheDstH_ = scaled_.height;
    }

    if (!scaled_.empty()) {
      fl_draw_image(&scaled_.pixels[0], p.dstX, p.dstY, scaled_.width,
                    scaled_.height, 3);
    }

    fl_color(FL_DARK2);
    fl_rect(p.dstX - 1, p.dstY - 1, p.dstW + 2, p.dstH + 2);

    drawOverlay(p);
    drawCaption(p);
  }

private:
  void setZoom(int percent)
  {
    if (zoom_ == percent)
      return;

    zoom_ = percent;

    clampScroll();
    damage(FL_DAMAGE_ALL);
  }

  // The pane the picture goes in: the widget minus its frame and the caption.
  void interior(int& width, int& height) const
  {
    width = std::max(1, w() - 4);
    height = std::max(1, h() - kCaptionHeight - 4);
  }

  double currentScale() const
  {
    if (zoom_ != 0)
      return std::max(0.05, zoom_ / 100.0);

    if (!haveFrame_)
      return 1.0;

    int availW, availH;
    interior(availW, availH);

    double scale = std::min((double)availW / frame_.width,
                           (double)availH / frame_.height);

    if (scale >= 1.0)
      return std::min((double)(int)scale, (double)kMaxFitUpscale);

    return std::max(scale, 0.05);
  }

  // Maps a scale and a scroll offset, in source pixels, onto the widget. The
  // picture, the pointer cross and the marker all come through here, so that
  // they can never disagree about where a remote pixel is.
  Placement place(double scale, int scrollX, int scrollY) const
  {
    int availW, availH;
    interior(availW, availH);

    Placement p;
    p.scale = scale;

    double fullWidth = frame_.width * scale;
    double fullHeight = frame_.height * scale;

    if (fullWidth <= availW) {
      p.srcX = 0;
      p.srcW = frame_.width;
    } else {
      p.srcX = scrollX;
      p.srcW = std::min(frame_.width - scrollX,
                        (int)std::ceil(availW / scale) + 1);
    }

    if (fullHeight <= availH) {
      p.srcY = 0;
      p.srcH = frame_.height;
    } else {
      p.srcY = scrollY;
      p.srcH = std::min(frame_.height - scrollY,
                        (int)std::ceil(availH / scale) + 1);
    }

    p.srcW = std::max(1, std::min(p.srcW, frame_.width - p.srcX));
    p.srcH = std::max(1, std::min(p.srcH, frame_.height - p.srcY));

    p.dstW = std::max(1, (int)std::lround(p.srcW * scale));
    p.dstH = std::max(1, (int)std::lround(p.srcH * scale));

    p.dstX = x() + 2 + (fullWidth <= availW
                          ? (availW - (int)std::lround(fullWidth)) / 2
                          : -(int)std::lround(p.srcX * scale));
    p.dstY = y() + kCaptionHeight + 2 + (fullHeight <= availH
                          ? (availH - (int)std::lround(fullHeight)) / 2
                          : -(int)std::lround(p.srcY * scale));

    return p;
  }

  bool scrollable() const
  {
    if (!haveFrame_)
      return false;

    double scale = currentScale();

    int availW, availH;
    interior(availW, availH);

    return (frame_.width * scale > availW) || (frame_.height * scale > availH);
  }

  void clampScroll()
  {
    if (!haveFrame_) {
      scrollX_ = 0;
      scrollY_ = 0;
      return;
    }

    int availW, availH;
    interior(availW, availH);

    double scale = currentScale();

    // What is on screen, in source pixels, is the pane divided by the scale.
    int visibleW = (int)std::ceil(availW / scale);
    int visibleH = (int)std::ceil(availH / scale);

    scrollX_ = std::min(std::max(scrollX_, 0),
                        std::max(0, frame_.width - visibleW));
    scrollY_ = std::min(std::max(scrollY_, 0),
                        std::max(0, frame_.height - visibleH));
  }

  void scrollBy(int notchesX, int notchesY)
  {
    // Wheel notches are the same distance to the hand whatever the zoom, so the
    // scroll is measured on screen and converted to source pixels.
    int step = std::max(1, (int)std::lround((double)kScrollStep / currentScale()));

    scrollX_ += notchesX * step;
    scrollY_ += notchesY * step;

    clampScroll();
    damage(FL_DAMAGE_ALL);
  }

  // Steps the zoom up or down, keeping the remote point under the pointer under
  // the pointer, which is the whole reason a wheel is a decent way to zoom.
  void zoomAt(int widgetX, int widgetY, bool bigger)
  {
    const int levels = (int)(sizeof(kZoomLevels) / sizeof(kZoomLevels[0]));

    int at = 0;
    for (int i = 0; i < levels; i++) {
      if (kZoomLevels[i] == zoom_) {
        at = i;
        break;
      }
    }

    if (bigger)
      at = std::min(levels - 1, at + 1);
    else
      at = std::max(0, at - 1);

    if (kZoomLevels[at] == zoom_)
      return;

    Placement before = place(currentScale(), scrollX_, scrollY_);

    double anchorX = before.srcX + (double)(widgetX - before.dstX) / before.scale;
    double anchorY = before.srcY + (double)(widgetY - before.dstY) / before.scale;

    zoom_ = kZoomLevels[at];

    clampScroll();

    // Now aim the scroll at the same remote point for the new scale. Only the
    // axes that actually scroll have an offset to fix up.
    if (haveFrame_) {
      int availW, availH;
      interior(availW, availH);

      double scale = currentScale();

      if (frame_.width * scale > availW)
        scrollX_ = (int)std::lround(anchorX -
                                    (double)(widgetX - x() - 2) / scale);

      if (frame_.height * scale > availH)
        scrollY_ = (int)std::lround(anchorY - (double)(widgetY - y() -
                                                       kCaptionHeight - 2) /
                                        scale);
    }

    clampScroll();
    damage(FL_DAMAGE_ALL);
  }

  bool cacheMatches(const Placement& p) const
  {
    return (cacheRevision_ == frameRevision_) &&
           (cacheSrcX_ == p.srcX) && (cacheSrcY_ == p.srcY) &&
           (cacheSrcW_ == p.srcW) && (cacheSrcH_ == p.srcH) &&
           (cacheDstW_ == p.dstW) && (cacheDstH_ == p.dstH) &&
           !scaled_.empty();
  }

  // The centred paragraph shown instead of a picture.
  void drawMessage()
  {
    if (message_.empty())
      return;

    fl_font(FL_HELVETICA, 12);
    fl_color(FL_LIGHT2);

    std::vector<std::string> lines;
    size_t start = 0;

    while (true) {
      size_t nl = message_.find('\n', start);
      if (nl == std::string::npos) {
        lines.push_back(message_.substr(start));
        break;
      }
      lines.push_back(message_.substr(start, nl - start));
      start = nl + 1;
    }

    int h = (int)lines.size() * 17 + 8;
    int y = this->y() + (this->h() - h) / 2;

    for (size_t i = 0; i < lines.size(); i++) {
      int tw = fl_width(lines[i].c_str());
      fl_draw(lines[i].c_str(), this->x() + (this->w() - tw) / 2,
              y + (int)i * 17);
    }
  }

  void drawCaption(const Placement& p)
  {
    // A strip along the top edge, so that the text stays readable whatever the
    // remote application is showing underneath it.
    fl_color(darkGrey(16));
    fl_rectf(x(), y(), w(), kCaptionHeight - 1);

    fl_font(FL_HELVETICA_BOLD, 10);

    // How big the picture is being drawn, and how to change it, because none of
    // this is discoverable from the picture itself.
    char scale[64];

    if (!haveFrame_)
      scale[0] = '\0';
    else if (zoom_ != 0)
      snprintf(scale, sizeof(scale), "%d%%  wheel scrolls, double click fits",
               (int)std::lround(p.scale * 100.0));
    else if (p.scale > 1.001)
      snprintf(scale, sizeof(scale), "fit %.0f%%  ctrl+wheel zooms",
               p.scale * 100.0);
    else if (p.scale < 0.999)
      snprintf(scale, sizeof(scale), "fit %d%%  ctrl+wheel zooms",
               (int)std::lround(p.scale * 100.0));
    else
      snprintf(scale, sizeof(scale), "actual size  ctrl+wheel zooms");

    int scaleWidth = scale[0] != '\0' ? (int)fl_width(scale) + 12 : 0;

    // Which of the two gives way: what the picture is drawn at is the thing you
    // cannot tell by looking at it, so the session name is the one that gets
    // shortened.
    std::string caption = fitText(caption_, w() - scaleWidth - 12);

    fl_color(FL_WHITE);
    fl_draw(caption.c_str(), x() + 6, y() + 13);

    if (scale[0] != '\0') {
      fl_color(FL_LIGHT1);
      fl_draw(scale, x() + w() - fl_width(scale) - 6, y() + 13);
    }
  }

  void drawOverlay(const Placement& p)
  {
    if ((screenWidth_ <= 0) || (screenHeight_ <= 0))
      return;

    // Where a point of the remote screen is drawn. The scale is the same on both
    // axes because the picture is never stretched.
    double scale = p.scale;

    if (pointerValid_) {
      int px = p.dstX + (int)std::lround((pointerX_ - p.srcX) * scale);
      int py = p.dstY + (int)std::lround((pointerY_ - p.srcY) * scale);

      fl_color(FL_CYAN);
      fl_line_style(FL_SOLID, 1);
      fl_line(px - 8, py, px - 3, py);
      fl_line(px + 3, py, px + 8, py);
      fl_line(px, py - 8, px, py - 3);
      fl_line(px, py + 3, px, py + 8);
    }

    int band = markerBand(marker_);
    if (band <= 0)
      return;

    int px = p.dstX + (int)std::lround((marker_.x - p.srcX) * scale);
    int py = p.dstY + (int)std::lround((marker_.y - p.srcY) * scale);

    // Fades as it ages, so the newest action stands out but is still there for
    // a few seconds for anybody glancing over.
    if (band == 3)
      fl_color(FL_YELLOW);
    else if (band == 2)
      fl_color(FL_DARK_YELLOW);
    else
      fl_color(FL_DARK1);

    fl_line_style(FL_SOLID, 2);
    fl_circle((float)px, (float)py, 13.0f);
    fl_line(px - 21, py, px - 15, py);
    fl_line(px + 15, py, px + 21, py);
    fl_line(px, py - 21, px, py - 15);
    fl_line(px, py + 15, px, py + 21);

    fl_font(FL_HELVETICA_BOLD, 10);
    fl_draw(marker_.kind.c_str(), px + 24, py - 16);

    fl_line_style(FL_SOLID, 0);
  }

  Image frame_;
  bool haveFrame_;

  // The visible part of the frame, scaled, and everything it depends on. Only
  // recomputed when one of those changes.
  Image scaled_;
  unsigned frameRevision_;

  unsigned cacheRevision_;
  int cacheSrcX_;
  int cacheSrcY_;
  int cacheSrcW_;
  int cacheSrcH_;
  int cacheDstW_;
  int cacheDstH_;

  Session::Marker marker_;
  int drawnBand_;

  bool pointerValid_;
  int pointerX_;
  int pointerY_;

  int screenWidth_;
  int screenHeight_;

  // Zero means fit to the pane, otherwise a percentage of the real size.
  int zoom_;

  // Top left source pixel that is drawn, in source pixels.
  int scrollX_;
  int scrollY_;

  std::string caption_;
  std::string message_;
};

/* ================================================================== *
 * The activity log pane                                              *
 * ================================================================== */

// The tail of the activity log, newest at the bottom like a terminal.
//
// Fl_Text_Display would have been the obvious widget, but FLTK 1.3 gives no way
// to keep it scrolled to the end, and drawing the last few dozen lines by hand
// is both cheaper and lets each level have its own colour. Scrolling back with
// the mouse wheel pauses the follow; the wheel back down resumes it.
class LogView : public Fl_Widget {
public:
  LogView(int x, int y, int w, int h)
    : Fl_Widget(x, y, w, h),
      scrolled_(0)
  {
    box(FL_DOWN_BOX);
    color(darkGrey(8));
  }

protected:
  int handle(int event) override
  {
    switch (event) {
    case FL_ENTER:
      return 1;

    case FL_MOUSEWHEEL:
      {
        // Fl::event_dy() is positive when the wheel is pushed away from the
        // user, which is towards the newest entry.
        int dy = Fl::event_dy();
        if (dy == 0)
          return 1;

        scrolled_ -= dy;
        if (scrolled_ < 0)
          scrolled_ = 0;

        damage(FL_DAMAGE_ALL);
        return 1;
      }

    default:
      return Fl_Widget::handle(event);
    }
  }

  void draw() override
  {
    fl_color(darkGrey(8));
    fl_rectf(x(), y(), w(), h());

    fl_font(FL_COURIER, 11);

    int rows = std::max(1, h() / kLogLineHeight) + 1;

    std::vector<LogEntry> entries = ActivityLog::get().tail((size_t)rows +
                                                            scrolled_);

    // end is one past the newest entry to show.
    int end = (int)entries.size() - scrolled_;
    if (end < 0)
      end = 0;

    int start = std::max(0, end - rows);

    // A log that is shorter than the pane reads better starting at the top; one
    // that overflows has to be anchored at the bottom so that the newest entry
    // is always on screen.
    int lines = end - start;
    int first = (lines < rows) ? (y() + kLogLineHeight)
                               : (y() + h() - 4 - (rows - 1) * kLogLineHeight);

    // Long messages would otherwise be drawn over whatever is next to the pane.
    fl_push_clip(x(), y(), w(), h());

    for (int i = start; i < end; i++) {
      const LogEntry& e = entries[i];

      int baseline = first + (i - start) * kLogLineHeight;
      if (baseline < y() + kLogLineHeight)
        continue;

      time_t seconds = (time_t)(e.timeMs / 1000);

      struct tm tmv;
      char stamp[16];

      if (localtime_r(&seconds, &tmv) == nullptr)
        continue;
      strftime(stamp, sizeof(stamp), "%H:%M:%S", &tmv);

      // Time, level and source, then the message, which is the only part worth
      // reading in a hurry and so gets the most room.
      fl_color(FL_DARK1);
      fl_draw(stamp, x() + 4, baseline);

      fl_color(levelColour(e.level));
      fl_draw(logLevelName(e.level), x() + 66, baseline);

      fl_color(FL_CYAN);
      fl_draw(e.source.c_str(), x() + 112, baseline);

      fl_color(e.level == LogLevel::Error ? FL_RED : FL_LIGHT2);
      fl_draw(e.message.c_str(), x() + 168, baseline);
    }

    fl_pop_clip();

    if (scrolled_ > 0) {
      fl_font(FL_HELVETICA_BOLD, 10);
      fl_color(FL_YELLOW);

      char text[48];
      snprintf(text, sizeof(text), "%d below", scrolled_);

      int tw = fl_width(text);
      fl_draw(text, x() + w() - tw - 8, y() + 12);
    }
  }

private:
  static Fl_Color levelColour(LogLevel level)
  {
    switch (level) {
    case LogLevel::Debug:  return FL_DARK3;
    case LogLevel::Info:   return FL_DARK_CYAN;
    case LogLevel::Action: return FL_DARK_YELLOW;
    case LogLevel::Error:  return FL_RED;
    }

    return FL_LIGHT2;
  }

  int scrolled_;
};

/* ================================================================== *
 * A draggable divider                                                *
 * ================================================================== */

// The bar between two panes, which the human can drag to move it.
//
// Fl_Tile does this without any code of one's own, but it works out the size of
// everything it owns from fractions it keeps to itself, which fights a layout
// written by hand, and switching one of its panes off is more trouble than the
// widget is worth. The drag is a dozen lines and the window keeps the numbers.
class Splitter : public Fl_Widget {
public:
  // Which way the bar runs. A vertical bar divides left from right, and is what
  // goes between the session list and the picture.
  Splitter(bool vertical, Fl_Callback* cb, void* data)
    : Fl_Widget(0, 0, 0, 0),
      vertical_(vertical),
      callback_(cb),
      userData_(data),
      grab_(0)
  {
    box(FL_FLAT_BOX);
    color(darkGrey(30));
  }

  // How far inside the bar the pointer grabbed it, so that the window can put
  // the bar back under the pointer instead of under the middle of it.
  int grab() const { return grab_; }

protected:
  int handle(int event) override
  {
    switch (event) {
    case FL_ENTER:
      // FLTK puts cursors on windows, not on widgets, so the window is told what
      // to show while the pointer is on the bar and reminded otherwise when it
      // leaves. This window has one pointer and two splitters, which is a case
      // simple enough to manage by hand.
      if (window() != nullptr)
        window()->cursor(vertical_ ? FL_CURSOR_WE : FL_CURSOR_NS);
      return 1;

    case FL_LEAVE:
      if (window() != nullptr)
        window()->cursor(FL_CURSOR_DEFAULT);
      return 1;

    case FL_PUSH:
      if (Fl::event_button() != FL_LEFT_MOUSE)
        return 0;

      grab_ = Fl::event_x() - x();
      if (!vertical_)
        grab_ = Fl::event_y() - y();

      // Returning one from a press is all the grab FLTK has: the drags and the
      // release that follow come here whatever is underneath the pointer, which
      // is lucky, because a divider is exactly where two panes meet.
      if (callback_ != nullptr)
        callback_(this, userData_);
      return 1;

    case FL_DRAG:
      if (callback_ != nullptr)
        callback_(this, userData_);
      return 1;

    default:
      return Fl_Widget::handle(event);
    }
  }

  void draw() override
  {
    draw_box();

    // Three dashes, so it reads as something to pull rather than a line that
    // happens to be there.
    fl_color(darkGrey(120));

    int cx = x() + w() / 2;
    int cy = y() + h() / 2;

    if (vertical_) {
      for (int i = -1; i <= 1; i++)
        fl_line(cx, cy + i * 4 - 1, cx, cy + i * 4 + 1);
    } else {
      for (int i = -1; i <= 1; i++)
        fl_line(cx + i * 4 - 1, cy, cx + i * 4 + 1, cy);
    }
  }

private:
  bool vertical_;
  Fl_Callback* callback_;
  void* userData_;
  int grab_;
};

/* ================================================================== *
 * The monitor window                                                 *
 * ================================================================== */

// The monitor window, for the global event handler. FLTK 1.3 hands a handler
// nothing but the event, and there is exactly one monitor window per process, so
// a file scope pointer is both the simplest way to reach it and honest about how
// many there can be.
static MonitorWindow* monitorSelf = nullptr;

MonitorWindow::MonitorWindow()
  : Fl_Double_Window(1200, 840, nullptr),
    sessionList_(nullptr),
    view_(nullptr),
    log_(nullptr),
    status_(nullptr),
    clearButton_(nullptr),
    verboseButton_(nullptr),
    drawCursorButton_(nullptr),
    showListButton_(nullptr),
    showLogButton_(nullptr),
    showStatusButton_(nullptr),
    listSplit_(nullptr),
    logSplit_(nullptr),
    selected_(),
    lastLogRevision_(0),
    lastUpdateCount_(0),
    ticksUntilSessionScan_(0),
    listWidth_(240),
    logHeight_(220),
    showList_(true),
    showLog_(true),
    showStatus_(true),
    statusText_(),
    drawCursor_(true),
    closed_(false),
    visible_(false)
{
  copy_label(PACKAGE_NAME " MCP Monitor");

  // A window with no resizable child is not resizable at all in FLTK, and
  // size_range() is what tells the window manager to drop the fixed size hint,
  // so a monitor that cannot be enlarged is both of these things.
  size_range(640, 400);

  begin();

  status_ = new Fl_Box(0, 0, 10, kToolbarHeight, "Waiting for a connection...");
  status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  status_->labelsize(11);
  status_->labelcolor(FL_WHITE);
  status_->color(darkGrey(16));
  status_->box(FL_FLAT_BOX);

  clearButton_ = new Fl_Button(0, 0, 86, kToolbarHeight, "Clear log");
  clearButton_->callback(onClear, this);

  verboseButton_ = new Fl_Check_Button(0, 0, 104, kToolbarHeight, "Debug log");
  verboseButton_->callback(onVerbose, this);
  verboseButton_->value(ActivityLog::get().verbose() ? 1 : 0);

  drawCursorButton_ = new Fl_Check_Button(0, 0, 118, kToolbarHeight,
                                          "Draw cursor");
  drawCursorButton_->callback(onCursorToggled, this);
  drawCursorButton_->value(1);

  // What is on screen is the human's business, not the agent's, so each of the
  // three surrounding panes can be put away when it is in the way.
  showListButton_ = new Fl_Check_Button(0, 0, 100, kToolbarHeight, "Sessions");
  showListButton_->callback(onShowToggled, this);
  showListButton_->value(1);

  showLogButton_ = new Fl_Check_Button(0, 0, 70, kToolbarHeight, "Log");
  showLogButton_->callback(onShowToggled, this);
  showLogButton_->value(1);

  showStatusButton_ = new Fl_Check_Button(0, 0, 92, kToolbarHeight, "Status");
  showStatusButton_->callback(onShowToggled, this);
  showStatusButton_->value(1);

  showListButton_->copy_tooltip("Show or hide the list of VNC sessions");
  showLogButton_->copy_tooltip("Show or hide the log of what the agent does");
  showStatusButton_->copy_tooltip("Show or hide the status line");
  drawCursorButton_->copy_tooltip("Draw the remote pointer on the picture");

  sessionList_ = new Fl_Browser(0, 0, 10, 10);
  sessionList_->type(FL_HOLD_BROWSER);
  sessionList_->textsize(12);

  view_ = new ScreenView(0, 0, 10, 10);
  view_->setMessage("No VNC session is open.\n"
                    "Ask the agent to run vnc_connect against the machine "
                    "under test.");

  log_ = new LogView(0, 0, 10, 10);

  listSplit_ = new Splitter(true, onSplitList, this);
  logSplit_ = new Splitter(false, onSplitLog, this);

  listSplit_->copy_tooltip("Drag to make the session list wider");
  logSplit_->copy_tooltip("Drag to make the log taller");

  end();

  // The picture is the thing worth making bigger when the window is.
  resizable(view_);

  // For Ctrl+Q; see onGlobalEvent().
  monitorSelf = this;
  Fl::add_handler(onGlobalEvent);

  arrange();
}

MonitorWindow::~MonitorWindow()
{
  Fl::remove_timeout(onTimeout, this);
  Fl::remove_handler(onGlobalEvent);
  monitorSelf = nullptr;
}

void MonitorWindow::showUp()
{
  visible_ = true;

  updateSessions();
  updateView();

  Fl::add_timeout(kRefreshInterval, onTimeout, this);
}

void MonitorWindow::moveTo(Fl_Widget* widget, int x, int y, int w, int h)
{
  if ((widget->x() == x) && (widget->y() == y) &&
      (widget->w() == w) && (widget->h() == h))
    return;

  // The rectangle covered before and after together, so that whatever used to be
  // there is painted over rather than left behind.
  const int left = std::min(widget->x(), x);
  const int top = std::min(widget->y(), y);
  const int right = std::max(widget->x() + widget->w(), x + w);
  const int bottom = std::max(widget->y() + widget->h(), y + h);

  widget->resize(x, y, w, h);

  // Nothing to clean up before the window has ever been on screen, and FLTK
  // ignores damage to a window that is not mapped anyway.
  if (shown())
    damage(FL_DAMAGE_ALL, left, top, right - left, bottom - top);
}

void MonitorWindow::arrange()
{
  // resize() places as well as sizes, and Fl_Browser_ has its own one argument
  // position() for scrolling, so positions are set through resize() here.
  const int right = w() - kMargin;

  // The toolbar, laid out left to right because six fixed positions turn into
  // a puzzle the moment one of them changes.
  int x = kMargin;

  moveTo(clearButton_, x, kMargin, kClearLogWidth, kToolbarHeight);
  x += kClearLogWidth + kToolbarGap;

  moveTo(verboseButton_, x, kMargin, kVerboseWidth, kToolbarHeight);
  x += kVerboseWidth + kToolbarGap;

  moveTo(drawCursorButton_, x, kMargin, kDrawCursorWidth, kToolbarHeight);
  x += kDrawCursorWidth + kToolbarGap + kToolbarGap;

  moveTo(showListButton_, x, kMargin, kShowListWidth, kToolbarHeight);
  x += kShowListWidth + kToolbarGap;

  moveTo(showLogButton_, x, kMargin, kShowLogWidth, kToolbarHeight);
  x += kShowLogWidth + kToolbarGap;

  moveTo(showStatusButton_, x, kMargin, kShowStatusWidth, kToolbarHeight);
  x += kShowStatusWidth + kToolbarGap + kToolbarGap;

  // The status line is a convenience and the buttons are the point of the
  // toolbar, so when the window is narrow the status gives way rather than
  // crowding them. Everything it says is in the picture's caption too.
  if (showStatus_ && (right - x) >= kMinStatusWidth) {
    status_->show();
    moveTo(status_, x, kMargin, right - x, kToolbarHeight);
  } else {
    status_->hide();
  }

  int bodyTop = kMargin + kToolbarHeight + kToolbarGap;
  int bodyBottom = h() - kMargin;

  // The log along the bottom, with its divider above it.
  if (showLog_) {
    logHeight_ = std::min(std::max(logHeight_, kMinLogHeight),
                          std::max(kMinLogHeight, bodyBottom - bodyTop - 120));

    int logTop = bodyBottom - logHeight_;

    log_->show();
    moveTo(log_, kMargin, logTop, std::max(20, right - kMargin), logHeight_);

    logSplit_->show();
    moveTo(logSplit_, kMargin, logTop - kSplitterWidth,
           std::max(20, right - kMargin), kSplitterWidth);

    bodyBottom = logTop - kSplitterWidth;
  } else {
    log_->hide();
    logSplit_->hide();
  }

  // The session list down the left, with its divider to the right of it.
  int viewX = kMargin;

  if (showList_) {
    listWidth_ = std::min(std::max(listWidth_, kMinListWidth),
                          std::max(kMinListWidth, right - viewX - 160));

    sessionList_->show();
    moveTo(sessionList_, kMargin, bodyTop, listWidth_,
           std::max(20, bodyBottom - bodyTop));

    listSplit_->show();
    moveTo(listSplit_, kMargin + listWidth_, bodyTop, kSplitterWidth,
           std::max(20, bodyBottom - bodyTop));

    viewX = kMargin + listWidth_ + kSplitterWidth;
  } else {
    sessionList_->hide();
    listSplit_->hide();
  }

  moveTo(view_, viewX, bodyTop, std::max(20, right - viewX),
         std::max(20, bodyBottom - bodyTop));
}

void MonitorWindow::onSplitList(Fl_Widget* widget, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);
  Splitter* split = static_cast<Splitter*>(widget);

  // Where the pointer is, minus how far inside the bar it grabbed, is where the
  // bar should be, and the list is everything to the left of the bar.
  self->listWidth_ = Fl::event_x() - split->grab() - kMargin;

  self->arrange();
}

void MonitorWindow::onSplitLog(Fl_Widget* widget, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);
  Splitter* split = static_cast<Splitter*>(widget);

  // The log runs to the bottom of the window, so its height is whatever is left
  // once the bar is where the pointer wants it.
  self->logHeight_ = self->h() - kMargin - kSplitterWidth -
                     (Fl::event_y() - split->grab());

  self->arrange();
}

void MonitorWindow::resize(int x, int y, int w, int h)
{
  Fl_Window::resize(x, y, w, h);

  arrange();
  view_->redraw();
}

void MonitorWindow::requestClose()
{
  closed_ = true;
  Fl::remove_timeout(onTimeout, this);
  hide();
}

int MonitorWindow::onGlobalEvent(int event)
{
  // Ctrl+Q quits, for anyone who would rather not hunt for the close button.
  //
  // A global handler rather than FL_KEYDOWN in handle(), because this window's
  // children take the focus, and a key pressed while the session list is focused
  // never reaches the window at all. Keys only ever arrive at the focused window,
  // and this is the only window there is.
  if ((monitorSelf == nullptr) || !monitorSelf->visible_)
    return 0;

  if ((event != FL_KEYDOWN) || (Fl::event_key() != 'q') || !Fl::event_ctrl())
    return 0;

  monitorSelf->requestClose();
  return 1;
}

int MonitorWindow::handle(int event)
{
  switch (event) {
  case FL_CLOSE:
    // The window manager's close button, or Alt+F4. Closing the monitor stops
    // the server: with no way to watch the agent, keeping it running helps
    // nobody, and the agent will notice the pipe went away.
    requestClose();
    return 1;

  case FL_SHOW:
    visible_ = true;
    break;

  case FL_HIDE:
    // This is what closing the window looks like with FLTK 1.3: the window
    // manager's request hides it and the window is told so, with no FL_CLOSE to
    // trap, and Fl::wait() then simply runs out of windows to wait for. Nothing
    // else hides this window except the paths above, so a hidden monitor means
    // the human watching has finished watching.
    visible_ = false;
    closed_ = true;
    Fl::remove_timeout(onTimeout, this);
    break;

  default:
    break;
  }

  return Fl_Window::handle(event);
}

void MonitorWindow::onTimeout(void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);

  self->refresh();

  if (!self->closed())
    Fl::repeat_timeout(kRefreshInterval, onTimeout, data);
}

void MonitorWindow::onClear(Fl_Widget*, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);

  ActivityLog::get().clear();
  self->lastLogRevision_ = 0;
  self->log_->damage(FL_DAMAGE_ALL);
}

void MonitorWindow::onVerbose(Fl_Widget*, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);

  ActivityLog::get().setVerbose(self->verboseButton_->value() != 0);
  self->lastLogRevision_ = 0;
  self->log_->damage(FL_DAMAGE_ALL);
}

void MonitorWindow::onCursorToggled(Fl_Widget*, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);

  self->drawCursor_ = self->drawCursorButton_->value() != 0;

  // Force the next refresh to re-grab with the new setting.
  self->lastUpdateCount_ = 0;
}

void MonitorWindow::onShowToggled(Fl_Widget* widget, void* data)
{
  MonitorWindow* self = static_cast<MonitorWindow*>(data);

  if (widget == self->showListButton_)
    self->showList_ = self->showListButton_->value() != 0;
  else if (widget == self->showLogButton_)
    self->showLog_ = self->showLogButton_->value() != 0;
  else if (widget == self->showStatusButton_)
    self->showStatus_ = self->showStatusButton_->value() != 0;

  // arrange() hides and shows the panes and gives the freed space to the rest.
  self->arrange();
  self->view_->redraw();
}

void MonitorWindow::syncSelection()
{
  int line = sessionList_->value();
  if (line <= 0)
    return;

  const char* text = sessionList_->text(line);
  if (text == nullptr)
    return;

  // A browser line reads "s1  Connected ..."; the id is the first word.
  std::string id(text);
  size_t space = id.find_first_of(" \n");
  if (space != std::string::npos)
    id.erase(space);

  if (id != selected_) {
    selected_ = id;
    lastUpdateCount_ = 0;
  }
}

void MonitorWindow::refresh()
{
  if (closed_)
    return;

  if (ActivityLog::get().revision() != lastLogRevision_) {
    lastLogRevision_ = ActivityLog::get().revision();
    log_->damage(FL_DAMAGE_ALL);
  }

  syncSelection();

  if (ticksUntilSessionScan_ <= 0) {
    updateSessions();
    ticksUntilSessionScan_ = kSessionScanTicks;
  } else {
    ticksUntilSessionScan_--;
  }

  updateView();

  // The marker fades whether or not the remote screen is doing anything, and
  // that is the only reason to redraw a still desktop.
  view_->tick();
}

void MonitorWindow::setStatus(const std::string& text)
{
  // copy_label() always damages the widget, and this is called on every refresh
  // of a window that is mostly sitting still.
  if (statusText_ == text)
    return;

  statusText_ = text;
  status_->copy_label(text.c_str());
}

void MonitorWindow::updateSessions()
{
  std::vector<SessionRef> sessions = SessionManager::get().sessions();

  ticksUntilSessionScan_ = kSessionScanTicks;

  std::vector<std::string> rows;

  for (size_t n = 0; n < sessions.size(); n++) {
    const SessionRef& s = sessions[n];

    // One line per session, not two. Fl_Browser_ scrolls to whatever line is
    // selected, and when a session takes two lines that scroll lands in the
    // middle of one and cuts its text in half, which is the one thing a list of
    // what is connected must not do. The width is the human's to have, and the
    // caption and the log carry the rest.
    std::string row = core::format("%s  %s", s->id().c_str(),
                                   s->label().empty() ? s->address().c_str()
                                                      : s->label().c_str());

    if (s->isActive()) {
      row += core::format("  %dx%d", s->screenWidth(), s->screenHeight());

      // Buckets rather than a countdown. Rewriting a browser line disturbs the
      // list, and a seconds display changes a line every second, so a session
      // that has done nothing for a minute would keep the list refreshing.
      int64_t idle = s->msSinceChange();

      if (idle < 5000)
        row += "  live";
      else
        row += core::format("  quiet %llds", (long long)((idle / 10000) * 10));
    } else {
      row += core::format("  %s", s->stateString().c_str());
    }

    rows.push_back(row);
  }

  // Only touch the browser when something actually changed, otherwise the
  // selection jumps around under a human trying to click it.
  bool same = ((size_t)sessionList_->size() == rows.size());

  for (size_t n = 0; same && n < rows.size(); n++) {
    const char* old = sessionList_->text((int)n + 1);
    if ((old == nullptr) || (strcmp(old, rows[n].c_str()) != 0))
      same = false;
  }

  if (same)
    return;

  // Work out which line the session being watched will be before the browser
  // is torn down, defaulting to the newest session.
  int select = 0;

  for (size_t n = 0; n < sessions.size(); n++) {
    if (sessions[n]->id() == selected_) {
      select = (int)n + 1;
      break;
    }
  }

  sessionList_->clear();

  for (size_t n = 0; n < rows.size(); n++)
    sessionList_->add(rows[n].c_str());

  if (sessions.empty()) {
    selected_.clear();

    view_->clearFrame();
    view_->setCaption("");
    view_->setMessage("No VNC session is open.\n"
                      "Ask the agent to run vnc_connect against the machine "
                      "under test.");
    setStatus("No session");
    return;
  }

  if (select == 0)
    select = sessionList_->size();

  sessionList_->value(select);

  selected_ = sessions[(size_t)select - 1]->id();
  lastUpdateCount_ = 0;
}

SessionRef MonitorWindow::selectedSession() const
{
  std::string ignored;
  return SessionManager::get().find(selected_, &ignored);
}

void MonitorWindow::updateView()
{
  if (!visible_)
    return;

  SessionRef session = selectedSession();

  if (!session) {
    if (!selected_.empty()) {
      view_->clearFrame();
      view_->setMessage(core::format("%s is gone.", selected_.c_str()));
    }
    return;
  }

  selected_ = session->id();

  if (!session->isActive()) {
    view_->clearFrame();
    view_->setMessage(core::format("%s (%s) is not connected.\n\n%s",
                                   session->id().c_str(),
                                   session->address().c_str(),
                                   session->lastError().empty() ?
                                     "The session is closed." :
                                     session->lastError().c_str()));
    setStatus(core::format("%s: %s", session->id().c_str(),
                           session->stateString().c_str()));
    return;
  }

  uint64_t updates = session->changeCount();

  view_->setScreenSize(session->screenWidth(), session->screenHeight());
  view_->setCaption(core::format("%s  %s  %d x %d  %llu changes",
                                 session->id().c_str(),
                                 session->address().c_str(),
                                 session->screenWidth(),
                                 session->screenHeight(),
                                 (unsigned long long)updates));

  core::Point p = session->pointerState();
  view_->setPointer(p.x, p.y);
  view_->setMarker(session->marker());

  setStatus(core::format("%s  %s  %d x %d", session->id().c_str(),
                         session->screenName().c_str(),
                         session->screenWidth(), session->screenHeight()));

  // Grabbing a framebuffer means locking the session and copying it, so it is
  // only worth doing when the server has sent something new.
  if ((updates == lastUpdateCount_) && view_->hasFrame())
    return;

  lastUpdateCount_ = updates;

  Image frame = session->grab(session->fullScreen(), drawCursor_);
  if (frame.empty()) {
    view_->clearFrame();
    view_->setMessage("Waiting for the server to send the screen...");
    return;
  }

  view_->setFrame(frame);
}
