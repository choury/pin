#pragma once

#include <stddef.h>

#define KBD_STACK_MAX 8

#define DEC_MODE_BRACKETED_PASTE (1u << 0) // ?2004
#define DEC_MODE_FOCUS_EVENTS    (1u << 1) // ?1004
#define DEC_MODE_MOUSE_X10       (1u << 2) // ?1000
#define DEC_MODE_MOUSE_BTN       (1u << 3) // ?1002
#define DEC_MODE_MOUSE_ANY       (1u << 4) // ?1003
#define DEC_MODE_MOUSE_SGR       (1u << 5) // ?1006
#define DEC_MODE_CURSOR_HIDDEN   (1u << 6) // ?25l
#define DEC_MODE_MOUSE_MASK      (DEC_MODE_MOUSE_X10 | DEC_MODE_MOUSE_BTN | DEC_MODE_MOUSE_ANY)

struct kitty_stack {
    int base_flags;
    int stack[KBD_STACK_MAX];
    int depth;
};

struct kbd_state {
    int parse_mode;
    char csi_buf[64];
    size_t csi_len;

    int in_alt_screen;
    struct kitty_stack main_kitty;
    struct kitty_stack alt_kitty;
    int modify_other_keys;
    unsigned int dec_modes;
    unsigned int dec_modes_ever;
};

void kbd_state_init(struct kbd_state* st);
void kbd_state_feed(struct kbd_state* st, const char* data, size_t len);

// Inspect a completed CSI sequence ("\033[..." ending with 0x40..0x7e) and update st.
// Returns: 1 = keyboard protocol mode-setting, 2 = keyboard protocol query, 0 = other.
int kbd_state_handle_csi(struct kbd_state* st, const char* csi, size_t len);
void kbd_state_handle_esc(struct kbd_state* st, char ch);

// Scan a single stdin read for Ctrl+\ (legacy 0x1c, Kitty CSI u, or modifyOtherKeys),
// supporting coalesced multi-event reads with zero Esc latency.
// Copies bytes before the detach key (or all bytes) into forward_buf.
// Returns 1 if detach key was detected, 0 otherwise.
int kbd_scan_detach(const struct kbd_state* st, const char* data, size_t len,
                    char* forward_buf, size_t* forward_len);

// Format escape sequences to restore keyboard protocol and DEC private mode state on re-attach.
size_t kbd_format_restore_kitty(const struct kbd_state* st, int alt_screen, char* buf, size_t buf_size);
size_t kbd_format_restore_mok(const struct kbd_state* st, char* buf, size_t buf_size);
size_t kbd_format_restore_dec_modes(const struct kbd_state* st, char* buf, size_t buf_size);

// Format escape sequences to cleanly reset terminal state on detach (is_detach=1) or child exit (is_detach=0).
size_t kbd_format_reset(const struct kbd_state* st, int is_detach, char* buf, size_t buf_size);
