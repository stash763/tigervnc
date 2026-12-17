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

#ifndef VNCMCP_KEYSYMS_H
#define VNCMCP_KEYSYMS_H

#include <stdint.h>

#include <string>
#include <vector>

namespace vncmcp {

// A single key press, expressed as the keysym to send plus whether Shift has
// to be held to produce it on a ordinary US style keyboard.
struct KeysymPress {
  uint32_t keysym;
  bool shift;
};

// Splits a UTF-8 encoded string into the keysyms needed to type it.
//
// Latin-1 characters map straight onto the identically numbered keysyms.
// Characters that only exist as the shifted form of another key ("A", "$")
// are returned with the shift flag set. Anything else is encoded using the
// Unicode keysym range (0x01000000 + code point), which modern servers can
// deliver via XK_UNICODE style handling.
//
// Returns false, and a description of the problem, if the input is not valid
// UTF-8.
bool textToKeysyms(const std::string& utf8,
                   std::vector<KeysymPress>* out,
                   std::string* error);

// Resolves a human readable key name such as "Return", "f5", "pgup" or
// "minus". Names are matched case insensitively. A single character string
// ("a", "$") is resolved through the normal text translation instead.
bool keyNameToKeysym(const std::string& name, uint32_t* keysym);

// The modifier keysyms, so that callers can build chords without needing the
// X11 headers.
uint32_t keysymShift();
uint32_t keysymCtrl();
uint32_t keysymAlt();
uint32_t keysymSuper();

// Parses a key chord such as "ctrl+alt+Delete" into its modifiers and the
// final key. The last element of the chord is the key that gets pressed, the
// preceding ones have to be modifiers. Returns false, and an error message,
// if the chord does not parse.
//
// Multiple chords can be chained with spaces: "ctrl+a ctrl+c" is a sequence,
// not a single chord.
bool parseChord(const std::string& chord,
                std::vector<uint32_t>* modifiers,
                uint32_t* keysym,
                std::string* error);

// Splits a whole key sequence specification into chords.
std::vector<std::string> splitKeySequence(const std::string& sequence);

// Printable name for a keysym, used in the activity log. Falls back to
// "0x%04x" for unknown keysyms.
std::string keysymToString(uint32_t keysym);

}

#endif
