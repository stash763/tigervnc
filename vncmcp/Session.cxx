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
#include <cerrno>
#include <cstring>
#include <stdexcept>

#include <poll.h>
#include <sys/time.h>
#include <unistd.h>

#include <core/Exception.h>
#include <core/string.h>
#include <core/time.h>

#include <network/Socket.h>
#include <network/TcpSocket.h>

#include <rdr/FdInStream.h>
#include <rdr/FdOutStream.h>
#include <rdr/InStream.h>
#include <rdr/OutStream.h>

#include <rfb/Exception.h>
#include <rfb/PixelBuffer.h>
#include <rfb/ScreenSet.h>
#include <rfb/SecurityClient.h>

#include "ActivityLog.h"
#include "Keysyms.h"
#include "Session.h"

using namespace vncmcp;

// What snapshots are converted to. The shift values put red in the first byte,
// which keeps the conversion away from host endianness, and 32 bits hits the
// accelerated paths in rfb's pixel format code. The padding byte is dropped
// straight afterwards.
static const rfb::PixelFormat pfRGBX(32, 24, false, true,
                                     255, 255, 255, 0, 8, 16);

// How long the connection thread blocks in poll() while idle. Short enough
// that disconnect() is immediate, long enough to be irrelevant.
static const int kPollTimeoutMs = 200;

namespace {

// Turns a 32 bits per pixel buffer into tightly packed RGB.
void compactRGBX(const uint8_t* src, uint8_t* dst, int pixels)
{
  for (int i = 0; i < pixels; i++) {
    dst[0] = src[0];
    dst[1] = src[1];
    dst[2] = src[2];
    src += 4;
    dst += 3;
  }
}

// Pauses the calling thread. Input pacing deliberately happens on the caller's
// thread rather than on the connection thread, which must never block.
void sleepMs(int ms)
{
  if (ms <= 0)
    return;

  struct timespec ts;
  ts.tv_sec = ms / 1000;
  ts.tv_nsec = (long)(ms % 1000) * 1000000L;

  while (nanosleep(&ts, &ts) != 0) {
    if (errno != EINTR)
      break;
  }
}

}

struct Session::Sync {
  Sync() : done(false) {}
  std::mutex m;
  std::condition_variable cv;
  bool done;
  std::exception_ptr error;
};

Session::Session(const Config& config)
  : config_(config),
    sock(nullptr),
    quit(false),
    started(false),
    state_(State::Connecting),
    ptrX(0),
    ptrY(0),
    buttons(0),
    haveCursor_(false),
    updates_(0),
    changes_(0),
    lastChangeMs_(0),
    clipboardGotData_(false),
    clipboardSentOffer_(false)
{
  wakeFds[0] = wakeFds[1] = -1;

  setShared(config_.shared);

  // Take the cursor as a separate encoding rather than letting the server burn
  // it into the framebuffer. Pointer moves then stay out of the update stream,
  // which is what makes waiting for the screen to go quiet usable, and we can
  // still composite the cursor when a screenshot asks for it.
  supportsLocalCursor = true;
  supportsCursorPosition = true;
  supportsDesktopResize = true;
  supportsLEDState = false;
  supportsAudio = false;

  if (config_.compression >= 0)
    setCompressLevel(config_.compression);
  if (config_.quality >= 0)
    setQualityLevel(config_.quality);
}

Session::~Session()
{
  disconnect();

  delete sock;
  sock = nullptr;

  if (wakeFds[0] != -1) {
    ::close(wakeFds[0]);
    ::close(wakeFds[1]);
    wakeFds[0] = wakeFds[1] = -1;
  }
}

std::string Session::label() const
{
  if (!config_.label.empty())
    return config_.label;
  return address();
}

std::string Session::address() const
{
  return core::format("%s:%d", config_.host.c_str(), config_.port);
}

Session::State Session::state() const
{
  std::lock_guard<std::mutex> lock(stateMutex_);
  return state_;
}

std::string Session::stateString() const
{
  switch (state()) {
  case State::Connecting: return "connecting";
  case State::Connected: return "connected";
  case State::Disconnected: return "disconnected";
  case State::Failed: return "failed";
  }

  return "unknown";
}

std::string Session::lastError() const
{
  std::lock_guard<std::mutex> lock(stateMutex_);
  return lastError_;
}

