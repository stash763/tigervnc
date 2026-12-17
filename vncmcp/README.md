vnc-mcp: drive a remote desktop from an agent
=============================================

`vnc-mcp` is an MCP (Model Context Protocol) server built on the TigerVNC
viewer's own RFB client. It lets an agent, such as OpenCode, connect to a VNC
server, look at the screen, and drive the mouse and keyboard, which is what you
want for testing a machine you cannot otherwise automate: a BIOS-era
application, an embedded UI, a kiosk build, a Windows box with no agent
installed on it.

It reuses `common/rfb` from this tree, so it speaks the same protocol with the
same security types, encodings and clipboard handling as `vncviewer`, and it
benefits from every fix made there.

A monitor window shows what the agent is doing while it does it: the remote
screen live, the pointer and clicks overlaid, and a log of every tool call. The
window is view only. Whoever is watching should not grab the mouse in the middle
of a test.


Building
--------

The MCP protocol layer comes from <https://github.com/hkr04/cpp-mcp>, held as a
submodule in `3rdparty/cpp-mcp`. It is MIT licensed, which links without problem
against this GPL v2 code; only its server side is compiled in. Fetch it before
building:

    git submodule update --init 3rdparty/cpp-mcp

Then build it along with the rest of TigerVNC. It needs the viewer's
dependencies, including FLTK, and is skipped with `-DBUILD_VIEWER=Off`:

    cmake -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo .
    cmake --build build --target vnc-mcp

The result is `build/vncmcp/vnc-mcp`.


Running it
----------

    vnc-mcp [options]

    -gui              Show the monitor window (the default when a display
                      can be reached)
    -nogui            Run without a window
    -http <host:port> Serve streamable HTTP instead of stdio
    -log <params>     Logging for the RFB layer, "*:stderr:30" by default
    -verbose          Also show debug level messages
    -version          Print the version and exit
    -h, -help         Show the options

Protocol messages go on stdout and everything else on stderr, so a stray log
line cannot corrupt the transport. With no `DISPLAY`, or with `-http`, the
window is dropped and the server runs headless. Closing the monitor window, or
pressing `Ctrl+Q` in it, shuts the server down, and so do `Ctrl+C` and
`SIGTERM`: remote sessions are closed either way, and an agent that is still
connected finds the pipe gone.

