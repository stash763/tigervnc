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
#include <cstdio>
#include <cstring>
#include <map>

#define XK_MISCELLANY
#define XK_XKB_KEYS
#define XK_LATIN1
#include <rfb/keysymdef.h>

#include <core/string.h>

#include "Keysyms.h"

using namespace vncmcp;

// The RFB protocol encodes any Unicode character as a keysym in the private
// range, which modern servers resolve for us.
static const uint32_t unicodeKeysymBase = 0x01000000;

namespace {

struct KeyName {
  const char* name;
  uint32_t keysym;
};

// Aliases are deliberately generous: agents tend to invent their own spelling
// for common keys, and a typo in a test script is annoying to debug.
const KeyName keyNames[] = {
  { "backspace",    XK_BackSpace },
  { "bs",           XK_BackSpace },
  { "tab",          XK_Tab },
  { "linefeed",     XK_Linefeed },
  { "clear",        XK_Clear },
  { "return",       XK_Return },
  { "enter",        XK_Return },
  { "pause",        XK_Pause },
  { "scrolllock",   XK_Scroll_Lock },
  { "scroll_lock",  XK_Scroll_Lock },
  { "sysrq",        XK_Sys_Req },
  { "escape",       XK_Escape },
  { "esc",          XK_Escape },
  { "space",        XK_space },
  { "spacebar",     XK_space },
  { "pgup",         XK_Page_Up },
  { "pageup",       XK_Page_Up },
  { "page_up",      XK_Page_Up },
  { "pgdn",         XK_Page_Down },
  { "pagedown",     XK_Page_Down },
  { "page_down",    XK_Page_Down },
  { "end",          XK_End },
  { "home",         XK_Home },
  { "left",         XK_Left },
  { "up",           XK_Up },
  { "right",        XK_Right },
  { "down",         XK_Down },
  { "arrowleft",    XK_Left },
  { "arrowup",      XK_Up },
  { "arrowright",   XK_Right },
  { "arrowdown",    XK_Down },
  { "select",       XK_Select },
  { "print",        XK_Print },
  { "printscreen",  XK_Print },
  { "execute",      XK_Execute },
  { "insert",       XK_Insert },
  { "ins",          XK_Insert },
  { "undo",         XK_Undo },
  { "redo",         XK_Redo },
  { "menu",         XK_Menu },
  { "contextmenu",  XK_Menu },
  { "find",         XK_Find },
  { "cancel",       XK_Cancel },
  { "help",         XK_Help },
  { "break",        XK_Break },
  { "numlock",      XK_Num_Lock },
  { "num_lock",     XK_Num_Lock },

  { "kp_space",     XK_KP_Space },
  { "kp_tab",       XK_KP_Tab },
  { "kp_enter",     XK_KP_Enter },
  { "kp_home",      XK_KP_Home },
  { "kp_left",      XK_KP_Left },
  { "kp_end",       XK_KP_End },
  { "kp_up",        XK_KP_Up },
  { "kp_next",      XK_KP_Next },
  { "kp_right",     XK_KP_Right },
  { "kp_begin",     XK_KP_Begin },
  { "kp_prior",     XK_KP_Prior },
  { "kp_down",      XK_KP_Down },
  { "kp_insert",    XK_KP_Insert },
  { "kp_delete",    XK_KP_Delete },
  { "kp_multiply",  XK_KP_Multiply },
  { "kp_add",       XK_KP_Add },
  { "kp_separator", XK_KP_Separator },
  { "kp_subtract",  XK_KP_Subtract },
  { "kp_decimal",   XK_KP_Decimal },
  { "kp_divide",    XK_KP_Divide },
  { "kp_0",         XK_KP_0 },
  { "kp_1",         XK_KP_1 },
  { "kp_2",         XK_KP_2 },
  { "kp_3",         XK_KP_3 },
  { "kp_4",         XK_KP_4 },
  { "kp_5",         XK_KP_5 },
  { "kp_6",         XK_KP_6 },
  { "kp_7",         XK_KP_7 },
  { "kp_8",         XK_KP_8 },
  { "kp_9",         XK_KP_9 },

  { "f1",           XK_F1 },
  { "f2",           XK_F2 },
  { "f3",           XK_F3 },
  { "f4",           XK_F4 },
  { "f5",           XK_F5 },
  { "f6",           XK_F6 },
  { "f7",           XK_F7 },
  { "f8",           XK_F8 },
  { "f9",           XK_F9 },
  { "f10",          XK_F10 },
  { "f11",          XK_F11 },
  { "f12",          XK_F12 },
  { "f13",          XK_F13 },
  { "f14",          XK_F14 },
  { "f15",          XK_F15 },
  { "f16",          XK_F16 },
  { "f17",          XK_F17 },
  { "f18",          XK_F18 },
  { "f19",          XK_F19 },
  { "f20",          XK_F20 },
  { "f21",          XK_F21 },
  { "f22",          XK_F22 },
  { "f23",          XK_F23 },
  { "f24",          XK_F24 },

  { "shift",        XK_Shift_L },
  { "lshift",       XK_Shift_L },
  { "shiftl",       XK_Shift_L },
  { "shift_l",      XK_Shift_L },
  { "rshift",       XK_Shift_R },
  { "shiftr",       XK_Shift_R },
  { "shift_r",      XK_Shift_R },
  { "control",      XK_Control_L },
  { "ctrl",         XK_Control_L },
  { "lctrl",        XK_Control_L },
  { "control_l",    XK_Control_L },
  { "rctrl",        XK_Control_R },
  { "control_r",    XK_Control_R },
  { "alt",          XK_Alt_L },
  { "meta",         XK_Meta_L },
  { "lalt",         XK_Alt_L },
  { "alt_l",        XK_Alt_L },
  { "ralt",         XK_Alt_R },
  { "alt_r",        XK_Alt_R },
  { "altgr",        XK_ISO_Level3_Shift },
  { "level3shift",  XK_ISO_Level3_Shift },
  { "super",        XK_Super_L },
  { "lsuper",       XK_Super_L },
  { "super_l",      XK_Super_L },
  { "rsuper",       XK_Super_R },
  { "super_r",      XK_Super_R },
  { "win",          XK_Super_L },
  { "windows",      XK_Super_L },
  { "cmd",          XK_Super_L },
  { "command",      XK_Super_L },
  { "capslock",     XK_Caps_Lock },
  { "caps_lock",    XK_Caps_Lock },
  { "shiftlock",    XK_Shift_Lock },

  { "minus",        XK_minus },
  { "equal",        XK_equal },
  { "plus",         XK_plus },
  { "comma",        XK_comma },
  { "period",       XK_period },
  { "slash",        XK_slash },
  { "backslash",    XK_backslash },
  { "semicolon",    XK_semicolon },
  { "colon",        XK_colon },
  { "quote",        XK_apostrophe },
  { "apostrophe",   XK_apostrophe },
  { "doublequote",  XK_quotedbl },
  { "grave",        XK_grave },
  { "backquote",    XK_grave },
  { "asciitilde",   XK_asciitilde },
  { "bracketleft",  XK_bracketleft },
  { "bracketright", XK_bracketright },
  { "braceleft",    XK_braceleft },
  { "braceright",   XK_braceright },
  { "parenleft",    XK_parenleft },
  { "parenright",   XK_parenright },
};

typedef std::map<std::string, uint32_t> KeyNameMap;

const KeyNameMap& keyNameMap()
{
  static KeyNameMap map;
  if (map.empty()) {
    for (size_t i = 0; i < sizeof(keyNames)/sizeof(keyNames[0]); i++)
      map.insert(std::make_pair(keyNames[i].name, keyNames[i].keysym));
  }
  return map;
}

// The shifted forms of the unshifted punctuation on a US keyboard. X gives
// these keysyms their own numbers, but a lot of remote keyboard layouts do
// not resolve them, so we prefer pressing Shift and the plain key.
struct ShiftedPair {
  uint32_t shifted;
  uint32_t base;
};

const ShiftedPair shiftedPairs[] = {
  { XK_exclam,      XK_1 },
  { XK_at,          XK_2 },
  { XK_numbersign,  XK_3 },
  { XK_dollar,      XK_4 },
  { XK_percent,     XK_5 },
  { XK_asciicircum, XK_6 },
  { XK_ampersand,   XK_7 },
  { XK_asterisk,    XK_8 },
  { XK_parenleft,   XK_9 },
  { XK_parenright,  XK_0 },
  { XK_underscore,  XK_minus },
  { XK_plus,        XK_equal },
  { XK_braceleft,   XK_bracketleft },
  { XK_braceright,  XK_bracketright },
  { XK_bar,         XK_backslash },
  { XK_colon,       XK_semicolon },
  { XK_quotedbl,    XK_apostrophe },
  { XK_asciitilde,  XK_grave },
  { XK_less,        XK_comma },
  { XK_greater,     XK_period },
  { XK_question,    XK_slash },
};

uint32_t unshiftedKeysym(uint32_t keysym)
{
  for (size_t i = 0; i < sizeof(shiftedPairs)/sizeof(shiftedPairs[0]); i++) {
    if (shiftedPairs[i].shifted == keysym)
      return shiftedPairs[i].base;
  }
  return 0;
}

std::string asciiLower(const std::string& s)
{
  std::string ret = s;
  std::transform(ret.begin(), ret.end(), ret.begin(),
                 [](unsigned char c) { return ::tolower(c); });
  return ret;
}

// Decodes one UTF-8 sequence starting at |pos|. Returns false on a malformed
// sequence or when the input ends early.
bool decodeUtf8(const std::string& s, size_t* pos, uint32_t* codepoint)
{
  const unsigned char* p = (const unsigned char*)s.c_str();
  size_t i = *pos;
  size_t len = s.size();

  if (i >= len)
    return false;

  unsigned char c = p[i];

  uint32_t cp;
  size_t extra;

  if (c < 0x80) {
    cp = c;
    extra = 0;
  } else if ((c & 0xe0) == 0xc0) {
    cp = c & 0x1f;
    extra = 1;
  } else if ((c & 0xf0) == 0xe0) {
    cp = c & 0x0f;
    extra = 2;
  } else if ((c & 0xf8) == 0xf0) {
    cp = c & 0x07;
    extra = 3;
  } else {
    // A continuation byte where a lead byte was expected
    return false;
  }

  if (i + extra >= len)
    return false;

  for (size_t n = 1; n <= extra; n++) {
    if ((p[i + n] & 0xc0) != 0x80)
      return false;
    cp = (cp << 6) | (uint32_t)(p[i + n] & 0x3f);
  }

  // Reject overlong encodings and anything outside Unicode
  if ((cp > 0x10ffff) || ((cp >= 0xd800) && (cp <= 0xdfff)))
    return false;
  if ((extra == 1 && cp < 0x80) ||
      (extra == 2 && cp < 0x800) ||
      (extra == 3 && cp < 0x10000))
    return false;

  *codepoint = cp;
  *pos = i + extra + 1;
  return true;
}

}

