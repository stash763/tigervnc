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

#include "X11Probe.h"

#if !defined(_WIN32) && !defined(__APPLE__)
#include <X11/Xlib.h>
#endif

bool vncmcp::x11DisplayReachable()
{
#if !defined(_WIN32) && !defined(__APPLE__)
  Display* dpy = XOpenDisplay(nullptr);
  if (dpy == nullptr)
    return false;

  XCloseDisplay(dpy);
  return true;
#else
  // The monitor window is only built with FLTK on X11 right now, and there is
  // nothing to reach anywhere else.
  return false;
#endif
}
