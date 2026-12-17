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

#ifndef VNCMCP_X11PROBE_H
#define VNCMCP_X11PROBE_H

namespace vncmcp {

// True when an X display can actually be reached, which is not something FLTK
// will tell you: it treats the failure as fatal and exits.
//
// This lives on its own because Xlib.h defines macros such as Success and None
// that play badly with the rest of the server's headers.
bool x11DisplayReachable();

}

#endif
