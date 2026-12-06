/*
 * foot @ send-key: a key by its name ("ctrl+c", "shift+tab", "up",
 * "f5", "enter"), as the terminal would send it if it was pressed
 * there: in the keyboard mode its program has set (cursor keys,
 * modifyOtherKeys, the kitty keyboard protocol).
 *
 * Not through the keyboard's own path (input.c): that one is the
 * seat's, with the layout's key codes, what's held down right now, and
 * foot's shortcuts. A key that's sent is for the program, whatever the
 * keyboard is doing. The sequences are foot's tables (keymap.h,
 * kitty-keymap.h), and what's done with them is what input.c does
 * (legacy_kbd_protocol(), kitty_kbd_protocol()).
 */

#include "control.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define LOG_MODULE "send-key"
#define LOG_ENABLE_DBG 0
#include "log.h"
#include "char32.h"
#include "debug.h"
#include "keymap.h"
#include "kitty-keymap.h"
#include "terminal.h"
#include "util.h"

struct key {
    xkb_keysym_t sym;       /* A named key (0: a character) */
    char32_t c;             /* The character, as written */
    enum modifier mods;
};

static const struct {
    const char *name;
    xkb_keysym_t sym;
} names[] = {
    {"enter", XKB_KEY_Return}, {"return", XKB_KEY_Return},
    {"tab", XKB_KEY_Tab},
    {"escape", XKB_KEY_Escape}, {"esc", XKB_KEY_Escape},
    {"backspace", XKB_KEY_BackSpace},
    {"delete", XKB_KEY_Delete}, {"insert", XKB_KEY_Insert},
    {"up", XKB_KEY_Up}, {"down", XKB_KEY_Down},
    {"left", XKB_KEY_Left}, {"right", XKB_KEY_Right},
    {"home", XKB_KEY_Home}, {"end", XKB_KEY_End},
    {"page_up", XKB_KEY_Page_Up}, {"pageup", XKB_KEY_Page_Up},
    {"page_down", XKB_KEY_Page_Down}, {"pagedown", XKB_KEY_Page_Down},
};

static const struct {
    const char *name;
    enum modifier mod;
} modifiers[] = {
    {"ctrl", MOD_CTRL}, {"control", MOD_CTRL},
    {"shift", MOD_SHIFT},
    {"alt", MOD_ALT}, {"option", MOD_ALT}, {"opt", MOD_ALT},
    {"super", MOD_META}, {"cmd", MOD_META}, {"command", MOD_META},
};

/* "ctrl+shift+a": the modifiers, and what's after them (a "+" may be the key) */
static bool
parse(const char *spec, struct key *key)
{
    *key = (struct key){0};

    for (;;) {
        const char *plus = strchr(spec, '+');
        if (plus == NULL || plus == spec || plus[1] == '\0')
            break;

        bool found = false;
        for (size_t i = 0; i < ALEN(modifiers) && !found; i++) {
            if (strlen(modifiers[i].name) == (size_t)(plus - spec) &&
                strncasecmp(spec, modifiers[i].name, plus - spec) == 0)
            {
                key->mods |= modifiers[i].mod;
                found = true;
            }
        }
        if (!found)
            return false;
        spec = plus + 1;
    }

    for (size_t i = 0; i < ALEN(names); i++) {
        if (strcasecmp(spec, names[i].name) == 0) {
            key->sym = names[i].sym;
            return true;
        }
    }

    if (strcasecmp(spec, "space") == 0) {
        key->c = U' ';
        return true;
    }

    /* F1 to F24 */
    if ((spec[0] == 'f' || spec[0] == 'F') && spec[1] >= '1' && spec[1] <= '9') {
        char *end;
        const long n = strtol(spec + 1, &end, 10);
        if (*end == '\0' && n >= 1 && n <= 24) {
            key->sym = XKB_KEY_F1 + (n - 1);
            return true;
        }
    }

    /* One character */
    char32_t *chars = ambstoc32(spec);
    const bool one = chars != NULL && chars[0] != U'\0' && chars[1] == U'\0' &&
                     isc32print(chars[0]);
    if (one)
        key->c = chars[0];
    free(chars);
    return one;
}

