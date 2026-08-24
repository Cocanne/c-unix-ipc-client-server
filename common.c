#define _POSIX_C_SOURCE 200809L

#include "common.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int make_fifo_names(pid_t pid, char *c2s, size_t c2s_size, char *s2c,
                    size_t s2c_size) {
    int a = snprintf(c2s, c2s_size, "FIFO_C2S_%ld", (long)pid);
    int b = snprintf(s2c, s2c_size, "FIFO_S2C_%ld", (long)pid);
    if (a < 0 || b < 0 || (size_t)a >= c2s_size || (size_t)b >= s2c_size) {
        return -1;
    }
    return 0;
}

static int token_is_done(char end) {
    return end == '\0' || isspace((unsigned char)end);
}

int parse_uint64_token(const char *s, uint64_t *out) {
    char *end = NULL;
    unsigned long long value;

    if (s == NULL || *s == '-' || *s == '\0') {
        return -1;
    }
    errno = 0;
    value = strtoull(s, &end, 10);
    if (errno != 0 || end == s || !token_is_done(*end)) {
        return -1;
    }
    *out = (uint64_t)value;
    return 0;
}

int parse_size_token(const char *s, size_t *out) {
    uint64_t value;

    if (parse_uint64_token(s, &value) != 0 || value > (uint64_t)SIZE_MAX) {
        return -1;
    }
    *out = (size_t)value;
    return 0;
}

int parse_ssize_token(const char *s, ssize_t *out) {
    char *end = NULL;
    long long value;

    if (s == NULL || *s == '\0') {
        return -1;
    }
    errno = 0;
    value = strtoll(s, &end, 10);
    if (errno != 0 || end == s || !token_is_done(*end)) {
        return -1;
    }
    if (value > (long long)SSIZE_MAX ||
        value < (long long)(-SSIZE_MAX - 1)) {
        return -1;
    }
    *out = (ssize_t)value;
    return 0;
}

int parse_int_token(const char *s, int *out) {
    ssize_t value;

    if (parse_ssize_token(s, &value) != 0 || value > INT_MAX ||
        value < INT_MIN) {
        return -1;
    }
    *out = (int)value;
    return 0;
}

int valid_username(const char *name) {
    size_t i;

    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    for (i = 0; name[i] != '\0'; i++) {
        if (i >= USER_MAX_LEN || !isalnum((unsigned char)name[i])) {
            return 0;
        }
    }
    return 1;
}

void trim_newline(char *line) {
    size_t len;

    if (line == NULL) {
        return;
    }
    len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
        line[len - 1] = '\0';
        len--;
    }
}

ssize_t write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t written = write(fd, p + done, len - done);
        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (written == 0) {
            return -1;
        }
        done += (size_t)written;
    }
    return (ssize_t)done;
}

int write_line_fd(int fd, const char *line) {
    size_t len = strlen(line);

    if (write_all(fd, line, len) < 0) {
        return -1;
    }
    if (len == 0 || line[len - 1] != '\n') {
        if (write_all(fd, "\n", 1) < 0) {
            return -1;
        }
    }
    return 0;
}

int read_line_fd(int fd, char *buf, size_t size) {
    size_t used = 0;

    if (size == 0) {
        return -1;
    }
    while (used + 1 < size) {
        char c;
        ssize_t got = read(fd, &c, 1);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (got == 0) {
            if (used == 0) {
                return 0;
            }
            break;
        }
        buf[used++] = c;
        if (c == '\n') {
            break;
        }
    }
    buf[used] = '\0';
    return (int)used;
}
