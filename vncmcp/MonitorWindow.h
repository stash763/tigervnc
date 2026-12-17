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
#include <FL/Fl_Window.H>

#include "Session.h"

class Fl_Browser;
class Fl_Box;
class Fl_Button;
class Fl_Check_Button;
class LogView;
class ScreenView;

namespace vncmcp {

// The window a human watches the agent work in.
//
// It shows the screen of whichever session is selected, the list of open
// sessions, and a running log of every tool call, so that a remote test is
// never a completely blind process. The framebuffer is pulled at a modest frame
// rate, and only when a session reports new updates, which keeps the monitor
// from competing with the test for bandwidth.
//
// The window is deliberately view only. Letting a second pair of hands drive
// the same desktop while an automated test is clicking around produces results
// nobody can explain.
class MonitorWindow : public Fl_Window {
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
  void arrange();
  void updateSessions();
  void updateView();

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

  // Which session the picture is of. Empty means "whatever there is", which is
  // what keeps the single machine case free of bookkeeping.
  std::string selected_;

  uint64_t lastLogRevision_;
  uint64_t lastUpdateCount_;
  int ticksUntilSessionScan_;
  bool drawCursor_;
  bool closed_;
  bool visible_;
};

}

#endif