/* keymap_data_for_sym() of input.c, for the keys there are names for */
static const struct key_data *
legacy_data(xkb_keysym_t sym, size_t *count)
{
#define KEY(sym, table) case sym: *count = ALEN(table); return table
    switch (sym) {
    KEY(XKB_KEY_Escape, key_escape);
    KEY(XKB_KEY_Return, key_return);
    KEY(XKB_KEY_ISO_Left_Tab, key_iso_left_tab);
    KEY(XKB_KEY_Tab, key_tab);
    KEY(XKB_KEY_BackSpace, key_backspace);
    KEY(XKB_KEY_Up, key_up);
    KEY(XKB_KEY_Down, key_down);
    KEY(XKB_KEY_Right, key_right);
    KEY(XKB_KEY_Left, key_left);
    KEY(XKB_KEY_Home, key_home);
    KEY(XKB_KEY_End, key_end);
    KEY(XKB_KEY_Insert, key_insert);
    KEY(XKB_KEY_Delete, key_delete);
    KEY(XKB_KEY_Page_Up, key_pageup);
    KEY(XKB_KEY_Page_Down, key_pagedown);
    KEY(XKB_KEY_F1, key_f1);   KEY(XKB_KEY_F2, key_f2);   KEY(XKB_KEY_F3, key_f3);
    KEY(XKB_KEY_F4, key_f4);   KEY(XKB_KEY_F5, key_f5);   KEY(XKB_KEY_F6, key_f6);
    KEY(XKB_KEY_F7, key_f7);   KEY(XKB_KEY_F8, key_f8);   KEY(XKB_KEY_F9, key_f9);
    KEY(XKB_KEY_F10, key_f10); KEY(XKB_KEY_F11, key_f11); KEY(XKB_KEY_F12, key_f12);
    KEY(XKB_KEY_F13, key_f13); KEY(XKB_KEY_F14, key_f14); KEY(XKB_KEY_F15, key_f15);
    KEY(XKB_KEY_F16, key_f16); KEY(XKB_KEY_F17, key_f17); KEY(XKB_KEY_F18, key_f18);
    KEY(XKB_KEY_F19, key_f19); KEY(XKB_KEY_F20, key_f20); KEY(XKB_KEY_F21, key_f21);
    KEY(XKB_KEY_F22, key_f22); KEY(XKB_KEY_F23, key_f23); KEY(XKB_KEY_F24, key_f24);
    }
#undef KEY
    return NULL;
}

/* keymap_lookup() of input.c */
static const char *
legacy_sequence(const struct terminal *term, xkb_keysym_t sym, enum modifier mods)
{
    size_t count;
    const struct key_data *info = legacy_data(sym, &count);
    if (info == NULL)
        return NULL;

    for (size_t i = 0; i < count; i++) {
        enum modifier modifiers = info[i].modifiers;

        if (modifiers & MOD_MODIFY_OTHER_KEYS_STATE1) {
            if (term->modify_other_keys_2)
                continue;
            modifiers &= ~MOD_MODIFY_OTHER_KEYS_STATE1;
        }
        if (modifiers & MOD_MODIFY_OTHER_KEYS_STATE2) {
            if (!term->modify_other_keys_2)
                continue;
            modifiers &= ~MOD_MODIFY_OTHER_KEYS_STATE2;
        }

        if (modifiers != MOD_ANY && modifiers != mods)
            continue;
        if (info[i].cursor_keys_mode != CURSOR_KEYS_DONTCARE &&
            info[i].cursor_keys_mode != term->cursor_keys_mode)
            continue;
        if (info[i].keypad_keys_mode != KEYPAD_DONTCARE &&
            info[i].keypad_keys_mode != term->keypad_keys_mode)
            continue;
        return info[i].seq;
    }
    return NULL;
}

/* xterm's, and the kitty protocol's (less one): 1 + shift 1, alt 2, ctrl 4, super 8 */
static unsigned
modifier_parameter(enum modifier mods)
{
    return 1 + (mods & MOD_SHIFT ? 1 : 0) + (mods & MOD_ALT ? 2 : 0) +
           (mods & MOD_CTRL ? 4 : 0) + (mods & MOD_META ? 8 : 0);
}

static bool
is_letter(char32_t c)
{
    return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z');
}

/* What the key types: with shift, a letter is its capital (other keys: the layout's to say) */
static char32_t
shifted(const struct key *key)
{
    if (!is_letter(key->c))
        return key->c;
    return key->mods & MOD_SHIFT ? (key->c & ~0x20) : key->c;
}

static bool
legacy(struct terminal *term, const struct key *key)
{
    if (key->sym != 0) {
        /* (Shift and Tab is a key of its own, for X11) */
        const xkb_keysym_t sym = key->sym == XKB_KEY_Tab && (key->mods & MOD_SHIFT)
            ? XKB_KEY_ISO_Left_Tab : key->sym;
        const char *seq = legacy_sequence(term, sym, key->mods);
        return seq != NULL && term_to_slave(term, seq, strlen(seq));
    }

    char32_t c = shifted(key);
    const enum modifier mods = key->mods;

    /* Ctrl and @, A to Z, [, \, ], ^, _, ?: the control characters */
    bool control = false;
    if (mods & MOD_CTRL) {
        const char32_t upper = c >= U'a' && c <= U'z' ? c & ~0x20 : c;
        if (upper >= 0x40 && upper <= 0x5f) {
            c = upper & 0x1f;
            control = true;
        } else if (upper == U'?') {
            c = 0x7f;
            control = true;
        } else if (upper == U' ') {
            c = 0;
            control = true;
        }
    }

    char utf8[8];
    size_t count = 1;
    utf8[0] = (char)c;
    if (c >= 0x80) {
        count = c32rtomb(utf8, c, &(mbstate_t){0});
        if (count == (size_t)-1)
            return false;
    }

    /* modifyOtherKeys, as xterm (and input.c): the key itself, with its modifiers */
    const bool other_keys = term->modify_other_keys_2 &&
        ((mods & ~MOD_SHIFT) != 0 || ((mods & MOD_SHIFT) && is_letter(key->c)));

    if (mods != MOD_NONE && (other_keys || ((mods & MOD_CTRL) && !control))) {
        char seq[32];
        const int n = snprintf(seq, sizeof(seq), "\033[27;%u;%u~",
                               modifier_parameter(mods), (unsigned)shifted(key));
        return term_to_slave(term, seq, n);
    }

    if ((mods & MOD_ALT) && term->meta.esc_prefix)
        return term_to_slave(term, "\033", 1) && term_to_slave(term, utf8, count);

    if ((mods & MOD_ALT) && term->meta.eight_bit && count == 1 && c < 0x80) {
        char meta[8];
        const size_t n = c32rtomb(meta, 0x80 | c, &(mbstate_t){0});
        if (n != (size_t)-1)
            return term_to_slave(term, meta, n);
    }

    return term_to_slave(term, utf8, count);
}

