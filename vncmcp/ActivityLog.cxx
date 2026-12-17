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
#include <stdio.h>
#include <sys/time.h>

#include "ActivityLog.h"

using namespace vncmcp;

// Roughly a screenful of history per couple of hundred actions. Anything
// older than this is of no interest to anybody.
static const size_t kMaxEntries = 4000;

ActivityLog::ActivityLog()
  : head_(0), count_(0), revision_(0), verbose_(false)
{
  entries_.resize(kMaxEntries);
}

ActivityLog::~ActivityLog()
{
}

ActivityLog& ActivityLog::get()
{
  static ActivityLog log;
  return log;
}

int64_t vncmcp::epochMs()
{
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

void ActivityLog::add(LogLevel level, const std::string& source,
                      const std::string& message)
{
  if ((level == LogLevel::Debug) && !verbose_)
    return;

  struct timeval tv;
  gettimeofday(&tv, nullptr);
  int64_t nowMs = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;

  {
    std::lock_guard<std::mutex> lock(mutex_);

    size_t idx = (head_ + count_) % entries_.size();
    if (count_ == entries_.size()) {
      // Full, overwrite the oldest entry
      entries_[head_] = { nowMs, level, source, message };
      head_ = (head_ + 1) % entries_.size();
    } else {
      entries_[idx] = { nowMs, level, source, message };
      count_++;
    }

    revision_++;
  }

  // Mirror to stderr. Never touch stdout: that is the MCP protocol channel.
  static const char* prefix[] = { "debug", "info", "action", "error" };
  fprintf(stderr, "[%8s] %s: %s\n",
          prefix[(int)level], source.c_str(), message.c_str());
  fflush(stderr);
}

std::vector<LogEntry> ActivityLog::entries() const
{
  std::vector<LogEntry> ret;

  std::lock_guard<std::mutex> lock(mutex_);

  ret.reserve(count_);
  for (size_t i = 0; i < count_; i++)
    ret.push_back(entries_[(head_ + i) % entries_.size()]);

  return ret;
}

std::vector<LogEntry> ActivityLog::tail(size_t maxEntries) const
{
  std::vector<LogEntry> ret;

  std::lock_guard<std::mutex> lock(mutex_);

  size_t n = std::min(maxEntries, count_);
  size_t skip = count_ - n;

  ret.reserve(n);
  for (size_t i = skip; i < count_; i++)
    ret.push_back(entries_[(head_ + i) % entries_.size()]);

  return ret;
}

size_t ActivityLog::size() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return count_;
}

void ActivityLog::clear()
{
  std::lock_guard<std::mutex> lock(mutex_);

  head_ = 0;
  count_ = 0;
  revision_++;
}

const char* vncmcp::logLevelName(LogLevel level)
{
  switch (level) {
  case LogLevel::Debug: return "debug";
  case LogLevel::Info: return "info";
  case LogLevel::Action: return "action";
  case LogLevel::Error: return "error";
  }

  return "?";
}

void vncmcp::logDebug(const std::string& source, const std::string& message)
{
  ActivityLog::get().add(LogLevel::Debug, source, message);
}

void vncmcp::logInfo(const std::string& source, const std::string& message)
{
  ActivityLog::get().add(LogLevel::Info, source, message);
}

void vncmcp::logAction(const std::string& source, const std::string& message)
{
  ActivityLog::get().add(LogLevel::Action, source, message);
}

void vncmcp::logError(const std::string& source, const std::string& message)
{
  ActivityLog::get().add(LogLevel::Error, source, message);
}
