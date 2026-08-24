#define _POSIX_C_SOURCE 200809L

#include "animate.h"
#include "common.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RESPONSE_MAX 128
#define USER_FILE "users.txt"

struct client;
struct job;

struct job {
    struct client *client;
    char line[LINE_MAX_LEN];
    char response[RESPONSE_MAX];
    enum response_kind kind;
    int complete;
    int barrier_waiting;
    struct job *next;
};

struct client {
    pid_t pid;
    int c2s_fd;
    int s2c_fd;
    int logged_in;
    int alive;
    int saw_writer;
    time_t reject_close_at;
    char username[USER_MAX_LEN + 1];
    char c2s_name[FIFO_NAME_MAX];
    char s2c_name[FIFO_NAME_MAX];
    char read_buf[LINE_MAX_LEN];
    size_t read_used;
    struct job *current;
    struct job *pending_head;
    struct job *pending_tail;
    struct client *next;
};

struct access_entry {
    char username[USER_MAX_LEN + 1];
    struct access_entry *next;
};

struct barrier_waiter {
    struct client *client;
    struct job *job;
    struct barrier_waiter *next;
};

struct canvas_entry {
    uint64_t id;
    struct canvas *canvas;
    size_t height;
    size_t width;
    struct access_entry *access;
    struct barrier_waiter *barriers;
    struct canvas_entry *next;
};

struct sprite_entry {
    uint64_t id;
    struct sprite *sprite;
    char owner[USER_MAX_LEN + 1];
    struct sprite_entry *next;
};

struct placement_entry {
    uint64_t id;
    uint64_t canvas_id;
    struct sprite_placement *placement;
    struct placement_entry *next;
};

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t work_available = PTHREAD_COND_INITIALIZER;
static struct client *clients;
static struct job *work_head;
static struct job *work_tail;
static struct canvas_entry *canvases;
static struct sprite_entry *sprites;
static struct placement_entry *placements;
static uint64_t next_handle = 1;
static int shutting_down;
static int signal_pipe_fds[2] = {-1, -1};

static void sigusr1_handler(int sig, siginfo_t *info, void *context) {
    pid_t pid;

    (void)sig;
    (void)context;
    if (info == NULL || signal_pipe_fds[1] < 0) {
        return;
    }
    pid = info->si_pid;
    (void)write(signal_pipe_fds[1], &pid, sizeof(pid));
}

static uint64_t allocate_handle(void) {
    if (next_handle == 0) {
        next_handle = 1;
    }
    return next_handle++;
}

static struct client *find_client_by_pid(pid_t pid) {
    struct client *cur = clients;
    while (cur != NULL) {
        if (cur->pid == pid) {
            return cur;
        }
        cur = cur->next;
    }
    return NULL;
}

static struct canvas_entry *find_canvas(uint64_t id) {
    struct canvas_entry *cur = canvases;
    while (cur != NULL) {
        if (cur->id == id) {
            return cur;
        }
        cur = cur->next;
    }
    return NULL;
}

static struct sprite_entry *find_sprite(uint64_t id) {
    struct sprite_entry *cur = sprites;
    while (cur != NULL) {
        if (cur->id == id) {
            return cur;
        }
        cur = cur->next;
    }
    return NULL;
}

static struct placement_entry *find_placement(uint64_t id) {
    struct placement_entry *cur = placements;
    while (cur != NULL) {
        if (cur->id == id) {
            return cur;
        }
        cur = cur->next;
    }
    return NULL;
}

static int user_balance(const char *username, long *balance) {
    FILE *file;
    char name[128];
    long value;

    file = fopen(USER_FILE, "r");
    if (file == NULL) {
        return 0;
    }
    while (fscanf(file, " %127s %ld", name, &value) == 2) {
        if (strcmp(name, username) == 0) {
            fclose(file);
            *balance = value;
            return 1;
        }
    }
    fclose(file);
    return 0;
}

static int has_access(struct canvas_entry *canvas, const char *username) {
    struct access_entry *cur;
    if (canvas == NULL || username == NULL || username[0] == '\0') {
        return 0;
    }
    cur = canvas->access;
    while (cur != NULL) {
        if (strcmp(cur->username, username) == 0) {
            return 1;
        }
        cur = cur->next;
    }
    return 0;
}

static int add_access(struct canvas_entry *canvas, const char *username) {
    struct access_entry *entry;

    if (has_access(canvas, username)) {
        return 0;
    }
    entry = calloc(1, sizeof(*entry));
    if (entry == NULL) {
        return -1;
    }
    snprintf(entry->username, sizeof(entry->username), "%s", username);
    entry->next = canvas->access;
    canvas->access = entry;
    return 0;
}

