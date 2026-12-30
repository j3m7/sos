// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// Terminal key decoding (see keys.h). Depends only on the C library, so it builds on the host
// for unit tests.

#include "shell/keys.h"

#include <string.h>

// ST_TEXT: in a string's text, ST_TEXT_ESC after an ESC there. ST_STR + 0 to 3, the last: after "ESC ]",
// "ESC P", "ESC ^" and "ESC _" (strings[]), with no byte of the text yet.
enum { ST_NONE, ST_ESC, ST_CSI, ST_SS3, ST_ALT_UTF8, ST_TEXT, ST_TEXT_ESC, ST_STR };

static const char strings[] = "]P^_";

#define PARAM_MAX 9999

// xterm's modifier, the second parameter: 1 + (1 Shift, 2 Alt, 4 Ctrl, 8 Meta).
static bool ctrl_or_alt(const keys_t *k) {
    return k->nparams == 2 && k->param[1] > 1 && ((k->param[1] - 1) & 6) != 0;
}

static bool ctrl(const keys_t *k) {
    return k->nparams == 2 && k->param[1] > 1 && ((k->param[1] - 1) & 4) != 0;
}

static bool shift(const keys_t *k) {
    return k->nparams == 2 && k->param[1] > 1 && ((k->param[1] - 1) & 1) != 0;
}

// The Shift form of a key that has one (#748), or the key itself.
static int shifted(int key) {
    switch (key) {
    case KEY_UP:         return KEY_SHIFT_UP;
    case KEY_DOWN:       return KEY_SHIFT_DOWN;
    case KEY_RIGHT:      return KEY_SHIFT_RIGHT;
    case KEY_LEFT:       return KEY_SHIFT_LEFT;
    case KEY_HOME:       return KEY_SHIFT_HOME;
    case KEY_END:        return KEY_SHIFT_END;
    case KEY_PGUP:       return KEY_SHIFT_PGUP;
    case KEY_PGDN:       return KEY_SHIFT_PGDN;
    case KEY_WORD_LEFT:  return KEY_SHIFT_WORD_LEFT;
    case KEY_WORD_RIGHT: return KEY_SHIFT_WORD_RIGHT;
    case KEY_CTRL_HOME:  return KEY_SHIFT_CTRL_HOME;
    case KEY_CTRL_END:   return KEY_SHIFT_CTRL_END;
    }
    return key;
}

int keys_unshift(int key) {
    switch (key) {
    case KEY_SHIFT_UP:         return KEY_UP;
    case KEY_SHIFT_DOWN:       return KEY_DOWN;
    case KEY_SHIFT_RIGHT:      return KEY_RIGHT;
    case KEY_SHIFT_LEFT:       return KEY_LEFT;
    case KEY_SHIFT_HOME:       return KEY_HOME;
    case KEY_SHIFT_END:        return KEY_END;
    case KEY_SHIFT_PGUP:       return KEY_PGUP;
    case KEY_SHIFT_PGDN:       return KEY_PGDN;
    case KEY_SHIFT_WORD_LEFT:  return KEY_WORD_LEFT;
    case KEY_SHIFT_WORD_RIGHT: return KEY_WORD_RIGHT;
    case KEY_SHIFT_CTRL_HOME:  return KEY_CTRL_HOME;
    case KEY_SHIFT_CTRL_END:   return KEY_CTRL_END;
    }
    return key;
}

static int csi_key_plain(const keys_t *k, unsigned char final);

// The key a CSI "params final" means, or KEYS_NONE: with Shift in the modifier, its Shift form.
static int csi_key(const keys_t *k, unsigned char final) {
    int key = csi_key_plain(k, final);
    return key >= 0 && shift(k) ? shifted(key) : key;
}

static int csi_key_plain(const keys_t *k, unsigned char final) {
    if (k->priv)
        return KEYS_NONE;
    switch (final) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return ctrl_or_alt(k) ? KEY_WORD_RIGHT : KEY_RIGHT;
    case 'D': return ctrl_or_alt(k) ? KEY_WORD_LEFT : KEY_LEFT;
    case 'H': return ctrl(k) ? KEY_CTRL_HOME : KEY_HOME;
    case 'F': return ctrl(k) ? KEY_CTRL_END : KEY_END;
    case 'a': return KEY_SHIFT_UP;          // rxvt: Shift+arrows, no parameters
    case 'b': return KEY_SHIFT_DOWN;
    case 'c': return KEY_SHIFT_RIGHT;
    case 'd': return KEY_SHIFT_LEFT;
    case 'R':                       // row and column count from 1
        return k->nparams == 2 && k->param[0] && k->param[1] ? KEY_CURSOR_POS : KEYS_NONE;
    case '~':                       // "ESC [ n ~" (vt220), possibly with a modifier "; m"
        switch (k->param[0]) {
        case 1: case 7: return ctrl(k) ? KEY_CTRL_HOME : KEY_HOME;
        case 2:         return KEY_INSERT;
        case 3:         return KEY_DELETE;
        case 4: case 8: return ctrl(k) ? KEY_CTRL_END : KEY_END;
        case 5:         return KEY_PGUP;
        case 6:         return KEY_PGDN;
        }
        return KEYS_NONE;
    case '^':                       // rxvt: "ESC [ n ^" is Ctrl + the vt220 key
        switch (k->param[0]) {
        case 7: return KEY_CTRL_HOME;
        case 8: return KEY_CTRL_END;
        }
        return KEYS_NONE;
    }
    return KEYS_NONE;
}

