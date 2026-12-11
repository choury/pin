#pragma once

// Send accept message and history to a new client, returns 0 normal, -1 on send error
int server_send_history(int client_fd);

// Handle message from client, returns 0 normal, -1 client disconnect, -2 fatal pty error
int server_handle_client(int client_fd, int pty_master);

// Flush any queued client->pty bytes, returns 0 normal, -1 on error
int server_flush_pty(int pty_master);

// Return non-zero if there are queued client->pty bytes waiting for EPOLLOUT
int server_has_pty_pending(void);

// Return non-zero if client->pty queue reached high-water mark (apply backpressure)
int server_pty_queue_full(void);

// Read from pty_master, record history, and forward to client (closes *client_fd on send error)
// Returns bytes read (>0), 0 on EAGAIN/EINTR, or -1 on pty error/EOF
int server_send_pty_data(int pty_master, int* client_fd);


// Close all fds >= 3
void close_extra_fds(void);

// Create socket and daemonize, returns listen_fd
int server_start(const char* path, int foreground);
