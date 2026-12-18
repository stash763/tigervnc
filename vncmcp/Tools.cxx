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

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <vector>

#include <sys/time.h>
#include <unistd.h>

#include <core/string.h>

#include <network/TcpSocket.h>

#include <mcp_server.h>
#include <mcp_tool.h>
#include <base64.hpp>

#include "ActivityLog.h"
#include "Image.h"
#include "Keysyms.h"
#include "Session.h"
#include "SessionManager.h"
#include "Tools.h"

using mcp::json;

namespace vncmcp {

const char* vncmcpVersion()
{
  return PACKAGE_VERSION;
}

namespace {

/* ------------------------------------------------------------------ *
 * Failures and results                                               *
 * ------------------------------------------------------------------ */

// Thrown for anything the agent needs to be told about. The MCP library turns
// an exception out of a tool handler into an isError result, which a model
// copes with far better than a JSON-RPC protocol error.
struct ToolFailure : public std::runtime_error {
  explicit ToolFailure(const std::string& message)
    : std::runtime_error(message) {}
};

#ifdef __GNUC__
__attribute__((format(printf, 1, 2)))
#endif
[[noreturn]] void fail(const char* format, ...)
{
  va_list ap;
  va_start(ap, format);
  std::string message = core::vformat(format, ap);
  va_end(ap);

  throw ToolFailure(message);
}

json textContent(const std::string& text)
{
  return { { "type", "text" }, { "text", text } };
}

json imageContent(const std::string& mimeType, const std::string& data)
{
  return { { "type", "image" },
           { "data", base64::encode(data) },
           { "mimeType", mimeType } };
}

json contentResult(const std::vector<json>& items)
{
  return json(items);
}

/* ------------------------------------------------------------------ *
 * Arguments                                                          *
 * ------------------------------------------------------------------ */

bool hasArg(const json& args, const char* name)
{
  return args.is_object() && args.contains(name) && !args[name].is_null();
}

json arg(const json& args, const char* name)
{
  if (!hasArg(args, name))
    fail("Missing required parameter \"%s\"", name);
  return args[name];
}

std::string asString(const json& value)
{
  if (value.is_string())
    return value.get<std::string>();
  if (value.is_number_integer())
    return core::format("%lld", (long long)value.get<long long>());
  if (value.is_number())
    return core::format("%g", value.get<double>());
  if (value.is_boolean())
    return value.get<bool>() ? "true" : "false";

  fail("Expected a string, number or boolean, got %s",
       value.type_name());
}

int asInt(const json& value, const char* name)
{
  if (value.is_number())
    return (int)llround(value.get<double>());

  // Several clients hand numbers over as strings, and a coordinate is a
  // coordinate however it arrives.
  if (value.is_string()) {
    std::string text = value.get<std::string>();
    char* end = nullptr;
    long value_ = strtol(text.c_str(), &end, 0);
    if ((end != text.c_str()) && ((end == nullptr) || (*end == '\0')))
      return (int)value_;
  }

  fail("\"%s\" must be a number", name);
}

bool asBool(const json& value, const char* name)
{
  if (value.is_boolean())
    return value.get<bool>();
  if (value.is_number())
    return value.get<double>() != 0.0;
  if (value.is_string()) {
    std::string text = value.get<std::string>();
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return ::tolower(c); });
    return (text == "true") || (text == "yes") || (text == "1") ||
           (text == "on");
  }

  fail("\"%s\" must be true or false", name);
}

std::string strArg(const json& args, const char* name)
{
  return asString(arg(args, name));
}

std::string optStrArg(const json& args, const char* name,
                      const std::string& def)
{
  if (!hasArg(args, name))
    return def;
  return asString(args[name]);
}

int intArg(const json& args, const char* name)
{
  return asInt(arg(args, name), name);
}

int optIntArg(const json& args, const char* name, int def)
{
  if (!hasArg(args, name))
    return def;
  return asInt(args[name], name);
}

double optDoubleArg(const json& args, const char* name, double def)
{
  if (!hasArg(args, name))
    return def;

  const json& value = args[name];
  if (value.is_number())
    return value.get<double>();

  return (double)asInt(value, name);
}

bool optBoolArg(const json& args, const char* name, bool def)
{
  if (!hasArg(args, name))
    return def;
  return asBool(args[name], name);
}

// Accepts #rrggbb, 0xrrggbb or bare rrbbgg.
void colorArg(const json& args, const char* name, uint8_t rgb[3])
{
  std::string text = strArg(args, name);

  if (!text.empty() && (text[0] == '#'))
    text.erase(0, 1);
  if ((text.size() > 2) && (text[0] == '0') && (text[1] == 'x'))
    text.erase(0, 2);

  if (text.size() != 6)
    fail("\"%s\" must be six hexadecimal digits, for example #ff0000", name);

  for (size_t i = 0; i < text.size(); i++) {
    if (!isxdigit((unsigned char)text[i]))
      fail("\"%s\" is not a colour: %s", name, text.c_str());
  }

  unsigned long value = strtoul(text.c_str(), nullptr, 16);

  rgb[0] = (uint8_t)(value >> 16);
  rgb[1] = (uint8_t)(value >> 8);
  rgb[2] = (uint8_t)value;
}

SessionRef sessionArg(const json& args)
{
  std::string error;
  SessionRef session =
    SessionManager::get().find(optStrArg(args, "session", ""), &error);

  if (!session)
    fail("%s", error.c_str());

  return session;
}

// A session that is actually usable, which is what almost every tool wants.
SessionRef liveSession(const json& args)
{
  SessionRef session = sessionArg(args);

  if (!session->isActive()) {
    fail("%s (%s) is not connected: %s", session->id().c_str(),
         session->label().c_str(),
         session->lastError().empty() ? "the session was closed" :
         session->lastError().c_str());
  }

  return session;
}

// Reads x/y/width/height, defaulting to the whole screen and clipping to it.
core::Rect regionArg(const json& args, const SessionRef& session)
{
  core::Rect screen = session->fullScreen();

  if (!hasArg(args, "x") && !hasArg(args, "y") &&
      !hasArg(args, "width") && !hasArg(args, "height"))
    return screen;

  int x = optIntArg(args, "x", 0);
  int y = optIntArg(args, "y", 0);
  int w = optIntArg(args, "width", screen.width() - x);
  int h = optIntArg(args, "height", screen.height() - y);

  if ((w <= 0) || (h <= 0))
    fail("width and height must both be greater than zero");

  core::Rect region = core::Rect(x, y, x + w, y + h).intersect(screen);
  if (region.is_empty())
    fail("The region %d,%d %dx%d is entirely outside the %d x %d screen",
         x, y, w, h, screen.width(), screen.height());

  return region;
}

ImageFormat formatArg(const json& args)
{
  std::string format = optStrArg(args, "format", "png");

  std::transform(format.begin(), format.end(), format.begin(),
                 [](unsigned char c) { return ::tolower(c); });

  if ((format == "jpeg") || (format == "jpg"))
    return ImageFormatJPEG;
  if (format == "png")
    return ImageFormatPNG;

  fail("Unknown image format \"%s\", expected png or jpeg", format.c_str());
}

