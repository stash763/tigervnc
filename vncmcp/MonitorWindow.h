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

#ifndef VNCMCP_MONITORWINDOW_H
#define VNCMCP_MONITORWINDOW_H

#include <cstdint>
#include <string>

#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>

#include "Session.h"

class Fl_Browser;
class Fl_Box;
class Fl_Button;
class Fl_Check_Button;
class LogView;
class ScreenView;
class Splitter;

namespace vncmcp {

// The window a human watches the agent work in.
//
// It shows the screen of whichever session is selected, the list of open
// sessions, and a running log of every tool call, so that a remote test is
// never a completely blind process. The framebuffer is pulled at a modest frame
// rate, and only when a session reports new updates, which keeps the monitor
// from competing with the test for bandwidth.
//
// Every part of the layout is the human's to change: the window resizes, the
// two dividers drag, and the list, the status line and the log can each be put
// away when they are not what is being looked at. The sizes are remembered
// while the program runs.
//
// It is double buffered, because a picture that is redrawn twelve times a
// second flickers on X11 otherwise, and it is deliberately view only. Letting a
// second pair of hands drive the same desktop while an automated test is
// clicking around produces results nobody can explain.
class MonitorWindow : public Fl_Double_Window {
public:
  MonitorWindow();
  ~MonitorWindow() override;

  // Call after show(), once the window manager has given the window its real
  // size. This is what starts the refresh timer.
  void showUp();

  // Brings the picture, the session list and the log up to date. Called on a
  // timer; safe to call at any other time too.
  void refresh();

  // True once the user has closed the window, which main treats as a request
  // to shut the server down.
  bool closed() const { return closed_; }

protected:
  int handle(int event) override;
  void resize(int x, int y, int w, int h) override;

private:
  // Lays the widgets out around the current divider positions and the panes
  // that are switched on. Called whenever either changes, which is why nothing
  // caches a geometry.
  void arrange();

  // Resizes a child and cleans up after it. FLTK damages what a resized widget
  // occupies afterwards, but not the area it has just left, so dragging a
  // divider fills the window with ghost images of frames that are no longer
  // there. Every move in arrange() goes through here.
  void moveTo(Fl_Widget* widget, int x, int y, int w, int h);

  void updateSessions();
  void updateView();
  void setStatus(const std::string& text);

  // Marks the window as closed and takes it off screen. Everything that ends a
  // session with the monitor goes through here, and main watches closed().
  void requestClose();

  // Picks up a click on the session list, which is polled rather than handled
  // in a callback so that a rebuild can never lose the selection.
  void syncSelection();

  static void onTimeout(void* data);
  static void onClear(Fl_Widget*, void* data);
  static void onVerbose(Fl_Widget*, void* data);
  static void onCursorToggled(Fl_Widget*, void* data);
  static void onShowToggled(Fl_Widget*, void* data);

  // Dragging one of the two dividers. Both are passed the new position of the
  // pointer in window coordinates.
  static void onSplitList(Fl_Widget*, void* data);
  static void onSplitLog(Fl_Widget*, void* data);

  // Global event handler, registered with Fl::add_handler, for Ctrl+Q.
  static int onGlobalEvent(int event);

  SessionRef selectedSession() const;

  Fl_Browser* sessionList_;
  ScreenView* view_;
  LogView* log_;
  Fl_Box* status_;
  Fl_Button* clearButton_;
  Fl_Check_Button* verboseButton_;
  Fl_Check_Button* drawCursorButton_;
  Fl_Check_Button* showListButton_;
  Fl_Check_Button* showLogButton_;
  Fl_Check_Button* showStatusButton_;
  Splitter* listSplit_;
  Splitter* logSplit_;

  // Which session the picture is of. Empty means "whatever there is", which is
  // what keeps the single machine case free of bookkeeping.
  std::string selected_;

  uint64_t lastLogRevision_;
  uint64_t lastUpdateCount_;
  int ticksUntilSessionScan_;

  // The layout as the human left it, so that resizing the window or hiding a
  // pane does not undo work.
  int listWidth_;
  int logHeight_;
  bool showList_;
  bool showLog_;
  bool showStatus_;

  // Last text of the status line. copy_label() always damages the widget, and
  // this is called on every refresh whether it changed or not.
  std::string statusText_;

  bool drawCursor_;
  bool closed_;
  bool visible_;
};

}

#endif