void Session::setState(State state)
{
  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    state_ = state;
  }
  stateCv_.notify_all();
}

void Session::fail(const std::string& message)
{
  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!message.empty() && lastError_.empty())
      lastError_ = message;
    state_ = message.empty() ? State::Disconnected : State::Failed;
  }

  stateCv_.notify_all();
  updateCv_.notify_all();
}

bool Session::connect(std::string* error, int timeoutMs)
{
  if (started) {
    if (error)
      *error = core::format("Session %s already has a connection", config_.id.c_str());
    return false;
  }

  if (pipe(wakeFds) != 0) {
    if (error)
      *error = core::format("Could not create wakeup pipe: %s",
                            strerror(errno));
    return false;
  }

  try {
    sock = new network::TcpSocket(config_.host.c_str(), config_.port);
  } catch (std::exception& e) {
    if (error)
      *error = core::format("Could not connect to %s: %s", address().c_str(), e.what());
    ::close(wakeFds[0]);
    ::close(wakeFds[1]);
    wakeFds[0] = wakeFds[1] = -1;
    setState(State::Failed);
    return false;
  }

  logInfo(config_.id, core::format("Connecting to %s", address().c_str()));

  started = true;
  thread = std::thread(&Session::run, this);

  std::unique_lock<std::mutex> lock(stateMutex_);
  if (!stateCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                         [this] { return state_ != State::Connecting; })) {
    lock.unlock();
    if (error)
      *error = core::format("Timed out after %d ms waiting for the RFB "
                            "handshake with %s", timeoutMs, address().c_str());
    disconnect();
    return false;
  }

  if (state_ != State::Connected) {
    std::string err = lastError_;
    lock.unlock();
    if (error)
      *error = err.empty() ?
        core::format("The connection to %s did not come up", address().c_str()) : err;
    disconnect();
    return false;
  }

  return true;
}

void Session::disconnect()
{
  quit = true;
  wake();

  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    queue.clear();
    // Release anybody waiting for a closure that will now never run
    for (size_t i = 0; i < pending.size(); i++)
      pending[i]->cv.notify_all();
  }

  if (thread.joinable())
    thread.join();

  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (state_ == State::Connecting)
      state_ = State::Disconnected;
  }
  stateCv_.notify_all();
  clipboardCv_.notify_all();
  updateCv_.notify_all();
}

void Session::wake()
{
  if (wakeFds[1] == -1)
    return;

  const char byte = 'x';
  // The pipe can fill up if the connection thread is busy, which is harmless:
  // a wakeup that is already pending is all we need.
  ssize_t ignored = write(wakeFds[1], &byte, 1);
  (void)ignored;
}

void Session::drainWakePipe()
{
  if (wakeFds[0] == -1)
    return;

  char buf[128];
  while (true) {
    ssize_t len = read(wakeFds[0], buf, sizeof(buf));
    if (len < (ssize_t)sizeof(buf))
      break;
  }
}

void Session::post(const std::function<void()>& fn)
{
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (quit || !started)
      return;
    queue.push_back(fn);
  }
  wake();
}

bool Session::postAndWait(const std::function<void()>& fn, int timeoutMs)
{
  if (!started || quit)
    return false;

  std::shared_ptr<Sync> sync = std::make_shared<Sync>();

  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (quit || !started)
      return false;

    queue.push_back([fn, sync] {
      try {
        fn();
      } catch (...) {
        std::lock_guard<std::mutex> guard(sync->m);
        sync->error = std::current_exception();
      }
      {
        std::lock_guard<std::mutex> guard(sync->m);
        sync->done = true;
      }
      sync->cv.notify_all();
    });

    pending.push_back(sync);
  }

  wake();

  std::unique_lock<std::mutex> lock(sync->m);
  bool awake = sync->cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                 [this, sync] {
                                   return sync->done || quit.load();
                                 });

  {
    std::lock_guard<std::mutex> qlock(queueMutex_);
    pending.erase(std::remove(pending.begin(), pending.end(), sync),
                  pending.end());
  }

  if (!awake || !sync->done)
    return false;
  if (sync->error)
    std::rethrow_exception(sync->error);

  return true;
}

