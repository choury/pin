#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <sys/types.h>

#include "history.h"
#include "kbd.h"

//环形缓冲区
struct cbuffer {
    char* buffer;
    size_t start;
    size_t len;
    size_t capacity;
};

void cbuffer_init(struct cbuffer* cb, size_t size) {
    cb->buffer = malloc(size);
    cb->capacity = size;
    cb->start = 0;
    cb->len = 0;
}

//写入数据，如果缓冲区满了，循环覆盖掉前面的数据, 返回实际写入的数据长度
int cbuffer_write(struct cbuffer* cb, const char* data, int len) {
    if (len <= 0) {
        return 0;
    }
    if (cb->len + len > cb->capacity) {
        //缓冲区满了
        int drop = cb->len + len - cb->capacity;
        if(drop > cb->len){
            //len 肯定比 capacity 大了，直接截取最后capacity长度的数据
            cb->start = 0;
            cb->len = 0;
            data = data + len - cb->capacity;
            len = cb->capacity;
        }else{
            //截取掉前面的部分数据
            cb->start = cb->start + drop;
            cb->len -= drop;
        }
    }
    size_t tail = (cb->start + cb->len) % cb->capacity;
    if (tail + len > cb->capacity) {
        //数据分两段存储
        size_t first = cb->capacity - tail;
        memcpy(cb->buffer + tail, data, first);
        memcpy(cb->buffer, data + first, len - first);
    } else {
        memcpy(cb->buffer + tail, data, len);
    }
    cb->len += len;
    assert(cb->len <= cb->capacity);
    return len;
}

// 写入单个字符,满了就挤掉最前面的
void cbuffer_push(struct cbuffer* cb, char c) {
    if (cb->len == cb->capacity) {
        cb->start = cb->start + 1;
        cb->len -= 1;
    }
    size_t tail = (cb->start + cb->len) % cb->capacity;
    cb->buffer[tail] = c;
    cb->len += 1;
}

//从off位置读取数据，返回实际读取的数据长度
int cbuffer_read(struct cbuffer* cb, char* data, off_t off, int len) {
    if (off + len > cb->len) {
        len = cb->len - off;
    }
    size_t front = (cb->start + off) % cb->capacity;
    if(front + len > cb->capacity){
        size_t first = cb->capacity - front;
        memcpy(data, cb->buffer + front, first);
        memcpy(data + first, cb->buffer, len - first);
    }else{
        memcpy(data, cb->buffer + front, len);
    }
    return len;
}

void cbuffer_free(struct cbuffer* cb) {
    free(cb->buffer);
    cb->buffer = NULL;
    cb->capacity = 0;
    cb->start = 0;
    cb->len = 0;
}

struct cbuffer main_buffer;
struct cbuffer alter_buffer;
static struct kbd_state server_kbd;

static char alt_enter_seq[16] = "\033[?1049h";
static size_t alt_enter_seq_len = 8;

int mode = 0;
#define MODE_NORMAL   0
#define MODE_ESC      1
#define MODE_CSI      2
#define MODE_OSC      3

#define MODE_ZMODEM_1 11
#define MODE_ZMODEM_2 12
#define MODE_ZMODEM_3 13
#define MODE_ZMODEM   14

char csi_buffer[64];
size_t csi_len = 0;

static struct cbuffer* cur_history_buf(void) {
    return server_kbd.in_alt_screen ? &alter_buffer : &main_buffer;
}

void init_history(void) {
    cbuffer_init(&main_buffer, 1024 * 1024);
    cbuffer_init(&alter_buffer, 1024 * 1024);
    kbd_state_init(&server_kbd);
    mode = MODE_NORMAL;
    csi_len = 0;
    memcpy(alt_enter_seq, "\033[?1049h", 8);
    alt_enter_seq_len = 8;
}

static int is_alt_enter(const char* s, size_t len) {
    return (len == 8 && (memcmp(s, "\033[?1049h", 8) == 0 || memcmp(s, "\033[?1047h", 8) == 0)) ||
           (len == 6 && memcmp(s, "\033[?47h", 6) == 0);
}

static int is_alt_leave(const char* s, size_t len) {
    return (len == 8 && (memcmp(s, "\033[?1049l", 8) == 0 || memcmp(s, "\033[?1047l", 8) == 0)) ||
           (len == 6 && memcmp(s, "\033[?47l", 6) == 0);
}

