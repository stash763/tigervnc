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

#ifndef VNCMCP_SESSION_H
#define VNCMCP_SESSION_H

#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <core/Rect.h>

#include <rfb/CConnection.h>

#include "Image.h"

namespace network { class Socket; }

namespace vncmcp {

// A connection to one RFB server.
//
// Threading
// ---------
// The RFB state machine, the socket and the pixel buffer all belong to a
// single connection thread, which is what the rfb library expects: it has no
// internal locking, and its decoder workers write straight into our pixel
// buffer while processMsg() is running.
//
// The rules this class implements are:
//
//  - dataMutex_ guards the pixel buffer, everything reachable through the
//    rfb "server" parameters (size, name, cursor, pixel format), and the
//    update accounting. The connection thread holds it for the duration of
//    every processMsg() call.
//  - The CConnection callbacks below are therefore called with dataMutex_
//    already held and must not take it again.
//  - Anything that sends to the server runs on the connection thread, reached
//    through post()/postAndWait(), because the output stream is not
//    thread safe either.
//
// Callers that need to pace themselves, such as typing with a delay between
// characters or dragging in steps, sleep on their own thread and keep posting,
// so a slow interaction never stalls the connection thread.
class Session : public rfb::CConnection {
public:
  struct Config {
    Config() : port(5900), shared(true), compression(-1), quality(-1) {}

    std::string id;
    std::string label;
    std::string host;
    int port;
    std::string username;
    std::string password;

    // False asks the server to disconnect the other clients
    bool shared;

    // -1 leaves the server default alone
    int compression;
    int quality;
  };

  enum class State {
    Connecting,
    Connected,
    Disconnected,
    Failed
  };

  // A short lived highlight the monitor window draws over the most recent
  // interaction, so that a human can see what the agent just did.
  struct Marker {
    Marker() : valid(false), x(0), y(0), timeMs(0) {}
    bool valid;
    int x;
    int y;
    int64_t timeMs;
    std::string kind;
  };

  Session(const Config& config);
  ~Session() override;

  // Not copyable, and the tools must not slice it either
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  // Opens the TCP connection and waits for the RFB handshake to finish.
  bool connect(std::string* error, int timeoutMs = 20000);

  // Closes the connection and joins the connection thread. Idempotent.
  void disconnect();

  const std::string& id() const { return config_.id; }
  std::string label() const;
  std::string address() const;

  State state() const;
  // One of "connecting", "connected", "disconnected", "failed"
  std::string stateString() const;
  bool isActive() const { return state() == State::Connected; }
  std::string lastError() const;

  // Screen description. Meaningful once connected.
  int screenWidth() const;
  int screenHeight() const;
  std::string screenName() const;
  // Whether the RFB transport itself is encrypted.
  bool transportIsSecure() const;

  core::Rect fullScreen() const;
  core::Rect clamp(const core::Rect& region) const;

  // Copies out a region of the framebuffer as 24 bit RGB, optionally with the
  // remote cursor composited on top. Returns an empty image when there is
  // nothing to read.
  Image grab(const core::Rect& region, bool withCursor = false);

  // Reads the colour of a single pixel. False if out of bounds.
  bool readPixel(int x, int y, uint8_t rgb[3]);

  // Frame update accounting.
  //
  // |updateCount| is every update the server has sent, which is how a viewer
  // knows the connection is alive. |changeCount| only counts the updates that
  // carried pixels: servers that poll the framebuffer, VirtualBox among them,
  // keep sending updates that turn out to contain nothing, and a wait built on
  // the message count would then never finish.
  uint64_t updateCount() const;
  uint64_t changeCount() const;

  // Milliseconds since the last update that actually changed something, or -1
  // if there has not been one yet.
  int64_t msSinceChange() const;

  // Bounding box of what the most recent update touched.
  core::Rect lastDirtyRect() const;

  // Where we think our virtual pointer is, and which buttons are held.
  core::Point pointerState() const;
  uint16_t buttonState() const;
  // Where the server says its pointer is.
  core::Point serverCursorPos() const;

  Marker marker() const;
  void noteAction(const std::string& kind, int x, int y);

  /* ---- Input. All of these are safe to call from any thread. ---- */

  // Moves the pointer, clamped to the framebuffer so that a coordinate from
  // an out of date screenshot cannot point somewhere the server will not go.
  bool movePointer(int x, int y, std::string* error);

  // Presses or releases one of the eight protocol buttons (1 based).
  bool holdButton(int button, bool down, std::string* error);

  // Move, then press and release, repeated for multi click.
  bool clickAt(int x, int y, int button, int clicks, int intervalMs,
               std::string* error);

  // Wheel buttons. dx/dy are notches; negative is up and left.
  bool scroll(int dx, int dy, std::string* error);

  bool pressKey(uint32_t keysym, std::string* error);
  bool releaseKey(uint32_t keysym, std::string* error);
  // Press and release, optionally wrapped in a Shift press for characters
  // that only exist as the shifted form of a key.
  bool tapKey(uint32_t keysym, bool shift, std::string* error);