void Session::run()
{
  std::string failure;

  try {
    setServerName(address().c_str());
    setStreams(&sock->inStream(), &sock->outStream());
    initialiseProtocol();

    while (!quit) {
      struct pollfd fds[2];

      fds[0].fd = sock->getFd();
      fds[0].events = POLLIN;
      fds[0].revents = 0;

      fds[1].fd = wakeFds[0];
      fds[1].events = POLLIN;
      fds[1].revents = 0;

      int ret;
      do {
        ret = poll(fds, 2, kPollTimeoutMs);
      } while ((ret < 0) && (errno == EINTR));

      if (ret < 0)
        throw core::socket_error(core::format("poll on %s", address().c_str()), errno);

      if (quit)
        break;

      if (fds[1].revents & POLLIN)
        drainWakePipe();

      bool queued;

      {
        std::lock_guard<std::mutex> lock(queueMutex_);
        queued = !queue.empty();
      }

      // Whatever the tools queued goes out together, and before we read, so
      // that a click sent just before a screenshot really is answered by a
      // framebuffer update.
      if (queued) {
        sock->cork(true);
        while (true) {
          std::function<void()> fn;
          {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (queue.empty())
              break;
            fn = queue.front();
            queue.pop_front();
          }
          fn();
        }
        sock->outStream().flush();
        sock->cork(false);
      } else {
        // There may still be data left over from the previous round trip
        if (sock->outStream().hasBufferedData())
          sock->outStream().flush();
      }

      bool readable = (fds[0].revents & POLLIN) != 0;
      bool dead = (fds[0].revents & (POLLERR | POLLNVAL)) != 0;
      // POLLHUP only means the peer has stopped writing. There can still be
      // buffered data, so treat it as fatal only once the reads come up dry.
      bool hup = (fds[0].revents & POLLHUP) != 0;

      if (readable || hup) {
        bool again = true;
        while (again && !quit) {
          std::lock_guard<std::mutex> lock(dataMutex_);
          again = processMsg();
        }
      }

      if (dead || (hup && !readable))
        throw std::runtime_error("The connection to the server was closed");
    }
  } catch (rfb::auth_error& e) {
    failure = core::format("Authentication with %s failed: %s",
                           address().c_str(), e.what());
  } catch (rfb::auth_cancelled&) {
    failure = "Authentication was cancelled";
  } catch (rdr::end_of_stream& e) {
    if (state() == State::Connected) {
      failure = core::format("%s: %s", address().c_str(), e.what());
    } else {
      logDebug(config_.id, core::format("%s went away: %s",
                                        address().c_str(), e.what()));
    }
  } catch (std::exception& e) {
    failure = e.what();
  } catch (...) {
    failure = "Unspecified failure on the connection thread";
  }

  // Nobody can usefully answer anything that is queued now, so let the waiters
  // go before we start tearing things down.
  quit = true;
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    for (size_t i = 0; i < pending.size(); i++)
      pending[i]->cv.notify_all();
  }
  clipboardCv_.notify_all();
  stateCv_.notify_all();
  updateCv_.notify_all();

  {
    std::lock_guard<std::mutex> lock(dataMutex_);
    try {
      close();
    } catch (std::exception&) {
      // We are already on our way out
    }
  }

  fail(failure);
}

/////////////////////// CConnection callbacks ///////////////////////
//
// All of these run on the connection thread with dataMutex_ held, apart from
// the authentication and clipboard ones, which never touch the framebuffer.

void Session::initDone()
{
  // The viewer would ask for a pixel format of its own here. We keep the
  // server's native format and convert when a snapshot is taken instead, which
  // avoids having to reason about format changes racing with updates.
  setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(),
                                             server.width(),
                                             server.height()));

  {
    std::lock_guard<std::mutex> lock(stateMutex_);
    lastError_.clear();
  }

  logInfo(config_.id,
          core::format("Connected to \"%s\", %d x %d",
                       server.name(), server.width(), server.height()));

  setState(State::Connected);
}

void Session::getUserPasswd(std::string* user, std::string* password)
{
  if (user)
    *user = config_.username;
  if (password)
    *password = config_.password;
}

bool Session::verifyCertificate(unsigned int status,
                               const uint8_t*, size_t)
{
  // There is nobody to ask, so behave like a machine: accept only a
  // certificate that is actually valid.
  return (status == 0);
}

bool Session::verifyHostKey(const uint8_t*, size_t, const char* fingerprint)
{
  logInfo(config_.id,
          core::format("Accepting the server host key %s", fingerprint));
  return true;
}

