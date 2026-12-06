#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <signal.h>
#include <sys/epoll.h>
#include <stdarg.h>

#define SOCK_CHAT   "/tmp/chat.sock"
#define BACKLOG     5
#define MAX_EVENTS  10
#define MAX_CLIENTS 3
#define NAME_LEN    32
#define BUF_SIZE    256

struct client {
    int  fd;              // -1 = empty slot
    char name[NAME_LEN];  // "" = not registered yet
    char   inbuf[BUF_SIZE];   // bytes received from this client, not processed yet
    size_t inlen;             // how many bytes are waiting in inbuf
};

volatile sig_atomic_t stop = 0;

void signal_handler(int sig) {
    (void)sig; // Unused parameter
    stop = 1;
}

// Write ALL len bytes to fd. write() may write only part of the data
// (a "short write"), so keep writing the rest until everything is sent.
// Returns 0 on success, -1 on error.
static int write_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;                       // how many bytes were written so far
    while (sent < len) {
        ssize_t w = write(fd, buf + sent, len - sent);   // try to write what is left
        if (w == -1) {
            if (errno == EINTR) {
                continue;                  // interrupted by a signal: just try again
            }
            return -1;                     // real error
        }
        sent += (size_t)w;                 // move forward by what was actually written
    }
    return 0;
}

// Print a formatted message (like printf) to every registered client
// except except_fd (-1 = send to all)
void broadcast(struct client *clients, int except_fd, const char *message_format, ...) {
    // 1. Build the message once, into a local buffer
    char out[NAME_LEN + BUF_SIZE + 32];
    va_list args;
    va_start(args, message_format);
    int len = vsnprintf(out, sizeof(out), message_format, args);
    va_end(args);
    if (len < 0) {
        return;
    }
    if ((size_t)len >= sizeof(out)) {
        len = sizeof(out) - 1;              // message was cut to fit the buffer
    }

    // 2. Send it to every registered client except the sender
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd == -1)           continue;   // empty slot
        if (clients[i].fd == except_fd)    continue;   // don't send back to the sender
        if (clients[i].name[0] == '\0')    continue;   // not registered yet

        if (write_all(clients[i].fd, out, (size_t)len) == -1) {
            perror("write");
        }
    }
}

// Handle ONE complete line (without the '\n') that came from client idx
void handle_line(struct client *clients, int idx, char *line) {
    struct client *c = &clients[idx];

    line[strcspn(line, "\r")] = '\0';   // remove '\r' if the sender used "\r\n"
    if (line[0] == '\0') {
        return;                          // empty line: ignore
    }

    if (c->name[0] == '\0') {
        // First line = username -> announce join
        strncpy(c->name, line, NAME_LEN - 1);
        c->name[NAME_LEN - 1] = '\0';
        printf("Registered: %s\n", c->name);
        broadcast(clients, c->fd, "*** %s joined ***\n", c->name);
    } else {
        // Chat message -> forward to everyone else
        broadcast(clients, c->fd, "%s: %s\n", c->name, line);
    }
}

