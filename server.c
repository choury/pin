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


static void server_emit_data(const char* data, size_t len, void* ctx) {
    int client_fd = *(int*)ctx;
    char buff[MAX_MSG_SIZE];
    struct message* hmsg = (struct message*)buff;
    size_t sent = 0;
    while (sent < len) {
        size_t chunk = MIN(len - sent, MAX_DATA_SIZE);
        hmsg->type = MSG_TYPE_DATA;
        hmsg->len = (int)chunk;
        memcpy(hmsg->data, data + sent, chunk);
        write(client_fd, buff, sizeof(struct message) + chunk);
        sent += chunk;
    }
}

int server_send_history(int client_fd) {
    struct message msg = { .type = MSG_TYPE_ACCEPT, .len = 0 };
    write(client_fd, &msg, sizeof(msg));

    size_t total = history_replay(server_emit_data, &client_fd);
    printf("sent history, size: %zu\n", total);
    return 0;
}

int server_handle_client(int client_fd, int pty_master) {
    char buff[MAX_MSG_SIZE];
    int ret = read(client_fd, buff, sizeof(buff));
    if (ret <= 0) {
        return -1;
    }
    struct message* msg = (struct message*)buff;
    if (msg->type == MSG_TYPE_DATA) {
        write(pty_master, msg->data, msg->len);
    }else if (msg->type == MSG_TYPE_WSIZE) {
        struct winsize* ws = (struct winsize*)msg->data;
        ioctl(pty_master, TIOCSWINSZ, ws);
    }
    return 0;
}

int server_send_pty_data(int pty_master, int client_fd) {
    char buff[MAX_MSG_SIZE];
    struct message* msg = (struct message*)buff;
    int len = read(pty_master, msg->data, MAX_DATA_SIZE);
    if (len <= 0) {
        return -1;
    }
    add_history(msg->data, len);
    if (client_fd >= 0) {
        msg->type = MSG_TYPE_DATA;
        msg->len = len;
        write(client_fd, buff, sizeof(struct message) + len);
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