bool vncmcp::textToKeysyms(const std::string& utf8,
                           std::vector<KeysymPress>* out,
                           std::string* error)
{
  size_t pos = 0;

  out->clear();

  while (pos < utf8.size()) {
    uint32_t cp;

    if (!decodeUtf8(utf8, &pos, &cp)) {
      if (error)
        *error = core::format("Invalid UTF-8 in text at byte offset %zu", pos);
      out->clear();
      return false;
    }

    // Control characters have dedicated keysyms rather than the identically
    // numbered Unicode ones.
    switch (cp) {
    case '\n': out->push_back({ XK_Return, false }); continue;
    case '\r': out->push_back({ XK_Return, false }); continue;
    case '\t': out->push_back({ XK_Tab, false }); continue;
    case '\b': out->push_back({ XK_BackSpace, false }); continue;
    case 0x1b: out->push_back({ XK_Escape, false }); continue;
    case ' ':  out->push_back({ XK_space, false }); continue;
    default:
      break;
    }

    if (cp < 0x20)
      continue;

    // Latin-1 keeps the Unicode code point as its keysym number.
    if (cp <= 0xff) {
      uint32_t keysym = cp;

      // Upper case letters and shifted punctuation are much more reliably
      // delivered as Shift plus the base key.
      if ((keysym >= 'A') && (keysym <= 'Z')) {
        out->push_back({ (uint32_t)(keysym - 'A' + 'a'), true });
      } else {
        uint32_t base = unshiftedKeysym(keysym);
        if (base != 0)
          out->push_back({ base, true });
        else
          out->push_back({ keysym, false });
      }
      continue;
    }

    if (cp <= 0x10ffff) {
      out->push_back({ unicodeKeysymBase + cp, false });
      continue;
    }

    if (error)
      *error = core::format("Character U+%04X cannot be typed", cp);
    out->clear();
    return false;
  }

  return true;
}

