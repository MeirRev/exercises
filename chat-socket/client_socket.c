#include <stdio.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <termios.h>
#include <stdlib.h>

#define SOCK_CHAT  "/tmp/chat.sock"
#define MAX_EVENTS 2
#define BUF_SIZE   256

static int epoll_add(int epfd, int fd) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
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

// Send one line (adds the '\n' at the end) to the server, using write_all
static int send_line(int fd, const char *text) {
    char out[BUF_SIZE + 2];
    int len = snprintf(out, sizeof(out), "%s\n", text);
    if (len < 0) {
        return -1;
    }
    if ((size_t)len >= sizeof(out)) {
        len = sizeof(out) - 1;
    }
    return write_all(fd, out, (size_t)len);
}

// ---------- Keyboard state ----------
// In raw mode the client itself collects what the user types, so it can redraw it.
static char   kb_buf[BUF_SIZE];   // typed text that was not sent yet
static size_t kb_len = 0;

static struct termios orig_termios;   // terminal settings before we changed them
static int raw_mode = 0;              // 1 = we read the keyboard key by key

// Put the terminal back the way it was (called automatically at exit)
static void restore_terminal(void) {
    if (raw_mode) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_termios);
        raw_mode = 0;
    }
}

// Raw mode: give us every key immediately (no ICANON), don't print keys (no ECHO),
// and let Ctrl+C / Ctrl+D come to us as normal keys (no ISIG), so we can exit cleanly
static void enable_raw_mode(void) {
    if (tcgetattr(STDIN_FILENO, &orig_termios) == -1) {
        perror("tcgetattr");
        return;
    }
    struct termios raw = orig_termios;
    raw.c_lflag &= ~(ICANON | ECHO | ISIG);
    raw.c_cc[VMIN]  = 1;     // read() returns as soon as 1 byte is available
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        perror("tcsetattr");
        return;
    }
    raw_mode = 1;
    atexit(restore_terminal);
}

// Print the prompt. In raw mode also reprint what the user already typed.
static void print_prompt(void) {
    if (raw_mode) {
        printf("> %.*s", (int)kb_len, kb_buf);
    } else {
        printf("> ");
    }
    fflush(stdout);
}

// Handle keys typed in raw mode. Returns 0 if the client should exit.
static int handle_keys(int sock, const char *keys, ssize_t n) {
    for (ssize_t k = 0; k < n; k++) {
        unsigned char ch = (unsigned char)keys[k];

        if (ch == '\r' || ch == '\n') {           // Enter: the line is finished
            printf("\n");
            kb_buf[kb_len] = '\0';
            if (strcmp(kb_buf, "/quit") == 0) {
                printf("Exiting...\n");
                return 0;
            }
            if (kb_len > 0 && send_line(sock, kb_buf) == -1) {
                perror("send");
                return 0;
            }
            kb_len = 0;
            print_prompt();

        } else if (ch == 127 || ch == '\b') {      // Backspace: remove the last character
            if (kb_len > 0) {
                kb_len--;
                printf("\b \b");                  // back, erase with a space, back
                fflush(stdout);
            }

        } else if (ch == 3 || ch == 4) {           // Ctrl+C or Ctrl+D: exit
            printf("\nExiting...\n");
            return 0;

        } else if (ch >= 32) {                     // normal character
            if (kb_len < BUF_SIZE - 1) {
                kb_buf[kb_len++] = (char)ch;
                putchar(ch);                      // we show it ourselves (ECHO is off)
                fflush(stdout);
            }
        }
    }
    return 1;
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

    if (send_line(sock_client, username) == -1) {
        perror("send username");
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

    // Bytes from the server that don't form a full line yet
    // (the keyboard buffer kb_buf is global, so print_prompt can redraw it)
    char   srv_buf[BUF_SIZE];   // from the server (socket)
    size_t srv_len = 0;

    // If the keyboard is a real terminal, read it key by key (so we can redraw typed text).
    // If input comes from a pipe or a file, keep reading whole lines.
    if (isatty(STDIN_FILENO)) {
        enable_raw_mode();
    }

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
                // ---------- User typed something ----------
                if (raw_mode) {
                    char keys[64];
                    ssize_t nkeys = read(STDIN_FILENO, keys, sizeof(keys));
                    if (nkeys <= 0 || !handle_keys(sock_client, keys, nkeys)) {
                        running = 0;
                        break;
                    }
                    continue;
                }

                // Not a terminal (pipe / file): read whole lines, as before
                ssize_t bytes_read = read(STDIN_FILENO, kb_buf + kb_len, BUF_SIZE - 1 - kb_len);
                if (bytes_read > 0) {
                    kb_len += bytes_read;
                    kb_buf[kb_len] = '\0';

                    // Handle every complete line (there may be several, e.g. after a paste)
                    char *line = kb_buf;
                    char *nl;
                    while ((nl = strchr(line, '\n')) != NULL) {
                        *nl = '\0';
                        line[strcspn(line, "\r")] = '\0';

                        if (strcmp(line, "/quit") == 0) {
                            printf("Exiting...\n");
                            running = 0;
                            break;
                        }
                        if (send_line(sock_client, line) == -1) {
                            perror("send");
                            running = 0;
                            break;
                        }
                        line = nl + 1;
                    }
                    if (!running) {
                        break;
                    }

                    // Keep the unfinished part for the next read
                    size_t left = strlen(line);
                    memmove(kb_buf, line, left);
                    kb_len = left;

                    // Buffer full and still no '\n': send what we have as one line
                    if (kb_len == BUF_SIZE - 1) {
                        send_line(sock_client, kb_buf);
                        kb_len = 0;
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
                // ---------- Data from the server ----------
                ssize_t bytes_read = read(sock_client, srv_buf + srv_len, BUF_SIZE - 1 - srv_len);
                if (bytes_read > 0) {
                    srv_len += bytes_read;
                    srv_buf[srv_len] = '\0';

                    // Print only complete lines, so the prompt never lands in the middle of one
                    char *line = srv_buf;
                    char *nl;
                    int printed = 0;
                    while ((nl = strchr(line, '\n')) != NULL) {
                        *nl = '\0';
                        printf("\r\033[K%s\n", line);   // clear the prompt line, print the message
                        printed = 1;
                        line = nl + 1;
                    }

                    // Keep the unfinished part for the next read
                    size_t left = strlen(line);
                    memmove(srv_buf, line, left);
                    srv_len = left;

                    // Buffer full and still no '\n': print what we have
                    if (srv_len == BUF_SIZE - 1) {
                        printf("\r\033[K%s\n", srv_buf);
                        srv_len = 0;
                        printed = 1;
                    }
                    if (printed) {
                        print_prompt();
                    }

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