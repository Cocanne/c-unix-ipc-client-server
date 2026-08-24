#define _POSIX_C_SOURCE 200809L

#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

struct pending_response {
    enum response_kind kind;
    char username[USER_MAX_LEN + 1];
    struct pending_response *next;
};

static struct pending_response *pending_head;
static struct pending_response *pending_tail;
static int logged_in;
static int login_pending;
static int c2s_fd = -1;
static int stdin_closed;
static int disconnect_requested;
static volatile sig_atomic_t got_sigusr2;

static void sigusr2_handler(int sig) {
    (void)sig;
    got_sigusr2 = 1;
}

static void enqueue_pending(enum response_kind kind, const char *username) {
    struct pending_response *item = calloc(1, sizeof(*item));
    if (item == NULL) {
        return;
    }
    item->kind = kind;
    if (username != NULL) {
        snprintf(item->username, sizeof(item->username), "%s", username);
    }
    if (pending_tail == NULL) {
        pending_head = item;
        pending_tail = item;
    } else {
        pending_tail->next = item;
        pending_tail = item;
    }
}

static struct pending_response *pop_pending(void) {
    struct pending_response *item = pending_head;
    if (item == NULL) {
        return NULL;
    }
    pending_head = item->next;
    if (pending_head == NULL) {
        pending_tail = NULL;
    }
    return item;
}

static int first_token(const char *line, char *token, size_t size) {
    size_t i = 0;
    size_t j = 0;

    while (line[i] == ' ' || line[i] == '\t') {
        i++;
    }
    while (line[i] != '\0' && line[i] != '\n' && line[i] != '\r' &&
           line[i] != ' ' && line[i] != '\t') {
        if (j + 1 < size) {
            token[j++] = line[i];
        }
        i++;
    }
    token[j] = '\0';
    return token[0] != '\0';
}

static int parse_login_username(const char *line, char *username, size_t size) {
    char copy[LINE_MAX_LEN];
    char *save = NULL;
    char *cmd;
    char *name;
    char *extra;

    snprintf(copy, sizeof(copy), "%s", line);
    cmd = strtok_r(copy, " \t\r\n", &save);
    name = strtok_r(NULL, " \t\r\n", &save);
    extra = strtok_r(NULL, " \t\r\n", &save);
    if (cmd == NULL || name == NULL || extra != NULL ||
        strcmp(cmd, "Login") != 0 || !valid_username(name)) {
        return -1;
    }
    snprintf(username, size, "%s", name);
    return 0;
}

static enum response_kind classify_command(const char *line) {
    char token[64];
    if (!first_token(line, token, sizeof(token))) {
        return RESPONSE_RPC;
    }
    if (strcmp(token, "generate") == 0) {
        return RESPONSE_GENERATE;
    }
    return RESPONSE_RPC;
}

static void display_rpc_response(const char *line) {
    char copy[LINE_MAX_LEN];
    char *save = NULL;
    char *first;
    char *second;

    snprintf(copy, sizeof(copy), "%s", line);
    trim_newline(copy);
    first = strtok_r(copy, " \t\r\n", &save);
    second = strtok_r(NULL, " \t\r\n", &save);
    if (first == NULL) {
        return;
    }
    if (strcmp(first, "-1") == 0) {
        printf("RPC Failed\n");
    } else if (strcmp(first, "-2") == 0) {
        printf("Value error\n");
    } else if (strcmp(first, "-3") == 0) {
        printf("Internal error\n");
    } else if (strcmp(first, "0") == 0 && second == NULL) {
        printf("Success\n");
    } else if (strcmp(first, "0") == 0) {
        printf("Success %s\n", second);
    } else {
        printf("%s\n", line);
    }
    fflush(stdout);
}

static void display_generate_response(const char *line) {
    char copy[LINE_MAX_LEN];
    char *save = NULL;
    char *a;
    char *b;
    char *c;

    snprintf(copy, sizeof(copy), "%s", line);
    trim_newline(copy);
    a = strtok_r(copy, " \t\r\n", &save);
    b = strtok_r(NULL, " \t\r\n", &save);
    c = strtok_r(NULL, " \t\r\n", &save);
    if (a == NULL) {
        return;
    }
    if (strcmp(a, "-1") == 0) {
        printf("RPC Failed\n");
    } else if (strcmp(a, "-2") == 0) {
        printf("Value error\n");
    } else if (strcmp(a, "-3") == 0) {
        printf("Internal error\n");
    } else if (strcmp(a, "0") == 0 && b != NULL && strcmp(b, "-1") == 0) {
        printf("Data write failed\n");
    } else if (strcmp(a, "0") == 0 && b != NULL && c != NULL &&
               strcmp(b, "0") == 0 && strcmp(c, "-1") == 0) {
        printf("Movie write failed\n");
    } else if (strcmp(a, "0") == 0 && b != NULL && c != NULL &&
               strcmp(b, "0") == 0 && strcmp(c, "0") == 0) {
        printf("Success\n");
    } else {
        display_rpc_response(line);
        return;
    }
    fflush(stdout);
}

