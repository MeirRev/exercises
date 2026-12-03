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
};

volatile sig_atomic_t stop = 0;

void signal_handler(int sig) {
    (void)sig; // Unused parameter
    stop = 1;
}

// Print a formatted message (like printf) to every registered client
// except except_fd (-1 = send to all)
void broadcast(struct client *clients, int except_fd, const char *message_format, ...) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd == -1)           continue;   // empty slot
        if (clients[i].fd == except_fd)    continue;   // don't send back to the sender
        if (clients[i].name[0] == '\0')    continue;   // not registered yet

        va_list args;
        va_start(args, message_format);
        vdprintf(clients[i].fd, message_format, args);            // printf into the client's socket
        va_end(args);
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
    char buffer[BUF_SIZE];
    struct client clients[MAX_CLIENTS];
    int num_clients = 0;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        clients[i].fd = -1;          // no client
        clients[i].name[0] = '\0';   // not registered yet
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
                    dprintf(client_fd, "Server is full, try again later\n");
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
                        num_clients++;
                        break;
                    }
                }
                printf("Client connected (fd %d)\n", client_fd);

            } else {
                // ---------- Message from an existing client ----------
                ssize_t bytes_read = read(fd, buffer, sizeof(buffer) - 1);

                if (bytes_read > 0) {
                    buffer[bytes_read] = '\0';                // make it a string
                    buffer[strcspn(buffer, "\r\n")] = '\0';   // strip newline

                    // Find this client's slot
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

                    if (buffer[0] == '\0') {
                        continue;   // empty line: ignore
                    }

                    if (clients[idx].name[0] == '\0') {
                        // First message = username -> announce join
                        strncpy(clients[idx].name, buffer, NAME_LEN - 1);
                        clients[idx].name[NAME_LEN - 1] = '\0';
                        printf("Registered: %s\n", clients[idx].name);

                        broadcast(clients, fd, "*** %s joined ***\n", clients[idx].name);
                    } else {
                        // Chat message -> forward to everyone else
                        broadcast(clients, fd, "%s: %s\n", clients[idx].name, buffer);
                    }

                } else if (bytes_read == -1) {
                    perror("read");

                } else {
                    // bytes_read == 0 -> client disconnected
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