int main(void) {

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);   // writing to a closed client must not kill the server

    int sock_server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock_server == -1) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_CHAT, sizeof(addr.sun_path) - 1);

    if (unlink(SOCK_CHAT) == -1 && errno != ENOENT) {
        perror("unlink");
        close(sock_server);
        return 1;
    }

    if (bind(sock_server, (struct sockaddr *)&addr, sizeof(struct sockaddr_un)) == -1) {
        perror("bind");
        close(sock_server);
        return 1;
    }

    if (listen(sock_server, BACKLOG) == -1) {
        perror("listen");
        close(sock_server);
        unlink(SOCK_CHAT);
        return 1;
    }

    struct epoll_event epoll_ev;
    memset(&epoll_ev, 0, sizeof(epoll_ev));
    epoll_ev.events = EPOLLIN;
    epoll_ev.data.fd = sock_server;

    int epfd = epoll_create1(0);
    if (epfd == -1) {
        perror("epoll create");
        close(sock_server);
        unlink(SOCK_CHAT);
        return 1;
    }

    if (epoll_ctl(epfd, EPOLL_CTL_ADD, sock_server, &epoll_ev) == -1) {
        perror("epoll_ctl");
        close(sock_server);
        unlink(SOCK_CHAT);
        close(epfd);
        return 1;
    }

    struct epoll_event epoll_array[MAX_EVENTS];
    struct client clients[MAX_CLIENTS];
    int num_clients = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;          // no client
        clients[i].name[0] = '\0';   // not registered yet
        clients[i].inlen = 0;        // empty buffer
    }

    printf("Server listening on %s\n", SOCK_CHAT);

    while (!stop) {

        int n = epoll_wait(epfd, epoll_array, MAX_EVENTS, -1);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; i++) {
            int fd = epoll_array[i].data.fd;   // who rang?

            if (fd == sock_server) {
                // ---------- New client ----------
                int client_fd = accept(sock_server, NULL, NULL);
                if (client_fd == -1) {
                    if (errno == EINTR) {
                        continue;
                    }
                    perror("accept");
                    continue;
                }

                if (num_clients >= MAX_CLIENTS) {
                    printf("Maximum clients reached. Rejecting new connection.\n");
                    const char *full_msg = "Server is full, try again later\n";
                    write_all(client_fd, full_msg, strlen(full_msg));
                    close(client_fd);
                    continue;
                }

                struct epoll_event client_ev;
                memset(&client_ev, 0, sizeof(client_ev));
                client_ev.events = EPOLLIN;
                client_ev.data.fd = client_fd;
                if (epoll_ctl(epfd, EPOLL_CTL_ADD, client_fd, &client_ev) == -1) {
                    perror("epoll_ctl add client");
                    close(client_fd);
                    continue;
                }

                for (int j = 0; j < MAX_CLIENTS; j++) {
                    if (clients[j].fd == -1) {
                        clients[j].fd = client_fd;
                        clients[j].name[0] = '\0';
                        clients[j].inlen = 0;
                        num_clients++;
                        break;
                    }
                }
                printf("Client connected (fd %d)\n", client_fd);

            } else {
                // ---------- Data from an existing client ----------

                // Find this client's slot (we need it before read: each client has its own buffer)
                int idx = -1;
                for (int j = 0; j < MAX_CLIENTS; j++) {
                    if (clients[j].fd == fd) {
                        idx = j;
                        break;
                    }
                }
                if (idx == -1) {
                    continue;   // should not happen
                }
                struct client *c = &clients[idx];

                // Append the new bytes AFTER what is already waiting in this client's buffer
                ssize_t bytes_read = read(fd, c->inbuf + c->inlen, BUF_SIZE - 1 - c->inlen);

                if (bytes_read > 0) {
                    c->inlen += bytes_read;

                    // Take out every complete line (ending with '\n')
                    c->inbuf[c->inlen] = '\0';          // make the buffer a string
                    char *line = c->inbuf;              // the first line starts at the beginning
                    char *nl;

                    while ((nl = strchr(line, '\n')) != NULL) {
                        *nl = '\0';                     // cut the line where the '\n' was
                        handle_line(clients, idx, line);
                        line = nl + 1;                  // the next line starts after the '\n'
                    }

                    // Keep the unfinished part (no '\n' yet) at the start of the buffer
                    size_t left = strlen(line);
                    memmove(c->inbuf, line, left);
                    c->inlen = left;

                    // Buffer full and still no '\n': treat what we have as one line
                    if (c->inlen == BUF_SIZE - 1) {
                        c->inbuf[c->inlen] = '\0';
                        handle_line(clients, idx, c->inbuf);
                        c->inlen = 0;
                    }

                } else {
                    // bytes_read == 0 (disconnected) or -1 (error) -> remove client
                    if (bytes_read == -1) {
                        perror("read");
                    }
                    printf("Client disconnected (fd %d)\n", fd);
                    close(fd);

                    for (int j = 0; j < MAX_CLIENTS; j++) {
                        if (clients[j].fd == fd) {
                            // Announce first (while the name still exists), then clear the slot
                            if (clients[j].name[0] != '\0') {
                                broadcast(clients, fd, "*** %s left ***\n", clients[j].name);
                            }
                            clients[j].fd = -1;
                            clients[j].name[0] = '\0';
                            clients[j].inlen = 0;
                            num_clients--;
                            break;
                        }
                    }
                }
            }
        }
    }

    // Close all clients that are still connected
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd != -1) {
            close(clients[i].fd);
            clients[i].fd = -1;
        }
    }

    close(epfd);
    close(sock_server);
    unlink(SOCK_CHAT);
    printf("\nServer stopped, socket file removed.\n");
    return 0;
}