  // Lets go of everything we might be holding. Called when a test is
  // abandoned so that the remote machine is left usable.
  bool releaseAll(std::string* error);

  // Runs a closure on the connection thread and waits for it to have run.
  // Returns false if the connection is gone or the thread is stuck.
  bool postAndWait(const std::function<void()>& fn, int timeoutMs = 5000);

  // Queued, but the caller does not wait.
  void post(const std::function<void()>& fn);

  /* ---- Clipboard ---- */

  // Asks the server for its clipboard text. Times out fairly often in
  // practice: several servers only answer once a local application has asked
  // for the selection.
  bool getClipboard(std::string* text, int timeoutMs, std::string* error);

  // Offers text to the server, which picks it up when its clipboard manager
  // comes asking.
  bool setClipboard(const std::string& text, int timeoutMs, std::string* error);

  // Whatever the server sent unsolicited most recently.
  std::string serverClipboardText() const;

  /* ---- Waiting ---- */

  // Waits until the screen has stopped changing, deciding that by comparing
  // frames rather than by counting messages: plenty of servers poll the
  // framebuffer and keep sending updates that contain nothing, and a wait built
  // on the message count would then never finish.
  //
  // |idleMs| is how long the picture has to hold still. |tolerance| is how far
  // a colour channel may differ and still count as the same.
  // |maxChangedFraction| is the proportion of the screen that may differ
  // between two samples before that counts as a change, so that a blinking text
  // cursor or a clock in the corner does not hold the wait open for ever.
  // Zero demands an exact match.
  bool waitForStable(int idleMs, int timeoutMs, int tolerance,
                     double maxChangedFraction, std::string* error);

  // Waits for the next update that actually delivers pixels, optionally
  // restricted to a region. Returns the part of the region that changed. An
  // empty region means "anywhere".
  bool waitForChange(const core::Rect& region, int timeoutMs,
                     core::Rect* changed, std::string* error);

  /* ---- rfb::CConnection overrides, all called on the connection thread
         with dataMutex_ already held ---- */

  void initDone() override;
  void bell() override;

  void framebufferUpdateStart() override;
  void framebufferUpdateEnd() override;
  bool dataRect(const core::Rect& r, int encoding) override;

  void setDesktopSize(int w, int h) override;
  void setExtendedDesktopSize(unsigned reason, unsigned result,
                              int w, int h,
                              const rfb::ScreenSet& layout) override;
  void setName(const char* name) override;
  void setCursor(int width, int height, const core::Point& hotspot,
                 const uint8_t* data) override;
  void setCursorPos(const core::Point& pos) override;

  void serverCutText(const char* str) override;

  /* ---- rfb::CConnection callbacks that are not on the hot path ---- */

  void getUserPasswd(std::string* user, std::string* password) override;
  bool verifyCertificate(unsigned int status, const uint8_t* certificate,
                         size_t length) override;
  bool verifyHostKey(const uint8_t* key, size_t length,
                     const char* fingerprint) override;

  void handleClipboardAnnounce(bool available) override;
  void handleClipboardRequest() override;
  void handleClipboardData(const char* data) override;

protected:
  void resizeFramebuffer() override;

private:
  void run();
  void fail(const std::string& message);
  void setState(State state);
  void wake();
  void drainWakePipe();
  // Sends the currently tracked pointer position and button mask. Must be
  // called on the connection thread.
  void sendPointerState();
  void compositeCursor(Image& image, const core::Point& origin) const;

  Config config_;

  network::Socket* sock;
  std::thread thread;
  std::atomic<bool> quit;
  std::atomic<bool> started;

  // Self pipe that wakes poll() in the connection thread
  int wakeFds[2];

  mutable std::mutex stateMutex_;
  std::condition_variable stateCv_;
  State state_;
  std::string lastError_;

  // Guards the pixel buffer, the rfb server parameters and update accounting
  mutable std::mutex dataMutex_;

  struct Sync;

  std::mutex queueMutex_;
  std::deque<std::function<void()> > queue;
  // Live postAndWait() waits, so that disconnect() can release them
  std::vector<std::shared_ptr<Sync> > pending;

  mutable std::mutex inputMutex_;
  int ptrX;
  int ptrY;
  uint16_t buttons;
  std::set<uint32_t> heldKeys;
  Marker marker_;

  // Cursor shape, converted to RGB plus one alpha byte per pixel
  Image cursor_;
  std::vector<uint8_t> cursorAlpha_;
  core::Point cursorHotspot_;
  bool haveCursor_;
  core::Point serverCursor_;

  uint64_t updates_;
  uint64_t changes_;
  int64_t lastChangeMs_;
  core::Rect dirty_;
  core::Rect changedRegion_;

  std::mutex waitMutex_;
  std::condition_variable updateCv_;

  mutable std::mutex clipboardMutex_;
  std::condition_variable clipboardCv_;
  std::string clipboardText_;
  std::string clipboardOffer_;
  bool clipboardGotData_;
  bool clipboardSentOffer_;
};

typedef std::shared_ptr<Session> SessionRef;

}

#endif
