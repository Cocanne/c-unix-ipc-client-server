#define _POSIX_C_SOURCE 200809L

#include "animate.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct canvas {
    size_t height;
    size_t width;
    color_t background;
    struct sprite_placement *placements;
};

struct sprite {
    size_t width;
    size_t height;
    color_t color;
    bool filled;
    unsigned refs;
    char *file;
};

struct sprite_placement {
    struct canvas *canvas;
    struct sprite *sprite;
    ssize_t x;
    ssize_t y;
    ssize_t vx;
    ssize_t vy;
    ssize_t ax;
    ssize_t ay;
    struct sprite_placement *prev;
    struct sprite_placement *next;
};

struct canvas *animate_create_canvas(size_t height, size_t width,
                                     color_t background_color) {
    struct canvas *canvas = calloc(1, sizeof(*canvas));
    if (canvas == NULL || height == 0 || width == 0) {
        free(canvas);
        return NULL;
    }
    canvas->height = height;
    canvas->width = width;
    canvas->background = background_color;
    return canvas;
}

void animate_destroy_canvas(struct canvas *canvas) {
    struct sprite_placement *cur;

    if (canvas == NULL) {
        return;
    }
    cur = canvas->placements;
    while (cur != NULL) {
        struct sprite_placement *next = cur->next;
        if (cur->sprite != NULL && cur->sprite->refs > 0) {
            cur->sprite->refs--;
        }
        free(cur);
        cur = next;
    }
    free(canvas);
}

struct sprite *animate_create_sprite(const char *file) {
    struct sprite *sprite = calloc(1, sizeof(*sprite));
    if (sprite == NULL || file == NULL || file[0] == '\0') {
        free(sprite);
        return NULL;
    }
    sprite->width = 16;
    sprite->height = 16;
    sprite->color = 0xffffffffu;
    sprite->filled = true;
    sprite->file = strdup(file);
    if (sprite->file == NULL) {
        free(sprite);
        return NULL;
    }
    return sprite;
}

struct sprite *animate_create_rectangle(size_t width, size_t height, color_t c,
                                        bool filled) {
    struct sprite *sprite = calloc(1, sizeof(*sprite));
    if (sprite == NULL || width == 0 || height == 0) {
        free(sprite);
        return NULL;
    }
    sprite->width = width;
    sprite->height = height;
    sprite->color = c;
    sprite->filled = filled;
    return sprite;
}

struct sprite *animate_create_circle(size_t radius, color_t c, bool filled) {
    struct sprite *sprite = calloc(1, sizeof(*sprite));
    if (sprite == NULL || radius == 0) {
        free(sprite);
        return NULL;
    }
    sprite->width = radius * 2 + 1;
    sprite->height = radius * 2 + 1;
    sprite->color = c;
    sprite->filled = filled;
    return sprite;
}

bool animate_destroy_sprite(struct sprite *sprite) {
    if (sprite == NULL || sprite->refs != 0) {
        return true;
    }
    free(sprite->file);
    free(sprite);
    return false;
}

struct sprite_placement *animate_place_sprite(struct canvas *canvas,
                                              struct sprite *sprite,
                                              ssize_t x, ssize_t y) {
    struct sprite_placement *placement;

    if (canvas == NULL || sprite == NULL) {
        return NULL;
    }
    placement = calloc(1, sizeof(*placement));
    if (placement == NULL) {
        return NULL;
    }
    placement->canvas = canvas;
    placement->sprite = sprite;
    placement->x = x;
    placement->y = y;
    placement->prev = NULL;
    placement->next = canvas->placements;
    if (canvas->placements != NULL) {
        canvas->placements->prev = placement;
    }
    canvas->placements = placement;
    sprite->refs++;
    return placement;
}

static void unlink_placement(struct sprite_placement *placement) {
    if (placement->prev != NULL) {
        placement->prev->next = placement->next;
    } else if (placement->canvas != NULL) {
        placement->canvas->placements = placement->next;
    }
    if (placement->next != NULL) {
        placement->next->prev = placement->prev;
    }
    placement->prev = NULL;
    placement->next = NULL;
}

