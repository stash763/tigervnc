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

#ifndef VNCMCP_SESSIONMANAGER_H
#define VNCMCP_SESSIONMANAGER_H

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "Image.h"
#include "Session.h"

namespace vncmcp {

// The set of live sessions, plus the stored images that the comparison and
// template matching tools need.
//
// Session identifiers are handed out as s1, s2, ... and stay allocated for the
// lifetime of the process so that a session that a tool is holding a reference
// to cannot be renumbered underneath it.
class SessionManager {
public:
  static SessionManager& get();

  // Connects and registers a new session. Returns null, with an explanation,
  // if the connection could not be established.
  SessionRef open(Session::Config config, std::string* error,
                  int timeoutMs = 20000);

  // Looks a session up by id, or by a unique prefix of its label. Returns null
  // when nothing matches, and sets error when the prefix was ambiguous.
  SessionRef find(const std::string& id, std::string* error) const;

  // Disconnects and forgets a session.
  bool close(const std::string& id, std::string* error);

  std::vector<SessionRef> sessions() const;
  size_t count() const;

  // Disconnects everything, on the way out.
  void closeAll();

  // A stored framebuffer, used by vnc_snapshot and vnc_diff, and a stored
  // template used by vnc_find_image.
  struct SavedImage {
    SavedImage() : timeMs(0) {}
    std::string session;
    std::string description;
    int64_t timeMs;
    Image image;
  };

  void save(const std::string& key, const SavedImage& image);
  const SavedImage* findSaved(const std::string& key) const;
  bool eraseSaved(const std::string& key);
  std::vector<std::pair<std::string, SavedImage> > saved() const;

private:
  SessionManager();
  ~SessionManager();

  SessionManager(const SessionManager&) = delete;
  SessionManager& operator=(const SessionManager&) = delete;

  mutable std::mutex mutex_;
  std::vector<SessionRef> sessions_;
  unsigned nextId_;
  std::map<std::string, SavedImage> saved_;
};

}

#endif
