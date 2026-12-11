/*
 * gcc main.c -lutil -o pin
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <getopt.h>
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sched.h>
#include <signal.h>
#include <pty.h>
#include <limits.h>
#include <sys/wait.h>

#include "pin.h"
#include "history.h"
#include "server.h"

struct init_args{
    int pty;
    char** argv;
    int argc;
    const char* socket;
};

static int init(void* data) {
    struct init_args *args = (struct init_args*)data;

    // Make the current process a new session leader
    setsid();

    dup2(args->pty, STDIN_FILENO);
    dup2(args->pty, STDOUT_FILENO);
    dup2(args->pty, STDERR_FILENO);

    // As the child is a session leader, set the controlling terminal to
    // be the slave side of the PTY (Mandatory for programs like the
    // shell to make them correctly manage their outputs)
    ioctl(0, TIOCSCTTY, 1);

    setenv("PIN_SOCK", args->socket, 1);
    if(execvpe(args->argv[0], args->argv, environ) <0 ){
        errExit("execve");
    }
    return 0;           /* Child terminates now */
}


static struct option long_options[] = {
    {"attach",    required_argument, 0, 'a'},
    {"socket",    required_argument, 0, 's'},
    {"foreground",no_argument,       0, 'f'},
    {"detach",    no_argument,       0,  0 },
    {0,           0,                 0,  0 }
};

#define STACK_SIZE (1024 * 1024)    /* Stack size for cloned child */

