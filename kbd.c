#include "kbd.h"

#include <stdio.h>
#include <string.h>

#define PARSE_NORMAL  0
#define PARSE_ESC     1
#define PARSE_CSI     2
#define PARSE_OSC     3
#define PARSE_OSC_ESC 4

static struct kitty_stack* active_kitty(struct kbd_state* st) {
    return st->in_alt_screen ? &st->alt_kitty : &st->main_kitty;
}

static int active_kitty_flags(const struct kbd_state* st) {
    const struct kitty_stack* ks = st->in_alt_screen ? &st->alt_kitty : &st->main_kitty;
    return ks->depth > 0 ? ks->stack[ks->depth - 1] : ks->base_flags;
}

static int parse_uint(const char* p, const char* end, int* out, const char** next) {
    if (p >= end || *p < '0' || *p > '9') {
        return 0;
    }
    int val = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        if (val < 1000000) val = val * 10 + (*p - '0');
        p++;
    }
    *out = val;
    if (next) *next = p;
    return 1;
}

void kbd_state_init(struct kbd_state* st) {
    memset(st, 0, sizeof(*st));
}

void kbd_state_handle_esc(struct kbd_state* st, char ch) {
    if (ch == 'c') {
        st->in_alt_screen = 0;
        memset(&st->main_kitty, 0, sizeof(st->main_kitty));
        memset(&st->alt_kitty, 0, sizeof(st->alt_kitty));
        st->modify_other_keys = 0;
        st->dec_modes = 0;
    }
}

static const struct {
    unsigned int bit;
    int code;
    int inverted;
} dec_modes[] = {
    { DEC_MODE_BRACKETED_PASTE, 2004, 0 },
    { DEC_MODE_FOCUS_EVENTS,    1004, 0 },
    { DEC_MODE_MOUSE_X10,       1000, 0 },
    { DEC_MODE_MOUSE_BTN,       1002, 0 },
    { DEC_MODE_MOUSE_ANY,       1003, 0 },
    { DEC_MODE_MOUSE_SGR,       1006, 0 },
    { DEC_MODE_CURSOR_HIDDEN,     25, 1 },
};

static void apply_dec_mode(struct kbd_state* st, int param, int set) {
    if (param == 1049 || param == 1047 || param == 47) {
        if (set) {
            st->in_alt_screen = 1;
        } else {
            st->in_alt_screen = 0;
            memset(&st->alt_kitty, 0, sizeof(st->alt_kitty));
        }
        return;
    }
    for (size_t i = 0; i < sizeof(dec_modes) / sizeof(dec_modes[0]); i++) {
        if (dec_modes[i].code != param) continue;
        unsigned int bit = dec_modes[i].bit;
        int on = dec_modes[i].inverted ? !set : set;
        st->dec_modes_ever |= bit;
        if (bit & DEC_MODE_MOUSE_MASK) {
            st->dec_modes &= ~DEC_MODE_MOUSE_MASK;
            if (on) st->dec_modes |= bit;
        } else if (on) {
            st->dec_modes |= bit;
        } else {
            st->dec_modes &= ~bit;
        }
        return;
    }
}