static void remove_access(struct canvas_entry *canvas, const char *username) {
    struct access_entry **link;

    if (canvas == NULL) {
        return;
    }
    link = &canvas->access;
    while (*link != NULL) {
        if (strcmp((*link)->username, username) == 0) {
            struct access_entry *old = *link;
            *link = old->next;
            free(old);
            return;
        }
        link = &(*link)->next;
    }
}

static int active_access_count(struct canvas_entry *canvas) {
    struct client *cur;
    int count = 0;

    cur = clients;
    while (cur != NULL) {
        if (cur->alive && cur->logged_in && has_access(canvas, cur->username)) {
            count++;
        }
        cur = cur->next;
    }
    return count;
}

static int barrier_wait_count(struct canvas_entry *canvas) {
    struct barrier_waiter *cur = canvas->barriers;
    int count = 0;

    while (cur != NULL) {
        if (cur->client->alive && cur->client->logged_in &&
            has_access(canvas, cur->client->username)) {
            count++;
        }
        cur = cur->next;
    }
    return count;
}

static void release_barrier_if_ready(struct canvas_entry *canvas) {
    int active;
    int waiting;

    if (canvas == NULL || canvas->barriers == NULL) {
        return;
    }
    active = active_access_count(canvas);
    waiting = barrier_wait_count(canvas);
    if (active <= 0 || waiting < active) {
        return;
    }
    while (canvas->barriers != NULL) {
        struct barrier_waiter *old = canvas->barriers;
        canvas->barriers = old->next;
        snprintf(old->job->response, sizeof(old->job->response), "0");
        old->job->complete = 1;
        old->job->barrier_waiting = 0;
        free(old);
    }
}

static void enqueue_work_locked(struct job *job) {
    job->next = NULL;
    if (work_tail == NULL) {
        work_head = job;
        work_tail = job;
    } else {
        work_tail->next = job;
        work_tail = job;
    }
    pthread_cond_signal(&work_available);
}

static void schedule_client_locked(struct client *client) {
    struct job *job;

    if (!client->alive || client->current != NULL ||
        client->pending_head == NULL) {
        return;
    }
    job = client->pending_head;
    client->pending_head = job->next;
    if (client->pending_head == NULL) {
        client->pending_tail = NULL;
    }
    client->current = job;
    enqueue_work_locked(job);
}

static int queue_request_locked(struct client *client, const char *line,
                                enum response_kind kind) {
    struct job *job = calloc(1, sizeof(*job));
    if (job == NULL) {
        return -1;
    }
    job->client = client;
    job->kind = kind;
    snprintf(job->line, sizeof(job->line), "%s", line);
    if (client->pending_tail == NULL) {
        client->pending_head = job;
        client->pending_tail = job;
    } else {
        client->pending_tail->next = job;
        client->pending_tail = job;
    }
    schedule_client_locked(client);
    return 0;
}

static void remove_placements_for_canvas(uint64_t canvas_id) {
    struct placement_entry **link = &placements;
    while (*link != NULL) {
        if ((*link)->canvas_id == canvas_id) {
            struct placement_entry *old = *link;
            *link = old->next;
            free(old);
        } else {
            link = &(*link)->next;
        }
    }
}

static void destroy_canvas_entry(struct canvas_entry *canvas) {
    struct access_entry *access;
    struct barrier_waiter *waiter;

    if (canvas == NULL) {
        return;
    }
    remove_placements_for_canvas(canvas->id);
    animate_destroy_canvas(canvas->canvas);
    access = canvas->access;
    while (access != NULL) {
        struct access_entry *next = access->next;
        free(access);
        access = next;
    }
    waiter = canvas->barriers;
    while (waiter != NULL) {
        struct barrier_waiter *next = waiter->next;
        snprintf(waiter->job->response, sizeof(waiter->job->response), "-2");
        waiter->job->complete = 1;
        free(waiter);
        waiter = next;
    }
    free(canvas);
}

static void remove_canvas_from_list(struct canvas_entry *target) {
    struct canvas_entry **link = &canvases;
    while (*link != NULL) {
        if (*link == target) {
            *link = target->next;
            destroy_canvas_entry(target);
            return;
        }
        link = &(*link)->next;
    }
}

static void cleanup_user_resources_locked(const char *username) {
    struct canvas_entry *canvas = canvases;
    struct sprite_entry **sprite_link = &sprites;

    while (canvas != NULL) {
        struct canvas_entry *next = canvas->next;
        remove_access(canvas, username);
        release_barrier_if_ready(canvas);
        if (active_access_count(canvas) == 0) {
            remove_canvas_from_list(canvas);
        }
        canvas = next;
    }
    while (*sprite_link != NULL) {
        if (strcmp((*sprite_link)->owner, username) == 0) {
            struct sprite_entry *old = *sprite_link;
            bool failed = animate_destroy_sprite(old->sprite);
            if (!failed) {
                *sprite_link = old->next;
                free(old);
            } else {
                sprite_link = &(*sprite_link)->next;
            }
        } else {
            sprite_link = &(*sprite_link)->next;
        }
    }
}

