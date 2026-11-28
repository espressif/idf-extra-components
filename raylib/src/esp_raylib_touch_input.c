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
    uint32_t id_base;                         /**< Disjoint namespace for this device's point ids */
    esp_raylib_touch_frame_t last;            /**< Last accepted raw sample, replayed when poll_cb fails */
    bool have_last;
    struct esp_raylib_touch_input_t *next;
} touch_input_t;

static touch_input_t *s_inputs;
static int s_poll_depth;

/* Raw track ids restart at 0 on every controller, so give each device a
 * disjoint range before merging points into one frame. Ids are masked to this
 * width: a driver must report stable, unique ids inside one device. */
#define IDS_PER_DEVICE 256
static uint32_t s_next_id_base;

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
    /* Keep device ID namespaces monotonic across del/add cycles so a newly
     * added device cannot inherit a recently removed device's IDs before the
     * next PollInputEvents(). GetTouchPointId() is a signed int, so wrap before
     * it would go negative. */
    if (s_next_id_base > (uint32_t)INT_MAX - IDS_PER_DEVICE) {
        s_next_id_base = 0;
    }
    in->id_base = s_next_id_base;
    s_next_id_base += IDS_PER_DEVICE;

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
        const bool fresh = in->poll_cb(&dev_frame, in->user_data);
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

        for (uint8_t i = 0; (i < dev_frame.count) && (frame->count < ESP_RAYLIB_MAX_TOUCH_POINTS); i++) {
            esp_raylib_touch_point_t *dst = &frame->points[frame->count++];
            int x = dev_frame.points[i].x;
            int y = dev_frame.points[i].y;
            transform_point(in, &x, &y, width, height);
            dst->x = (uint16_t)x;
            dst->y = (uint16_t)y;
            const uint32_t raw = (uint32_t)dev_frame.points[i].id;
            dst->id = (int)(in->id_base + (raw & (IDS_PER_DEVICE - 1u)));
        }
    }

    s_poll_depth--;
}

bool esp_raylib_touch_input_present(void)
{
    return s_inputs != NULL;
}