int kbd_state_handle_csi(struct kbd_state* st, const char* csi, size_t len) {
    if (len < 3 || csi[0] != '\033' || csi[1] != '[') {
        return 0;
    }
    char final = csi[len - 1];
    const char* body = csi + 2;
    const char* end = csi + len - 1;

    // DEC private modes (DECSET/DECRST): CSI ? p1 [;p2...] h|l
    if ((final == 'h' || final == 'l') && body < end && *body == '?') {
        for (const char* q = body + 1; q < end; q++) {
            if ((*q < '0' || *q > '9') && *q != ';') {
                return 0;
            }
        }
        int set = (final == 'h');
        for (const char* p = body + 1; p < end; ) {
            if (*p == ';') {
                p++;
                continue;
            }
            int param = 0;
            parse_uint(p, end, &param, &p);
            apply_dec_mode(st, param, set);
        }
        return 0;
    }

    // Kitty keyboard protocol: CSI > [flags] u | CSI < [n] u | CSI = [flags][;mode] u | CSI ? u
    if (final == 'u' && body < end) {
        const char* p = body + 1;
        if (*body == '?') {
            return (p == end) ? 2 : 0;
        }
        if (*body == '>') {
            int flags = 0;
            if (p != end && (!parse_uint(p, end, &flags, &p) || p != end)) return 0;
            struct kitty_stack* ks = active_kitty(st);
            if (ks->depth < KBD_STACK_MAX) {
                ks->stack[ks->depth++] = flags;
            } else {
                ks->stack[KBD_STACK_MAX - 1] = flags;
            }
            return 1;
        }
        if (*body == '<') {
            int count = 1;
            if (p != end && (!parse_uint(p, end, &count, &p) || p != end)) return 0;
            if (count <= 0) count = 1;
            struct kitty_stack* ks = active_kitty(st);
            if (count > ks->depth) {
                ks->depth = 0;
                ks->base_flags = 0;
            } else {
                ks->depth -= count;
            }
            return 1;
        }
        if (*body == '=') {
            int flags = 0, mode = 1;
            if (p < end && *p != ';' && !parse_uint(p, end, &flags, &p)) return 0;
            if (p < end) {
                if (*p != ';') return 0;
                p++;
                if (p < end && (!parse_uint(p, end, &mode, &p) || p != end)) return 0;
            }
            if (mode == 0) mode = 1;
            if (mode >= 1 && mode <= 3) {
                struct kitty_stack* ks = active_kitty(st);
                int* target = ks->depth > 0 ? &ks->stack[ks->depth - 1] : &ks->base_flags;
                if (mode == 2) *target |= flags;
                else if (mode == 3) *target &= ~flags;
                else *target = flags;
            }
            return 1;
        }
    }

    // xterm modifyOtherKeys: CSI > 4 [;n] m | CSI > 4 n | CSI ? 4 m
    if ((final == 'm' || final == 'n') && body < end) {
        const char* p = body + 1;
        int resource = 0;
        if (final == 'm' && *body == '?') {
            return (parse_uint(p, end, &resource, &p) && p == end && resource == 4) ? 2 : 0;
        }
        if (*body == '>' && parse_uint(p, end, &resource, &p) && resource == 4) {
            if (p == end) {
                st->modify_other_keys = 0;
                return 1;
            }
            if (final == 'm' && *p == ';') {
                p++;
                int level = 0;
                if (p == end || (parse_uint(p, end, &level, &p) && p == end)) {
                    st->modify_other_keys = level > 0 ? level : 0;
                    return 1;
                }
            }
        }
    }

    return 0;
}

void kbd_state_feed(struct kbd_state* st, const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (st->parse_mode) {
        case PARSE_NORMAL:
            if (c == '\033') st->parse_mode = PARSE_ESC;
            break;
        case PARSE_ESC:
            if (c == '[') {
                st->parse_mode = PARSE_CSI;
                st->csi_buf[0] = '\033';
                st->csi_buf[1] = '[';
                st->csi_len = 2;
            } else if (c == ']') {
                st->parse_mode = PARSE_OSC;
            } else if (c != '\033') {
                kbd_state_handle_esc(st, (char)c);
                st->parse_mode = PARSE_NORMAL;
            }
            break;
        case PARSE_CSI:
            if (c == '\033') {
                st->csi_len = 0;
                st->parse_mode = PARSE_ESC;
            } else if (st->csi_len < sizeof(st->csi_buf)) {
                st->csi_buf[st->csi_len++] = (char)c;
                if (c >= 0x40 && c <= 0x7e) {
                    kbd_state_handle_csi(st, st->csi_buf, st->csi_len);
                    st->parse_mode = PARSE_NORMAL;
                    st->csi_len = 0;
                }
            } else if (c >= 0x40 && c <= 0x7e) {
                st->parse_mode = PARSE_NORMAL;
                st->csi_len = 0;
            }
            break;
        case PARSE_OSC:
            if (c == '\007') st->parse_mode = PARSE_NORMAL;
            else if (c == '\033') st->parse_mode = PARSE_OSC_ESC;
            break;
        case PARSE_OSC_ESC:
            st->parse_mode = (c == '\\') ? PARSE_NORMAL : PARSE_OSC;
            if (c == '[') {
                st->parse_mode = PARSE_CSI;
                st->csi_buf[0] = '\033';
                st->csi_buf[1] = '[';
                st->csi_len = 2;
            }
            break;
        }
    }
}