const char* mimeTypeFor(ImageFormat format)
{
  return (format == ImageFormatJPEG) ? "image/jpeg" : "image/png";
}

std::string describeRegion(const core::Rect& r, const core::Rect& screen)
{
  if ((r.tl.x == 0) && (r.tl.y == 0) && (r.br.x == screen.width()) &&
      (r.br.y == screen.height()))
    return core::format("the whole screen (%dx%d)", r.width(), r.height());

  return core::format("%dx%d at %d,%d", r.width(), r.height(),
                      r.tl.x, r.tl.y);
}

// A display that has blanked itself looks exactly like an empty desktop, and a
// black frame carries nothing to tell those two apart. Saying so beats letting
// the agent guess.
bool looksBlank(const Image& image)
{
  if (image.pixels.empty())
    return false;

  for (size_t i = 0; i < image.pixels.size(); i++) {
    if (image.pixels[i] != 0)
      return false;
  }

  return true;
}

// Encodes a snapshot, optionally writing a copy to disk, and wraps it up as
// MCP content with a one line summary. Screenshots dominate the token usage of
// a test session, so the summary states what the agent is actually looking at.
json pictureResult(const Image& image, ImageFormat format, int quality,
                   const std::string& note, const std::string& saveTo)
{
  if (image.empty())
    fail("There was nothing to capture");

  std::string encoded = encodeImage(image, format, quality);

  if (!saveTo.empty()) {
    std::ofstream out(saveTo.c_str(), std::ios::binary | std::ios::trunc);
    if (!out)
      fail("Could not write the image to \"%s\"", saveTo.c_str());
    out.write(encoded.data(), (std::streamsize)encoded.size());
    if (!out)
      fail("Writing \"%s\" failed", saveTo.c_str());
  }

  std::string label = note.empty() ? "" : (note + ": ");

  std::string summary = core::format("%s%dx%d %s, %d byte%s",
                                     label.c_str(),
                                     image.width, image.height,
                                     (format == ImageFormatJPEG) ? "JPEG"
                                                                 : "PNG",
                                     (int)encoded.size(),
                                     saveTo.empty() ? "" : ", saved to file");

  if (looksBlank(image)) {
    summary += "\nThe picture is entirely black. If the machine has switched " \
               "its display off when idle, send a key (vnc_key with Escape is " \
               "harmless) and take another screenshot; a session that has just " \
               "connected may simply not have received a frame yet, in which " \
               "case vnc_refresh will ask for one.";
  }

  std::vector<json> items;
  items.push_back(imageContent(mimeTypeFor(format), encoded));
  items.push_back(textContent(summary));

  return contentResult(items);
}

/* ------------------------------------------------------------------ *
 * Tool schemas                                                       *
 * ------------------------------------------------------------------ */

// Slightly more than the cpp-mcp builder, which only knows the plain JSON
// types. Enumerations in particular make a visible difference to how often a
// model gets a parameter right.
class Schema {
public:
  Schema& str(const char* name, const char* desc, bool required = false)
  {
    return add(name, desc, "string", required);
  }

  Schema& num(const char* name, const char* desc, bool required = false)
  {
    return add(name, desc, "number", required);
  }

  Schema& boolean(const char* name, const char* desc, bool required = false)
  {
    return add(name, desc, "boolean", required);
  }

  Schema& choice(const char* name, const char* desc,
                 const std::vector<std::string>& values,
                 bool required = false)
  {
    json property;
    property["type"] = "string";
    property["description"] = desc;
    property["enum"] = values;
    props_[name] = property;
    if (required)
      required_.push_back(name);
    return *this;
  }

  mcp::tool build(const char* name, const char* desc) const
  {
    mcp::tool tool;
    tool.name = name;
    tool.description = desc;
    tool.parameters_schema["type"] = "object";
    tool.parameters_schema["properties"] = props_;
    tool.parameters_schema["required"] = required_;
    tool.annotations = json(nullptr);
    return tool;
  }

private:
  Schema& add(const char* name, const char* desc, const char* type,
              bool required)
  {
    json property;
    property["type"] = type;
    property["description"] = desc;
    props_[name] = property;
    if (required)
      required_.push_back(name);
    return *this;
  }

  json props_ = json::object();
  std::vector<std::string> required_;
};

// The session parameter, which every tool that acts on a machine starts with.
#define SESSION_PARAM \
  .str("session", "Which connection to act on: its id such as \"s1\", or any " \
       "unique part of the label it was given. Optional when only one session " \
       "is open.")

#define REGION_PARAMS \
  .num("x", "Left edge of the area, in remote screen pixels. Omit all four " \
       "region parameters to use the whole screen.") \
  .num("y", "Top edge of the area.") \
  .num("width", "Width of the area.") \
  .num("height", "Height of the area.")

/* ------------------------------------------------------------------ *
 * Sessions                                                           *
 * ------------------------------------------------------------------ */

void registerSessionTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      .str("host", "Machine running a VNC server. Accepts \"host\", " \
          "\"host:5901\" or \"host::5901\"; a number below 100 after a single " \
          "colon is a display number, so \"host:1\" means port 5901.", true)
      .num("port", "Port to connect to, overriding any port inside host. " \
           "Defaults to 5900.")
      .str("password", "VNC password. The protocol truncates it to the first " \
           "eight characters.")
      .str("username", "Username for security types that ask for one. Modern " \
           "VNC servers usually do not.")
      .str("name", "Short label for this connection so that later calls, and " \
           "the monitor window, can say \"build\" instead of an id.")
      .boolean("shared", "Set false to ask the server to disconnect the other " \
               "clients from that desktop. Defaults to true.")
      .num("timeout_ms", "How long to wait for the handshake, in " \
           "milliseconds. Defaults to 20000.")
      .num("compression", "0 to 9, higher trades CPU for bandwidth. Leave " \
           "unset to let the server decide.")
      .num("quality", "0 to 9 encoding quality. Low values blur text, so " \
           "leave this alone unless bandwidth is the problem.")
      .build("vnc_connect",
             "Connects to a VNC server and reports the desktop it found. Call " \
             "this before anything else. The connection stays open until " \
             "vnc_disconnect, and the monitor window shows it as it moves."),

    [](const json& args, const std::string&) -> json {
      Session::Config config;

      std::string host = strArg(args, "host");

      // Reuse rfb's own address parser so that the tool spells addresses the
      // same way as the rest of TigerVNC.
      try {
        network::getHostAndPort(host.c_str(), &config.host, &config.port);
      } catch (std::exception& e) {
        fail("Could not understand the address \"%s\": %s", host.c_str(),
             e.what());
      }

      if (hasArg(args, "port"))
        config.port = intArg(args, "port");

      config.password = optStrArg(args, "password", "");
      config.username = optStrArg(args, "username", "");
      config.label = optStrArg(args, "name", "");
      config.shared = optBoolArg(args, "shared", true);
      config.compression = optIntArg(args, "compression", -1);
      config.quality = optIntArg(args, "quality", -1);

      int timeout = optIntArg(args, "timeout_ms", 20000);

      std::string error;
      SessionRef session = SessionManager::get().open(config, &error, timeout);
      if (!session)
        fail("%s", error.c_str());

      logAction("mcp", core::format("%s is connected to %s", session->id().c_str(),
                                    session->address().c_str()));

      return contentResult({
        textContent(core::format(
          "Connected to %s as session \"%s\".\n"
          "Desktop name: %s\n"
          "Screen: %d x %d\n"
          "Transport encrypted: %s\n"
          "Call vnc_screenshot to see the desktop.",
          session->address().c_str(), session->id().c_str(),
          session->screenName().c_str(),
          session->screenWidth(), session->screenHeight(),
          session->transportIsSecure() ? "yes" : "no"))
      });
    });

  server.register_tool(
    Schema().build("vnc_sessions",
             "Lists the VNC connections that are open, with id, state, screen " \
             "size, and how long ago each screen last changed."),

    [](const json&, const std::string&) -> json {
      std::vector<SessionRef> sessions = SessionManager::get().sessions();

      if (sessions.empty())
        return contentResult({ textContent("No VNC sessions are open. Call " \
                                           "vnc_connect first.") });

      std::string out;

      for (size_t i = 0; i < sessions.size(); i++) {
        const SessionRef& s = sessions[i];

        if (i)
          out += "\n";

        out += core::format("%s  %-12s %s", s->id().c_str(),
                            s->stateString().c_str(), s->label().c_str());

        if (s->isActive()) {
          out += core::format("  %dx%d  %llu changes", s->screenWidth(),
                              s->screenHeight(),
                              (unsigned long long)s->changeCount());

          int64_t quiet = s->msSinceChange();
          if (quiet >= 0)
            out += core::format("  idle %lld ms", (long long)quiet);

          out += core::format("  pointer %d,%d", s->pointerState().x,
                              s->pointerState().y);
        } else if (!s->lastError().empty()) {
          out += core::format("  %s", s->lastError().c_str());
        }
      }

      return contentResult({ textContent(out) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .build("vnc_status",
             "Detailed state for one connection: screen, where the pointer is, " \
             "update counters, which buttons and keys are still held, and the " \
             "last error."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = sessionArg(args);

      std::string out;

      out += core::format("id: %s\n", session->id().c_str());
      out += core::format("label: %s\n", session->label().c_str());
      out += core::format("address: %s\n", session->address().c_str());
      out += core::format("state: %s\n", session->stateString().c_str());
      out += core::format("encrypted: %s\n",
                          session->transportIsSecure() ? "yes" : "no");

      if (session->isActive()) {
        out += core::format("desktop: %s\n", session->screenName().c_str());
        out += core::format("screen: %d x %d\n", session->screenWidth(),
                            session->screenHeight());
        out += core::format("updates: %llu received, %llu with changes\n",
                            (unsigned long long)session->updateCount(),
                            (unsigned long long)session->changeCount());

        int64_t quiet = session->msSinceChange();
        if (quiet >= 0)
          out += core::format("idle: %lld ms since the last screen change\n",
                              (long long)quiet);
        else
          out += "idle: the server has not changed the screen yet\n";

        core::Point sent = session->pointerState();
        core::Point reported = session->serverCursorPos();

        out += core::format("pointer sent to: %d,%d\n", sent.x, sent.y);
        out += core::format("pointer reported by the server: %d,%d\n",
                            reported.x, reported.y);

        uint16_t mask = session->buttonState();
        std::string held;
        for (int b = 0; b < 8; b++) {
          if (mask & (1 << b)) {
            if (!held.empty())
              held += " ";
            held += core::format("button%d", b + 1);
          }
        }

        out += core::format("buttons held: %s\n",
                            held.empty() ? "none" : held.c_str());
        out += core::format("clipboard last seen: %s\n",
                            session->serverClipboardText().empty() ?
                              "empty" : "has text");
      }

      if (!session->lastError().empty())
        out += core::format("last error: %s\n", session->lastError().c_str());

      return contentResult({ textContent(out) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .build("vnc_disconnect",
             "Lets go of anything still held, closes the connection and " \
             "forgets the session."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = sessionArg(args);

      std::string ignored;
      session->releaseAll(&ignored);

      std::string id = session->id();
      SessionManager::get().close(id, &ignored);

      logAction("mcp", core::format("%s disconnected", id.c_str()));

      return contentResult({ textContent(core::format("%s closed.", id.c_str())) });
    });

  server.register_tool(
    Schema()
      .choice("what", "What to clear: \"sessions\" closes every connection, " \
              "\"snapshots\" forgets the images stored by vnc_snapshot and the " \
              "templates saved from the screen.", { "sessions", "snapshots" })
      .build("vnc_reset",
             "Clears server state between test runs. Handy at the start of a " \
             "run so that a stale session or snapshot cannot confuse it, and " \
             "at the end to tidy up."),

    [](const json& args, const std::string&) -> json {
      std::string what = optStrArg(args, "what", "sessions");

      if (what == "sessions") {
        size_t n = SessionManager::get().count();
        SessionManager::get().closeAll();

        logAction("mcp", core::format("Closed %d session(s)", (int)n));

        return contentResult({ textContent(core::format(
                                "%d session(s) closed", (int)n)) });
      }

      if (what == "snapshots") {
        std::vector<std::pair<std::string,
                SessionManager::SavedImage> > all =
                                            SessionManager::get().saved();

        for (size_t i = 0; i < all.size(); i++)
          SessionManager::get().eraseSaved(all[i].first);

        return contentResult({ textContent(core::format(
                                "%d stored image(s) forgotten",
                                (int)all.size())) });
      }

      fail("\"what\" must be \"sessions\" or \"snapshots\", not \"%s\"",
           what.c_str());
    });
}

/* ------------------------------------------------------------------ *
 * Looking at the screen                                              *
 * ------------------------------------------------------------------ */

void registerScreenTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      SESSION_PARAM
      .choice("format", "Image encoding. PNG is lossless and the better choice "
              "for reading text; JPEG is several times smaller.",
              { "png", "jpeg" })
      .num("quality", "JPEG quality from 1 to 100. Defaults to 80.")
      .boolean("cursor", "Draw the remote pointer into the image. Defaults to " \
               "true. Turn it off when comparing images pixel by pixel.")
      .num("scale", "Shrink the image by this factor, for example 0.5 to halve " \
           "each axis. Large displays cost a lot of tokens.")
      .str("file", "Also write the image to this path on the machine running " \
           "the MCP server, for saving test evidence.")
      .build("vnc_screenshot",
             "Screenshot of the remote desktop, whole or of a region. This is " \
             "how you see the machine, so look before and after acting."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      core::Rect screen = session->fullScreen();
      core::Rect region = regionArg(args, session);
      ImageFormat format = formatArg(args);
      int quality = optIntArg(args, "quality", -1);
      bool withCursor = optBoolArg(args, "cursor", true);
      double scale = optDoubleArg(args, "scale", 1.0);
      std::string saveTo = optStrArg(args, "file", "");

      std::string note = core::format("%s screenshot of %s", session->id().c_str(),
                                      describeRegion(region, screen).c_str());

      Image image = session->grab(region, withCursor);
      if (image.empty())
        fail("The screen came back empty, the server may not have sent a " \
             "framebuffer yet. Try vnc_refresh.");

      if (scale <= 0.0)
        fail("scale must be greater than zero");

      if (scale < 1.0) {
        int w = std::max(1, (int)llround(image.width * scale));
        int h = std::max(1, (int)llround(image.height * scale));
        image = scaleImage(image, w, h);
        note += core::format(" (scaled down from %d x %d)", region.width(),
                             region.height());
      }

      return pictureResult(image, format, quality, note, saveTo);
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("x", "Column of the pixel to read.", true)
      .num("y", "Row of the pixel to read.", true)
      .build("vnc_pixel",
             "Reads the colour of one pixel on the remote screen. Cheaper than " \
             "a screenshot when a test only needs to check an indicator."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int x = intArg(args, "x");
      int y = intArg(args, "y");

      uint8_t rgb[3];
      if (!session->readPixel(x, y, rgb))
        fail("%d,%d is outside the %d x %d screen", x, y,
             session->screenWidth(), session->screenHeight());

      return contentResult({
        textContent(core::format("#%02x%02x%02x (rgb %d, %d, %d) at %d,%d",
                                 rgb[0], rgb[1], rgb[2],
                                 rgb[0], rgb[1], rgb[2], x, y)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("id", "Name for the stored image. Defaults to the session id, so " \
           "most tests can leave it out.")
      .build("vnc_snapshot",
             "Stores the current screen as a reference that vnc_diff can " \
             "compare against later. Take it after vnc_wait_for_stable so the " \
             "reference is not a half drawn screen."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string id = optStrArg(args, "id", session->id().c_str());
      core::Rect screen = session->fullScreen();
      core::Rect region = regionArg(args, session);

      Image image = session->grab(region, false);
      if (image.empty())
        fail("Nothing to store, the region was empty");

      struct timeval tv;
      gettimeofday(&tv, nullptr);

      SessionManager::SavedImage saved;
      saved.session = session->id();
      saved.description = core::format("%s, %s", session->label().c_str(),
                                       describeRegion(region, screen).c_str());
      saved.timeMs = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
      saved.image = image;

      SessionManager::get().save(id, saved);

      return contentResult({
        textContent(core::format("Stored snapshot \"%s\" (%s). Use the same id "
                                 "with vnc_diff to compare against it.",
                                 id.c_str(), saved.description.c_str())) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("id", "Which stored snapshot to compare with. Defaults to the one " \
           "named after the session.")
      .num("tolerance", "How far a colour channel may differ and still count as " \
           "the same, 0 to 255. Defaults to 0 for an exact comparison; use " \
           "something like 8 to 16 against lossy video.")
      .build("vnc_diff",
             "Compares the live screen against a stored snapshot and reports " \
             "how much changed and where. The cheap way to assert that " \
             "something did or did not happen on screen."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string id = optStrArg(args, "id", session->id().c_str());
      int tolerance = optIntArg(args, "tolerance", 0);
      core::Rect region = regionArg(args, session);

      const SessionManager::SavedImage* saved =
        SessionManager::get().findSaved(id);
      if (saved == nullptr)
        fail("There is no snapshot named \"%s\". Call vnc_snapshot first.",
             id.c_str());

      Image now = session->grab(region, false);
      if (now.empty())
        fail("The live screen came back empty");

      // Compare the overlap only, so that a resize in between shows up as a
      // difference rather than an error.
      int w = std::min(now.width, saved->image.width);
      int h = std::min(now.height, saved->image.height);

      Image before = Image(w, h);
      Image current = Image(w, h);

      for (int y = 0; y < h; y++) {
        memcpy(&before.pixels[(size_t)y * w * 3],
               &saved->image.pixels[((size_t)y * saved->image.width) * 3],
               (size_t)w * 3);
        memcpy(&current.pixels[(size_t)y * w * 3],
               &now.pixels[((size_t)y * now.width) * 3], (size_t)w * 3);
      }

      DiffResult diff = compareImages(before, current, tolerance);

      int total = w * h;
      double percent = 100.0 * diff.changedPixels / total;

      std::string summary;

      if (diff.empty()) {
        summary = core::format("No change against snapshot \"%s\": %d x %d " \
                               "compared with tolerance %d", id.c_str(),
                               w, h, tolerance);
      } else {
        summary = core::format("%d of %d pixels changed (%.2f%%) against " \
                               "snapshot \"%s\". Changed area %d x %d at " \
                               "offset %d,%d within the compared region.",
                               diff.changedPixels, total, percent,
                               id.c_str(), diff.width, diff.height,
                               diff.x, diff.y);

        summary += core::format("\nThe change covers %d,%d %dx%d in screen " \
                                "coordinates.",
                                region.tl.x + diff.x, region.tl.y + diff.y,
                                diff.width, diff.height);
      }

      if ((now.width != saved->image.width) ||
          (now.height != saved->image.height)) {
        summary += core::format("\nNote: the area size changed from %d x %d to " \
                                "%d x %d, so only the overlapping %d x %d was " \
                                "compared.",
                                saved->image.width, saved->image.height,
                                now.width, now.height, w, h);
      }

      return contentResult({ textContent(summary) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .build("vnc_refresh",
             "Asks the server to resend the entire screen. Use this if " \
             "screenshots look stale, torn or wrong after a resize."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      if (!session->postAndWait([&session] { session->refreshFramebuffer(); },
                                5000))
        fail("The connection stopped responding while requesting a refresh");

      // What a refresh is for is a complete frame, so wait for the full update
      // the request provokes rather than for the screen to settle: a desktop
      // that animates forever would never settle.
      std::string error;
      core::Rect changed;
      if (!session->waitForChange(core::Rect(), 10000, &changed, &error))
        return contentResult({ textContent("Refresh sent, but no new screen data " \
                                           "arrived within 10 s. The screenshot " \
                                           "you have is whatever was last sent.") });

      return contentResult({ textContent("Screen refreshed") });
    });
}

/* ------------------------------------------------------------------ *
 * Pointing and clicking                                              *
 * ------------------------------------------------------------------ */

void registerPointerTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("x", "Column to move to, in remote screen pixels.", true)
      .num("y", "Row to move to.", true)
      .build("vnc_move",
             "Moves the remote pointer. Coordinates are pixels on the remote " \
             "screen, not the screenshot you were shown, so check the screen " \
             "size if a scaled image was involved."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int x = intArg(args, "x");
      int y = intArg(args, "y");

      std::string error;
      if (!session->movePointer(x, y, &error))
        fail("%s", error.c_str());

      core::Point at = session->pointerState();

      return contentResult({
        textContent(core::format("Pointer at %d,%d", at.x, at.y)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("x", "Where to click. Omit both x and y to click where the pointer " \
           "already is.")
      .num("y", "")
      .choice("button", "Which mouse button. 1 is left, 2 middle, 3 right.",
              { "1", "2", "3", "4", "5", "6", "7", "8" })
      .num("clicks", "1 for a single click, 2 for a double click.")
      .num("interval_ms", "Milliseconds between the clicks of a double click. " \
           "Defaults to 120.")
      .build("vnc_click",
             "Clicks on the remote desktop. Moves there first, so a single " \
             "call is usually all a test needs for one click."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      core::Point here = session->pointerState();
      int x = optIntArg(args, "x", here.x);
      int y = optIntArg(args, "y", here.y);
      int button = optIntArg(args, "button", 1);
      int clicks = optIntArg(args, "clicks", 1);
      int interval = optIntArg(args, "interval_ms", 120);

      core::Rect screen = session->fullScreen();
      if ((x < 0) || (y < 0) || (x >= screen.width()) ||
          (y >= screen.height()))
        fail("%d,%d is outside the %d x %d screen", x, y, screen.width(),
             screen.height());

      std::string error;
      if (!session->clickAt(x, y, button, clicks, interval, &error))
        fail("%s", error.c_str());

      logAction(session->id(), core::format("click %d at %d,%d", button, x, y));

      return contentResult({
        textContent(core::format("%s button %d at %d,%d",
                                 (clicks > 1) ? "Double clicked" : "Clicked",
                                 button, x, y)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .choice("button", "Which mouse button, 1 to 8.",
              { "1", "2", "3", "4", "5", "6", "7", "8" }, true)
      .choice("action", "press holds the button down, release lets it go.",
              { "press", "release" }, true)
      .num("x", "Move here first.")
      .num("y", "")
      .build("vnc_button",
             "Holds or releases a mouse button without clicking. Needed for " \
             "drag and drop, rubber band selection, or press and hold menus. " \
             "Always release what you press."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int button = intArg(args, "button");
      std::string action = optStrArg(args, "action", "press");
      core::Point here = session->pointerState();

      if (hasArg(args, "x") || hasArg(args, "y")) {
        std::string error;
        if (!session->movePointer(optIntArg(args, "x", here.x),
                                 optIntArg(args, "y", here.y), &error))
          fail("%s", error.c_str());
      }

      std::string error;
      bool ok;
      if (action == "press")
        ok = session->holdButton(button, true, &error);
      else if (action == "release")
        ok = session->holdButton(button, false, &error);
      else
        fail("action must be press or release, not \"%s\"", action.c_str());

      if (!ok)
        fail("%s", error.c_str());

      core::Point at = session->pointerState();
      logAction(session->id(),
                core::format("%s button %d at %d,%d", action.c_str(), button,
                             at.x, at.y));

      return contentResult({
        textContent(core::format("Button %d %s at %d,%d", button,
                                 action.c_str(), at.x, at.y)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("from_x", "Where the drag starts.", true)
      .num("from_y", "", true)
      .num("to_x", "Where the pointer ends up.", true)
      .num("to_y", "", true)
      .choice("button", "Which mouse button performs the drag.",
              { "1", "2", "3" })
      .num("steps", "How many moves to break the path into. More steps look " \
           "more natural to applications that track motion. Defaults to 25.")
      .num("step_ms", "Milliseconds to pause between the steps. Defaults to 10.")
      .num("hold_ms", "Milliseconds to sit on the destination before letting " \
           "go, which some drop targets need. Defaults to 150.")
      .build("vnc_drag",
             "Drags from one point to another: press, move in steps, release. " \
             "Use this for drag and drop, sliders and resize handles."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int fromX = intArg(args, "from_x");
      int fromY = intArg(args, "from_y");
      int toX = intArg(args, "to_x");
      int toY = intArg(args, "to_y");
      int button = optIntArg(args, "button", 1);
      int steps = optIntArg(args, "steps", 25);
      int stepMs = optIntArg(args, "step_ms", 10);
      int holdMs = optIntArg(args, "hold_ms", 150);

      if (steps < 1)
        steps = 1;
      if (steps > 200)
        steps = 200;

      std::string error;

      if (!session->movePointer(fromX, fromY, &error))
        fail("%s", error.c_str());
      if (!session->holdButton(button, true, &error))
        fail("%s", error.c_str());

      // The path is walked in equal steps because plenty of applications only
      // start a drag after they have seen several motion events.
      for (int i = 1; i <= steps; i++) {
        double t = (double)i / steps;
        int x = fromX + (int)lround((toX - fromX) * t);
        int y = fromY + (int)lround((toY - fromY) * t);

        if (!session->movePointer(x, y, &error)) {
          session->holdButton(button, false, &error);
          fail("%s", error.c_str());
        }

        usleep((useconds_t)std::max(0, stepMs) * 1000);
      }

      usleep((useconds_t)std::max(0, holdMs) * 1000);

      if (!session->holdButton(button, false, &error))
        fail("%s", error.c_str());

      logAction(session->id(),
                core::format("dragged button %d from %d,%d to %d,%d", button,
                             fromX, fromY, toX, toY));

      return contentResult({
        textContent(core::format("Dragged from %d,%d to %d,%d with button %d",
                                 fromX, fromY, toX, toY, button)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .choice("direction", "Which way to scroll.",
              { "up", "down", "left", "right" }, true)
      .num("amount", "How many wheel notches, 1 to 50. Defaults to 3.")
      .num("x", "Move the pointer here first, since scrolling applies to " \
           "whatever is underneath the pointer.")
      .num("y", "")
      .build("vnc_scroll",
             "Scrolls with the mouse wheel. Move the pointer over the area you " \
             "want to scroll first, or pass x and y here."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string direction = optStrArg(args, "direction", "down");
      int amount = optIntArg(args, "amount", 3);

      if (hasArg(args, "x") || hasArg(args, "y")) {
        core::Point here = session->pointerState();
        std::string error;
        if (!session->movePointer(optIntArg(args, "x", here.x),
                                 optIntArg(args, "y", here.y), &error))
          fail("%s", error.c_str());
      }

      int dx = 0, dy = 0;
      if (direction == "up") dy = -amount;
      else if (direction == "down") dy = amount;
      else if (direction == "left") dx = -amount;
      else if (direction == "right") dx = amount;
      else fail("direction must be up, down, left or right, not \"%s\"",
                direction.c_str());

      std::string error;
      if (!session->scroll(dx, dy, &error))
        fail("%s", error.c_str());

      logAction(session->id(), core::format("scrolled %s %d",
                                            direction.c_str(), amount));

      return contentResult({
        textContent(core::format("Scrolled %s by %d notch(es)",
                                 direction.c_str(), std::min(amount, 50))) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .build("vnc_release",
             "Lets go of every key and mouse button this session is holding. " \
             "Call it when a test fails part way through, so that the next one " \
             "does not start with a modifier stuck down."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string error;
      if (!session->releaseAll(&error))
        fail("%s", error.c_str());

      logAction(session->id(), "Released all keys and buttons");

      return contentResult({ textContent("Released all held keys and buttons") });
    });
}

/* ------------------------------------------------------------------ *
 * Typing                                                             *
 * ------------------------------------------------------------------ */

void registerKeyboardTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("text", "The text to type. Newlines become Return and tabs become " \
           "Tab. Characters outside Latin-1 are sent as Unicode keysyms, which " \
           "modern servers render.", true)
      .num("interval_ms", "Milliseconds between characters. Defaults to 15; " \
           "raise it if characters go missing on a slow connection.")
      .build("vnc_type",
             "Types a string on the remote machine. Click the field you want " \
             "the text in first, since typing goes to whatever has focus."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string text = strArg(args, "text");
      int interval = optIntArg(args, "interval_ms", 15);

      std::vector<KeysymPress> presses;
      std::string error;

      if (!textToKeysyms(text, &presses, &error))
        fail("%s", error.c_str());

      if (presses.empty())
        fail("The text contained nothing that can be typed");

      size_t typed = 0;

      for (size_t i = 0; i < presses.size(); i++) {
        if (!session->isActive())
          fail("The connection dropped after %d of %d characters",
               (int)typed, (int)presses.size());

        if (!session->tapKey(presses[i].keysym, presses[i].shift, &error))
          fail("Could not type \"%s\": %s", keysymToString(presses[i].keysym).c_str(),
               error.c_str());

        typed++;

        if ((i + 1 < presses.size()) && (interval > 0))
          usleep((useconds_t)interval * 1000);
      }

      logAction(session->id(),
                core::format("typed %d character(s): %s", (int)typed,
                             text.size() > 60 ? (text.substr(0, 60) + "...").c_str()
                                              : text.c_str()));

      return contentResult({
        textContent(core::format("Typed %d character(s)", (int)typed)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("keys", "One or more key combinations separated by spaces. Use plus " \
           "for chords: \"ctrl+alt+t\", \"Return\", \"f5\", \"ctrl+a ctrl+c " \
           "delete\" types three chords in order. Names are case insensitive " \
           "and include ctrl, shift, alt, super, return, escape, tab, " \
           "backspace, delete, insert, home, end, pgup, pgdn, up, down, left, " \
           "right, f1 to f24, and kp_ names for the keypad.", true)
      .num("repeat", "How many times to play the whole sequence. Defaults to 1.")
      .num("interval_ms", "Milliseconds between the chords of a sequence, and " \
           "between repeats. Defaults to 25.")
      .build("vnc_key",
             "Presses key combinations such as ctrl+s or alt+f4. For literal " \
             "text use vnc_type instead."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string keys = strArg(args, "keys");
      int repeat = optIntArg(args, "repeat", 1);
      int interval = optIntArg(args, "interval_ms", 25);

      std::vector<std::string> chords = splitKeySequence(keys);
      if (chords.empty())
        fail("\"%s\" did not contain any keys", keys.c_str());

      // Validate the whole sequence up front so that a typo in the third chord
      // does not leave the machine half way through the first two.
      std::vector<std::pair<std::vector<uint32_t>, uint32_t> > parsed;

      for (size_t i = 0; i < chords.size(); i++) {
        std::vector<uint32_t> modifiers;
        uint32_t key = 0;
        std::string error;

        if (!parseChord(chords[i], &modifiers, &key, &error))
          fail("%s", error.c_str());

        parsed.push_back(std::make_pair(modifiers, key));
      }

      std::string error;

      for (int r = 0; r < std::max(1, repeat); r++) {
        for (size_t i = 0; i < parsed.size(); i++) {
          if (!session->isActive())
            fail("The connection dropped part way through the key sequence");

          const std::vector<uint32_t>& modifiers = parsed[i].first;
          uint32_t key = parsed[i].second;

          for (size_t m = 0; m < modifiers.size(); m++) {
            if (!session->pressKey(modifiers[m], &error))
              fail("%s", error.c_str());
          }

          bool ok = session->pressKey(key, &error);
          usleep(15 * 1000);
          if (ok)
            ok = session->releaseKey(key, &error);

          // Release modifiers in the opposite order they went down.
          for (size_t m = modifiers.size(); m > 0; m--)
            session->releaseKey(modifiers[m - 1], &error);

          if (!ok)
            fail("%s", error.c_str());

          logAction(session->id(), core::format("key %s", chords[i].c_str()));

          if ((interval > 0) && ((i + 1 < parsed.size()) ||
                                 (r + 1 < std::max(1, repeat))))
            usleep((useconds_t)interval * 1000);
        }
      }

      return contentResult({
        textContent(core::format("Pressed %s", keys.c_str())) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("key", "A single key name, for example \"shift\" or \"control\".",
           true)
      .build("vnc_key_down",
             "Holds one key down without releasing it. Mostly for modifiers " \
             "that need to stay down across several other actions. Always " \
             "pair this with vnc_key_up or vnc_release."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string name = strArg(args, "key");

      uint32_t keysym;
      if (!keyNameToKeysym(name, &keysym))
        fail("\"%s\" is not a key name I know. Try vnc_key for combinations.",
             name.c_str());

      std::string error;
      if (!session->pressKey(keysym, &error))
        fail("%s", error.c_str());

      logAction(session->id(), core::format("held %s down", name.c_str()));

      return contentResult({
        textContent(core::format("%s is now held down", name.c_str())) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("key", "The key to release.", true)
      .build("vnc_key_up",
             "Releases a key that vnc_key_down held."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string name = strArg(args, "key");

      uint32_t keysym;
      if (!keyNameToKeysym(name, &keysym))
        fail("\"%s\" is not a key name I know", name.c_str());

      std::string error;
      if (!session->releaseKey(keysym, &error))
        fail("%s", error.c_str());

      logAction(session->id(), core::format("released %s", name.c_str()));

      return contentResult({ textContent(core::format("%s released",
                                                     name.c_str())) });
    });
}

/* ------------------------------------------------------------------ *
 * Clipboard                                                          *
 * ------------------------------------------------------------------ */

void registerClipboardTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("timeout_ms", "How long to wait for the server to answer. Defaults " \
           "to 4000.")
      .build("vnc_clipboard_get",
             "Reads the remote desktop's clipboard. Far more reliable than " \
             "reading text off a screenshot, so prefer it whenever the remote " \
             "application has put something there."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int timeout = optIntArg(args, "timeout_ms", 4000);

      std::string text, error;
      if (!session->getClipboard(&text, timeout, &error))
        fail("%s", error.c_str());

      logAction(session->id(),
                core::format("read %d byte(s) from the clipboard",
                             (int)text.size()));

      // The text itself is what the agent asked for, so it leads; the length is
      // only useful as a guard against an empty clipboard.
      return contentResult({
        textContent(core::format("Remote clipboard, %d byte(s):\\n%s",
                                 (int)text.size(), text.c_str())) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("text", "Text to put on the remote clipboard.", true)
      .num("timeout_ms", "How long to wait for the server to pick it up. " \
           "Defaults to 4000.")
      .build("vnc_clipboard_set",
             "Puts text on the remote desktop's clipboard, which is the " \
             "quickest way to get a long string into a field: set it here and " \
             "then send ctrl+v."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string text = strArg(args, "text");
      int timeout = optIntArg(args, "timeout_ms", 4000);

      std::string error;
      if (!session->setClipboard(text, timeout, &error))
        fail("%s", error.c_str());

      logAction(session->id(),
                core::format("placed %d byte(s) on the clipboard",
                             (int)text.size()));

      return contentResult({
        textContent(core::format("Clipboard set to %d byte(s). Send ctrl+v to "
                                 "paste it.", (int)text.size())) });
    });
}

/* ------------------------------------------------------------------ *
 * Waiting, which is what makes tests reliable                        *
 * ------------------------------------------------------------------ */

void registerWaitTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      .num("ms", "How long to wait, in milliseconds. Capped at 60000.", true)
      .build("vnc_sleep",
             "Waits for a fixed time. Prefer vnc_wait_for_stable, which goes " \
             "as soon as the screen has settled, but some applications need a " \
             "plain pause."),

    [](const json& args, const std::string&) -> json {
      int ms = optIntArg(args, "ms", 1000);

      if (ms < 0)
        fail("ms must not be negative");
      if (ms > 60000)
        ms = 60000;

      usleep((useconds_t)ms * 1000);

      return contentResult({ textContent(core::format("Waited %d ms", ms)) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("idle_ms", "How long the screen must look unchanged before the wait " \
           "is over. Defaults to 700.")
      .num("changed_percent", "How much of the screen may differ between two " \
           "samples and still count as unchanged, as a percentage. Defaults to " \
           "0.05, which waves through a blinking text cursor or a clock in the " \
           "corner. Set 0 to require an exact match, or raise it for a desktop " \
           "with busy background animation.")
      .num("tolerance", "How far a colour channel may differ and still count as " \
           "the same, 0 to 255. Defaults to 6, which absorbs the small " \
           "variations a lossy encoding produces on an otherwise still screen.")
      .num("timeout_ms", "Give up after this many milliseconds. Defaults to " \
           "15000.")
      .build("vnc_wait_for_stable",
             "Waits until the remote screen stops changing, by comparing frames " \
             "rather than trusting the server to go quiet. Use this after an " \
             "action and before a screenshot or an assertion, instead of " \
             "guessing how long the machine will take. It reports what it saw if " \
             "the screen never settles, which is usually a desktop that animates " \
             "for a reason unimportant to the test."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int idle = optIntArg(args, "idle_ms", 700);
      double percent = optDoubleArg(args, "changed_percent", 0.05);
      int tolerance = optIntArg(args, "tolerance", 6);
      int timeout = optIntArg(args, "timeout_ms", 15000);

      std::string detail;
      if (!session->waitForStable(idle, timeout, tolerance, percent, &detail)) {
        fail("The screen was still changing after %d ms (%s). If something on " \
             "the desktop animates for ever, raise changed_percent or idle_ms, " \
             "or take the screenshot anyway and read it.",
             timeout, detail.c_str());
      }

      return contentResult({
        textContent(core::format("Screen has looked unchanged for %d ms "
                                 "(%llu changes seen so far)", idle,
                                 (unsigned long long)session->changeCount())) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .num("timeout_ms", "How long to watch for a change. Defaults to 10000.")
      .build("vnc_wait_for_change",
             "Waits for the remote screen to deliver new pixels, optionally " \
               "restricted to a region. Pass x/y/width/height to watch one part " \
               "of the screen, such as a progress bar or an animated icon, and " \
               "ignore activity elsewhere. Note that some servers resend pixels " \
               "that have not changed; use vnc_wait_for_stable when the question " \
               "is whether the picture settled."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      int timeout = optIntArg(args, "timeout_ms", 10000);
      core::Rect region = regionArg(args, session);
      core::Rect screen = session->fullScreen();

      core::Rect changed;
      std::string error;

      if (!session->waitForChange(region, timeout, &changed, &error)) {
        if (error.empty())
          fail("Nothing changed in %s within %d ms",
               describeRegion(region, screen).c_str(), timeout);
        fail("%s", error.c_str());
      }

      std::string text;
      if (changed.is_empty())
        text = "Something on the screen changed";
      else
        text = core::format("Screen changed in %d x %d at %d,%d",
                            changed.width(), changed.height(),
                            changed.tl.x, changed.tl.y);

      logAction(session->id(), text);

      return contentResult({ textContent(text) });
    });
}

/* ------------------------------------------------------------------ *
 * Looking for something specific                                     *
 * ------------------------------------------------------------------ */

// Resolves the template to search for: a PNG or JPEG file on the machine
// running the MCP server, base64 image data, or a rectangle of the current
// screen.
Image templateFromArgs(const json& args, const SessionRef& session,
                       std::string* source)
{
  if (hasArg(args, "image_file")) {
    std::string path = strArg(args, "image_file");

    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in)
      fail("Could not read the template file \"%s\"", path.c_str());

    std::string data((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

    Image image;
    std::string error;
    if (!decodeImage(data, &image, &error))
      fail("\"%s\": %s", path.c_str(), error.c_str());

    if (source)
      *source = core::format("file %s", path.c_str());

    return image;
  }

  if (hasArg(args, "image_data")) {
    std::string encoded = strArg(args, "image_data");

    std::string data;
    try {
      data = base64::decode(encoded);
    } catch (std::exception& e) {
      fail("image_data is not valid base64: %s", e.what());
    }

    Image image;
    std::string error;
    if (!decodeImage(data, &image, &error))
      fail("image_data could not be decoded: %s", error.c_str());

    if (source)
      *source = "inline image data";

    return image;
  }

  if (hasArg(args, "snapshot")) {
    std::string id = strArg(args, "snapshot");

    const SessionManager::SavedImage* saved =
      SessionManager::get().findSaved(id);
    if (saved == nullptr)
      fail("There is no snapshot named \"%s\"", id.c_str());

    if (source)
      *source = core::format("snapshot %s", id.c_str());

    return saved->image;
  }

  if (hasArg(args, "x") || hasArg(args, "y") ||
      hasArg(args, "width") || hasArg(args, "height")) {
    core::Rect region = regionArg(args, session);

    if (source)
      *source = core::format("region %s", describeRegion(region, session->fullScreen()).c_str());

    return session->grab(region, false);
  }

  fail("Tell me what to look for: give me image_file, image_data, snapshot, " \
       "or an x/y/width/height region of the current screen to use as the " \
       "template");
}

std::string describeMatches(const std::vector<Match>& matches,
                            const Image& needle, const core::Rect& region)
{
  if (matches.empty())
    return "No match found";

  std::string out = core::format("%d match(es) for the %d x %d template",
                                 (int)matches.size(), needle.width,
                                 needle.height);

  size_t shown = std::min(matches.size(), (size_t)10);

  for (size_t i = 0; i < shown; i++) {
    int cx = region.tl.x + matches[i].x + needle.width / 2;
    int cy = region.tl.y + matches[i].y + needle.height / 2;

    out += core::format("\n%d. centre %d,%d (top left %d,%d), %.1f%% match",
                        (int)(i + 1), cx, cy,
                        region.tl.x + matches[i].x,
                        region.tl.y + matches[i].y,
                        matches[i].score * 100.0);
  }

  if (matches.size() > shown)
    out += core::format("\n... and %d more", (int)(matches.size() - shown));

  return out;
}

void registerVisionTools(mcp::server& server)
{
  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("image_file", "Path to a PNG or JPEG template on the machine " \
           "running the MCP server. The usual choice for a saved test asset.")
      .str("image_data", "Template as base64 encoded PNG or JPEG.")
      .str("snapshot", "Use a snapshot stored earlier by vnc_snapshot.")
      .num("x", "Or capture this region of the current screen and search for " \
           "that. Handy for finding where a widget moved to.")
      .num("y", "")
      .num("width", "")
      .num("height", "")
      .num("tolerance", "How far a colour channel may differ and still match, " \
           "0 to 255. Defaults to 8.")
      .num("threshold", "Fraction of the template that must match, 0 to 1. " \
           "Defaults to 0.95.")
      .num("max_results", "Stop after this many matches. Defaults to 20.")
      .build("vnc_find_image",
             "Finds a template image on the remote screen and returns the " \
             "centre of every match in screen coordinates, ready to hand to " \
             "vnc_click. This is the reliable way to locate a widget you have " \
             "seen before without asking a vision model to guess pixels."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string source;
      Image needle = templateFromArgs(args, session, &source);

      if (needle.empty())
        fail("The template was empty");

      core::Rect screen = session->fullScreen();
      if ((needle.width > screen.width()) || (needle.height > screen.height()))
        fail("The template is %d x %d, which is larger than the %d x %d screen",
             needle.width, needle.height, screen.width(), screen.height());

      int tolerance = optIntArg(args, "tolerance", 8);
      double threshold = optDoubleArg(args, "threshold", 0.95);
      int maxResults = optIntArg(args, "max_results", 20);

      if ((threshold <= 0.0) || (threshold > 1.0))
        fail("threshold must be between 0 and 1");

      Image haystack = session->grab(screen, false);

      std::vector<Match> matches = findTemplate(haystack, needle, tolerance,
                                               threshold, maxResults);

      logAction(session->id(),
                core::format("searched for %s: %d match(es)", source.c_str(),
                             (int)matches.size()));

      return contentResult({
        textContent(describeMatches(matches, needle, core::Rect(0, 0, 0, 0))) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("color", "Colour to look for, as #rrggbb.", true)
      .num("tolerance", "How far each channel may differ, 0 to 255. Defaults " \
           "to 20.")
      .build("vnc_find_color",
             "Counts the pixels of a given colour on the remote screen and " \
             "reports where they are. Good for status indicators and for " \
             "asserting that a control is in a particular state."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      uint8_t want[3];
      colorArg(args, "color", want);

      int tolerance = optIntArg(args, "tolerance", 20);
      core::Rect region = regionArg(args, session);
      core::Rect screen = session->fullScreen();

      Image image = session->grab(region, false);
      if (image.empty())
        fail("Nothing to search, the screen came back empty");

      long count = 0;
      int minX = image.width, minY = image.height, maxX = -1, maxY = -1;

      for (int y = 0; y < image.height; y++) {
        const uint8_t* p = image.at(0, y);

        for (int x = 0; x < image.width; x++) {
          if ((abs((int)p[0] - (int)want[0]) <= tolerance) &&
              (abs((int)p[1] - (int)want[1]) <= tolerance) &&
              (abs((int)p[2] - (int)want[2]) <= tolerance)) {
            count++;
            if (x < minX) minX = x;
            if (x > maxX) maxX = x;
            if (y < minY) minY = y;
            if (y > maxY) maxY = y;
          }
          p += 3;
        }
      }

      std::string text;

      if (count == 0) {
        text = core::format("No pixel within %d of #%02x%02x%02x anywhere in " \
                            "%s", tolerance, want[0], want[1], want[2],
                            describeRegion(region, screen).c_str());
      } else {
        text = core::format("%ld pixel(s) within %d of #%02x%02x%02x in %s; " \
                            "they span %d x %d at %d,%d, centred on %d,%d",
                            count, tolerance, want[0], want[1], want[2],
                            describeRegion(region, screen).c_str(),
                            maxX - minX + 1, maxY - minY + 1,
                            region.tl.x + minX, region.tl.y + minY,
                            region.tl.x + (minX + maxX) / 2,
                            region.tl.y + (minY + maxY) / 2);
      }

      return contentResult({ textContent(text) });
    });

  server.register_tool(
    Schema()
      SESSION_PARAM
      .str("image_file", "Template as a file on the machine running the MCP " \
           "server.")
      .str("image_data", "Template as base64 encoded PNG or JPEG.")
      .str("snapshot", "A snapshot stored earlier by vnc_snapshot.")
      .num("x", "Or use this region of the current screen as the template, " \
           "captured at the moment the call starts.")
      .num("y", "")
      .num("width", "")
      .num("height", "")
      .choice("present", "Wait for the template to appear, which is the " \
              "default, or to disappear.", { "appear", "disappear" })
      .num("tolerance", "Per channel colour tolerance, 0 to 255. Defaults to 8.")
      .num("threshold", "Fraction of the template that must match. Defaults " \
           "to 0.95.")
      .num("timeout_ms", "How long to keep looking. Defaults to 15000.")
      .num("poll_ms", "How often to look. Defaults to 300.")
      .build("vnc_wait_for_image",
             "Waits for an image to appear on, or disappear from, the remote " \
             "screen. The assertion to reach for when a test needs a specific " \
             "dialog, icon or spinner to show up."),

    [](const json& args, const std::string&) -> json {
      SessionRef session = liveSession(args);

      std::string source;
      Image needle = templateFromArgs(args, session, &source);

      if (needle.empty())
        fail("The template was empty");

      std::string present = optStrArg(args, "present", "appear");
      bool wantPresent;
      if (present == "appear")
        wantPresent = true;
      else if (present == "disappear")
        wantPresent = false;
      else
        fail("present must be appear or disappear, not \"%s\"", present.c_str());

      int tolerance = optIntArg(args, "tolerance", 8);
      double threshold = optDoubleArg(args, "threshold", 0.95);
      int timeout = optIntArg(args, "timeout_ms", 15000);
      int poll = optIntArg(args, "poll_ms", 300);

      if ((threshold <= 0.0) || (threshold > 1.0))
        fail("threshold must be between 0 and 1");
      if (poll < 50)
        poll = 50;

      core::Rect screen = session->fullScreen();
      std::vector<Match> matches;
      std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);

      while (true) {
        if (!session->isActive())
          fail("The connection dropped while waiting for the image");

        Image haystack = session->grab(screen, false);
        matches = findTemplate(haystack, needle, tolerance, threshold, 1);

        if (!matches.empty() == wantPresent)
          break;

        if (std::chrono::steady_clock::now() >= deadline) {
          if (wantPresent)
            fail("The %s template never appeared within %d ms",
                 source.c_str(), timeout);
          fail("The %s template was still on screen after %d ms",
               source.c_str(), timeout);
        }

        usleep((useconds_t)poll * 1000);
      }

      std::string text;
      if (wantPresent) {
        int cx = matches[0].x + needle.width / 2;
        int cy = matches[0].y + needle.height / 2;
        text = core::format("Found the %s template centred at %d,%d (%.1f%% " \
                            "match). Click there to use it.",
                            source.c_str(), cx, cy,
                            matches[0].score * 100.0);
      } else {
        text = core::format("The %s template has disappeared", source.c_str());
      }

      logAction(session->id(), text);

      return contentResult({ textContent(text) });
    });
}

}

void registerVncTools(mcp::server& server)
{
  registerSessionTools(server);
  registerScreenTools(server);
  registerPointerTools(server);
  registerKeyboardTools(server);
  registerClipboardTools(server);
  registerWaitTools(server);
  registerVisionTools(server);
}

}