static int
kitty_compare(const void *a, const void *b)
{
    const xkb_keysym_t *sym = a;
    const struct kitty_key_data *data = b;
    return *sym < data->sym ? -1 : *sym > data->sym;
}

/* The kitty keyboard protocol: pressed, and released for a program that's told of that */
static bool
kitty(struct terminal *term, const struct key *key, enum kitty_kbd_flags flags)
{
    const bool report_events = flags & KITTY_KBD_REPORT_EVENT;
    const bool report_alternate = flags & KITTY_KBD_REPORT_ALTERNATE;
    const bool report_all = flags & KITTY_KBD_REPORT_ALL;
    const bool text = key->sym == 0 && (key->mods & ~MOD_SHIFT) == 0;

    if (!report_all) {
        /* As ever: so that a shell is of use after a program that left the mode on */
        if (key->mods == MOD_NONE) {
            switch (key->sym) {
            case XKB_KEY_Return:    return term_to_slave(term, "\r", 1);
            case XKB_KEY_BackSpace: return term_to_slave(term, "\x7f", 1);
            case XKB_KEY_Tab:       return term_to_slave(term, "\t", 1);
            }
        }

        if (text)
            return legacy(term, key);
    }

    unsigned code;
    unsigned alternate = 0;
    char final = 'u';

    enum modifier key_mods = key->mods;
    if (key->sym != 0) {
        const struct kitty_key_data *info = bsearch(
            &key->sym, kitty_keymap, ALEN(kitty_keymap), sizeof(kitty_keymap[0]),
            &kitty_compare);
        if (info == NULL)
            return false;
        code = info->key;
        final = info->final;
    } else {
        /* The key is the one without shift; what it types then, its alternate */
        if (key->c >= U'A' && key->c <= U'Z') {
            code = key->c | 0x20;
            key_mods |= MOD_SHIFT;
        } else
            code = key->c;
        if (shifted(key) != code)
            alternate = shifted(key);
    }

    const unsigned mods = modifier_parameter(key_mods);

    for (int event = 1; event <= 3; event += 2) {
        if (event == 3 && !report_events)
            break;

        char events[4] = "";
        if (report_events)
            snprintf(events, sizeof(events), ":%d", event);

        char seq[64];
        int n;
        if (final == 'u' || final == '~') {
            n = snprintf(seq, sizeof(seq), "\033[%u", code);
            if (report_alternate && alternate != 0)
                n += snprintf(seq + n, sizeof(seq) - n, ":%u", alternate);

            const bool with_mods = mods > 1 || events[0] != '\0';
            if (with_mods)
                n += snprintf(seq + n, sizeof(seq) - n, ";%u%s", mods, events);
            if ((flags & KITTY_KBD_REPORT_ASSOCIATED) && text && event == 1) {
                n += snprintf(seq + n, sizeof(seq) - n, "%s;%u", with_mods ? "" : ";",
                              (unsigned)shifted(key));
            }
            n += snprintf(seq + n, sizeof(seq) - n, "%c", final);
        } else if (mods > 1 || events[0] != '\0')
            n = snprintf(seq, sizeof(seq), "\033[1;%u%s%c", mods, events, final);
        else
            n = snprintf(seq, sizeof(seq), "\033[%c", final);

        if (!term_to_slave(term, seq, n))
            return false;
    }
    return true;
}

bool
send_key_valid(const char *spec)
{
    struct key key;
    return parse(spec, &key);
}

bool
send_key(struct terminal *term, const char *spec)
{
    struct key key;
    if (!parse(spec, &key))
        return false;

    const enum kitty_kbd_flags flags = term->grid->kitty_kbd.flags[term->grid->kitty_kbd.idx];
    return flags & (KITTY_KBD_DISAMBIGUATE | KITTY_KBD_REPORT_ALL)
        ? kitty(term, &key, flags) : legacy(term, &key);
}
