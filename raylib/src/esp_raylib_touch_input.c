/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_raylib.h"
#include "esp_raylib_private.h"

typedef struct {
    int raw_id;
    int mapped_id;
} active_id_t;

/* One registered touch input device, appended in registration order.
 * poll_cb runs on the rendering task (from PollInputEvents). The list is not
 * locked: add/del are refused while a poll is on the stack, and must not race
 * a poll from another task. */
typedef struct esp_raylib_touch_input_t {
    esp_raylib_touch_input_poll_cb_t poll_cb;
    void *user_data;
    uint16_t native_width;
    uint16_t native_height;
    uint32_t transform;
    active_id_t active_ids[ESP_RAYLIB_MAX_TOUCH_POINTS]; /**< Active raw -> mapped IDs from last poll */
    uint8_t active_id_count;
    esp_raylib_touch_frame_t last;            /**< Last accepted raw sample, replayed when poll_cb fails */
    bool have_last;
    struct esp_raylib_touch_input_t *next;
} touch_input_t;

static touch_input_t *s_inputs;
static int s_poll_depth;

/* Monotonic non-negative ID counter shared across all devices so two devices
 * reporting raw id 0 (or a newly added device after del) cannot collide in
 * GetTouchPointId(). */
static int s_next_touch_id;

static bool list_is_busy(const char *what)
{
    if (s_poll_depth == 0) {
        return false;
    }
    ESP_LOGE(TAG, "%s from poll_cb is not allowed", what);
    return true;
}

esp_raylib_touch_input_handle_t esp_raylib_add_touch_input(const esp_raylib_touch_input_config_t *config)
{
    if (list_is_busy("esp_raylib_add_touch_input()")) {
        return NULL;
    }
    if ((config == NULL) || (config->poll_cb == NULL)) {
        ESP_LOGE(TAG, "Invalid input config: poll_cb is required");
        return NULL;
    }

    touch_input_t *in = calloc(1, sizeof(*in));
    if (in == NULL) {
        ESP_LOGE(TAG, "no RAM for input");
        return NULL;
    }

    in->poll_cb = config->poll_cb;
    in->user_data = config->user_data;
    in->native_width = config->native_width;
    in->native_height = config->native_height;
    in->transform = config->transform;

    touch_input_t **tail = &s_inputs;
    while (*tail != NULL) {
        tail = &(*tail)->next;
    }
    *tail = in;
    return in;
}

void esp_raylib_del_touch_input(esp_raylib_touch_input_handle_t input)
{
    if ((input == NULL) || list_is_busy("esp_raylib_del_touch_input()")) {
        return;
    }

    touch_input_t **link = &s_inputs;
    while (*link != NULL) {
        if (*link == input) {
            *link = input->next;
            free(input);
            return;
        }
        link = &(*link)->next;
    }
}

/* Map one sample onto a pixel axis. span is the number of discrete controller
 * positions (maximum sample + 1). span <= 0 means the sample is already a
 * pixel. Both ends land on pixels: 0 → 0 and span-1 → pixels-1. */
static int scale_axis(int sample, int span, int pixels)
{
    if (span <= 0) {
        return sample;
    }
    if ((pixels <= 1) || (span <= 1)) {
        return 0;
    }
    if (sample < 0) {
        sample = 0;
    } else if (sample >= span) {
        sample = span - 1;
    }
    return (int)(((int64_t)sample * (pixels - 1)) / (span - 1));
}

/* Map one controller coordinate into window pixels:
 *   1. SWAP_XY (swap native_width/native_height alongside x/y),
 *   2. scale from the controller span onto window pixels (0 = already pixels),
 *   3. MIRROR_X / MIRROR_Y,
 *   4. clamp to [0, width - 1] x [0, height - 1]. */
static void transform_point(const touch_input_t *in, int *x, int *y, int width, int height)
{
    if ((width <= 0) || (height <= 0)) {
        *x = 0;
        *y = 0;
        return;
    }

    int px = *x;
    int py = *y;
    int nw = in->native_width;
    int nh = in->native_height;

    if (in->transform & ESP_RAYLIB_INPUT_SWAP_XY) {
        const int tmp = px;
        px = py;
        py = tmp;
        const int ntmp = nw;
        nw = nh;
        nh = ntmp;
    }

    px = scale_axis(px, nw, width);
    py = scale_axis(py, nh, height);

    if (in->transform & ESP_RAYLIB_INPUT_MIRROR_X) {
        px = width - 1 - px;
    }
    if (in->transform & ESP_RAYLIB_INPUT_MIRROR_Y) {
        py = height - 1 - py;
    }

    *x = (px < 0) ? 0 : ((px >= width) ? width - 1 : px);
    *y = (py < 0) ? 0 : ((py >= height) ? height - 1 : py);
}

