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

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <clocale>
#include <signal.h>
#include <unistd.h>

#include <FL/Fl.H>

#include <core/Logger.h>
#include <core/LogWriter.h>
#include <core/Logger_stdio.h>
#include <core/string.h>

#include <mcp_server.h>

#include "ActivityLog.h"
#include "MonitorWindow.h"
#include "SessionManager.h"
#include "Tools.h"
#include "X11Probe.h"

using namespace vncmcp;

// How long the GUI loop sleeps in Fl::wait() before checking whether it is time
// to exit. Short enough that Ctrl+C feels instant.
static const double kEventInterval = 0.1;

namespace {

std::atomic<bool> stopRequested(false);

void onSignal(int)
{
  // All a signal handler may do. Both loops poll this flag, the protocol loop
  // between messages and the GUI loop on its timer, so there is nothing else to
  // wake.
  stopRequested.store(true);
}

void installSignalHandlers()
{
  // Writing to a pipe that the MCP client has closed must not be fatal: the
  // write fails, and the loop notices the closed input instead.
  signal(SIGPIPE, SIG_IGN);

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = onSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;

  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
}

void usage(const char* prg)
{
  fprintf(stderr,
          "TigerVNC MCP server %s\n"
          "\n"
          "Serves the VNC tools that let an agent drive and observe a remote\n"
          "desktop over RFB. Speaks MCP on stdin and stdout, and logs to stderr.\n"
          "\n"
          "Usage: %s [options]\n"
          "\n"
          "Options:\n"
          "  -gui            Show the monitor window (the default when a\n"
          "                  display is available)\n"
          "  -nogui          Run without a window, for a headless server\n"
          "  -http <host:port>\n"
          "                  Serve streamable HTTP instead of stdio\n"
          "  -log <params>   Logging parameters for the RFB layer, of the form\n"
          "                  *:<dest>:<level>, for example *:stderr:30\n"
          "  -verbose        Also log the debug level chatter to stderr\n"
          "  -version        Print the version and exit\n"
          "  -h, -help       Show this text\n",
          PACKAGE_VERSION, prg);
}

}

