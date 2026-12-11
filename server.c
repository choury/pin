#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <limits.h>
#include <stddef.h>

#include "pin.h"
#include "history.h"
#include "server.h"


void close_extra_fds(void) {
    // Try close_range() first (Linux 5.9+)
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3, ~0U, 0) == 0) {
        return;
    }
    // Fallback if syscall not supported
    if (errno != ENOSYS) {
        return; // Other error, still done
    }
#endif
    // Fallback: close fds manually
    for (int i = 3; i <= 1024; i++) {
        close(i);
    }
}


#define PTY_QUEUE_HIGH_WATER (256 * 1024)

static int send_packet(int fd, const void* buf, size_t len) {
    while (1) {
        ssize_t n = send(fd, buf, len, MSG_NOSIGNAL);
        if (n >= 0) {
            return (size_t)n == len ? 0 : -1;
        }
        if (errno == EINTR) {
            continue;
        }
        return -1;
    }
}

struct emit_ctx {
    int client_fd;
    int err;
};

static void server_emit_data(const char* data, size_t len, void* ctx) {
    struct emit_ctx* ec = (struct emit_ctx*)ctx;
    if (ec->err) return;
    char buff[MAX_MSG_SIZE];
    struct message* hmsg = (struct message*)buff;
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = MIN(len - sent, MAX_DATA_SIZE);
        hmsg->type = MSG_TYPE_DATA;
        hmsg->len = (int)chunk;
        memcpy(hmsg->data, data + sent, chunk);
        if (send_packet(ec->client_fd, buff, sizeof(struct message) + chunk) < 0) {
            ec->err = 1;
            return;
        }
        sent += chunk;
    }
}

int server_send_history(int client_fd) {
    struct message msg = { .type = MSG_TYPE_ACCEPT, .len = 0 };
    if (send_packet(client_fd, &msg, sizeof(msg)) < 0) {
        return -1;
    }

    struct emit_ctx ec = { .client_fd = client_fd, .err = 0 };
    size_t total = history_replay(server_emit_data, &ec);
    if (ec.err) {
        return -1;
    }
    printf("sent history, size: %zu\n", total);
    return 0;
}

static char* pty_out_buf = NULL;
static size_t pty_out_off = 0;
static size_t pty_out_len = 0;
static size_t pty_out_cap = 0;

int server_has_pty_pending(void) {
    return pty_out_off < pty_out_len;
}

int server_pty_queue_full(void) {
    return (pty_out_len - pty_out_off) >= PTY_QUEUE_HIGH_WATER;
}

static ssize_t write_nb(int fd, const char* data, size_t len) {
    size_t written = 0;
    while (written < len) {
        ssize_t w = write(fd, data + written, len - written);
        if (w > 0) {
            written += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            return -1;
        }
    }
    return (ssize_t)written;
}

static int pty_queue_append(const char* data, size_t len) {
    if (pty_out_off > 0 && pty_out_len + len > pty_out_cap) {
        size_t pending = pty_out_len - pty_out_off;
        memmove(pty_out_buf, pty_out_buf + pty_out_off, pending);
        pty_out_off = 0;
        pty_out_len = pending;
    }
    if (pty_out_len + len > pty_out_cap) {
        size_t new_cap = pty_out_cap ? pty_out_cap : 4096;
        while (new_cap < pty_out_len + len) {
            new_cap *= 2;
        }
        char* nb = realloc(pty_out_buf, new_cap);
        if (!nb) return -1;
        pty_out_buf = nb;
        pty_out_cap = new_cap;
    }
    memcpy(pty_out_buf + pty_out_len, data, len);
    pty_out_len += len;
    return 0;
}

int server_flush_pty(int pty_master) {
    ssize_t w = write_nb(pty_master, pty_out_buf + pty_out_off, pty_out_len - pty_out_off);
    if (w < 0) return -1;
    pty_out_off += (size_t)w;
    if (pty_out_off == pty_out_len) {
        pty_out_off = 0;
        pty_out_len = 0;
    }
    return 0;
}

static int server_write_pty(int pty_master, const char* data, size_t len) {
    size_t written = 0;
    if (!server_has_pty_pending()) {
        ssize_t w = write_nb(pty_master, data, len);
        if (w < 0) return -2;
        written = (size_t)w;
    }
    if (written < len) {
        if (pty_queue_append(data + written, len - written) < 0) {
            return -1;
        }
    }
    return 0;
}

int server_handle_client(int client_fd, int pty_master) {
    char buff[MAX_MSG_SIZE];
    int ret = read(client_fd, buff, sizeof(buff));
    if (ret < 0 && errno == EINTR) {
        return 0;
    }
    if (ret <= 0) {
        return -1;
    }
    if ((size_t)ret < sizeof(struct message)) {
        return 0;
    }
    struct message* msg = (struct message*)buff;
    if (msg->type == MSG_TYPE_DATA) {
        if (msg->len > 0 && sizeof(struct message) + (size_t)msg->len <= (size_t)ret) {
            int wrc = server_write_pty(pty_master, msg->data, (size_t)msg->len);
            if (wrc < 0) {
                return wrc;
            }
        }
    } else if (msg->type == MSG_TYPE_WSIZE) {
        if ((size_t)ret >= sizeof(struct message) + sizeof(struct winsize)) {
            struct winsize* ws = (struct winsize*)msg->data;
            ioctl(pty_master, TIOCSWINSZ, ws);
        }
    }
    return 0;
}

int server_send_pty_data(int pty_master, int* client_fd) {
    char buff[MAX_MSG_SIZE];
    struct message* msg = (struct message*)buff;
    int len = read(pty_master, msg->data, MAX_DATA_SIZE);
    if (len < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return 0;
        }
        return -1;
    }
    if (len == 0) {
        return -1;
    }
    add_history(msg->data, len);
    if (*client_fd >= 0) {
        msg->type = MSG_TYPE_DATA;
        msg->len = len;
        if (send_packet(*client_fd, buff, sizeof(struct message) + len) < 0) {
            close(*client_fd);
            *client_fd = -1;
        }
    }
    return len;
}


int server_start(const char* path, int foreground) {
    int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listen_fd == -1) {
        errExit("create socket");
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(struct sockaddr_un));
    addr.sun_family = AF_UNIX;
    socklen_t addr_len;
    if (path[0] == '@') {
        // Abstract namespace socket: first byte is null, rest is the name
        addr.sun_path[0] = '\0';
        strncpy(addr.sun_path + 1, path + 1, sizeof(addr.sun_path) - 2);
        addr_len = offsetof(struct sockaddr_un, sun_path) + strlen(path);  // strlen('@name') = 1 + name_len, but sun_path[0] is null so total = offset + name_len + 1 = offset + strlen(path)
    } else {
        strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
        addr_len = sizeof(struct sockaddr_un);
    }
    if (bind(listen_fd, (struct sockaddr*)&addr, addr_len) == -1) {
        errExit("bind socket");
    }
    if (listen(listen_fd, 5) == -1) {
        errExit("listen socket");
    }
    printf("socket path: %s\n", path);

    // Become subreaper so we receive SIGCHLD for orphaned children
    // after daemon() re-parents us
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    if (!foreground) {
        daemon(1, 0);
    }
    init_history();
    return listen_fd;
}