void Session::bell()
{
  logInfo(config_.id, "The server rang the bell");
}

void Session::setName(const char* name)
{
  logInfo(config_.id, core::format("Desktop name is now \"%s\"", name));
}

void Session::setDesktopSize(int w, int h)
{
  rfb::CConnection::setDesktopSize(w, h);
  logInfo(config_.id, core::format("Screen is now %d x %d", w, h));
}

void Session::setExtendedDesktopSize(unsigned reason, unsigned result,
                                     int w, int h,
                                     const rfb::ScreenSet& layout)
{
  rfb::CConnection::setExtendedDesktopSize(reason, result, w, h, layout);
  logInfo(config_.id, core::format("Screen is now %d x %d", w, h));
}

void Session::resizeFramebuffer()
{
  setFramebuffer(new rfb::ManagedPixelBuffer(server.pf(),
                                             server.width(),
                                             server.height()));
  dirty_.setXYWH(0, 0, server.width(), server.height());
  changedRegion_ = dirty_;
  updates_++;
  changes_++;
  lastChangeMs_ = epochMs();
}

void Session::framebufferUpdateStart()
{
  rfb::CConnection::framebufferUpdateStart();
  dirty_.clear();
}

void Session::framebufferUpdateEnd()
{
  rfb::CConnection::framebufferUpdateEnd();

  updates_++;

  // Only an update that actually delivered pixels counts as the screen having
  // changed. Plenty of servers, VirtualBox among them, poll the framebuffer and
  // send an empty update when nothing moved, and waits built on the message
  // count would then never return.
  if (!dirty_.is_empty()) {
    changes_++;
    lastChangeMs_ = epochMs();
    changedRegion_ = changedRegion_.union_boundary(dirty_);
  }

  updateCv_.notify_all();
}

bool Session::dataRect(const core::Rect& r, int encoding)
{
  if (!rfb::CConnection::dataRect(r, encoding))
    return false;

  dirty_ = dirty_.union_boundary(r);

  return true;
}

void Session::setCursor(int width, int height, const core::Point& hotspot,
                        const uint8_t* data)
{
  rfb::CConnection::setCursor(width, height, hotspot, data);

  // rfb has already normalised all four cursor encodings down to RGBA
  if ((width <= 0) || (height <= 0)) {
    cursor_.reset(0, 0);
    cursorAlpha_.clear();
    haveCursor_ = false;
    return;
  }

  cursor_.reset(width, height);
  cursorAlpha_.resize((size_t)width * height);

  for (int i = 0, p = 0; i < width * height; i++, p += 4) {
    cursor_.pixels[i * 3 + 0] = data[p + 0];
    cursor_.pixels[i * 3 + 1] = data[p + 1];
    cursor_.pixels[i * 3 + 2] = data[p + 2];
    cursorAlpha_[i] = data[p + 3];
  }

  cursorHotspot_ = hotspot;
  haveCursor_ = true;
}

void Session::setCursorPos(const core::Point& pos)
{
  rfb::CConnection::setCursorPos(pos);
  serverCursor_ = pos;
}

void Session::serverCutText(const char* str)
{
  rfb::CConnection::serverCutText(str);

  std::lock_guard<std::mutex> lock(clipboardMutex_);
  clipboardText_ = str;
  clipboardGotData_ = true;
  clipboardCv_.notify_all();
}

void Session::handleClipboardAnnounce(bool available)
{
  std::lock_guard<std::mutex> lock(clipboardMutex_);
  logDebug(config_.id,
           core::format("Server clipboard %s",
                        available ? "is available" : "was cleared"));
  clipboardCv_.notify_all();
}

void Session::handleClipboardRequest()
{
  std::string offer;

  {
    std::lock_guard<std::mutex> lock(clipboardMutex_);
    offer = clipboardOffer_;
    clipboardSentOffer_ = true;
    clipboardCv_.notify_all();
  }

  if (!offer.empty())
    sendClipboardData(offer.c_str());
}

void Session::handleClipboardData(const char* data)
{
  std::lock_guard<std::mutex> lock(clipboardMutex_);
  clipboardText_ = data;
  clipboardGotData_ = true;
  clipboardCv_.notify_all();
}

/////////////////////// Screen state ///////////////////////

int Session::screenWidth() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return server.width();
}

int Session::screenHeight() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return server.height();
}

std::string Session::screenName() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return server.name();
}