static int ss3_key(unsigned char c) {
    switch (c) {
    case 'A': return KEY_UP;
    case 'B': return KEY_DOWN;
    case 'C': return KEY_RIGHT;
    case 'D': return KEY_LEFT;
    case 'H': return KEY_HOME;
    case 'F': return KEY_END;
    case 'c': return KEY_WORD_RIGHT;        // rxvt: Ctrl+Right/Left
    case 'd': return KEY_WORD_LEFT;
    }
    return KEYS_NONE;
}

// Does a terminal's answer begin with this? Colours and the clipboard "10;", "52;", titles "l" and
// "L" ("]"); settings and names "1$r", "1+r", ">|", "!|", "@kitty" ("P"); graphics "G" ("_").
static bool answer_begins(unsigned kind, unsigned char c) {
    static const char *const first[] = {"lLI", ">!$@", "", "G"};
    return (c >= '0' && c <= '9') || (c && strchr(first[kind], c));
}

void keys_time(keys_t *k, uint32_t now_ms) {
    k->now_ms = now_ms;
    uint32_t most = k->state >= ST_STR ? KEYS_STRING_START_MS : KEYS_STRING_MS;
    if (k->state >= ST_TEXT && now_ms - k->since_ms > most)
        k->state = ST_NONE;
}

// In a string's text: dropped, Enter too. An ESC in it that doesn't end it is dropped like the rest.
static int text_byte(keys_t *k, unsigned char c) {
    bool ends = c == 0x07 || c == 0x03 || (k->state == ST_TEXT_ESC && c == '\\');
    k->state = ends || ++k->len >= KEYS_STRING_MAX ? ST_NONE : c == 0x1b ? ST_TEXT_ESC : ST_TEXT;
    return c == 0x03 ? c : KEYS_NONE;
}

int keys_feed(keys_t *k, unsigned char c) {
    if (k->state == ST_TEXT || k->state == ST_TEXT_ESC)
        return text_byte(k, c);
    if (k->state >= ST_STR) {
        if (answer_begins(k->state - ST_STR, c)) {
            k->state = ST_TEXT;
            k->len = 1;
            return KEYS_NONE;
        }
        k->state = ST_NONE;                     // Alt+key it was: this byte is the next key's
    }
    if (c == 0x1b) {
        k->state = ST_ESC;
        return KEYS_NONE;
    }
    if (k->state == ST_NONE)
        return c;
    if (k->state == ST_ESC && c == 0x08) {      // ESC Ctrl-H: Alt+Backspace on some terminals
        k->state = ST_NONE;
        return KEY_WORD_BACKSPACE;
    }
    if (c < 0x20) {                             // control character: abandon the sequence
        k->state = ST_NONE;
        return c;
    }
    switch (k->state) {
    case ST_ESC:
        if (c == '[') {
            k->state = ST_CSI;
            k->nparams = 0;
            k->priv = false;
            k->param[0] = k->param[1] = 0;
        } else if (c == 'O') {
            k->state = ST_SS3;
        } else if (c == 'b' || c == 'f') {      // Alt+B, Alt+F: a word back or forward
            k->state = ST_NONE;
            return c == 'b' ? KEY_WORD_LEFT : KEY_WORD_RIGHT;
        } else if (c == 'd' || c == 0x7f) {     // Alt+D, Alt+Backspace: delete a word
            k->state = ST_NONE;
            return c == 'd' ? KEY_WORD_DELETE : KEY_WORD_BACKSPACE;
        } else if (c >= 0xc2 && c <= 0xf4) {    // Alt + a UTF-8 character: drop all of it
            k->state = ST_ALT_UTF8;
            k->skip = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : 1;
        } else if (strchr(strings, c)) {        // a string, or Alt+key
            k->state = (unsigned char)(ST_STR + (strchr(strings, c) - strings));
            k->since_ms = k->now_ms;
        } else {
            k->state = ST_NONE;                 // anything else: Alt+key, dropped
        }
        return KEYS_NONE;
    case ST_ALT_UTF8:
        if (c >= 0x80 && c <= 0xbf) {
            if (--k->skip == 0)
                k->state = ST_NONE;
            return KEYS_NONE;
        }
        k->state = ST_NONE;                     // not a continuation byte: an ordinary byte
        return c;
    case ST_CSI:
        if (c >= '0' && c <= '9') {             // parameter digits
            if (k->nparams == 0)
                k->nparams = 1;
            if (k->nparams <= 2) {
                unsigned short *p = &k->param[k->nparams - 1];
                unsigned v = *p * 10u + (unsigned)(c - '0');
                *p = v > PARAM_MAX ? PARAM_MAX : (unsigned short)v;
            }
        } else if (c == ';') {
            if (k->nparams == 0)
                k->nparams = 1;                 // ";5" is an empty first parameter
            if (k->nparams < 255)
                k->nparams++;
        } else if ((c >= 0x3c && c <= 0x3f) || (c >= 0x20 && c <= 0x2f)) {
            k->priv = true;                     // private marker or intermediate byte
        } else if (c >= 0x40 && c <= 0x7e) {   // final byte
            k->state = ST_NONE;
            return csi_key(k, c);
        } else if (c >= 0x7f) {                 // DEL or a UTF-8 byte: no sequence has one;
            k->state = ST_NONE;                 // abandon it, as a control byte does (#536)
            return c;
        }
        return KEYS_NONE;                       // ':' (sub-parameters): skipped
    default:                                    // SS3: one byte
        k->state = ST_NONE;
        return ss3_key(c);
    }
}
