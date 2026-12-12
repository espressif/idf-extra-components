/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_raylib.h"
#include "esp_raylib_private.h"

/* The single registered touch input device. poll_cb runs on the rendering
 * task (from PollInputEvents). The pointer is not locked: add/del are only
 * valid between polls on the rendering task (see the API contract). */
typedef struct esp_raylib_touch_input_t {
    esp_raylib_touch_input_poll_cb_t poll_cb;
    void *user_data;
    uint16_t native_width;
    uint16_t native_height;
    uint32_t transform;
} touch_input_t;

static touch_input_t *s_input;

esp_raylib_touch_input_handle_t esp_raylib_add_touch_input(const esp_raylib_touch_input_config_t *config)
{
    if ((config == NULL) || (config->poll_cb == NULL)) {
        ESP_LOGE(TAG, "Invalid input config: poll_cb is required");
        return NULL;
    }
    if (s_input != NULL) {
        ESP_LOGE(TAG, "only one touch input is currently supported");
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
    s_input = in;
    return in;
}

void esp_raylib_del_touch_input(esp_raylib_touch_input_handle_t input)
{
    if (input == NULL) {
        return;
    }
    if (input != s_input) {
        ESP_LOGE(TAG, "unknown touch input handle");
        return;
    }

    s_input = NULL;
    free(input);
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
 *   3. clamp to [0, width - 1] x [0, height - 1],
 *   4. MIRROR_X / MIRROR_Y. */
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
    px = (px < 0) ? 0 : ((px >= width) ? width - 1 : px);
    py = (py < 0) ? 0 : ((py >= height) ? height - 1 : py);

    if (in->transform & ESP_RAYLIB_INPUT_MIRROR_X) {
        px = width - 1 - px;
    }
    if (in->transform & ESP_RAYLIB_INPUT_MIRROR_Y) {
        py = height - 1 - py;
    }

    *x = px;
    *y = py;
}

/* Sample the registered device for one frame. Called by PollInputEvents()
 * on the rendering task. Points are transformed and clamped into the window,
 * up to the cap; track ids are passed through unchanged. */
void esp_raylib_touch_input_poll(esp_raylib_touch_frame_t *frame, int width, int height)
{
    memset(frame, 0, sizeof(*frame));

    touch_input_t *in = s_input;
    if (in == NULL) {
        return;
    }

    in->poll_cb(in, frame, in->user_data);
    if (frame->count > ESP_RAYLIB_MAX_TOUCH_POINTS) {
        frame->count = ESP_RAYLIB_MAX_TOUCH_POINTS;
    }

    for (uint8_t i = 0; i < frame->count; i++) {
        esp_raylib_touch_point_t *p = &frame->points[i];
        int x = p->x;
        int y = p->y;
        transform_point(in, &x, &y, width, height);
        p->x = (uint16_t)x;
        p->y = (uint16_t)y;
    }
}

bool esp_raylib_touch_input_present(void)
{
    return s_input != NULL;
}