bool vncmcp::keyNameToKeysym(const std::string& name, uint32_t* keysym)
{
  if (name.empty())
    return false;

  KeyNameMap::const_iterator i = keyNameMap().find(asciiLower(name));
  if (i != keyNameMap().end()) {
    *keysym = i->second;
    return true;
  }

  // A lone character is spelled out, so that "a" and "$" work as key names
  // too. Anything needing Shift is resolved to the base keysym plus that
  // shift, but as a chord the caller has no way to express the shift, so we
  // hand back the dedicated keysym when the layout has one.
  std::vector<KeysymPress> presses;
  std::string error;
  if (!textToKeysyms(name, &presses, &error))
    return false;
  if (presses.size() != 1)
    return false;

  // Prefer the explicit keysym: "$" should be dollarsign, not shift+4, so
  // that servers with a non US layout still get the right character.
  *keysym = presses[0].keysym;
  if (presses[0].shift) {
    switch (presses[0].keysym) {
    case XK_1: *keysym = XK_exclam; break;
    case XK_2: *keysym = XK_at; break;
    case XK_3: *keysym = XK_numbersign; break;
    case XK_4: *keysym = XK_dollar; break;
    case XK_5: *keysym = XK_percent; break;
    case XK_6: *keysym = XK_asciicircum; break;
    case XK_7: *keysym = XK_ampersand; break;
    case XK_8: *keysym = XK_asterisk; break;
    case XK_9: *keysym = XK_parenleft; break;
    case XK_0: *keysym = XK_parenright; break;
    case XK_minus: *keysym = XK_underscore; break;
    case XK_equal: *keysym = XK_plus; break;
    case XK_bracketleft: *keysym = XK_braceleft; break;
    case XK_bracketright: *keysym = XK_braceright; break;
    case XK_backslash: *keysym = XK_bar; break;
    case XK_semicolon: *keysym = XK_colon; break;
    case XK_apostrophe: *keysym = XK_quotedbl; break;
    case XK_grave: *keysym = XK_asciitilde; break;
    case XK_comma: *keysym = XK_less; break;
    case XK_period: *keysym = XK_greater; break;
    case XK_slash: *keysym = XK_question; break;
    default:
      if (presses[0].keysym >= 'a' && presses[0].keysym <= 'z')
        *keysym = presses[0].keysym - 'a' + 'A';
      break;
    }
  }

  return true;
}