static void display_login_response(const char *line,
                                   struct pending_response *pending) {
    char copy[LINE_MAX_LEN];
    char *end = NULL;
    long balance;

    snprintf(copy, sizeof(copy), "%s", line);
    trim_newline(copy);
    if (strncmp(copy, "Reject ", 7) == 0) {
        printf("%s\n", copy);
        fflush(stdout);
        login_pending = 0;
        stdin_closed = 1;
        disconnect_requested = 1;
        return;
    }
    errno = 0;
    balance = strtol(copy, &end, 10);
    if (errno == 0 && end != copy && *end == '\0') {
        logged_in = 1;
        login_pending = 0;
        printf("Welcome %s. Your balance is %ld\n", pending->username,
               balance);
    } else {
        printf("%s\n", copy);
    }
    fflush(stdout);
}

static void display_response(char *line) {
    struct pending_response *pending = pop_pending();

    if (pending == NULL) {
        printf("%s", line);
        fflush(stdout);
        return;
    }
    if (pending->kind == RESPONSE_LOGIN) {
        display_login_response(line, pending);
    } else if (pending->kind == RESPONSE_GENERATE) {
        display_generate_response(line);
    } else {
        display_rpc_response(line);
    }
    free(pending);
}

static int send_command(const char *line) {
    if (write_line_fd(c2s_fd, line) != 0) {
        return -1;
    }
    return 0;
}

static void handle_stdin_line(char *line) {
    char command[64];
    char username[USER_MAX_LEN + 1];

    if (!first_token(line, command, sizeof(command))) {
        return;
    }
    if (strcmp(command, "Disconnect") == 0) {
        stdin_closed = 1;
        disconnect_requested = 1;
        return;
    }
    if (strcmp(command, "Login") == 0) {
        if (logged_in || login_pending ||
            parse_login_username(line, username, sizeof(username)) != 0) {
            printf("RPC Failed\n");
            fflush(stdout);
            return;
        }
        if (send_command(line) == 0) {
            login_pending = 1;
            enqueue_pending(RESPONSE_LOGIN, username);
        }
        return;
    }
    if (!logged_in) {
        printf("Not logged in\n");
        fflush(stdout);
        return;
    }
    if (send_command(line) == 0) {
        enqueue_pending(classify_command(line), NULL);
    }
}

static void cleanup_and_disconnect(void) {
    if (c2s_fd >= 0) {
        write_line_fd(c2s_fd, "Disconnect");
        close(c2s_fd);
        c2s_fd = -1;
    }
}

int main(int argc, char **argv) {
    long server_pid_long;
    char *end = NULL;
    pid_t server_pid;
    pid_t self = getpid();
    char c2s[FIFO_NAME_MAX];
    char s2c[FIFO_NAME_MAX];
    int s2c_fd;
    struct sigaction action;
    struct timespec timeout;
    char stdin_buf[LINE_MAX_LEN];
    char server_buf[LINE_MAX_LEN];

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <server pid>\n", argv[0]);
        return 1;
    }
    errno = 0;
    server_pid_long = strtol(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' ||
        server_pid_long <= 0) {
        fprintf(stderr, "Invalid server pid\n");
        return 1;
    }
    server_pid = (pid_t)server_pid_long;
    memset(&action, 0, sizeof(action));
    action.sa_handler = sigusr2_handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR2, &action, NULL) != 0) {
        return 1;
    }
    if (kill(server_pid, SIGUSR1) != 0) {
        perror("kill");
        return 1;
    }
    timeout.tv_sec = 0;
    timeout.tv_nsec = 10000000L;
    for (int i = 0; i < 100 && !got_sigusr2; i++) {
        nanosleep(&timeout, NULL);
    }
    if (!got_sigusr2) {
        fprintf(stderr, "Connection timed out\n");
        return 1;
    }
    if (make_fifo_names(self, c2s, sizeof(c2s), s2c, sizeof(s2c)) != 0) {
        return 1;
    }
    c2s_fd = open(c2s, O_WRONLY);
    if (c2s_fd < 0) {
        perror("open c2s");
        return 1;
    }
    s2c_fd = open(s2c, O_RDONLY);
    if (s2c_fd < 0) {
        perror("open s2c");
        close(c2s_fd);
        return 1;
    }
    atexit(cleanup_and_disconnect);
    for (;;) {
        struct pollfd fds[2];
        int ready;

        fds[0].fd = STDIN_FILENO;
        fds[0].events = (login_pending || stdin_closed) ? 0 : POLLIN;
        fds[0].revents = 0;
        fds[1].fd = s2c_fd;
        fds[1].events = POLLIN | POLLHUP;
        fds[1].revents = 0;
        ready = poll(fds, 2, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if ((fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            int got = read_line_fd(s2c_fd, server_buf, sizeof(server_buf));
            if (got <= 0) {
                break;
            }
            display_response(server_buf);
        }
        if ((fds[0].revents & POLLIN) != 0) {
            if (fgets(stdin_buf, sizeof(stdin_buf), stdin) == NULL) {
                stdin_closed = 1;
                disconnect_requested = 1;
            } else {
                handle_stdin_line(stdin_buf);
            }
        }
        if (disconnect_requested && pending_head == NULL && !login_pending) {
            if (c2s_fd >= 0) {
                write_line_fd(c2s_fd, "Disconnect");
                close(c2s_fd);
                c2s_fd = -1;
            }
            break;
        }
    }
    close(s2c_fd);
    return 0;
}
