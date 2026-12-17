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

#include <core/string.h>

#include "ActivityLog.h"
#include "SessionManager.h"

using namespace vncmcp;

SessionManager::SessionManager()
  : nextId_(1)
{
}

SessionManager::~SessionManager()
{
  closeAll();
}

SessionManager& SessionManager::get()
{
  static SessionManager manager;
  return manager;
}

SessionRef SessionManager::open(Session::Config config, std::string* error,
                                int timeoutMs)
{
  std::string id;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = core::format("s%u", nextId_++);
  }

  config.id = id;

  // The session is registered before it connects so that the monitor window
  // can show what is being attempted, and is dropped again if it fails.
  SessionRef session = std::make_shared<Session>(config);

  {
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.push_back(session);
  }

  std::string reason;
  if (!session->connect(&reason, timeoutMs)) {
    logError(id, core::format("Connection failed: %s", reason.c_str()));
    std::lock_guard<std::mutex> lock(mutex_);
    sessions_.erase(std::remove(sessions_.begin(), sessions_.end(), session),
                    sessions_.end());
    if (error)
      *error = reason;
    return SessionRef();
  }

  return session;
}

SessionRef SessionManager::find(const std::string& id,
                                std::string* error) const
{
  std::vector<SessionRef> matches;
  std::string want = id;

  std::transform(want.begin(), want.end(), want.begin(),
                 [](unsigned char c) { return ::tolower(c); });

  {
    std::lock_guard<std::mutex> lock(mutex_);

    if (want.empty()) {
      // With a single session there is nothing to argue about, and it keeps
      // the common single machine case free of boilerplate.
      if (sessions_.size() == 1)
        return sessions_.front();

      if (error)
        *error = "The session parameter is required when more than one "
                 "session is open";
      return SessionRef();
    }

    for (size_t i = 0; i < sessions_.size(); i++) {
      const SessionRef& s = sessions_[i];

      if (s->id() == id)
        return s;

      std::string label = s->label();
      std::transform(label.begin(), label.end(), label.begin(),
                     [](unsigned char c) { return ::tolower(c); });

      if (label == want) {
        matches.push_back(s);
        continue;
      }

      // A prefix is enough, which lets a test refer to "s" while there is only
      // one session, or "build" for a session labelled "build box".
      if ((want.size() >= 2) && (label.compare(0, want.size(), want) == 0))
        matches.push_back(s);
    }
  }

  if (matches.size() == 1)
    return matches.front();

  if (matches.empty()) {
    if (error)
      *error = core::format("No session named \"%s\". Use vnc_sessions to see "
                            "what is open.", id.c_str());
    return SessionRef();
  }

  std::string names;
  for (size_t i = 0; i < matches.size(); i++) {
    if (i)
      names += ", ";
    names += matches[i]->id();
    names += " (";
    names += matches[i]->label();
    names += ")";
  }

  if (error)
    *error = core::format("\"%s\" matches several sessions: %s", id.c_str(),
                          names.c_str());

  return SessionRef();
}

bool SessionManager::close(const std::string& id, std::string* error)
{
  SessionRef session = find(id, error);
  if (!session)
    return false;

  logInfo(session->id(), "Closing session");
  session->disconnect();

  std::lock_guard<std::mutex> lock(mutex_);
  sessions_.erase(std::remove(sessions_.begin(), sessions_.end(), session),
                  sessions_.end());

  return true;
}

std::vector<SessionRef> SessionManager::sessions() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return sessions_;
}

size_t SessionManager::count() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return sessions_.size();
}

void SessionManager::closeAll()
{
  std::vector<SessionRef> all;

  {
    std::lock_guard<std::mutex> lock(mutex_);
    all.swap(sessions_);
  }

  for (size_t i = 0; i < all.size(); i++)
    all[i]->disconnect();
}

void SessionManager::save(const std::string& key, const SavedImage& image)
{
  std::lock_guard<std::mutex> lock(mutex_);
  saved_[key] = image;
}

const SessionManager::SavedImage* SessionManager::findSaved(
                                                   const std::string& key) const
{
  std::lock_guard<std::mutex> lock(mutex_);

  std::map<std::string, SavedImage>::const_iterator it = saved_.find(key);
  if (it == saved_.end())
    return nullptr;

  return &it->second;
}

bool SessionManager::eraseSaved(const std::string& key)
{
  std::lock_guard<std::mutex> lock(mutex_);
  return saved_.erase(key) != 0;
}

std::vector<std::pair<std::string, SessionManager::SavedImage> >
SessionManager::saved() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return std::vector<std::pair<std::string, SavedImage> >(saved_.begin(),
                                                          saved_.end());
}
