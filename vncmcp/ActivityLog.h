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

#ifndef VNCMCP_ACTIVITYLOG_H
#define VNCMCP_ACTIVITYLOG_H

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace vncmcp {

enum class LogLevel {
  Debug,
  Info,
  Action,
  Error
};

struct LogEntry {
  // Milliseconds since the epoch, so that the GUI can render a timestamp
  int64_t timeMs;
  LogLevel level;
  // Which VNC session this relates to, or "mcp" for server wide events
  std::string source;
  std::string message;
};

// Thread safe ring buffer of interesting events.
//
// Everything that happens over the MCP protocol is recorded here so that the
// monitor window can show a human what the agent has been doing. Entries are
// mirrored to stderr as well, which is what makes the server usable without a
// display.
class ActivityLog {
public:
  static ActivityLog& get();

  void add(LogLevel level, const std::string& source,
           const std::string& message);

  // Returns the buffered entries, oldest first.
  std::vector<LogEntry> entries() const;

  // Returns at most |maxEntries| of the most recent entries, oldest first. A
  // GUI that draws a screenful wants this rather than a copy of the whole
  // buffer every time it repaints.
  std::vector<LogEntry> tail(size_t maxEntries) const;

  // How many entries are buffered.
  size_t size() const;

  // Bumped on every appended entry, so that a GUI can cheaply detect that it
  // needs to re-read the buffer.
  uint64_t revision() const { return revision_; }

  void clear();

  // Debug level entries are quite noisy and off by default.
  void setVerbose(bool verbose) { verbose_ = verbose; }
  bool verbose() const { return verbose_; }

private:
  ActivityLog();
  ~ActivityLog();

  ActivityLog(const ActivityLog&) = delete;
  ActivityLog& operator=(const ActivityLog&) = delete;

  mutable std::mutex mutex_;
  std::vector<LogEntry> entries_;
  size_t head_;
  size_t count_;
  uint64_t revision_;
  bool verbose_;
};

const char* logLevelName(LogLevel level);

// Milliseconds since the epoch. Used for the log timestamps and for ageing the
// interaction markers out of the monitor window.
int64_t epochMs();

void logDebug(const std::string& source, const std::string& message);
void logInfo(const std::string& source, const std::string& message);
void logAction(const std::string& source, const std::string& message);
void logError(const std::string& source, const std::string& message);

}

#endif