uint32_t vncmcp::keysymShift() { return XK_Shift_L; }
uint32_t vncmcp::keysymCtrl() { return XK_Control_L; }
uint32_t vncmcp::keysymAlt() { return XK_Alt_L; }
uint32_t vncmcp::keysymSuper() { return XK_Super_L; }

static bool isModifierKeysym(uint32_t keysym)
{
  switch (keysym) {
  case XK_Shift_L:
  case XK_Shift_R:
  case XK_Control_L:
  case XK_Control_R:
  case XK_Alt_L:
  case XK_Alt_R:
  case XK_Meta_L:
  case XK_Meta_R:
  case XK_Super_L:
  case XK_Super_R:
  case XK_Hyper_L:
  case XK_Hyper_R:
  case XK_ISO_Level3_Shift:
  case XK_ISO_Level5_Shift:
    return true;
  default:
    return false;
  }
}

bool vncmcp::parseChord(const std::string& chord,
                        std::vector<uint32_t>* modifiers,
                        uint32_t* keysym,
                        std::string* error)
{
  std::vector<std::string> parts;
  std::string current;

  modifiers->clear();

  if (chord.empty()) {
    if (error)
      *error = "Empty key specification";
    return false;
  }

  // Split on '+', but keep a literal plus ("+") as a key name.
  for (size_t i = 0; i < chord.size(); i++) {
    if ((chord[i] == '+') && (i != 0) && (i + 1 < chord.size()))
      parts.push_back(current), current.clear();
    else
      current += chord[i];
  }
  parts.push_back(current);

  for (size_t i = 0; i < parts.size(); i++) {
    std::string part = parts[i];
    if (part.empty()) {
      if (error)
        *error = core::format("Malformed key combination \"%s\"", chord.c_str());
      modifiers->clear();
      return false;
    }

    uint32_t ks;
    if (!keyNameToKeysym(part, &ks)) {
      if (error)
        *error = core::format("Unknown key name \"%s\" in \"%s\"",
                              part.c_str(), chord.c_str());
      modifiers->clear();
      return false;
    }

    if (i + 1 == parts.size()) {
      *keysym = ks;
    } else {
      if (!isModifierKeysym(ks)) {
        if (error)
          *error = core::format("\"%s\" is not a modifier and cannot be part "
                                "of the key combination \"%s\"", part.c_str(), chord.c_str());
        modifiers->clear();
        return false;
      }
      modifiers->push_back(ks);
    }
  }

  return true;
}

std::vector<std::string> vncmcp::splitKeySequence(const std::string& sequence)
{
  std::vector<std::string> ret;
  std::string current;

  for (size_t i = 0; i < sequence.size(); i++) {
    if (sequence[i] == ' ') {
      if (!current.empty())
        ret.push_back(current), current.clear();
    } else {
      current += sequence[i];
    }
  }

  if (!current.empty())
    ret.push_back(current);

  return ret;
}

std::string vncmcp::keysymToString(uint32_t keysym)
{
  // Prefer the spelling the caller used so that the activity log reads the
  // same way as the tool call that produced it.
  for (size_t i = 0; i < sizeof(keyNames)/sizeof(keyNames[0]); i++) {
    if (keyNames[i].keysym == keysym)
      return keyNames[i].name;
  }

  if (keysym >= ' ' && keysym < 0x7f)
    return std::string(1, (char)keysym);

  if (keysym >= unicodeKeysymBase)
    return core::format("U+%04X", keysym - unicodeKeysymBase);

  return core::format("0x%04x", keysym);
}