void add_history(const char* data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)data[i];
        switch (mode & 0x00ff) {
        case MODE_NORMAL:
            if (ch == '\033') {
                mode = MODE_ESC;
            } else if (ch == 0x18) {
                mode = MODE_ZMODEM_1;
            } else {
                cbuffer_push(cur_history_buf(), data[i]);
            }
            break;
        case MODE_ESC:
            if (ch == '[') {
                mode = MODE_CSI;
                csi_buffer[0] = '\033';
                csi_buffer[1] = '[';
                csi_len = 2;
            } else if (ch == ']') {
                mode = MODE_OSC;
                csi_buffer[0] = '\033';
                csi_buffer[1] = ']';
                csi_len = 2;
            } else if (ch == '\033') {
                cbuffer_push(cur_history_buf(), '\033');
            } else {
                kbd_state_handle_esc(&server_kbd, data[i]);
                if (ch == 'c') {
                    alter_buffer.len = 0;
                    alter_buffer.start = 0;
                }
                mode = MODE_NORMAL;
                cbuffer_push(cur_history_buf(), '\033');
                cbuffer_push(cur_history_buf(), data[i]);
            }
            break;
        case MODE_CSI:
            assert(csi_len >= 2);
            if (ch == '\033') {
                cbuffer_write(cur_history_buf(), csi_buffer, (int)csi_len);
                csi_len = 0;
                mode = MODE_ESC;
                break;
            }
            csi_buffer[csi_len++] = data[i];
            if (ch >= 0x40 && ch <= 0x7e) {
                mode = MODE_NORMAL;
                int was_alt = server_kbd.in_alt_screen;
                int kbd_ret = kbd_state_handle_csi(&server_kbd, csi_buffer, csi_len);
                if (kbd_ret != 0) {
                    // Keyboard protocol set/query tracked in server_kbd; omit from history
                    csi_len = 0;
                } else if (!was_alt && server_kbd.in_alt_screen) {
                    if (is_alt_enter(csi_buffer, csi_len)) {
                        memcpy(alt_enter_seq, csi_buffer, csi_len);
                        alt_enter_seq_len = csi_len;
                    } else {
                        memcpy(alt_enter_seq, "\033[?1049h", 8);
                        alt_enter_seq_len = 8;
                    }
                    csi_len = 0;
                } else if (was_alt && !server_kbd.in_alt_screen) {
                    alter_buffer.len = 0;
                    alter_buffer.start = 0;
                    csi_len = 0;
                } else if (is_alt_enter(csi_buffer, csi_len) || is_alt_leave(csi_buffer, csi_len)) {
                    csi_len = 0;
                } else if (ch == 'c' ||
                           (ch == 'q' && csi_len >= 4 && memcmp(csi_buffer, "\033[>", 3) == 0) ||
                           (csi_len == 4 && memcmp(csi_buffer, "\033[6n", 4) == 0) ||
                           (csi_len == 4 && memcmp(csi_buffer, "\033[5n", 4) == 0)) {
                    csi_len = 0;
                } else if (csi_len == 4 && memcmp(csi_buffer, "\033[3J", 4) == 0) {
                    struct cbuffer* cb = cur_history_buf();
                    cb->len = 0;
                    cb->start = 0;
                }
                cbuffer_write(cur_history_buf(), csi_buffer, (int)csi_len);
                csi_len = 0;
            } else if (csi_len >= sizeof(csi_buffer)) {
                cbuffer_write(cur_history_buf(), csi_buffer, (int)csi_len);
                csi_len = 0;
                mode = MODE_NORMAL;
            }
            break;
        case MODE_OSC:
            assert(csi_len >= 2);
            csi_buffer[csi_len++] = data[i];
            if ((ch == '\007' && csi_len >= 3) ||
                (ch == '\\' && csi_len >= 4 && csi_buffer[csi_len - 2] == '\033')) {
                if ((ch == '\007' && csi_len >= 4 && csi_buffer[csi_len - 2] == '?') ||
                    (ch == '\\' && csi_len >= 5 && csi_buffer[csi_len - 3] == '?')) {
                    csi_len = 0;
                }
                cbuffer_write(cur_history_buf(), csi_buffer, (int)csi_len);
                mode = MODE_NORMAL;
                csi_len = 0;
            } else if (csi_len >= sizeof(csi_buffer)) {
                cbuffer_write(cur_history_buf(), csi_buffer, (int)csi_len);
                csi_len = 0;
                mode = MODE_NORMAL;
            }
            break;
        case MODE_ZMODEM_1:
            if (ch == 'B') {
                mode = MODE_ZMODEM_2;
            } else {
                mode = MODE_NORMAL;
                cbuffer_push(cur_history_buf(), '\x18');
                i--;
            }
            break;
        case MODE_ZMODEM_2:
            if (ch == '0') {
                mode = MODE_ZMODEM_3;
            } else {
                mode = MODE_NORMAL;
                cbuffer_write(cur_history_buf(), "\x18""B", 2);
                i--;
            }
            break;
        case MODE_ZMODEM_3:
            if (ch == '0' || ch == '1') {
                mode = MODE_ZMODEM;
            } else {
                mode = MODE_NORMAL;
                cbuffer_write(cur_history_buf(), "\x18""B0", 3);
                i--;
            }
            break;
        case MODE_ZMODEM:
            if (ch == '\033') {
                mode = MODE_ESC;
            }
            break;
        }
    }
}

static void replay_cbuffer(struct cbuffer* cb, history_emit_fn emit, void* ctx) {
    char chunk[4096];
    size_t off = 0;
    while (off < cb->len) {
        int n = cbuffer_read(cb, chunk, (off_t)off, sizeof(chunk));
        if (n <= 0) break;
        emit(chunk, (size_t)n, ctx);
        off += (size_t)n;
    }
}

size_t history_replay(history_emit_fn emit, void* ctx) {
    char kbd_buf[128];
    size_t total = main_buffer.len;

    replay_cbuffer(&main_buffer, emit, ctx);

    size_t n = kbd_format_restore_kitty(&server_kbd, 0, kbd_buf, sizeof(kbd_buf));
    if (n > 0) emit(kbd_buf, n, ctx);

    if (server_kbd.in_alt_screen) {
        emit(alt_enter_seq, alt_enter_seq_len, ctx);
        replay_cbuffer(&alter_buffer, emit, ctx);
        total += alter_buffer.len;
        n = kbd_format_restore_kitty(&server_kbd, 1, kbd_buf, sizeof(kbd_buf));
        if (n > 0) emit(kbd_buf, n, ctx);
    }

    n = kbd_format_restore_mok(&server_kbd, kbd_buf, sizeof(kbd_buf));
    if (n > 0) emit(kbd_buf, n, ctx);

    n = kbd_format_restore_dec_modes(&server_kbd, kbd_buf, sizeof(kbd_buf));
    if (n > 0) emit(kbd_buf, n, ctx);

    return total;
}
