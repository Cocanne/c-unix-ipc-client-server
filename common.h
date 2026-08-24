#ifndef COMMON_H
#define COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FIFO_NAME_MAX 64
#define LINE_MAX_LEN 1024
#define USER_MAX_LEN 32

enum response_kind {
    RESPONSE_RPC = 0,
    RESPONSE_LOGIN = 1,
    RESPONSE_GENERATE = 2
};

int make_fifo_names(pid_t pid, char *c2s, size_t c2s_size, char *s2c,
                    size_t s2c_size);
int parse_uint64_token(const char *s, uint64_t *out);
int parse_size_token(const char *s, size_t *out);
int parse_ssize_token(const char *s, ssize_t *out);
int parse_int_token(const char *s, int *out);
int valid_username(const char *name);
void trim_newline(char *line);
ssize_t write_all(int fd, const void *buf, size_t len);
int write_line_fd(int fd, const char *line);
int read_line_fd(int fd, char *buf, size_t size);

#endif