bool Session::transportIsSecure() const
{
  return isSecure();
}

core::Rect Session::fullScreen() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return core::Rect(0, 0, server.width(), server.height());
}

core::Rect Session::clamp(const core::Rect& region) const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return region.intersect(core::Rect(0, 0, server.width(), server.height()));
}

void Session::compositeCursor(Image& image, const core::Point& origin) const
{
  if (!haveCursor_ || cursor_.empty() || cursorAlpha_.empty())
    return;

  core::Point base = serverCursor_.subtract(cursorHotspot_).subtract(origin);

  int x0 = std::max(0, base.x);
  int y0 = std::max(0, base.y);
  int x1 = std::min(image.width, base.x + cursor_.width);
  int y1 = std::min(image.height, base.y + cursor_.height);

  for (int y = y0; y < y1; y++) {
    const uint8_t* src = cursor_.at(x0 - base.x, y - base.y);
    const uint8_t* a = &cursorAlpha_[(size_t)(y - base.y) * cursor_.width +
                                     (size_t)(x0 - base.x)];
    uint8_t* dst = image.at(x0, y);

    for (int x = x0; x < x1; x++) {
      unsigned coverage = *a++;

      if (coverage != 0) {
        if (coverage >= 255) {
          dst[0] = src[0];
          dst[1] = src[1];
          dst[2] = src[2];
        } else {
          unsigned inv = 255 - coverage;
          dst[0] = (uint8_t)((src[0] * coverage + dst[0] * inv) / 255);
          dst[1] = (uint8_t)((src[1] * coverage + dst[1] * inv) / 255);
          dst[2] = (uint8_t)((src[2] * coverage + dst[2] * inv) / 255);
        }
      }

      src += 3;
      dst += 3;
    }
  }
}

Image Session::grab(const core::Rect& region, bool withCursor)
{
  std::lock_guard<std::mutex> lock(dataMutex_);

  rfb::ModifiablePixelBuffer* fb = getFramebuffer();
  if (fb == nullptr)
    return Image();

  core::Rect r = region.intersect(fb->getRect());
  if (r.is_empty())
    return Image();

  int stride;
  const uint8_t* buffer = fb->getBuffer(r, &stride);

  std::vector<uint8_t> wide((size_t)r.width() * r.height() * 4);
  pfRGBX.bufferFromBuffer(&wide[0], fb->getPF(), buffer,
                          r.width(), r.height(), r.width(), stride);

  Image image(r.width(), r.height());
  compactRGBX(&wide[0], &image.pixels[0], r.width() * r.height());

  if (withCursor)
    compositeCursor(image, r.tl);

  return image;
}

bool Session::readPixel(int x, int y, uint8_t rgb[3])
{
  Image one;

  {
    std::lock_guard<std::mutex> lock(dataMutex_);
    rfb::ModifiablePixelBuffer* fb = getFramebuffer();
    if (fb == nullptr)
      return false;
    if (!core::Rect(0, 0, fb->width(), fb->height()).contains(core::Point(x, y)))
      return false;
  }

  one = grab(core::Rect(x, y, x + 1, y + 1), false);
  if (one.empty())
    return false;

  rgb[0] = one.pixels[0];
  rgb[1] = one.pixels[1];
  rgb[2] = one.pixels[2];

  return true;
}

core::Point Session::serverCursorPos() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return serverCursor_;
}

uint64_t Session::updateCount() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return updates_;
}

uint64_t Session::changeCount() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return changes_;
}

int64_t Session::msSinceChange() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  if (lastChangeMs_ == 0)
    return -1;
  return epochMs() - lastChangeMs_;
}

core::Rect Session::lastDirtyRect() const
{
  std::lock_guard<std::mutex> lock(dataMutex_);
  return dirty_;
}

core::Point Session::pointerState() const
{
  std::lock_guard<std::mutex> lock(inputMutex_);
  return core::Point(ptrX, ptrY);
}

uint16_t Session::buttonState() const
{
  std::lock_guard<std::mutex> lock(inputMutex_);
  return buttons;
}

Session::Marker Session::marker() const
{
  std::lock_guard<std::mutex> lock(inputMutex_);
  return marker_;
}

void Session::noteAction(const std::string& kind, int x, int y)
{
  std::lock_guard<std::mutex> lock(inputMutex_);
  marker_.valid = true;
  marker_.kind = kind;
  marker_.x = x;
  marker_.y = y;
  marker_.timeMs = epochMs();
}