// Match Kitty CSI u encoding of Ctrl+\: CSI 92[:shifted[:base]] ; <mod>[:<event>] [;text] u
static int is_kitty_ctrl_backslash(const char* data, size_t len) {
    if (len < 7 || data[0] != '\033' || data[1] != '[' || data[len - 1] != 'u') return 0;
    const char* p = data + 2;
    const char* end = data + len - 1;
    int key = 0, base = 0, sub_idx = 0;
    if (!parse_uint(p, end, &key, &p)) return 0;
    while (p < end && *p == ':') {
        p++;
        sub_idx++;
        int v = 0;
        if (parse_uint(p, end, &v, &p) && sub_idx == 2) base = v;
    }
    if ((key != 92 && base != 92) || p >= end || *p != ';') return 0;
    p++;
    int mod = 0;
    if (!parse_uint(p, end, &mod, &p) || mod < 1) return 0;
    if (((mod - 1) & ~(64 | 128)) != 4) return 0; // Ctrl=4, ignore CapsLock/NumLock
    if (p < end && *p == ':') {
        p++;
        int ev = 1;
        if (!parse_uint(p, end, &ev, &p) || ev != 1) return 0;
    }
    return (p == end || *p == ';');
}

// Match xterm modifyOtherKeys encoding of Ctrl+\: CSI 27 ; 5 ; 92 ~
static int is_mok_ctrl_backslash(const char* data, size_t len) {
    return len == 10 && memcmp(data, "\033[27;5;92~", 10) == 0;
}

int kbd_scan_detach(const struct kbd_state* st, const char* data, size_t len,
                    char* forward_buf, size_t* forward_len) {
    int enhanced = active_kitty_flags(st) > 0 || st->modify_other_keys > 0;
    size_t out = 0;
    for (size_t i = 0; i < len; ) {
        if ((unsigned char)data[i] == 0x1c) {
            *forward_len = out;
            return 1;
        }
        if (enhanced && data[i] == '\033' && i + 1 < len && data[i + 1] == '[') {
            size_t j = i + 2;
            while (j < len && (unsigned char)data[j] >= 0x20 && (unsigned char)data[j] < 0x40) {
                j++;
            }
            if (j < len && (unsigned char)data[j] >= 0x40 && (unsigned char)data[j] <= 0x7e) {
                size_t seq_len = j - i + 1;
                if (is_kitty_ctrl_backslash(data + i, seq_len) ||
                    (st->modify_other_keys > 0 && is_mok_ctrl_backslash(data + i, seq_len))) {
                    *forward_len = out;
                    return 1;
                }
                memcpy(forward_buf + out, data + i, seq_len);
                out += seq_len;
                i = j + 1;
                continue;
            }
        }
        forward_buf[out++] = data[i++];
    }
    *forward_len = out;
    return 0;
}

static size_t append_seq(char* buf, size_t size, size_t pos, const char* fmt, int arg) {
    if (pos >= size) return pos;
    int n = snprintf(buf + pos, size - pos, fmt, arg);
    if (n <= 0 || (size_t)n >= size - pos) {
        buf[pos] = '\0';
        return pos;
    }
    return pos + (size_t)n;
}

