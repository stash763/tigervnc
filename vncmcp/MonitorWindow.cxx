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

// A dark grey that is not one of the FLTK 1.3 named colours.
static inline Fl_Color darkGrey(int v)
{
  return fl_rgb_color((uchar)v, (uchar)v, (uchar)v);
}

/* ================================================================== *
 * The framebuffer pane                                               *
 * ================================================================== */

// Draws one session's framebuffer, scaled down to fit but never up: stretching
// a 1024 x 768 desktop across a large window looks impressive and tells lies
// about where the pixels are.
//
// The scaling happens inside draw() rather than when the frame is grabbed, so
// that resizing the window re-scales by itself and a frame is scaled exactly
// once per real redraw.
class ScreenView : public Fl_Widget {
public:
  ScreenView(int x, int y, int w, int h)
    : Fl_Widget(x, y, w, h),
      haveFrame_(false),
      pointerValid_(false),
      pointerX_(0),
      pointerY_(0),
      screenWidth_(0),
      screenHeight_(0)
  {
    box(FL_DOWN_BOX);
    color(darkGrey(24));
  }

  void setFrame(const Image& frame)
  {
    frame_ = frame;
    haveFrame_ = !frame_.empty();
    damage(FL_DAMAGE_ALL);
  }

  void clearFrame()
  {
    frame_ = Image();
    haveFrame_ = false;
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

protected:
  void draw() override
  {
    fl_color(darkGrey(24));
    fl_rectf(x(), y(), w(), h());

    if (!haveFrame_) {
      drawMessage();
      return;
    }

    // Where the picture goes, letterboxed inside the pane below the caption.
    int availW = std::max(1, w() - 8);
    int availH = std::max(1, h() - kCaptionHeight - 8);

    double scale = std::min((double)availW / frame_.width,
                            (double)availH / frame_.height);
    if (scale > 1.0)
      scale = 1.0;

    int dw = std::max(1, (int)std::lround(frame_.width * scale));
    int dh = std::max(1, (int)std::lround(frame_.height * scale));

    int dx = x() + 4 + (availW - dw) / 2;
    int dy = y() + kCaptionHeight + 4 + (availH - dh) / 2;

    Image scaled = frame_;
    if ((dw != frame_.width) || (dh != frame_.height))
      scaled = scaleImage(frame_, dw, dh);

    fl_draw_image(&scaled.pixels[0], dx, dy, scaled.width, scaled.height, 3);

    fl_color(FL_DARK2);
    fl_rect(dx - 1, dy - 1, dw + 2, dh + 2);

    drawOverlay(dx, dy, dw, dh);
    drawCaption();
  }

private:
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

  void drawCaption()
  {
    // A strip along the top edge, so that the text stays readable whatever the
    // remote application is showing underneath it.
    fl_color(darkGrey(16));
    fl_rectf(x(), y(), w(), kCaptionHeight - 1);

    fl_font(FL_HELVETICA_BOLD, 10);
    fl_color(FL_WHITE);
    fl_draw(caption_.c_str(), x() + 6, y() + 13);

    if ((screenWidth_ > 0) &&
        ((frame_.width != screenWidth_) || (frame_.height != screenHeight_))) {
      char text[96];
      snprintf(text, sizeof(text), "%d x %d of %d x %d",
               frame_.width, frame_.height, screenWidth_, screenHeight_);

      int tw = fl_width(text);
      fl_color(FL_LIGHT1);
      fl_draw(text, x() + w() - tw - 6, y() + 13);
    }
  }

  void drawOverlay(int px_, int py_, int pw, int ph)
  {
    if ((screenWidth_ <= 0) || (screenHeight_ <= 0))
      return;

    double sx = (double)pw / screenWidth_;
    double sy = (double)ph / screenHeight_;

    // Where we told the server the pointer is. The server may report something
    // else, and seeing the two disagree is half of debugging a test.
    if (pointerValid_) {
      int px = px_ + (int)std::lround(pointerX_ * sx);
      int py = py_ + (int)std::lround(pointerY_ * sy);

      fl_color(FL_CYAN);
      fl_line_style(FL_SOLID, 1);
      fl_line(px - 8, py, px - 3, py);
      fl_line(px + 3, py, px + 8, py);
      fl_line(px, py - 8, px, py - 3);
      fl_line(px, py + 3, px, py + 8);
    }

    if (!marker_.valid)
      return;

    int64_t age = epochMs() - marker_.timeMs;
    if (age > kMarkerLifetimeMs)
      return;

    int px = px_ + (int)std::lround(marker_.x * sx);
    int py = py_ + (int)std::lround(marker_.y * sy);

    // Fades as it ages, so the newest action stands out but is still there for
    // a few seconds for anybody glancing over.
    if (age < 1500)
      fl_color(FL_YELLOW);
    else if (age < 3000)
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

  Session::Marker marker_;

  bool pointerValid_;
  int pointerX_;
  int pointerY_;

  int screenWidth_;
  int screenHeight_;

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
 * The monitor window                                                 *
 * ================================================================== */

// The monitor window, for the global event handler. FLTK 1.3 hands a handler
// nothing but the event, and there is exactly one monitor window per process, so
// a file scope pointer is both the simplest way to reach it and honest about how
// many there can be.
static MonitorWindow* monitorSelf = nullptr;

MonitorWindow::MonitorWindow()
  : Fl_Window(1200, 840, nullptr),
    sessionList_(nullptr),
    view_(nullptr),
    log_(nullptr),
    status_(nullptr),
    clearButton_(nullptr),
    verboseButton_(nullptr),
    drawCursorButton_(nullptr),
    selected_(),
    lastLogRevision_(0),
    lastUpdateCount_(0),
    ticksUntilSessionScan_(0),
    drawCursor_(true),
    closed_(false),
    visible_(false)
{
  copy_label(PACKAGE_NAME " MCP Monitor");

  begin();

  status_ = new Fl_Box(0, 0, 10, 22, "Waiting for a connection...");
  status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
  status_->labelsize(11);
  status_->labelcolor(FL_WHITE);
  status_->color(darkGrey(16));
  status_->box(FL_FLAT_BOX);

  clearButton_ = new Fl_Button(0, 0, 86, 22, "Clear log");
  clearButton_->callback(onClear, this);

  verboseButton_ = new Fl_Check_Button(0, 0, 110, 22, "Debug log");
  verboseButton_->callback(onVerbose, this);
  verboseButton_->value(ActivityLog::get().verbose() ? 1 : 0);

  drawCursorButton_ = new Fl_Check_Button(0, 0, 120, 22, "Draw cursor");
  drawCursorButton_->callback(onCursorToggled, this);
  drawCursorButton_->value(1);

  sessionList_ = new Fl_Browser(0, 0, 10, 10);
  sessionList_->type(FL_HOLD_BROWSER);
  sessionList_->textsize(12);

  view_ = new ScreenView(0, 0, 10, 10);
  view_->setMessage("No VNC session is open.\n"
                    "Ask the agent to run vnc_connect against the machine "
                    "under test.");

  log_ = new LogView(0, 0, 10, 10);

  end();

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

void MonitorWindow::arrange()
{
  // resize() places as well as sizes, and Fl_Browser_ has its own one argument
  // position() for scrolling, so positions are set through resize() here.
  const int left = 4;
  const int right = w() - 4;
  const int listW = 240;

  int top = 4;

  clearButton_->resize(left, top, 86, 22);
  verboseButton_->resize(left + 92, top, 110, 22);
  drawCursorButton_->resize(left + 210, top, 120, 22);

  status_->resize(left + 340, top, std::max(50, right - (left + 340)), 22);

  top += 26;

  int logH = std::min(260, std::max(80, h() / 4));
  int logTop = h() - logH - 4;
  int bodyH = std::max(20, logTop - 4 - top);

  sessionList_->resize(left, top, listW, bodyH);

  view_->resize(left + listW + 4, top,
                std::max(20, right - (left + listW + 4)), bodyH);

  log_->resize(left, logTop, std::max(20, right - left),
               std::max(20, h() - 4 - logTop));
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
}

void MonitorWindow::updateSessions()
{
  std::vector<SessionRef> sessions = SessionManager::get().sessions();

  ticksUntilSessionScan_ = kSessionScanTicks;

  std::vector<std::string> rows;

  for (size_t n = 0; n < sessions.size(); n++) {
    const SessionRef& s = sessions[n];

    std::string row = core::format("%s  %s", s->id().c_str(),
                                   s->stateString().c_str());

    if (s->isActive()) {
      row += core::format("  %dx%d", s->screenWidth(), s->screenHeight());

      int64_t idle = s->msSinceChange();
      if (idle < 2000)
        row += "  live";
      else
        row += core::format("  %llds quiet", (long long)(idle / 1000));
    }

    // The label on a second line of its own, so that neither it nor the state
    // has to be truncated in a narrow list.
    row += "\n      ";
    row += s->label();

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
    status_->copy_label("No session");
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
    status_->copy_label(core::format("%s: %s", session->id().c_str(),
                                     session->stateString().c_str()).c_str());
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

  status_->copy_label(core::format("%s  %s  %d x %d", session->id().c_str(),
                                   session->screenName().c_str(),
                                   session->screenWidth(),
                                   session->screenHeight()).c_str());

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