static bool id_in_use(int id, const active_id_t *next_ids, uint8_t next_id_count)
{
    for (uint8_t i = 0; i < next_id_count; i++) {
        if (next_ids[i].mapped_id == id) {
            return true;
        }
    }
    for (const touch_input_t *dev = s_inputs; dev != NULL; dev = dev->next) {
        for (uint8_t i = 0; i < dev->active_id_count; i++) {
            if (dev->active_ids[i].mapped_id == id) {
                return true;
            }
        }
    }
    return false;
}

static int alloc_touch_id(const active_id_t *next_ids, uint8_t next_id_count)
{
    for (;;) {
        const int id = s_next_touch_id;
        s_next_touch_id = (s_next_touch_id == INT_MAX) ? 0 : (s_next_touch_id + 1);
        if (!id_in_use(id, next_ids, next_id_count)) {
            return id;
        }
    }
}

static int resolve_touch_id(const touch_input_t *in, int raw_id,
                            active_id_t *next_ids, uint8_t *next_id_count)
{
    /* Reuse the mapped ID if this raw_id was already seen earlier in this
     * frame so duplicate driver IDs stay equal and trigger the downstream
     * slot-order fallback. */
    for (uint8_t i = 0; i < *next_id_count; i++) {
        if (next_ids[i].raw_id == raw_id) {
            return next_ids[i].mapped_id;
        }
    }

    int mapped_id = -1;
    for (uint8_t i = 0; i < in->active_id_count; i++) {
        if (in->active_ids[i].raw_id == raw_id) {
            mapped_id = in->active_ids[i].mapped_id;
            break;
        }
    }
    if (mapped_id < 0) {
        mapped_id = alloc_touch_id(next_ids, *next_id_count);
    }

    if (*next_id_count < ESP_RAYLIB_MAX_TOUCH_POINTS) {
        next_ids[*next_id_count].raw_id = raw_id;
        next_ids[*next_id_count].mapped_id = mapped_id;
        (*next_id_count)++;
    }
    return mapped_id;
}

/* Sample every registered device for one frame. Called by PollInputEvents()
 * on the rendering task. A poll_cb that returns false repeats that device's
 * previous raw sample. Points are appended in registration order, after each
 * device's transform/clamp, up to the cap. */
void esp_raylib_touch_input_poll(esp_raylib_touch_frame_t *frame, int width, int height)
{
    memset(frame, 0, sizeof(*frame));
    s_poll_depth++;

    for (touch_input_t *in = s_inputs; in != NULL; in = in->next) {
        esp_raylib_touch_frame_t dev_frame;
        memset(&dev_frame, 0, sizeof(dev_frame));
        const bool fresh = in->poll_cb(in, &dev_frame, in->user_data);
        if (!fresh) {
            if (!in->have_last) {
                continue;
            }
            dev_frame = in->last;
        } else {
            if (dev_frame.count > ESP_RAYLIB_MAX_TOUCH_POINTS) {
                dev_frame.count = ESP_RAYLIB_MAX_TOUCH_POINTS;
            }
            in->last = dev_frame;
            in->have_last = true;
        }

        active_id_t next_ids[ESP_RAYLIB_MAX_TOUCH_POINTS];
        uint8_t next_id_count = 0;

        for (uint8_t i = 0; i < dev_frame.count; i++) {
            const int mapped_id = resolve_touch_id(in, dev_frame.points[i].id,
                                                   next_ids, &next_id_count);
            if (frame->count < ESP_RAYLIB_MAX_TOUCH_POINTS) {
                esp_raylib_touch_point_t *dst = &frame->points[frame->count++];
                int x = dev_frame.points[i].x;
                int y = dev_frame.points[i].y;
                transform_point(in, &x, &y, width, height);
                dst->x = (uint16_t)x;
                dst->y = (uint16_t)y;
                dst->id = mapped_id;
            }
        }

        if (next_id_count > 0) {
            memcpy(in->active_ids, next_ids, (size_t)next_id_count * sizeof(next_ids[0]));
        }
        in->active_id_count = next_id_count;
    }

    s_poll_depth--;
}

bool esp_raylib_touch_input_present(void)
{
    return s_inputs != NULL;
}
