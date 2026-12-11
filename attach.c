#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <string.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/epoll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>

#include "pin.h"
#include "kbd.h"


static void resize(const struct termios* old_termios_p){
    struct termios new;
    memcpy(&new, old_termios_p, sizeof(new));
	new.c_cflag |= (CLOCAL | CREAD);
	new.c_lflag &= ~(ICANON | ECHO | ECHOE | ISIG);
	/* Users report:
	 *	The resize command messes up the terminal.
	 *	In my case it looks like it is hanging and
	 *	I need to press ctrl-c to get a prompt.
	 *	Actually the program does not hang but just
	 *	the terminal is messed up.
	 * Replaced TCSANOW with TCSAFLUSH:
	 * "the change occurs after all output written to fd
	 * has been transmitted, and all input that has been
	 * received but not read will be discarded before
	 * the change is made.
	 */
	tcsetattr(STDERR_FILENO, TCSAFLUSH, &new);

	/* save_cursor_pos 7
	 * scroll_whole_screen [r
	 * put_cursor_waaaay_off [$x;$yH
	 * get_cursor_pos [6n
	 * restore_cursor_pos 8
	 */ 
    struct winsize w = { 0, 0, 0, 0 };
	fprintf(stderr, ESC"7" ESC"[r" ESC"[999;999H" ESC"[6n");
    //BUG: death by signal won't restore termios
	scanf(ESC"[%hu;%huR", &w.ws_row, &w.ws_col);
	fprintf(stderr, ESC"8");

	/* BTW, other versions of resize recalculate w.ws_xpixel, ws.ws_ypixel
	 * by calculating character cell HxW from old values
	 * (gotten via TIOCGWINSZ) and recomputing *pixel values */
	ioctl(STDERR_FILENO, TIOCSWINSZ, &w);
    tcsetattr(STDERR_FILENO, TCSANOW, old_termios_p);
}

static int set_console(const struct termios* org_ops){
    if(isatty(STDOUT_FILENO) == 0){
        return 0;
    }
    struct termios term;
    memcpy(&term, org_ops, sizeof(struct termios));
    cfmakeraw(&term);
    if(tcsetattr(STDOUT_FILENO, TCSAFLUSH, &term)){
        perror("tcsetattr");
        return 1;
    }
    tcflush(STDIN_FILENO, TCIFLUSH);
    return 0;
}