void animate_placement_up(struct sprite_placement *placement) {
    struct sprite_placement *above;

    if (placement == NULL || placement->prev == NULL) {
        return;
    }
    above = placement->prev;
    unlink_placement(placement);
    placement->prev = above->prev;
    placement->next = above;
    above->prev = placement;
    if (placement->prev != NULL) {
        placement->prev->next = placement;
    } else {
        placement->canvas->placements = placement;
    }
}

void animate_placement_down(struct sprite_placement *placement) {
    struct sprite_placement *below;

    if (placement == NULL || placement->next == NULL) {
        return;
    }
    below = placement->next;
    unlink_placement(placement);
    placement->next = below->next;
    placement->prev = below;
    below->next = placement;
    if (placement->next != NULL) {
        placement->next->prev = placement;
    }
}

void animate_placement_top(struct sprite_placement *placement) {
    if (placement == NULL || placement->prev == NULL) {
        return;
    }
    unlink_placement(placement);
    placement->prev = NULL;
    placement->next = placement->canvas->placements;
    if (placement->next != NULL) {
        placement->next->prev = placement;
    }
    placement->canvas->placements = placement;
}

void animate_placement_bottom(struct sprite_placement *placement) {
    struct sprite_placement *cur;

    if (placement == NULL || placement->next == NULL) {
        return;
    }
    unlink_placement(placement);
    cur = placement->canvas->placements;
    while (cur->next != NULL) {
        cur = cur->next;
    }
    cur->next = placement;
    placement->prev = cur;
    placement->next = NULL;
}

void animate_destroy_placement(struct sprite_placement *placement) {
    if (placement == NULL) {
        return;
    }
    unlink_placement(placement);
    if (placement->sprite != NULL && placement->sprite->refs > 0) {
        placement->sprite->refs--;
    }
    free(placement);
}

void animate_set_animation_params(struct sprite_placement *placement,
                                  ssize_t vx, ssize_t vy, ssize_t ax,
                                  ssize_t ay) {
    if (placement == NULL) {
        return;
    }
    placement->vx = vx;
    placement->vy = vy;
    placement->ax = ax;
    placement->ay = ay;
}

void animate_set_animation_function(struct sprite_placement *placement,
                                    animate_fn fn, void *priv) {
    (void)placement;
    (void)fn;
    (void)priv;
}

size_t animate_frame_size_bytes(struct canvas *canvas) {
    if (canvas == NULL) {
        return 0;
    }
    return canvas->height * canvas->width * sizeof(color_t);
}

static void draw_sprite(color_t *pixels, const struct canvas *canvas,
                        const struct sprite_placement *placement,
                        size_t frame, size_t frame_rate) {
    ssize_t x0;
    ssize_t y0;
    size_t y;

    if (frame_rate == 0) {
        frame_rate = 1;
    }
    x0 = placement->x + placement->vx * (ssize_t)frame / (ssize_t)frame_rate;
    y0 = placement->y + placement->vy * (ssize_t)frame / (ssize_t)frame_rate;
    for (y = 0; y < placement->sprite->height; y++) {
        size_t x;
        ssize_t cy = y0 + (ssize_t)y;
        if (cy < 0 || (size_t)cy >= canvas->height) {
            continue;
        }
        for (x = 0; x < placement->sprite->width; x++) {
            ssize_t cx = x0 + (ssize_t)x;
            if (cx < 0 || (size_t)cx >= canvas->width) {
                continue;
            }
            pixels[(size_t)cy * canvas->width + (size_t)cx] =
                placement->sprite->color;
        }
    }
}

void animate_generate_frame(const struct canvas *canvas, size_t frame,
                            size_t frame_rate, void *buf) {
    color_t *pixels = buf;
    struct sprite_placement *cur;
    size_t total;
    size_t i;

    if (canvas == NULL || buf == NULL) {
        return;
    }
    total = canvas->height * canvas->width;
    for (i = 0; i < total; i++) {
        pixels[i] = canvas->background;
    }
    cur = canvas->placements;
    while (cur != NULL) {
        draw_sprite(pixels, canvas, cur, frame, frame_rate);
        cur = cur->next;
    }
}