/////////////////////// Input ///////////////////////

void Session::sendPointerState()
{
  int x, y;
  uint16_t mask;

  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    x = ptrX;
    y = ptrY;
    mask = buttons;
  }

  sendPointerEvent(core::Point(x, y), mask);
}

bool Session::movePointer(int x, int y, std::string* error)
{
  if (!isActive()) {
    if (error)
      *error = core::format("%s is not connected", label().c_str());
    return false;
  }

  // Clamp so that a coordinate read off an out of date screenshot, or a screen
  // that has since been resized, cannot leave us pointing at nowhere.
  {
    std::lock_guard<std::mutex> lock(dataMutex_);
    x = std::max(0, std::min(x, server.width() - 1));
    y = std::max(0, std::min(y, server.height() - 1));
  }

  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    ptrX = x;
    ptrY = y;
  }

  try {
    if (!postAndWait([this] { sendPointerState(); })) {
      if (error)
        *error = "The connection dropped while moving the pointer";
      return false;
    }
  } catch (std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }

  noteAction("move", x, y);
  return true;
}

bool Session::holdButton(int button, bool down, std::string* error)
{
  if ((button < 1) || (button > 8)) {
    if (error)
      *error = core::format("Button must be between 1 and 8, not %d", button);
    return false;
  }

  if (!isActive()) {
    if (error)
      *error = core::format("%s is not connected", label().c_str());
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    uint16_t bit = (uint16_t)(1 << (button - 1));
    if (down)
      buttons |= bit;
    else
      buttons &= (uint16_t)~bit;
  }

  try {
    if (!postAndWait([this] { sendPointerState(); })) {
      if (error)
        *error = "The connection dropped while handling the button";
      return false;
    }
  } catch (std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }

  return true;
}

bool Session::clickAt(int x, int y, int button, int clicks, int intervalMs,
                      std::string* error)
{
  if (!movePointer(x, y, error))
    return false;

  if (clicks < 1)
    clicks = 1;

  for (int i = 0; i < clicks; i++) {
    if (!isActive()) {
      if (error)
        *error = "The connection dropped in the middle of the click";
      return false;
    }

    if (!holdButton(button, true, error))
      return false;
    if (!holdButton(button, false, error))
      return false;

    if (i + 1 < clicks)
      sleepMs(std::max(10, intervalMs));
  }

  noteAction("click", x, y);
  return true;
}

bool Session::scroll(int dx, int dy, std::string* error)
{
  // Buttons 4 and 5 are the vertical wheel and 6 and 7 the horizontal one.
  // Each notch is a press and a release.
  int steps = std::min(std::max(std::abs(dx), std::abs(dy)), 50);

  for (int i = 0; i < steps; i++) {
    if (!isActive()) {
      if (error)
        *error = "The connection dropped while scrolling";
      return false;
    }

    if (dy < 0) {
      if (!holdButton(4, true, error) || !holdButton(4, false, error))
        return false;
    } else if (dy > 0) {
      if (!holdButton(5, true, error) || !holdButton(5, false, error))
        return false;
    }

    if (dx < 0) {
      if (!holdButton(6, true, error) || !holdButton(6, false, error))
        return false;
    } else if (dx > 0) {
      if (!holdButton(7, true, error) || !holdButton(7, false, error))
        return false;
    }

    sleepMs(20);
  }

  core::Point p = pointerState();
  noteAction("scroll", p.x, p.y);
  return true;
}

bool Session::pressKey(uint32_t keysym, std::string* error)
{
  if (!isActive()) {
    if (error)
      *error = core::format("%s is not connected", label().c_str());
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    heldKeys.insert(keysym);
  }

  try {
    bool ok = postAndWait([this, keysym] {
      // rfb only uses the system key code to match a release to its press, so
      // the keysym itself makes a perfectly good identifier.
      sendKeyPress((int)keysym, 0, keysym);
    });
    if (!ok) {
      std::lock_guard<std::mutex> lock(inputMutex_);
      heldKeys.erase(keysym);
      if (error)
        *error = "The connection dropped while pressing the key";
      return false;
    }
  } catch (std::exception& e) {
    std::lock_guard<std::mutex> lock(inputMutex_);
    heldKeys.erase(keysym);
    if (error)
      *error = e.what();
    return false;
  }

  return true;
}