static void disconnect_client_locked(struct client *client) {
    if (client == NULL || !client->alive) {
        return;
    }
    client->alive = 0;
    if (client->c2s_fd >= 0) {
        close(client->c2s_fd);
        client->c2s_fd = -1;
    }
    if (client->s2c_fd >= 0) {
        close(client->s2c_fd);
        client->s2c_fd = -1;
    }
    unlink(client->c2s_name);
    unlink(client->s2c_name);
    if (client->logged_in) {
        cleanup_user_resources_locked(client->username);
    }
}

static int exactly_tokens(char **tokens, int count, int expected) {
    (void)tokens;
    return count == expected;
}

static int tokenize(char *line, char **tokens, int max_tokens) {
    int count = 0;
    char *save = NULL;
    char *tok = strtok_r(line, " \t\r\n", &save);

    while (tok != NULL && count < max_tokens) {
        tokens[count++] = tok;
        tok = strtok_r(NULL, " \t\r\n", &save);
    }
    if (tok != NULL) {
        return -1;
    }
    return count;
}

static int validate_bool_token(const char *text, bool *out) {
    int value;
    if (parse_int_token(text, &value) != 0 || (value != 0 && value != 1)) {
        return -1;
    }
    *out = value != 0;
    return 0;
}

static void complete_job(struct job *job, const char *response) {
    pthread_mutex_lock(&state_lock);
    snprintf(job->response, sizeof(job->response), "%s", response);
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_create_canvas(struct job *job, char **tokens, int count) {
    size_t height;
    size_t width;
    uint64_t color;
    struct canvas *canvas;
    struct canvas_entry *entry;

    if (!exactly_tokens(tokens, count, 4) ||
        parse_size_token(tokens[1], &height) != 0 ||
        parse_size_token(tokens[2], &width) != 0 ||
        parse_uint64_token(tokens[3], &color) != 0 || height == 0 ||
        width == 0 || color > UINT32_MAX) {
        complete_job(job, "-2");
        return;
    }
    canvas = animate_create_canvas(height, width, (color_t)color);
    entry = calloc(1, sizeof(*entry));
    if (canvas == NULL || entry == NULL) {
        if (canvas != NULL) {
            animate_destroy_canvas(canvas);
        }
        free(entry);
        complete_job(job, "-3");
        return;
    }
    pthread_mutex_lock(&state_lock);
    entry->id = allocate_handle();
    entry->canvas = canvas;
    entry->height = height;
    entry->width = width;
    if (add_access(entry, job->client->username) != 0) {
        pthread_mutex_unlock(&state_lock);
        animate_destroy_canvas(canvas);
        free(entry);
        complete_job(job, "-3");
        return;
    }
    entry->next = canvases;
    canvases = entry;
    snprintf(job->response, sizeof(job->response), "0 %" PRIu64, entry->id);
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_create_sprite(struct job *job, char **tokens, int count) {
    struct sprite *sprite = NULL;
    struct sprite_entry *entry;
    uint64_t color;
    size_t width;
    size_t height;
    size_t radius;
    bool filled;

    if (strcmp(tokens[0], "create_sprite") == 0) {
        if (!exactly_tokens(tokens, count, 2)) {
            complete_job(job, "-2");
            return;
        }
        sprite = animate_create_sprite(tokens[1]);
    } else if (strcmp(tokens[0], "create_rectangle") == 0) {
        if (!exactly_tokens(tokens, count, 5) ||
            parse_size_token(tokens[1], &width) != 0 ||
            parse_size_token(tokens[2], &height) != 0 ||
            parse_uint64_token(tokens[3], &color) != 0 ||
            validate_bool_token(tokens[4], &filled) != 0 || width == 0 ||
            height == 0 || color > UINT32_MAX) {
            complete_job(job, "-2");
            return;
        }
        sprite = animate_create_rectangle(width, height, (color_t)color, filled);
    } else {
        if (!exactly_tokens(tokens, count, 4) ||
            parse_size_token(tokens[1], &radius) != 0 ||
            parse_uint64_token(tokens[2], &color) != 0 ||
            validate_bool_token(tokens[3], &filled) != 0 || radius == 0 ||
            color > UINT32_MAX) {
            complete_job(job, "-2");
            return;
        }
        sprite = animate_create_circle(radius, (color_t)color, filled);
    }
    entry = calloc(1, sizeof(*entry));
    if (sprite == NULL || entry == NULL) {
        if (sprite != NULL) {
            (void)animate_destroy_sprite(sprite);
        }
        free(entry);
        complete_job(job, "-3");
        return;
    }
    pthread_mutex_lock(&state_lock);
    entry->id = allocate_handle();
    entry->sprite = sprite;
    snprintf(entry->owner, sizeof(entry->owner), "%s", job->client->username);
    entry->next = sprites;
    sprites = entry;
    snprintf(job->response, sizeof(job->response), "0 %" PRIu64, entry->id);
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_destroy_canvas(struct job *job, char **tokens, int count) {
    uint64_t id;

    if (!exactly_tokens(tokens, count, 2) ||
        parse_uint64_token(tokens[1], &id) != 0 || id == 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct canvas_entry *canvas = find_canvas(id);
    if (canvas == NULL || !has_access(canvas, job->client->username)) {
        snprintf(job->response, sizeof(job->response), "-2");
    } else {
        remove_access(canvas, job->client->username);
        if (active_access_count(canvas) == 0) {
            remove_canvas_from_list(canvas);
        }
        snprintf(job->response, sizeof(job->response), "0");
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_destroy_sprite(struct job *job, char **tokens, int count) {
    uint64_t id;

    if (!exactly_tokens(tokens, count, 2) ||
        parse_uint64_token(tokens[1], &id) != 0 || id == 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct sprite_entry *sprite = find_sprite(id);
    if (sprite == NULL || strcmp(sprite->owner, job->client->username) != 0) {
        snprintf(job->response, sizeof(job->response), "-2");
    } else {
        bool failed = animate_destroy_sprite(sprite->sprite);
        if (!failed) {
            struct sprite_entry **link = &sprites;
            while (*link != NULL && *link != sprite) {
                link = &(*link)->next;
            }
            if (*link != NULL) {
                *link = sprite->next;
            }
            free(sprite);
        }
        snprintf(job->response, sizeof(job->response), "0 %d",
                 failed ? 1 : 0);
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_place_sprite(struct job *job, char **tokens, int count) {
    uint64_t canvas_id;
    uint64_t sprite_id;
    ssize_t x;
    ssize_t y;
    struct sprite_placement *placement;
    struct placement_entry *entry;

    if (!exactly_tokens(tokens, count, 5) ||
        parse_uint64_token(tokens[1], &canvas_id) != 0 ||
        parse_uint64_token(tokens[2], &sprite_id) != 0 ||
        parse_ssize_token(tokens[3], &x) != 0 ||
        parse_ssize_token(tokens[4], &y) != 0 || canvas_id == 0 ||
        sprite_id == 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct canvas_entry *canvas = find_canvas(canvas_id);
    struct sprite_entry *sprite = find_sprite(sprite_id);
    if (canvas == NULL || sprite == NULL ||
        !has_access(canvas, job->client->username) ||
        strcmp(sprite->owner, job->client->username) != 0) {
        snprintf(job->response, sizeof(job->response), "-2");
        job->complete = 1;
        pthread_mutex_unlock(&state_lock);
        return;
    }
    placement = animate_place_sprite(canvas->canvas, sprite->sprite, x, y);
    entry = calloc(1, sizeof(*entry));
    if (placement == NULL || entry == NULL) {
        free(entry);
        snprintf(job->response, sizeof(job->response), "-3");
    } else {
        entry->id = allocate_handle();
        entry->canvas_id = canvas_id;
        entry->placement = placement;
        entry->next = placements;
        placements = entry;
        snprintf(job->response, sizeof(job->response), "0 %" PRIu64,
                 entry->id);
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static int placement_accessible(uint64_t placement_id, const char *username,
                                struct placement_entry **placement_out) {
    struct placement_entry *placement = find_placement(placement_id);
    struct canvas_entry *canvas;

    if (placement == NULL) {
        return 0;
    }
    canvas = find_canvas(placement->canvas_id);
    if (canvas == NULL || !has_access(canvas, username)) {
        return 0;
    }
    *placement_out = placement;
    return 1;
}

static void rpc_placement_simple(struct job *job, char **tokens, int count) {
    uint64_t id;
    struct placement_entry *placement = NULL;

    if (!exactly_tokens(tokens, count, 2) ||
        parse_uint64_token(tokens[1], &id) != 0 || id == 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    if (!placement_accessible(id, job->client->username, &placement)) {
        snprintf(job->response, sizeof(job->response), "-2");
    } else {
        if (strcmp(tokens[0], "placement_up") == 0) {
            animate_placement_up(placement->placement);
        } else if (strcmp(tokens[0], "placement_down") == 0) {
            animate_placement_down(placement->placement);
        } else if (strcmp(tokens[0], "placement_top") == 0) {
            animate_placement_top(placement->placement);
        } else if (strcmp(tokens[0], "placement_bottom") == 0) {
            animate_placement_bottom(placement->placement);
        } else {
            struct placement_entry **link = &placements;
            animate_destroy_placement(placement->placement);
            while (*link != NULL && *link != placement) {
                link = &(*link)->next;
            }
            if (*link != NULL) {
                *link = placement->next;
            }
            free(placement);
        }
        snprintf(job->response, sizeof(job->response), "0");
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_animation_params(struct job *job, char **tokens, int count) {
    uint64_t id;
    ssize_t vx;
    ssize_t vy;
    ssize_t ax;
    ssize_t ay;
    struct placement_entry *placement = NULL;

    if (!exactly_tokens(tokens, count, 6) ||
        parse_uint64_token(tokens[1], &id) != 0 ||
        parse_ssize_token(tokens[2], &vx) != 0 ||
        parse_ssize_token(tokens[3], &vy) != 0 ||
        parse_ssize_token(tokens[4], &ax) != 0 ||
        parse_ssize_token(tokens[5], &ay) != 0 || id == 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    if (!placement_accessible(id, job->client->username, &placement)) {
        snprintf(job->response, sizeof(job->response), "-2");
    } else {
        animate_set_animation_params(placement->placement, vx, vy, ax, ay);
        snprintf(job->response, sizeof(job->response), "0");
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static int run_ffmpeg(const char *base, size_t width, size_t height,
                      size_t frame_rate) {
    char dat[LINE_MAX_LEN + 8];
    char mp4[LINE_MAX_LEN + 8];
    char log[LINE_MAX_LEN + 8];
    char size_arg[64];
    char rate_arg[32];
    pid_t pid;
    int status;

    if (snprintf(dat, sizeof(dat), "%s.dat", base) >= (int)sizeof(dat) ||
        snprintf(mp4, sizeof(mp4), "%s.mp4", base) >= (int)sizeof(mp4) ||
        snprintf(log, sizeof(log), "%s.log", base) >= (int)sizeof(log) ||
        snprintf(size_arg, sizeof(size_arg), "%zux%zu", width, height) >=
            (int)sizeof(size_arg) ||
        snprintf(rate_arg, sizeof(rate_arg), "%zu", frame_rate) >=
            (int)sizeof(rate_arg)) {
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        int log_fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (log_fd < 0) {
            _exit(1);
        }
        dup2(log_fd, STDOUT_FILENO);
        dup2(log_fd, STDERR_FILENO);
        close(log_fd);
        execlp("ffmpeg", "ffmpeg", "-y", "-f", "rawvideo", "-pixel_format",
               "argb", "-video_size", size_arg, "-framerate", rate_arg, "-i",
               dat, mp4, (char *)NULL);
        _exit(1);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }
    return 0;
}

static void rpc_generate(struct job *job, char **tokens, int count) {
    uint64_t canvas_id;
    size_t start;
    size_t end;
    size_t frame_rate;
    char dat_name[LINE_MAX_LEN + 8];
    FILE *dat;
    void *buf;
    size_t frame_size;
    size_t frame;
    size_t width;
    size_t height;

    if (!exactly_tokens(tokens, count, 6) ||
        parse_uint64_token(tokens[1], &canvas_id) != 0 ||
        parse_size_token(tokens[3], &start) != 0 ||
        parse_size_token(tokens[4], &end) != 0 ||
        parse_size_token(tokens[5], &frame_rate) != 0 || canvas_id == 0 ||
        tokens[2][0] == '\0' || start > end || frame_rate == 0) {
        complete_job(job, "-2");
        return;
    }
    if (snprintf(dat_name, sizeof(dat_name), "%s.dat", tokens[2]) >=
        (int)sizeof(dat_name)) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct canvas_entry *canvas = find_canvas(canvas_id);
    if (canvas == NULL || !has_access(canvas, job->client->username)) {
        snprintf(job->response, sizeof(job->response), "-2");
        job->complete = 1;
        pthread_mutex_unlock(&state_lock);
        return;
    }
    frame_size = animate_frame_size_bytes(canvas->canvas);
    width = canvas->width;
    height = canvas->height;
    buf = malloc(frame_size);
    if (buf == NULL || frame_size == 0) {
        free(buf);
        snprintf(job->response, sizeof(job->response), "-3");
        job->complete = 1;
        pthread_mutex_unlock(&state_lock);
        return;
    }
    dat = fopen(dat_name, "wb");
    if (dat == NULL) {
        free(buf);
        snprintf(job->response, sizeof(job->response), "0 -1");
        job->complete = 1;
        pthread_mutex_unlock(&state_lock);
        return;
    }
    frame = start;
    for (;;) {
        animate_generate_frame(canvas->canvas, frame, frame_rate, buf);
        if (fwrite(buf, 1, frame_size, dat) != frame_size) {
            fclose(dat);
            free(buf);
            snprintf(job->response, sizeof(job->response), "0 -1");
            job->complete = 1;
            pthread_mutex_unlock(&state_lock);
            return;
        }
        if (frame == end) {
            break;
        }
        frame++;
    }
    fclose(dat);
    free(buf);
    pthread_mutex_unlock(&state_lock);
    if (run_ffmpeg(tokens[2], width, height, frame_rate) != 0) {
        complete_job(job, "0 0 -1");
    } else {
        complete_job(job, "0 0 0");
    }
}

static void rpc_share_canvas(struct job *job, char **tokens, int count) {
    uint64_t canvas_id;
    long balance;

    if (!exactly_tokens(tokens, count, 3) ||
        parse_uint64_token(tokens[1], &canvas_id) != 0 ||
        !valid_username(tokens[2]) || canvas_id == 0) {
        complete_job(job, "-2");
        return;
    }
    if (!user_balance(tokens[2], &balance) || balance <= 0) {
        complete_job(job, "-2");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct canvas_entry *canvas = find_canvas(canvas_id);
    if (canvas == NULL || !has_access(canvas, job->client->username)) {
        snprintf(job->response, sizeof(job->response), "-2");
    } else if (add_access(canvas, tokens[2]) != 0) {
        snprintf(job->response, sizeof(job->response), "-3");
    } else {
        snprintf(job->response, sizeof(job->response), "0");
    }
    job->complete = 1;
    pthread_mutex_unlock(&state_lock);
}

static void rpc_barrier(struct job *job, char **tokens, int count) {
    uint64_t canvas_id;
    struct barrier_waiter *waiter;

    if (!exactly_tokens(tokens, count, 2) ||
        parse_uint64_token(tokens[1], &canvas_id) != 0 || canvas_id == 0) {
        complete_job(job, "-2");
        return;
    }
    waiter = calloc(1, sizeof(*waiter));
    if (waiter == NULL) {
        complete_job(job, "-3");
        return;
    }
    pthread_mutex_lock(&state_lock);
    struct canvas_entry *canvas = find_canvas(canvas_id);
    if (canvas == NULL || !has_access(canvas, job->client->username)) {
        free(waiter);
        snprintf(job->response, sizeof(job->response), "-2");
        job->complete = 1;
    } else {
        waiter->client = job->client;
        waiter->job = job;
        waiter->next = canvas->barriers;
        canvas->barriers = waiter;
        job->barrier_waiting = 1;
        release_barrier_if_ready(canvas);
    }
    pthread_mutex_unlock(&state_lock);
}

static void execute_job(struct job *job) {
    char copy[LINE_MAX_LEN];
    char *tokens[8];
    int count;

    snprintf(copy, sizeof(copy), "%s", job->line);
    count = tokenize(copy, tokens, 8);
    if (count <= 0) {
        complete_job(job, "-1");
        return;
    }
    if (strcmp(tokens[0], "create_canvas") == 0) {
        rpc_create_canvas(job, tokens, count);
    } else if (strcmp(tokens[0], "create_sprite") == 0 ||
               strcmp(tokens[0], "create_rectangle") == 0 ||
               strcmp(tokens[0], "create_circle") == 0) {
        rpc_create_sprite(job, tokens, count);
    } else if (strcmp(tokens[0], "destroy_canvas") == 0) {
        rpc_destroy_canvas(job, tokens, count);
    } else if (strcmp(tokens[0], "destroy_sprite") == 0) {
        rpc_destroy_sprite(job, tokens, count);
    } else if (strcmp(tokens[0], "place_sprite") == 0) {
        rpc_place_sprite(job, tokens, count);
    } else if (strcmp(tokens[0], "placement_up") == 0 ||
               strcmp(tokens[0], "placement_down") == 0 ||
               strcmp(tokens[0], "placement_top") == 0 ||
               strcmp(tokens[0], "placement_bottom") == 0 ||
               strcmp(tokens[0], "destroy_placement") == 0) {
        rpc_placement_simple(job, tokens, count);
    } else if (strcmp(tokens[0], "set_animation_params") == 0) {
        rpc_animation_params(job, tokens, count);
    } else if (strcmp(tokens[0], "generate") == 0) {
        rpc_generate(job, tokens, count);
    } else if (strcmp(tokens[0], "share_canvas") == 0) {
        rpc_share_canvas(job, tokens, count);
    } else if (strcmp(tokens[0], "barrier") == 0) {
        rpc_barrier(job, tokens, count);
    } else if (strcmp(tokens[0], "set_animation_function") == 0 ||
               strcmp(tokens[0], "frame_size_bytes") == 0 ||
               strcmp(tokens[0], "generate_frame") == 0) {
        complete_job(job, "-1");
    } else {
        complete_job(job, "-1");
    }
}

static void *worker_main(void *arg) {
    (void)arg;
    for (;;) {
        struct job *job;
        pthread_mutex_lock(&state_lock);
        while (work_head == NULL && !shutting_down) {
            pthread_cond_wait(&work_available, &state_lock);
        }
        if (shutting_down) {
            pthread_mutex_unlock(&state_lock);
            return NULL;
        }
        job = work_head;
        work_head = job->next;
        if (work_head == NULL) {
            work_tail = NULL;
        }
        pthread_mutex_unlock(&state_lock);
        execute_job(job);
    }
}

static void finish_completed_jobs_locked(void) {
    struct client *client = clients;
    while (client != NULL) {
        if (client->current != NULL && client->current->complete) {
            struct job *done = client->current;
            if (client->alive && client->s2c_fd >= 0) {
                write_line_fd(client->s2c_fd, done->response);
            }
            client->current = NULL;
            free(done);
            schedule_client_locked(client);
        }
        client = client->next;
    }
}

static void accept_signal_client(pid_t pid) {
    struct client *client;
    char c2s[FIFO_NAME_MAX];
    char s2c[FIFO_NAME_MAX];

    if (make_fifo_names(pid, c2s, sizeof(c2s), s2c, sizeof(s2c)) != 0) {
        return;
    }
    unlink(c2s);
    unlink(s2c);
    if (mkfifo(c2s, 0666) != 0 || mkfifo(s2c, 0666) != 0) {
        unlink(c2s);
        unlink(s2c);
        return;
    }
    client = calloc(1, sizeof(*client));
    if (client == NULL) {
        unlink(c2s);
        unlink(s2c);
        return;
    }
    client->pid = pid;
    client->alive = 1;
    client->c2s_fd = open(c2s, O_RDONLY | O_NONBLOCK);
    client->s2c_fd = -1;
    snprintf(client->c2s_name, sizeof(client->c2s_name), "%s", c2s);
    snprintf(client->s2c_name, sizeof(client->s2c_name), "%s", s2c);
    if (client->c2s_fd < 0) {
        free(client);
        unlink(c2s);
        unlink(s2c);
        return;
    }
    pthread_mutex_lock(&state_lock);
    client->next = clients;
    clients = client;
    pthread_mutex_unlock(&state_lock);
    kill(pid, SIGUSR2);
}

static void open_pending_writers_locked(void) {
    struct client *client = clients;
    while (client != NULL) {
        if (client->alive && client->s2c_fd < 0) {
            int fd = open(client->s2c_name, O_WRONLY | O_NONBLOCK);
            if (fd >= 0) {
                client->s2c_fd = fd;
            }
        }
        client = client->next;
    }
}

static int handle_login_locked(struct client *client, char *line) {
    char *tokens[3];
    char copy[LINE_MAX_LEN];
    int count;
    long balance = 0;

    snprintf(copy, sizeof(copy), "%s", line);
    count = tokenize(copy, tokens, 3);
    if (count == 2 && strcmp(tokens[0], "Login") == 0 &&
        valid_username(tokens[1])) {
        if (user_balance(tokens[1], &balance) && balance > 0) {
            snprintf(client->username, sizeof(client->username), "%s",
                     tokens[1]);
            client->logged_in = 1;
            if (client->s2c_fd >= 0) {
                char msg[64];
                snprintf(msg, sizeof(msg), "%ld", balance);
                write_line_fd(client->s2c_fd, msg);
            }
        } else {
            if (client->s2c_fd >= 0) {
                if (balance <= 0 && user_balance(tokens[1], &balance)) {
                    write_line_fd(client->s2c_fd, "Reject BALANCE");
                } else {
                    write_line_fd(client->s2c_fd, "Reject UNAUTHORISED");
                }
            }
            client->reject_close_at = time(NULL) + 1;
        }
        return 1;
    }
    return 0;
}

static void handle_client_line_locked(struct client *client, char *line) {
    trim_newline(line);
    if (strcmp(line, "Disconnect") == 0) {
        disconnect_client_locked(client);
        return;
    }
    if (!client->logged_in) {
        (void)handle_login_locked(client, line);
        return;
    }
    if (queue_request_locked(client, line,
                             strncmp(line, "generate", 8) == 0
                                 ? RESPONSE_GENERATE
                                 : RESPONSE_RPC) != 0) {
        if (client->s2c_fd >= 0) {
            write_line_fd(client->s2c_fd, "-3");
        }
    }
}

static void read_from_client_locked(struct client *client) {
    for (;;) {
        char chunk[256];
        ssize_t got = read(client->c2s_fd, chunk, sizeof(chunk));
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            disconnect_client_locked(client);
            return;
        }
        if (got == 0) {
            if (client->saw_writer) {
                disconnect_client_locked(client);
            }
            return;
        }
        client->saw_writer = 1;
        for (ssize_t i = 0; i < got; i++) {
            if (client->read_used + 1 >= sizeof(client->read_buf)) {
                client->read_used = 0;
                if (client->s2c_fd >= 0) {
                    write_line_fd(client->s2c_fd, "-1");
                }
            }
            client->read_buf[client->read_used++] = chunk[i];
            if (chunk[i] == '\n') {
                client->read_buf[client->read_used] = '\0';
                handle_client_line_locked(client, client->read_buf);
                client->read_used = 0;
                if (!client->alive) {
                    return;
                }
            }
        }
    }
}

static void periodic_client_checks_locked(void) {
    struct client *client = clients;
    time_t now = time(NULL);

    while (client != NULL) {
        if (client->alive && client->reject_close_at > 0 &&
            client->reject_close_at <= now) {
            disconnect_client_locked(client);
        } else if (client->alive && kill(client->pid, 0) != 0 &&
                   errno == ESRCH) {
            disconnect_client_locked(client);
        }
        client = client->next;
    }
    struct canvas_entry *canvas = canvases;
    while (canvas != NULL) {
        release_barrier_if_ready(canvas);
        canvas = canvas->next;
    }
}

static void poll_clients(void) {
    struct pollfd *fds;
    struct client **map;
    nfds_t count = 0;
    nfds_t i = 0;

    pthread_mutex_lock(&state_lock);
    struct client *client = clients;
    while (client != NULL) {
        if (client->alive && client->c2s_fd >= 0 && client->s2c_fd >= 0) {
            count++;
        }
        client = client->next;
    }
    fds = calloc(count == 0 ? 1 : count, sizeof(*fds));
    map = calloc(count == 0 ? 1 : count, sizeof(*map));
    if (fds == NULL || map == NULL) {
        free(fds);
        free(map);
        pthread_mutex_unlock(&state_lock);
        return;
    }
    client = clients;
    while (client != NULL) {
        if (client->alive && client->c2s_fd >= 0 && client->s2c_fd >= 0) {
            fds[i].fd = client->c2s_fd;
            fds[i].events = POLLIN | POLLHUP;
            map[i] = client;
            i++;
        }
        client = client->next;
    }
    pthread_mutex_unlock(&state_lock);

    if (poll(fds, count, 100) > 0) {
        pthread_mutex_lock(&state_lock);
        for (i = 0; i < count; i++) {
            if (map[i]->alive &&
                (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                read_from_client_locked(map[i]);
            }
        }
        pthread_mutex_unlock(&state_lock);
    }
    free(fds);
    free(map);
}

static void drain_signal_pipe(void) {
    for (;;) {
        pid_t pid;
        ssize_t got = read(signal_pipe_fds[0], &pid, sizeof(pid));
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return;
            }
            return;
        }
        if (got == 0) {
            return;
        }
        if (got == (ssize_t)sizeof(pid)) {
            pthread_mutex_lock(&state_lock);
            int known = find_client_by_pid(pid) != NULL;
            pthread_mutex_unlock(&state_lock);
            if (!known) {
                accept_signal_client(pid);
            } else {
                kill(pid, SIGUSR2);
            }
        }
    }
}

int main(int argc, char **argv) {
    long thread_count_long;
    char *end = NULL;
    pthread_t *threads;
    struct sigaction action;

    if (argc != 2) {
        fprintf(stderr, "Usage: %s <threadpool size>\n", argv[0]);
        return 1;
    }
    errno = 0;
    thread_count_long = strtol(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' ||
        thread_count_long < 1) {
        fprintf(stderr, "Invalid threadpool size\n");
        return 1;
    }
    threads = calloc((size_t)thread_count_long, sizeof(*threads));
    if (threads == NULL) {
        return 1;
    }
    if (pipe(signal_pipe_fds) != 0) {
        free(threads);
        return 1;
    }
    fcntl(signal_pipe_fds[0], F_SETFL, O_NONBLOCK);
    fcntl(signal_pipe_fds[1], F_SETFL, O_NONBLOCK);
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = sigusr1_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL) != 0) {
        free(threads);
        return 1;
    }
    for (long i = 0; i < thread_count_long; i++) {
        if (pthread_create(&threads[i], NULL, worker_main, NULL) != 0) {
            return 1;
        }
    }
    printf("Server PID: %ld.\n", (long)getpid());
    fflush(stdout);
    for (;;) {
        drain_signal_pipe();
        pthread_mutex_lock(&state_lock);
        open_pending_writers_locked();
        finish_completed_jobs_locked();
        periodic_client_checks_locked();
        pthread_mutex_unlock(&state_lock);
        poll_clients();
    }
    return 0;
}