static void write_all(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w > 0) {
            off += (size_t)w;
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static void emit_kbd_reset(const struct kbd_state* kbd, int is_detach) {
    char reset[256];
    size_t len = kbd_format_reset(kbd, is_detach, reset, sizeof(reset));
    if (len > 0) {
        fwrite(reset, 1, len, stdout);
        fflush(stdout);
    }
}

int attach(const char* path) {
    // connect to the unix domain socket
    if(!isatty(STDIN_FILENO)){
        fprintf(stderr, "stdin is not a tty\n");
        return 1;
    }

    struct termios org_ops;
    struct winsize ws;
    if(tcgetattr(STDOUT_FILENO, &org_ops)){
        errExit("tcgetattr");
    }
    resize(&org_ops);
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws);

    int cfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (cfd == -1) {
        errExit("socket");
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(struct sockaddr_un));
    addr.sun_family = AF_UNIX;
    socklen_t addr_len;
    if (path[0] == '@') {
        // Abstract namespace socket: first byte is null, rest is the name
        addr.sun_path[0] = '\0';
        strncpy(addr.sun_path + 1, path + 1, sizeof(addr.sun_path) - 2);
        addr_len = offsetof(struct sockaddr_un, sun_path) + strlen(path);
    } else {
        strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
        addr_len = sizeof(struct sockaddr_un);
    }
    if (connect(cfd, (struct sockaddr*)&addr, addr_len) == -1) {
        errExit("connect");
    }
    printf("connected to %s\n", path);
    //send initial window size
    char buf[MAX_MSG_SIZE];
    int n = read(cfd, buf, sizeof(buf));
    if (n < sizeof(struct message)) {
        fprintf(stderr, "failed to read accept\n");
        return -2;
    }
    struct message* msg = (struct message*)buf;
    if(msg->type != MSG_TYPE_ACCEPT) {
        fprintf(stderr, "failed to reuse connection: %d\n", msg->type);
        return -3;
    }
    //send size, ignore errors here
    msg->type = MSG_TYPE_WSIZE;
    msg->len = sizeof(struct winsize);
    memcpy(msg->data, &ws, sizeof(struct winsize));
    write(cfd, buf, sizeof(struct message) + sizeof(struct winsize));

    //epoll copy stdin to sfd and sfd to stdout
    int efd = epoll_create1(SOCK_CLOEXEC);
    if (efd == -1) {
        errExit("epoll_create1");
    }
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.fd = STDIN_FILENO;
    if (epoll_ctl(efd, EPOLL_CTL_ADD, STDIN_FILENO, &ev) == -1) {
        errExit("epoll add stdin");
    }
    ev.data.fd = cfd;
    if (epoll_ctl(efd, EPOLL_CTL_ADD, cfd, &ev) == -1) {
        errExit("epoll add cfd");
        return 1;
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGWINCH);

    /* Block signals so that they aren't handled
        according to their default dispositions. */
    if (sigprocmask(SIG_BLOCK, &mask, NULL) == -1)
        errExit("sigprocmask");

    int sfd = signalfd(-1, &mask, SOCK_CLOEXEC);
    if (sfd == -1)
        errExit("signalfd");

    ev.data.fd = sfd;
    ev.events = EPOLLIN;
    if(epoll_ctl(efd, EPOLL_CTL_ADD, sfd, &ev)){
        errExit("epoll add signal");
    }

    int logfd = -1;
    //logfd = open("log", O_CREAT | O_WRONLY | O_TRUNC, 0644);

    struct signalfd_siginfo fdsi = {0};
    struct kbd_state kbd;
    kbd_state_init(&kbd);
    set_console(&org_ops);
    while (1) {
        struct epoll_event events[10];
        int n = epoll_wait(efd, events, 10, -1);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            break;
        }
        for (int i = 0; i < n; i++) {
            if (events[i].events & (EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
                goto ret;
            }
            int fd = events[i].data.fd;
            if(fd == STDIN_FILENO) {
                char raw[MAX_DATA_SIZE];
                int n = read(fd, raw, sizeof(raw));
                if (n == -1) {
                    perror("read from stdin");
                    continue;
                }
                if (n == 0) {
                    goto ret;
                }
                char buf[MAX_MSG_SIZE];
                struct message* msg = (struct message*)buf;
                size_t fwd_len = 0;
                int detached = kbd_scan_detach(&kbd, raw, (size_t)n, msg->data, &fwd_len);
                if (fwd_len > 0) {
                    msg->type = MSG_TYPE_DATA;
                    msg->len = (int)fwd_len;
                    write(cfd, buf, sizeof(struct message) + fwd_len);
                }
                if (detached) {
                    goto ret;
                }
            }
            if(fd == cfd){
                char buf[MAX_MSG_SIZE];
                int n = read(fd, buf, sizeof(buf));
                if (n == -1) {
                    perror("read from socket");
                    continue;
                }
                if (n == 0) {
                    goto ret;
                }
                if ((size_t)n < sizeof(struct message)) {
                    continue;
                }
                struct message* msg = (struct message*)buf;
                if (msg->type == MSG_TYPE_DATA) {
                    if (msg->len > 0 && sizeof(struct message) + (size_t)msg->len <= (size_t)n) {
                        kbd_state_feed(&kbd, msg->data, (size_t)msg->len);
                        write_all(STDOUT_FILENO, msg->data, (size_t)msg->len);
                        //save to logfile for debug
                        if(logfd > 0){
                            write_all(logfd, msg->data, (size_t)msg->len);
                        }
                    }
                }
                if (msg->type == MSG_TYPE_EXIT) {
                    if ((size_t)n >= sizeof(struct message) + sizeof(struct signalfd_siginfo)) {
                        memcpy(&fdsi, msg->data, sizeof(struct signalfd_siginfo));
                    }
                    goto ret;
                }
                if (msg->type == MSG_TYPE_ERROR) {
                    fprintf(stderr, "already attached");
                    goto ret;
                }
            }
            if (fd == sfd) {
                struct signalfd_siginfo fdsi;
                ssize_t s = read(sfd, &fdsi, sizeof(struct signalfd_siginfo));
                if (s != sizeof(struct signalfd_siginfo))
                    goto ret;
                if (fdsi.ssi_signo == SIGWINCH) {
                    struct winsize size;
                    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) < 0) {
                        perror("ioctl TIOCGWINSZ");
                        continue;
                    }
                    char buf[MAX_MSG_SIZE];
                    struct message* msg = (struct message*)buf;
                    msg->type = MSG_TYPE_WSIZE;
                    msg->len = sizeof(struct winsize);
                    memcpy(msg->data, &size, sizeof(struct winsize));
                    write(cfd, buf, sizeof(struct message) + sizeof(struct winsize));
                }
            }
        }
    }
ret:
    tcsetattr(STDOUT_FILENO, TCSANOW, &org_ops);
    close(sfd);
    close(cfd);
    close(efd);
    close(logfd);

    if (fdsi.ssi_code == CLD_EXITED) {
        emit_kbd_reset(&kbd, 0);
        printf("\nexited, code=%d\n", fdsi.ssi_status);
    } else if (fdsi.ssi_code == CLD_KILLED) {
        emit_kbd_reset(&kbd, 0);
        printf("\nkilled by signal %d\n", fdsi.ssi_status);
    } else if (fdsi.ssi_code == CLD_DUMPED) {
        emit_kbd_reset(&kbd, 0);
        printf("\nkilled by signal %d (core dumped)\n", fdsi.ssi_status);
    } else if(fdsi.ssi_pid) {
        emit_kbd_reset(&kbd, 0);
        printf("\nsig code=%d,status=%d\n", fdsi.ssi_code, fdsi.ssi_status);
    } else {
        emit_kbd_reset(&kbd, 1);
        printf("Detached\n");
        fflush(stdout);
    }
    return fdsi.ssi_status;
}