bool Session::releaseKey(uint32_t keysym, std::string* error)
{
  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    heldKeys.erase(keysym);
  }

  if (!isActive())
    return false;

  try {
    if (!postAndWait([this, keysym] { sendKeyRelease((int)keysym); })) {
      if (error)
        *error = "The connection dropped while releasing the key";
      return false;
    }
  } catch (std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }

  return true;
}

bool Session::tapKey(uint32_t keysym, bool shift, std::string* error)
{
  uint32_t modifier = keysymShift();

  if (shift && !pressKey(modifier, error))
    return false;

  bool ok = pressKey(keysym, error);
  if (ok) {
    sleepMs(15);
    ok = releaseKey(keysym, error);
  }

  if (shift)
    releaseKey(modifier, error);

  if (ok) {
    core::Point p = pointerState();
    noteAction("key", p.x, p.y);
  }

  return ok;
}

bool Session::releaseAll(std::string* error)
{
  std::set<uint32_t> keys;

  {
    std::lock_guard<std::mutex> lock(inputMutex_);
    keys = heldKeys;
    heldKeys.clear();
    buttons = 0;
  }

  if (!isActive())
    return true;

  try {
    bool ok = postAndWait([this, keys] {
      for (std::set<uint32_t>::const_iterator it = keys.begin();
           it != keys.end(); ++it)
        sendKeyRelease((int)*it);
      sendPointerState();
    });
    if (!ok) {
      if (error)
        *error = "The connection dropped while releasing keys";
      return false;
    }
  } catch (std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }

  return true;
}

/////////////////////// Clipboard ///////////////////////

bool Session::getClipboard(std::string* text, int timeoutMs,
                           std::string* error)
{
  std::unique_lock<std::mutex> lock(clipboardMutex_);

  if (!isActive()) {
    if (error)
      *error = core::format("%s is not connected", label().c_str());
    return false;
  }

  // Only clear the text once the request is on the wire: a server that answers
  // unsolicited rather than on request will have filled clipboardText_ earlier,
  // and that is still the best answer we are going to get. The lock taken at the
  // top of the function is still held here, so it is reset and then dropped.
  clipboardGotData_ = false;
  lock.unlock();

  // requestClipboard() uses the extended clipboard pseudo encoding when the
  // server has it and falls back to the classic ClientCutText otherwise.
  try {
    if (!postAndWait([this] { requestClipboard(); })) {
      if (error)
        *error = "The connection dropped while requesting the clipboard";
      return false;
    }
  } catch (std::exception& e) {
    if (error)
      *error = e.what();
    return false;
  }

  lock.lock();
  clipboardCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                        [this] {
                          return clipboardGotData_ || !clipboardText_.empty() ||
                                 !isActive();
                        });

  bool answered = clipboardGotData_;
  std::string contents = clipboardText_;
  lock.unlock();

  if (contents.empty()) {
    if (error)
      *error = "The server did not offer its clipboard. Most only send it when " \
               "one of their own applications copies something, so try " \
               "triggering a copy on the remote machine, or move text the " \
               "other way with vnc_clipboard_set and paste it.";
    return false;
  }

  *text = contents;

  if (!answered)
    logDebug(config_.id, "Answered a clipboard request from the last text the "
                         "server offered unsolicited");

  return true;
}

bool Session::setClipboard(const std::string& text, int timeoutMs,
                           std::string* error)
{
  if (!isActive()) {
    if (error)
      *error = core::format("%s is not connected", label().c_str());
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(clipboardMutex_);
    clipboardOffer_ = text;
    clipboardSentOffer_ = false;
  }

  try {
    if (!postAndWait([this] { announceClipboard(true); })) {
      if (error)
        *error = "The connection dropped while announcing the clipboard";
      return false;
    }
  } catch (std::exception& e) {
    std::lock_guard<std::mutex> lock(clipboardMutex_);
    clipboardOffer_.clear();
    if (error)
      *error = e.what();
    return false;
  }

  std::unique_lock<std::mutex> lock(clipboardMutex_);
  bool sent = clipboardCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                                    [this] {
                                      return clipboardSentOffer_ || !isActive();
                                    });

  clipboardOffer_.clear();

  if (!sent || !clipboardSentOffer_) {
    if (error)
      *error = "The server never asked for the clipboard data, so it was not "
               "installed. This usually means there is no clipboard manager "
               "running in the remote desktop session.";
    return false;
  }

  return true;
}