static size_t append_lit(char* buf, size_t size, size_t pos, const char* s) {
    if (pos >= size) return pos;
    int n = snprintf(buf + pos, size - pos, "%s", s);
    if (n <= 0 || (size_t)n >= size - pos) {
        buf[pos] = '\0';
        return pos;
    }
    return pos + (size_t)n;
}

size_t kbd_format_restore_kitty(const struct kbd_state* st, int alt_screen, char* buf, size_t buf_size) {
    const struct kitty_stack* ks = alt_screen ? &st->alt_kitty : &st->main_kitty;
    size_t pos = 0;
    if (ks->base_flags > 0) pos = append_seq(buf, buf_size, pos, "\033[=%du", ks->base_flags);
    for (int i = 0; i < ks->depth; i++) {
        pos = append_seq(buf, buf_size, pos, "\033[>%du", ks->stack[i]);
    }
    return pos;
}

size_t kbd_format_restore_mok(const struct kbd_state* st, char* buf, size_t buf_size) {
    return st->modify_other_keys > 0 ? append_seq(buf, buf_size, 0, "\033[>4;%dm", st->modify_other_keys) : 0;
}

size_t kbd_format_restore_dec_modes(const struct kbd_state* st, char* buf, size_t buf_size) {
    size_t pos = 0;
    // Emit all disables ('l') before enables ('h') so mutually exclusive modes
    // (e.g. mouse 1000/1002/1003) cannot cancel an active mode just enabled.
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < sizeof(dec_modes) / sizeof(dec_modes[0]); i++) {
            if (!(st->dec_modes_ever & dec_modes[i].bit)) continue;
            int on = (st->dec_modes & dec_modes[i].bit) != 0;
            int emit_h = dec_modes[i].inverted ? !on : on;
            if (emit_h != pass) continue;
            pos = append_seq(buf, buf_size, pos, emit_h ? "\033[?%dh" : "\033[?%dl", dec_modes[i].code);
        }
    }
    return pos;
}

static size_t append_kitty_reset(const struct kitty_stack* ks, char* buf, size_t size, size_t pos) {
    if (ks->depth > 0) pos = append_seq(buf, size, pos, "\033[<%du", ks->depth);
    if (ks->base_flags > 0) pos = append_lit(buf, size, pos, "\033[=0u");
    return pos;
}

size_t kbd_format_reset(const struct kbd_state* st, int is_detach, char* buf, size_t buf_size) {
    size_t pos = 0;
    int has_alt = st->in_alt_screen && (st->alt_kitty.depth > 0 || st->alt_kitty.base_flags > 0);
    int has_main = st->main_kitty.depth > 0 || st->main_kitty.base_flags > 0 || st->modify_other_keys > 0;

    if (has_alt) {
        pos = append_kitty_reset(&st->alt_kitty, buf, buf_size, pos);
    }
    if (is_detach) {
        pos = append_lit(buf, buf_size, pos, "\033[?1004l\033[?2004l\033[?1047l\033[?1000l\033[?1002l\033[?1003l\033[?1006l\033[?25h\033[0J");
    } else {
        if (st->in_alt_screen && (has_alt || has_main)) {
            pos = append_lit(buf, buf_size, pos, "\033[?1047l");
        }
        for (size_t i = 0; i < sizeof(dec_modes) / sizeof(dec_modes[0]); i++) {
            if (st->dec_modes & dec_modes[i].bit) {
                pos = append_seq(buf, buf_size, pos, dec_modes[i].inverted ? "\033[?%dh" : "\033[?%dl", dec_modes[i].code);
            }
        }
    }
    pos = append_kitty_reset(&st->main_kitty, buf, buf_size, pos);
    if (st->modify_other_keys > 0) {
        pos = append_lit(buf, buf_size, pos, "\033[>4;0m");
    }
    return pos;
}
