#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>

#define SOCK_CHAT  "/tmp/chat.sock"
#define MAX_EVENTS 2

static int epoll_add(int epfd, int fd) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static void print_prompt(void) {
    printf("> ");
    fflush(stdout);
}

int main(int argc, char *argv[]) {

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <username>\n", argv[0]);
        return 1;
    }
    const char *username = argv[1];
    printf("Username: %s\n", username);

    int sock_client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sock_client == -1) {
        perror("socket");
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_CHAT, sizeof(addr.sun_path) - 1);

    if (connect(sock_client, (struct sockaddr *)&addr, sizeof(struct sockaddr_un)) == -1) {
        perror("connect");
        close(sock_client);
        return 1;
    }
    printf("Connected\n");

    if (dprintf(sock_client, "%s\n", username) < 0) {
        perror("dprintf");
        close(sock_client);
        return 1;
    }

    int epfd = epoll_create1(0);
    if (epfd == -1) {
        perror("epoll_create1");
        close(sock_client);
        return 1;
    }

    if (epoll_add(epfd, STDIN_FILENO) == -1 ||
        epoll_add(epfd, sock_client)  == -1) {
        perror("epoll_add");
        close(epfd);
        close(sock_client);
        return 1;
    }

    struct epoll_event events[MAX_EVENTS];
    char buffer[256];

    int running = 1;
    print_prompt();

    while (running) {
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            perror("epoll_wait");
            break;
        }

        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;

            if (fd == STDIN_FILENO) {
                // ---------- User typed a line ----------
                ssize_t bytes_read = read(STDIN_FILENO, buffer, sizeof(buffer) - 1);
                if (bytes_read > 0) {
                    buffer[bytes_read] = '\0';
                    buffer[strcspn(buffer, "\r\n")] = '\0';

                    if (strcmp(buffer, "/quit") == 0) {
                        printf("Exiting...\n");
                        running = 0;
                        break;
                    }

                    if (dprintf(sock_client, "%s\n", buffer) < 0) {
                        perror("dprintf");
                        running = 0;
                        break;
                    }
                    print_prompt();

                } else if (bytes_read == -1) {
                    perror("read");
                    running = 0;
                    break;

                } else {
                    printf("\nEOF on stdin, exiting\n");
                    running = 0;
                    break;
                }

            } else if (fd == sock_client) {
                // ---------- Message from the server ----------
                ssize_t bytes_read = read(sock_client, buffer, sizeof(buffer) - 1);
                if (bytes_read > 0) {
                    buffer[bytes_read] = '\0';
                    printf("\r\033[K%s", buffer);   // clear the prompt line, then print
                    print_prompt();

                } else if (bytes_read == -1) {
                    if (errno == ECONNRESET) {
                        printf("\r\033[KServer closed connection, exiting\n");
                    } else {
                        perror("read");
                    }
                    running = 0;
                    break;

                } else {
                    printf("\r\033[KServer closed connection, exiting\n");
                    running = 0;
                    break;
                }
            }
        }
    }

    close(epfd);
    close(sock_client);
    return 0;
}