std::string Session::serverClipboardText() const
{
  std::lock_guard<std::mutex> lock(clipboardMutex_);
  return clipboardText_;
}

/////////////////////// Waiting ///////////////////////

bool Session::waitForStable(int idleMs, int timeoutMs, int tolerance,
                            double maxChangedPercent, std::string* error)
{
  if (idleMs < 100)
    idleMs = 100;
  if (timeoutMs < idleMs)
    timeoutMs = idleMs;
  if (tolerance < 0)
    tolerance = 0;
  if (tolerance > 255)
    tolerance = 255;
  if (maxChangedPercent < 0.0)
    maxChangedPercent = 0.0;

  // Sampling a quarter of the idle window means roughly four matching frames in
  // a row are needed before the screen is called stable, which is what "nothing
  // has moved for idleMs" actually means. Too fine and a slow link never
  // settles; too coarse and the tool feels sluggish.
  const int pollMs = std::max(60, std::min(250, idleMs / 4));

  Image previous = grab(fullScreen(), false);
  if (previous.empty()) {
    if (error)
      *error = "The server has not sent a framebuffer yet. Try vnc_refresh.";
    return false;
  }

  std::chrono::steady_clock::time_point deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

  int stableMs = 0;
  int worstPixels = 0;

  while (isActive()) {
    sleepMs(pollMs);
    stableMs += pollMs;

    Image current = grab(fullScreen(), false);

    // An empty grab or a different size means the screen was resized out from
    // under us, which is a change however identical the pixels look.
    bool same = false;
    if (!current.empty() && (current.width == previous.width) &&
        (current.height == previous.height)) {
      DiffResult d = compareImages(previous, current, tolerance);

      // A blinking text cursor and a clock in the corner are changes, but they
      // are not the change anybody is waiting for, so a small part of the
      // screen is waved through.
      double pixels = (double)current.width * (double)current.height *
                      maxChangedPercent / 100.0;

      same = ((double)d.changedPixels <= pixels);

      if (!same && (d.changedPixels > worstPixels))
        worstPixels = d.changedPixels;
    }

    if (!same)
      stableMs = 0;

    if (stableMs >= idleMs)
      return true;

    if (std::chrono::steady_clock::now() >= deadline) {
      if (error) {
        double screen = (double)previous.width * (double)previous.height;
        *error = core::format("the largest change seen was %d pixels "
                              "(%.3f%% of the screen), and it never held still "
                              "for %d ms", worstPixels,
                              screen > 0.0 ? (100.0 * (double)worstPixels /
                                              screen) : 0.0,
                              idleMs);
      }
      return false;
    }

    if (!current.empty())
      previous = current;
  }

  if (error)
    *error = core::format("%s went away while waiting for the screen to settle",
                          label().c_str());

  return false;
}

bool Session::waitForChange(const core::Rect& region, int timeoutMs,
                            core::Rect* changed, std::string* error)
{
  std::unique_lock<std::mutex> lock(waitMutex_);

  // Anything that has already happened is in the past as far as the caller is
  // concerned. The accumulated region is shared, which is fine because the
  // transport handles one request at a time, so only one wait runs per session.
  uint64_t since;

  {
    std::lock_guard<std::mutex> dataLock(dataMutex_);
    changedRegion_.clear();
    since = changes_;
  }

  std::chrono::steady_clock::time_point deadline =
    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

  while (true) {
    if (!isActive()) {
      if (error)
        *error = core::format("%s is not connected", label().c_str());
      return false;
    }

    {
      std::lock_guard<std::mutex> dataLock(dataMutex_);
      if (changes_ > since) {
        if (region.is_empty()) {
          *changed = changedRegion_;
          return true;
        }

        core::Rect hit = changedRegion_.intersect(region);
        if (!hit.is_empty()) {
          *changed = hit;
          return true;
        }
      }
    }

    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now >= deadline)
      return false;

    // The connection thread does not hold waitMutex_ when it notifies, so a
    // wakeup can in principle be missed. Bounding the wait keeps that to a
    // quarter second of latency at worst.
    long left = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                  deadline - now).count();
    if (left > 250)
      left = 250;

    updateCv_.wait_for(lock, std::chrono::milliseconds(left));
  }
}