To drive it by hand, or from a script that is not an MCP client:

    vnc-mcp -nogui
    {"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"test","version":"1"}}}


Talking to OpenCode
-------------------

Add it to the `mcp` section of `~/.config/opencode/opencode.json`, or of a
project's `opencode.json`:

    {
      "mcp": {
        "vnc": {
          "type": "local",
          "command": ["/path/to/build/vncmcp/vnc-mcp"],
          "enabled": true,
          "timeout": 60000
        }
      }
    }

The timeout matters: a wait for a screen to settle can legitimately take
tens of seconds. For an MCP client that only speaks HTTP, run the server with
`-http 127.0.0.1:8308` and point it there as a remote server.

Then ask for what you would ask a human sitting in front of the machine:

    Connect to 192.168.1.20:5901, password hunter2, and check that the
    installer still offers the demo configuration.

The agent will call `vnc_connect`, take a `vnc_screenshot`, find its way around
with `vnc_click` and `vnc_type`, and report what it saw. Screenshots come back
as images, so the agent reads them the way it reads a file.


The tools
---------

Sessions

    vnc_connect        Connect and report the desktop found
    vnc_sessions       List open connections
    vnc_status         Detail on one connection: screen, pointer, counters
    vnc_disconnect     Let go of everything held and close a connection
    vnc_reset          Close all sessions, or forget all stored images

Screen

    vnc_screenshot     Whole screen or a region, PNG or JPEG, scaled, to a file
    vnc_refresh        Ask the server to resend the whole screen
    vnc_pixel          Colour of one pixel
    vnc_snapshot       Store the screen, or a region, under a name
    vnc_diff           Compare the live screen with a stored snapshot

Pointer

    vnc_move           Move the pointer
    vnc_click          Click, with button, click count and modifiers
    vnc_button         Hold or release one button without clicking
    vnc_drag           Press, move in steps, release
    vnc_scroll         Mouse wheel

Keyboard

    vnc_type           Type a string, Unicode included
    vnc_key            Press combinations such as ctrl+s, alt+f4, ctrl+alt+del
    vnc_key_down       Hold a key
    vnc_key_up         Release a key
    vnc_release        Let go of every key and button still held

Clipboard

    vnc_clipboard_set  Put text on the remote clipboard
    vnc_clipboard_get  Read the remote clipboard

Waiting and asserting

    vnc_wait_for_stable  Wait until the picture stops changing
    vnc_wait_for_change  Wait for the server to send new pixels
    vnc_wait_for_image   Wait for an image to appear or disappear
    vnc_sleep            Wait a fixed time

Looking

    vnc_find_image     Template match, returns the centre of every match
    vnc_find_color     Pixels near a given colour, and where they are

Every tool takes `session`, and accepts either the id, the address, or any part
of the name given at connect time, so `vnc_status` with `"session": "build
box"` works. With exactly one session open, `session` can be left out.


How a test is written
---------------------

The useful discipline is: act, wait for the screen to settle, then look.

    vnc_click        on the button
    vnc_wait_for_stable
    vnc_screenshot   or vnc_find_image, or vnc_diff against a snapshot

`vnc_wait_for_stable` compares frames rather than trusting the server to go
quiet, because several servers, VirtualBox's among them, poll the framebuffer
and keep sending updates that contain nothing. A wait built on counting those
never finishes. Anything that genuinely animates, a blinking cursor or a clock
in a corner, is waved through by the `changed_percent` parameter, which defaults
to a twentieth of one percent of the screen. `vnc_sleep` exists for the cases
where nothing on screen says whether the machine has caught up; prefer a wait
when it does.

To click on something you cannot address by coordinates, screenshot it, crop
the widget into a snapshot with `vnc_snapshot` and a region, and use
`vnc_find_image` or `vnc_wait_for_image` to get its centre back. That survives a
window moving around, which is the usual reason a recorded coordinate script
breaks.


Notes and limitations
---------------------

Input is not captured: the pointer is moved by absolute position events, so
where the agent works does not disturb whoever is watching, and the mouse can
leave the window while a test runs.

A session that is left connected shares the desktop with anyone else there. If
a human moves the mouse during a test, the pointer position the agent believes
is wrong. `vnc_status` reports both where the client thinks the pointer is and
what the server last said.

`vnc_clipboard_get` needs the server to answer a clipboard request. Many, the
VirtualBox VRDP server among them, only offer their clipboard after one of their
own applications has copied something, and refuse the request otherwise. The
error says so. `vnc_clipboard_set` works regardless, so text can still be moved
in and pasted with `ctrl+v`.

The framebuffer is kept in the server's native pixel format and converted when a
picture is asked for, so the protocol's `SetPixelFormat` is never used and there
is no format to reason about racing with an update.

Only one agent connection at a time is expected. Waits accumulate the changed
region per session on the assumption that requests are handled one at a time,
which is how MCP servers answer.

`vnc_key` sends XF86 keysyms, since that is what RFB carries. Names cover the
usual editors and terminals; an unknown name is an error rather than a silently
ignored keystroke.


How it is put together
----------------------

    main.cxx           Options, loggers, signals, the GUI or headless loop
    Tools.cxx          The MCP tool schemas and their handlers
    Session.h/.cxx     One RFB connection: a thread, the framebuffer, input
    SessionManager.h/.cxx  The id to session map and stored snapshots
    Image.h/.cxx       RGB images, PNG and JPEG encoding, template matching
    Keysyms.h/.cxx     Key names to XF86 keysyms, and UTF-8 to keysyms
    ActivityLog.h/.cxx The log the monitor window shows
    MonitorWindow.h/.cxx   The FLTK window: sessions, screen, log
    X11Probe.h/.cxx    Whether an X display can be reached

The FLTK window keeps the main thread, as FLTK requires. The MCP stdio loop runs
on its own thread, and each session has a connection thread that polls the
socket and its work queue together. Socket writes are marshalled onto the
connection thread, so a tool handler never writes to a socket the RFB library is
using. `Session`'s `dataMutex_` is held for the whole of `processMsg()`, which
means every `rfb::CConnection` callback runs with it held and must not take it
again.