int main(int argc, char *argv[]) {
    const char* attach_socket = NULL;
    const char* custom_socket = NULL;
    int foreground = 0;
    int detach = 0;
    while (1) {
        int option_index = 0;

        int c = getopt_long(argc, argv, "a:s:f", long_options, &option_index);
        if (c == -1)
            break;
        if (c == '?'){
            fprintf(stderr, "Usage: %s [options...] command [args...]\n"
                            " -a/--attach <socket>\n"
                            " -s/--socket <socket>\n"
                            " -f/--foreground\n"
                            " --detach\n"
                            "\nSocket path can be a file path or an abstract namespace (prefixed with @)\n", argv[0]);
            return EXIT_FAILURE;
        }
        switch (c) {
        case 'a':
            printf("option -a/--attach with arg %s\n", optarg);
            attach_socket = optarg;
            break;
        case 's':
            printf("option -s/--socket with arg %s\n", optarg);
            custom_socket = optarg;
            break;
        case 'f':
            printf("option -f/--foreground\n");
            foreground = 1;
            detach = 1;
            break;
        case 0:
            if (strcmp(long_options[option_index].name, "detach") == 0) {
                printf("option --detach\n");
                detach = 1;
            }
            break;
        default:
            fprintf(stderr, "Unknown option: %c\n", c);
            return EXIT_FAILURE;
        }
    }
    if (getenv("PIN_SOCK")) {
        fprintf(stderr, "Can't execute pin inside pin session!\n");
        exit(-2);
    }
    if(attach_socket) {
        return attach(attach_socket);
    }
    struct init_args args = {};
    if(optind == argc){
        static char *default_argv[] = {NULL, NULL};
        default_argv[0] = getenv("SHELL");
        args.argc = 1;
        args.argv = default_argv;
    }else{
        args.argv = argv + optind;
        args.argc = argc - optind;
    }

    char path[PATH_MAX];
    if (custom_socket) {
        strncpy(path, custom_socket, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
    } else {
        //put sock file into $TMPDIR/pin-{uid}/ or /tmp/pin-{uid}/
        const char* tmpdir = getenv("TMPDIR");
        if (!tmpdir || tmpdir[0] == '\0') {
            tmpdir = "/tmp";
        }
        snprintf(path, sizeof(path), "%s/pin-%d", tmpdir, getuid());
        if(mkdir(path, 0700) < 0){
            if(errno != EEXIST){
                errExit("mkdir socket dir");
            }
        }

        //create unix socket {cmd}-{pid}.sock in socket dir
        sprintf(path + strlen(path), "/%s-%d.sock", basename(args.argv[0]), getpid());
    }
    if (!detach && fork() > 0) {
        close_extra_fds();
        wait(NULL);
        return attach(path);
    }
    int cfd = server_start(path, foreground);
    args.socket = path;

    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = 40;
    ws.ws_col = 80;

    int pty_master, pty_slave;
    // crate new pty
    if(openpty(&pty_master, &pty_slave, NULL, NULL, &ws) < 0){
        errExit("openpty");
    }

    int flags = fcntl(pty_master, F_GETFD);
    flags |= FD_CLOEXEC;
    fcntl(pty_master, F_SETFD, flags);

    int fl = fcntl(pty_master, F_GETFL);
    if (fl != -1) {
        fcntl(pty_master, F_SETFL, fl | O_NONBLOCK);
    }

    flags = fcntl(pty_slave, F_GETFD);
    flags |= FD_CLOEXEC;
    fcntl(pty_slave, F_SETFD, flags);

    args.pty = pty_slave;

    /* Allocate stack for child */
    char *stack = malloc(STACK_SIZE);
    if (stack == NULL)
        errExit("malloc");

    pid_t pid = clone(init, stack + STACK_SIZE, SIGCHLD, &args);
    if (pid == -1)
        errExit("clone");
    printf("clone() returned %ld\n", (long) pid);

    int efd = epoll_create1(SOCK_CLOEXEC);
    struct  epoll_event ev;
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.fd = pty_master;
    if(epoll_ctl(efd, EPOLL_CTL_ADD, pty_master, &ev)){
        errExit("epoll add pty");
    }

    ev.data.fd = cfd;
    if(epoll_ctl(efd, EPOLL_CTL_ADD, cfd, &ev)){
        errExit("epoll add socket");
    }

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);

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

    int client_fd = -1;
    uint32_t pty_events = EPOLLIN | EPOLLRDHUP;
    uint32_t client_events = 0;
    // copy date between stdin/stdout and childern's tty
    while(1){
        uint32_t want_pty_events = (EPOLLIN | EPOLLRDHUP) | (server_has_pty_pending() ? EPOLLOUT : 0);
        if (want_pty_events != pty_events) {
            ev.events = want_pty_events;
            ev.data.fd = pty_master;
            if (epoll_ctl(efd, EPOLL_CTL_MOD, pty_master, &ev) == 0) {
                pty_events = want_pty_events;
            }
        }
        if (client_fd >= 0) {
            uint32_t want_client_events = EPOLLRDHUP | (server_pty_queue_full() ? 0 : EPOLLIN);
            if (want_client_events != client_events) {
                ev.events = want_client_events;
                ev.data.fd = client_fd;
                if (epoll_ctl(efd, EPOLL_CTL_MOD, client_fd, &ev) == 0) {
                    client_events = want_client_events;
                }
            }
        }
        int n;
        struct  epoll_event evs[100];
        uint32_t timeout = -1;
        if((n = epoll_wait(efd, evs, sizeof(evs)/sizeof(struct epoll_event), timeout)) < 0){
            if(errno != EINTR){
                errExit("epoll_wait");
            }
            continue;
        }
        for(int i = 0; i< n; i++){
            int fd = evs[i].data.fd;
            if(fd == pty_master) {
                int pty_hup = (evs[i].events & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) != 0;
                if(evs[i].events & EPOLLIN) {
                    int max_reads = pty_hup ? -1 : 16;
                    while (max_reads != 0) {
                        int rc = server_send_pty_data(pty_master, &client_fd);
                        if (rc < 0) {
                            goto ret;
                        }
                        if (rc == 0) {
                            break;
                        }
                        if (max_reads > 0) {
                            max_reads--;
                        }
                    }
                }
                if(evs[i].events & EPOLLOUT) {
                    if(server_flush_pty(pty_master) < 0){
                        goto ret;
                    }
                }
                if(pty_hup){
                    goto ret;
                }
            } else if(fd == client_fd){
                int client_hup = (evs[i].events & (EPOLLHUP | EPOLLERR | EPOLLRDHUP)) != 0;
                if (evs[i].events & EPOLLIN) {
                    int rc = server_handle_client(fd, pty_master);
                    if (rc == -1) {
                        close(client_fd);
                        client_fd = -1;
                        continue;
                    }
                    if (rc < -1) {
                        goto ret;
                    }
                }
                if (client_hup) {
                    close(client_fd);
                    client_fd = -1;
                    continue;
                }
            }else if(fd == sfd){
                char buff[MAX_MSG_SIZE];
                struct message* msg = (struct message*)buff;
                ssize_t s = read(sfd, msg->data, sizeof(struct signalfd_siginfo));
                if (s != sizeof(struct signalfd_siginfo)) {
                    perror("read signalfd");
                    goto ret;
                }
                struct signalfd_siginfo* fdsi = (struct signalfd_siginfo*)msg->data;
                if (fdsi->ssi_signo == SIGCHLD) {
                    if(fdsi->ssi_pid != pid){
                        continue;
                    }
                    if(fdsi->ssi_code != CLD_EXITED && fdsi->ssi_code != CLD_KILLED && fdsi->ssi_code != CLD_DUMPED){
                        continue;
                    }
                    if(client_fd >= 0) {
                        msg->type = MSG_TYPE_EXIT;
                        msg->len = sizeof(struct signalfd_siginfo);
                        send(client_fd, buff, sizeof(struct message) + sizeof(struct signalfd_siginfo), MSG_NOSIGNAL);
                    }
                    goto ret;
                }
                if ((fdsi->ssi_signo == SIGTERM) || (fdsi->ssi_signo == SIGINT)) {
                    //send signal to child
                    kill(pid, fdsi->ssi_signo);
                }
            } else if(fd == cfd){
                int nfd = accept(fd, NULL, NULL);
                if(nfd < 0){
                    perror("accept socket");
                    continue;
                }
                if(client_fd >= 0) {
                    //send error if one client already connected
                    struct message msg;
                    msg.type = MSG_TYPE_ERROR;
                    msg.len = 0;
                    send(nfd, &msg, sizeof(msg), MSG_NOSIGNAL);
                    close(nfd);
                    continue;
                }
                if (server_send_history(nfd) < 0) {
                    close(nfd);
                    continue;
                }
                client_fd = nfd;
                client_events = EPOLLRDHUP | (server_pty_queue_full() ? 0 : EPOLLIN);
                ev.data.fd = nfd;
                ev.events = client_events;
                if(epoll_ctl(efd, EPOLL_CTL_ADD, client_fd, &ev)){
                    perror("epoll add client");
                    close(client_fd);
                    client_fd = -1;
                    continue;
                }
            }
        }
    }
ret:
    if (client_fd >= 0) {
        close(client_fd);
    }
    close(pty_master);
    close(pty_slave);
    close(sfd);
    close(cfd);
    close(efd);
    // Only unlink filesystem sockets, not abstract namespace sockets
    if (path[0] != '@') {
        unlink(path);
    }
    return 0;
}