int main(int argc, char** argv)
{
  setlocale(LC_ALL, "");

  bool wantGui = true;
  bool http = false;
  std::string httpHost = "127.0.0.1";
  int httpPort = 0;
  std::string logParams = "*:stderr:30";

  for (int i = 1; i < argc; i++) {
    std::string arg(argv[i]);

    if (arg == "-nogui" || arg == "--no-gui" || arg == "-headless") {
      wantGui = false;
    } else if (arg == "-gui" || arg == "--gui") {
      wantGui = true;
    } else if (arg == "-verbose" || arg == "-debug") {
      ActivityLog::get().setVerbose(true);
    } else if (arg == "-log" && (i + 1 < argc)) {
      logParams = argv[++i];
    } else if (arg == "-http" || arg == "--http") {
      http = true;
      wantGui = false;

      if (i + 1 < argc) {
        std::string spec = argv[++i];
        size_t colon = spec.rfind(':');

        if (colon != std::string::npos) {
          httpHost = spec.substr(0, colon);
          httpPort = atoi(spec.c_str() + colon + 1);
        } else {
          httpPort = atoi(spec.c_str());
        }
      }

      if (httpPort <= 0 || httpPort > 65535) {
        fprintf(stderr, "Invalid -http port\n");
        return 1;
      }
    } else if (arg == "-version" || arg == "--version") {
      printf("vnc-mcp %s\n", PACKAGE_VERSION);
      return 0;
    } else if (arg == "-h" || arg == "-help" || arg == "--help") {
      usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "Unrecognised option \"%s\"\n\n", argv[i]);
      usage(argv[0]);
      return 1;
    }
  }

  // The RFB layer logs through core::LogWriter. Send it to stderr: stdout is the
  // MCP protocol channel and a stray log line there breaks the transport.
  core::initStdIOLoggers();
  core::LogWriter::setLogParams(logParams.c_str());

  // A monitor window needs a display. Fall back to headless rather than dying,
  // since the tools work perfectly well without somebody watching.
  if (wantGui && !http) {
    const char* display = getenv("DISPLAY");

    if ((display == nullptr) || (display[0] == '\0')) {
      logInfo("mcp", "No DISPLAY, running without the monitor window");
      wantGui = false;
    } else if (!x11DisplayReachable()) {
      logError("mcp", core::format("Cannot reach the X display \"%s\", running "
                                   "without the monitor window", display));
      wantGui = false;
    }
  }

  installSignalHandlers();

  mcp::server::configuration config;
  config.name = "vnc-mcp";
  config.version = PACKAGE_VERSION;

  if (http) {
    config.host = httpHost;
    config.port = httpPort;
  }

  mcp::server server(config);

  // cpp-mcp leaves the capabilities unset, which serialises as null, and the
  // spec asks for an object. Strict clients, OpenCode among them, refuse the
  // handshake over it, so say what this server offers: tools, and nothing else.
  mcp::json capabilities;
  capabilities["tools"] = mcp::json{{"listChanged", false}};
  server.set_capabilities(capabilities);

  server.set_instructions(
    "Drives and observes remote desktops over VNC, for automated testing.\n"
    "\n"
    "Start with vnc_connect, then vnc_screenshot to see what is there. Act with "
    "vnc_click, vnc_type and vnc_key, and look again afterwards: assume nothing "
    "about what the remote machine did in response.\n"
    "\n"
    "Prefer waiting properly to guessing. vnc_wait_for_stable returns once the "
    "remote screen has stopped changing, vnc_wait_for_change watches a region, "
    "and vnc_wait_for_image waits for a specific picture to appear or vanish. A "
    "fixed vnc_sleep is the last resort.\n"
    "\n"
    "Coordinates are pixels of the remote screen, which vnc_status reports. If "
    "you asked for a scaled screenshot, remember that the picture you were "
    "shown is smaller than the desktop.\n"
    "\n"
    "To read text, take vnc_screenshot with a region and PNG, or use "
    "vnc_clipboard_get when the remote application can put the text there. "
    "vnc_find_image locates a saved template and answers with the coordinates "
    "to click.\n"
    "\n"
    "Whatever you hold down, release: vnc_release clears stuck keys and "
    "buttons, and vnc_disconnect closes a session.");

  registerVncTools(server);

  logInfo("mcp", core::format("vnc-mcp %s starting", PACKAGE_VERSION));

  if (http) {
    logInfo("mcp", core::format("Listening for MCP over HTTP on %s:%d",
                                httpHost.c_str(), httpPort));
  }

  // Set once the protocol loop has ended by itself, which is the tidy way for
  // the process to finish.
  std::atomic<bool> ioFinished(false);

  // Something for the thread to report a fatal transport error with, since it
  // cannot return one to main.
  std::string ioError;

  // Neither transport can be interrupted from outside: stdio sits in a read on
  // a pipe, HTTP in accept(). They run here while this thread watches for a
  // signal or for the monitor window to close. FLTK insists on the main thread
  // anyway, which is the other reason neither transport can have it.
  std::thread ioThread([&server, &ioFinished, &ioError, http] {
    try {
      if (http) {
        // start(true) blocks and returns when the server stops.
        if (!server.start(true))
          ioError = "Could not start the HTTP listener, is the port in use?";
      } else {
        server.start_stdio();
      }
    } catch (std::exception& e) {
      ioError = core::format("The protocol loop stopped: %s", e.what());
    }

    ioFinished.store(true);
    stopRequested.store(true);
  });

  if (wantGui) {
    MonitorWindow window;

    // show() is what opens the X connection and maps the window. The display
    // has already been checked above, because FLTK treats one it cannot reach
    // as a fatal error and takes the process down with it.
    // FLTK parses argv itself and prints a help screen for any option it does
    // not recognise, which would land in the protocol stream, so it gets only
    // the program name: this program has already read the options it wants.
    char* fltkArgv[1] = { argv[0] };

    window.show(1, fltkArgv);
    window.showUp();

    while (!stopRequested.load() && !window.closed())
      Fl::wait(kEventInterval);

    if (window.closed())
      logInfo("mcp", "The monitor window was closed");
  } else {
    while (!stopRequested.load())
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }

  // The protocol loop only notices between messages, so stop it explicitly
  // rather than waiting for it to look up, but only once it has finished with
  // the client: taking a stdio session down while its read is still pending
  // waits on a read that nothing can interrupt.
  if (ioFinished.load()) {
    server.stop();
    ioThread.join();

    SessionManager::get().closeAll();

    if (!ioError.empty()) {
      logError("mcp", ioError);
      return 1;
    }

    logInfo("mcp", "The MCP client closed the connection");
    logInfo("mcp", "Stopped");

    return 0;
  }

  // Asked to stop by a signal, or by the monitor window being closed, with a
  // client still connected: the loop is parked in a read that cannot be woken,
  // and neither waiting for it nor taking the transport down would finish, so
  // say the goodbyes that can be said and leave. Closing the VNC sessions is
  // the part worth doing; the operating system closes the sockets.
  ioThread.detach();

  SessionManager::get().closeAll();
  logInfo("mcp", "Stopped");

  // Leaving through exit() would run static destructors while the detached
  // thread is parked in a system call, so go directly. The loggers flush every
  // line, so nothing of ours is left in a stdio buffer: flushing all the
  // streams here was tried and hung, on a lock held by a thread that had
  // already stopped caring about the answer.
  _exit(0);
}
