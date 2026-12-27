/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Virtual esp_lcd panel backed by SDL3.
 *
 * The panel keeps the only authoritative frame in a host-order framebuffer.
 * Draw calls may update it from any task; the SDL thread uploads it in
 * esp_lcd_sim_pump(). SDL itself is touched only by that thread.
 *
 * Call and event flow (two-thread model):
 *
 *   GUI / SDL main thread                       console_repl / other task
 *   ─────────────────────                       ─────────────────────────
 *   app loop:
 *     lv_timer_handler()                        esp_console command:
 *       ├─ get_input()  ◄── read drv->touch       ├─ touch x y down|up
 *       │    (or drv->mouse)                      │    write drv->touch (INJECTED)
 *       │    INJECTED ─► READ                     │    SDL_PushEvent(wake) ──┐
 *       └─ draw_bitmap()                          │    poll ack w/ vTaskDelay│
 *            copy pixels to drv->framebuffer      │                          │
 *            dirty = true (wake if was false)     ├─ screenshot [path]       │
 *            if READ: mark drawn_since_read       │    lock drv->lock        │
 *                                                 │    SDL_SavePNG(fb)       │
 *     esp_lcd_sim_pump(panel, timeout_ms)         │                          │
 *       ├─ flush_wake()                           └─ quit                    │
 *       ├─ if dirty: SDL_UpdateTexture()               running = false       │
 *       ├─ SDL_RenderPresent()                         SDL_PushEvent(wake) ──┤
 *       ├─ settle_touch():                                                   │
 *       │    INJECTED ─► timeout_ms = 0                                      │
 *       │    READ (drawn+5ms quiet, or 80ms)                                 │
 *       │         ─► ACKED (touch_acked_seq = touch_seq)                     │
 *       └─ SDL_WaitEventTimeout(timeout_ms) ◄────────── mouse / window / ────┘
 *            ├─ mouse  ─► drv->mouse                    wake event
 *            └─ close  ─► running = false
 *
 * All drv->* state above is guarded by pthread_mutex drv->lock; never hold
 * drv->lock across any FreeRTOS call (see sim_panel_t).
 */
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_lcd_panel_interface.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lcd_sim_priv.h"
#include "esp_lcd_sim_sdl_backend.h"

static const char *TAG = "lcd_sim";

#define SIM_MAX_DIMENSION        8192
#define SIM_MAX_SCALE            16
/* A CLI touch should return after its visual response is in the framebuffer
 * so a following `screenshot` sees the updated frame without sleeping.
 * Without a GUI-specific "frame complete" hook, settle heuristically after
 * the GUI draws and stays quiet briefly (helps async/cross-frame renderers
 * such as double-buffered present tasks avoid partial-frame captures), or at
 * SIM_TOUCH_SETTLE_MS when no redraw occurs. This is best-effort: background
 * animations may trigger early settle, and frames slower than 80 ms may not
 * finish in time. */
#define SIM_TOUCH_SETTLE_MS      80
#define SIM_TOUCH_QUIET_MS       5

typedef enum {
    TOUCH_ACKED,    /* nothing in flight */
    TOUCH_INJECTED, /* waiting for the GUI to read it */
    TOUCH_READ,     /* read, waiting for the resulting frame to settle */
} sim_touch_phase_t;

typedef struct {
    esp_lcd_panel_t base;
    int width;
    int height;
    size_t bytes_per_pixel;
    uint32_t sdl_format;
    bool byteswap;
    esp_lcd_sim_sdl_t *sdl;
    atomic_bool running;

    /* Use a native pthread mutex for all shared state so hot draw/input loops
     * never touch FreeRTOS queue/mutex internals on the Linux port (queue.c:1718).
     * Never hold drv->lock across a FreeRTOS call; for the low-frequency CLI
     * touch wait, yield outside the lock with vTaskDelay(1) so higher-priority
     * REPL tasks still give the FreeRTOS scheduler turn to the GUI task. */
    pthread_mutex_t lock;                   /* protects everything below */
    bool lock_initialized;
    uint8_t *framebuffer;                   /* host byte order */
    bool framebuffer_dirty;                 /* not uploaded to SDL yet */
    esp_lcd_sim_input_t mouse;
    esp_lcd_sim_input_t touch;              /* injected state, valid while touch_active */
    bool touch_active;
    sim_touch_phase_t touch_phase;
    uint32_t touch_seq;
    uint32_t touch_acked_seq;
    uint64_t touch_read_ms;
    uint64_t touch_last_draw_ms;
    bool drawn_since_read;
} sim_panel_t;

/* SDL's video and event state are process-wide, so only one panel is supported. */
static sim_panel_t *s_panel = NULL;

static sim_panel_t *sim_panel_from_handle(esp_lcd_panel_handle_t panel)
{
    return (s_panel && panel == &s_panel->base) ? s_panel : NULL;
}

bool esp_lcd_sim_panel_is_valid(esp_lcd_panel_handle_t panel)
{
    return sim_panel_from_handle(panel) != NULL;
}

static uint64_t sim_now_ms(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* ---------------------------------------------------------------- esp_lcd_panel_t */

static esp_err_t sim_panel_del(esp_lcd_panel_t *panel)
{
    sim_panel_t *drv = __containerof(panel, sim_panel_t, base);
    esp_lcd_sim_cli_commands_unregister(panel);
    s_panel = NULL;
    esp_lcd_sim_sdl_delete(drv->sdl);
    if (drv->lock_initialized) {
        pthread_mutex_destroy(&drv->lock);
    }
    free(drv->framebuffer);
    free(drv);
    return ESP_OK;
}

static esp_err_t sim_panel_init(esp_lcd_panel_t *panel)
{
    sim_panel_t *drv = __containerof(panel, sim_panel_t, base);
    pthread_mutex_lock(&drv->lock);
    memset(drv->framebuffer, 0, (size_t)drv->width * drv->height * drv->bytes_per_pixel);
    drv->framebuffer_dirty = true;
    pthread_mutex_unlock(&drv->lock);
    esp_lcd_sim_sdl_wake();
    return ESP_OK;
}

/* There is no hardware to program. The framebuffer is shown exactly as drawn, so orientation,
 * gap, inversion, power and brightness settings are accepted and ignored. */
static esp_err_t sim_panel_reset(esp_lcd_panel_t *panel)
{
    (void)panel;
    return ESP_OK;
}

static esp_err_t sim_panel_disp_on_off(esp_lcd_panel_t *panel, bool on_off)
{
    (void)panel;
    (void)on_off;
    return ESP_OK;
}

static esp_err_t sim_panel_disp_sleep(esp_lcd_panel_t *panel, bool sleep)
{
    (void)panel;
    (void)sleep;
    return ESP_OK;
}

static esp_err_t sim_panel_set_brightness(esp_lcd_panel_t *panel, int brightness)
{
    (void)panel;
    (void)brightness;
    return ESP_OK;
}

static esp_err_t sim_panel_invert_color(esp_lcd_panel_t *panel, bool invert_color_data)
{
    (void)panel;
    (void)invert_color_data;
    return ESP_OK;
}

static esp_err_t sim_panel_mirror(esp_lcd_panel_t *panel, bool x_axis, bool y_axis)
{
    (void)panel;
    (void)x_axis;
    (void)y_axis;
    return ESP_OK;
}

static esp_err_t sim_panel_swap_xy(esp_lcd_panel_t *panel, bool swap_axes)
{
    (void)panel;
    (void)swap_axes;
    return ESP_OK;
}

static esp_err_t sim_panel_set_gap(esp_lcd_panel_t *panel, int x_gap, int y_gap)
{
    (void)panel;
    (void)x_gap;
    (void)y_gap;
    return ESP_OK;
}

static esp_err_t sim_panel_draw_bitmap_2d(esp_lcd_panel_t *panel, int x_start, int y_start, int x_end, int y_end,
                                          const void *src_data, size_t src_x_size, size_t src_y_size,
                                          int src_x_start, int src_y_start, int src_x_end, int src_y_end)
{
    sim_panel_t *drv = __containerof(panel, sim_panel_t, base);
    int64_t dst_width = (int64_t)x_end - x_start;
    int64_t dst_height = (int64_t)y_end - y_start;

    ESP_RETURN_ON_FALSE(src_data && dst_width > 0 && dst_height > 0
                        && (int64_t)src_x_end - src_x_start == dst_width
                        && (int64_t)src_y_end - src_y_start == dst_height
                        && src_x_start >= 0 && src_y_start >= 0
                        && (uint64_t)src_x_end <= src_x_size && (uint64_t)src_y_end <= src_y_size
                        && src_x_size <= SIZE_MAX / drv->bytes_per_pixel
                        && src_y_size <= SIZE_MAX / (src_x_size * drv->bytes_per_pixel),
                        ESP_ERR_INVALID_ARG, TAG, "invalid bitmap region");

    /* Match the other esp_lcd panel drivers: draw the part that falls inside the panel. */
    int x1 = x_start < 0 ? 0 : x_start;
    int y1 = y_start < 0 ? 0 : y_start;
    int x2 = x_end > drv->width ? drv->width : x_end;
    int y2 = y_end > drv->height ? drv->height : y_end;
    if (x1 >= x2 || y1 >= y2) {
        return ESP_OK;
    }

    size_t bpp = drv->bytes_per_pixel;
    size_t row_pixels = (size_t)(x2 - x1);
    size_t src_stride = src_x_size * bpp;
    size_t dst_stride = (size_t)drv->width * bpp;
    int64_t src_x = (int64_t)src_x_start + x1 - x_start;
    int64_t src_y = (int64_t)src_y_start + y1 - y_start;
    const uint8_t *src = (const uint8_t *)src_data + ((size_t)src_y * src_x_size + (size_t)src_x) * bpp;

    pthread_mutex_lock(&drv->lock);
    uint8_t *dst = drv->framebuffer + (size_t)y1 * dst_stride + (size_t)x1 * bpp;
    for (int y = y1; y < y2; y++) {
        if (drv->byteswap) {
            for (size_t x = 0; x < row_pixels; x++) {
                dst[2 * x] = src[2 * x + 1];
                dst[2 * x + 1] = src[2 * x];
            }
        } else {
            memcpy(dst, src, row_pixels * bpp);
        }
        src += src_stride;
        dst += dst_stride;
    }
    /* Wake only on the clean -> dirty edge: pump() uploads the whole framebuffer
     * at once, so partial-buffer chunks after the first do not need extra events. */
    bool wake = !drv->framebuffer_dirty;
    drv->framebuffer_dirty = true;
    if (drv->touch_phase == TOUCH_READ) {
        /* Record draw activity so sim_panel_settle_touch() can ack once quiet. */
        drv->drawn_since_read = true;
        drv->touch_last_draw_ms = sim_now_ms();
    }
    pthread_mutex_unlock(&drv->lock);

    /* The SDL thread may be sleeping in esp_lcd_sim_pump() while another task draws. */
    if (wake) {
        esp_lcd_sim_sdl_wake();
    }
    return ESP_OK;
}

static esp_err_t sim_panel_draw_bitmap(esp_lcd_panel_t *panel, int x_start, int y_start,
                                       int x_end, int y_end, const void *color_data)
{
    /* x_end/y_end are exclusive. The 2D variant rejects negative or reversed regions. */
    int64_t width = (int64_t)x_end - x_start;
    int64_t height = (int64_t)y_end - y_start;
    ESP_RETURN_ON_FALSE(width > 0 && height > 0 && width <= INT_MAX && height <= INT_MAX,
                        ESP_ERR_INVALID_ARG, TAG, "invalid bitmap region");
    return sim_panel_draw_bitmap_2d(panel, x_start, y_start, x_end, y_end, color_data,
                                    (size_t)width, (size_t)height, 0, 0, (int)width, (int)height);
}

/* ---------------------------------------------------------------- creation */

esp_err_t esp_lcd_new_panel_sim(const esp_lcd_sim_config_t *config, esp_lcd_panel_handle_t *ret_panel)
{
    esp_err_t ret = ESP_OK;
    sim_panel_t *drv = NULL;
    size_t bytes_per_pixel = 0;
    uint32_t sdl_format = 0;
    bool byteswap = false;

    ESP_RETURN_ON_FALSE(ret_panel, ESP_ERR_INVALID_ARG, TAG, "ret_panel is NULL");
    *ret_panel = NULL;
    ESP_RETURN_ON_FALSE(config, ESP_ERR_INVALID_ARG, TAG, "config is NULL");
    ESP_RETURN_ON_FALSE(config->width > 0 && config->width <= SIM_MAX_DIMENSION
                        && config->height > 0 && config->height <= SIM_MAX_DIMENSION
                        && config->scale >= 0 && config->scale <= SIM_MAX_SCALE,
                        ESP_ERR_INVALID_ARG, TAG, "panel size or scale out of range");
    ESP_RETURN_ON_FALSE(!s_panel, ESP_ERR_INVALID_STATE, TAG, "only one sim panel is supported");
    ESP_RETURN_ON_ERROR(esp_lcd_sim_sdl_pixel_format(config->color_format, &sdl_format, &bytes_per_pixel, &byteswap),
                        TAG, "unsupported color format");

    drv = calloc(1, sizeof(sim_panel_t));
    ESP_GOTO_ON_FALSE(drv, ESP_ERR_NO_MEM, err, TAG, "no mem for sim panel");
    drv->width = config->width;
    drv->height = config->height;
    drv->bytes_per_pixel = bytes_per_pixel;
    drv->sdl_format = sdl_format;
    drv->byteswap = byteswap;
    drv->framebuffer_dirty = true;
    atomic_init(&drv->running, true);
    drv->framebuffer = calloc((size_t)config->width * config->height, bytes_per_pixel);
    ESP_GOTO_ON_FALSE(drv->framebuffer, ESP_ERR_NO_MEM, err, TAG, "no mem for framebuffer");
    ESP_GOTO_ON_FALSE(pthread_mutex_init(&drv->lock, NULL) == 0, ESP_ERR_NO_MEM, err, TAG, "no mem for mutex");
    drv->lock_initialized = true;
    ESP_GOTO_ON_ERROR(esp_lcd_sim_sdl_create(config, sdl_format, bytes_per_pixel, &drv->sdl),
                      err, TAG, "failed to create SDL preview");

    drv->base.del = sim_panel_del;
    drv->base.init = sim_panel_init;
    drv->base.reset = sim_panel_reset;
    drv->base.draw_bitmap = sim_panel_draw_bitmap;
    drv->base.draw_bitmap_2d = sim_panel_draw_bitmap_2d;
    drv->base.disp_on_off = sim_panel_disp_on_off;
    drv->base.disp_sleep = sim_panel_disp_sleep;
    drv->base.set_brightness = sim_panel_set_brightness;
    drv->base.invert_color = sim_panel_invert_color;
    drv->base.mirror = sim_panel_mirror;
    drv->base.swap_xy = sim_panel_swap_xy;
    drv->base.set_gap = sim_panel_set_gap;

    s_panel = drv;
    *ret_panel = &drv->base;
    ESP_LOGI(TAG, "SDL sim panel created (%dx%d)", drv->width, drv->height);
    return ESP_OK;

err:
    if (drv) {
        if (drv->lock_initialized) {
            pthread_mutex_destroy(&drv->lock);
        }
        free(drv->framebuffer);
        free(drv);
    }
    return ret;
}

/* ---------------------------------------------------------------- GUI loop */

bool esp_lcd_sim_is_running(esp_lcd_panel_handle_t panel)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    return drv && atomic_load(&drv->running);
}

void esp_lcd_sim_panel_request_stop(esp_lcd_panel_handle_t panel)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    /* atomic_exchange ensures only the first caller (window close or CLI quit) wakes SDL. */
    if (!drv || !atomic_exchange(&drv->running, false)) {
        return;
    }
    esp_lcd_sim_sdl_wake();
}

/* Acknowledge a settled CLI touch, and cap pump()'s sleep so we wake up on time.
 * Also guards against wake-ups dropped by esp_lcd_sim_sdl_flush_wake() for
 * concurrent stop or touch-injection requests. */
static uint32_t sim_panel_settle_touch(sim_panel_t *drv, uint32_t timeout_ms)
{
    if (!atomic_load(&drv->running)) {
        return 0;
    }

    pthread_mutex_lock(&drv->lock);
    if (drv->touch_phase == TOUCH_INJECTED) {
        /* Do not sleep while an injected touch is unread: return immediately so
         * the next GUI tick calls esp_lcd_sim_get_input() to pick it up. */
        timeout_ms = 0;
    } else if (drv->touch_phase == TOUCH_READ) {
        uint64_t now = sim_now_ms();
        uint64_t since_read = now - drv->touch_read_ms;
        uint64_t quiet_for = drv->drawn_since_read ? now - drv->touch_last_draw_ms : 0;
        if (since_read >= SIM_TOUCH_SETTLE_MS || (drv->drawn_since_read && quiet_for >= SIM_TOUCH_QUIET_MS)) {
            drv->touch_phase = TOUCH_ACKED;
            drv->touch_acked_seq = drv->touch_seq;
        } else {
            /* Clamp sleep to the earlier of the quiet window or the 80 ms fallback. */
            uint64_t remaining = SIM_TOUCH_SETTLE_MS - since_read;
            if (drv->drawn_since_read) {
                uint64_t until_quiet = SIM_TOUCH_QUIET_MS - quiet_for;
                if (until_quiet < remaining) {
                    remaining = until_quiet;
                }
            }
            uint32_t remaining_ms = (uint32_t)remaining;
            timeout_ms = timeout_ms < remaining_ms ? timeout_ms : remaining_ms;
        }
    }
    pthread_mutex_unlock(&drv->lock);
    return timeout_ms;
}

void esp_lcd_sim_pump(esp_lcd_panel_handle_t panel, uint32_t timeout_ms)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    if (!drv || !atomic_load(&drv->running)) {
        return;
    }

    /* Wake-ups queued before here are covered by the upload and state checks below.
     * Any draw, touch or stop racing after them queues a new wake-up, so none can be lost. */
    esp_lcd_sim_sdl_flush_wake();
    pthread_mutex_lock(&drv->lock);
    if (drv->framebuffer_dirty && esp_lcd_sim_sdl_upload(drv->sdl, drv->framebuffer)) {
        drv->framebuffer_dirty = false;
    }
    pthread_mutex_unlock(&drv->lock);
    esp_lcd_sim_sdl_present(drv->sdl);

    if (!atomic_load(&drv->running)) {
        return;
    }
    timeout_ms = sim_panel_settle_touch(drv, timeout_ms);
    esp_lcd_sim_input_t pointer;
    bool closed = esp_lcd_sim_sdl_poll_events(drv->sdl, timeout_ms, &pointer);
    pthread_mutex_lock(&drv->lock);
    drv->mouse = pointer;
    pthread_mutex_unlock(&drv->lock);
    if (closed) {
        esp_lcd_sim_panel_request_stop(panel);
    }
}

esp_err_t esp_lcd_sim_get_input(esp_lcd_panel_handle_t panel, esp_lcd_sim_input_t *input)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    ESP_RETURN_ON_FALSE(drv && input, ESP_ERR_INVALID_ARG, TAG, "invalid argument");

    pthread_mutex_lock(&drv->lock);
    if (drv->touch_active) {
        *input = drv->touch;
        if (drv->touch_phase == TOUCH_INJECTED) {
            drv->touch_phase = TOUCH_READ;
            drv->touch_read_ms = sim_now_ms();
            drv->touch_last_draw_ms = drv->touch_read_ms;
            drv->drawn_since_read = false;
            /* A release is reported once; the host mouse then takes over again. */
            drv->touch_active = drv->touch.pressed;
        }
    } else {
        *input = drv->mouse;
    }
    pthread_mutex_unlock(&drv->lock);
    return ESP_OK;
}

/* ---------------------------------------------------------------- console services */

esp_err_t esp_lcd_sim_panel_inject_touch(esp_lcd_panel_handle_t panel, int x, int y, bool pressed,
                                         uint32_t timeout_ms)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    ESP_RETURN_ON_FALSE(drv, ESP_ERR_INVALID_ARG, TAG, "invalid panel handle");
    ESP_RETURN_ON_FALSE(x >= 0 && x < drv->width && y >= 0 && y < drv->height,
                        ESP_ERR_INVALID_ARG, TAG, "touch (%d, %d) is outside the %dx%d panel",
                        x, y, drv->width, drv->height);
    ESP_RETURN_ON_FALSE(atomic_load(&drv->running), ESP_ERR_INVALID_STATE, TAG, "panel is stopped");

    pthread_mutex_lock(&drv->lock);
    drv->touch = (esp_lcd_sim_input_t) {
        .pressed = pressed, .x = x, .y = y
    };
    drv->touch_active = true;
    drv->touch_phase = TOUCH_INJECTED;
    /* Sequence number ties each ack to this injection, so a late ack from an
     * earlier timed-out call cannot satisfy a newer touch. */
    uint32_t seq = ++drv->touch_seq;
    pthread_mutex_unlock(&drv->lock);
    ESP_RETURN_ON_FALSE(atomic_load(&drv->running), ESP_ERR_INVALID_STATE, TAG, "panel is stopped");
    esp_lcd_sim_sdl_wake();

    uint64_t deadline_ms = sim_now_ms() + timeout_ms;
    while (atomic_load(&drv->running)) {
        pthread_mutex_lock(&drv->lock);
        bool acked = (drv->touch_acked_seq == seq);
        pthread_mutex_unlock(&drv->lock);
        if (acked) {
            return ESP_OK;
        }
        uint64_t now_ms = sim_now_ms();
        if (now_ms >= deadline_ms) {
            break;
        }
        vTaskDelay(1);
    }
    if (!atomic_load(&drv->running)) {
        return ESP_ERR_INVALID_STATE;
    }
    pthread_mutex_lock(&drv->lock);
    /* Re-check in case the GUI settled this touch right as the deadline passed. */
    if (drv->touch_acked_seq == seq) {
        pthread_mutex_unlock(&drv->lock);
        return ESP_OK;
    }
    if (drv->touch_phase == TOUCH_INJECTED && drv->touch_seq == seq) {
        drv->touch_active = false;
        drv->touch_phase = TOUCH_ACKED;
    }
    pthread_mutex_unlock(&drv->lock);
    ESP_LOGE(TAG, "the GUI did not read the touch state");
    return ESP_ERR_TIMEOUT;
}

esp_err_t esp_lcd_sim_panel_save_png(esp_lcd_panel_handle_t panel, const char *filepath)
{
    sim_panel_t *drv = sim_panel_from_handle(panel);
    ESP_RETURN_ON_FALSE(drv && filepath && filepath[0] != '\0', ESP_ERR_INVALID_ARG, TAG, "invalid argument");

    /* Encoding under the lock produces a consistent snapshot; draw calls wait for it. */
    pthread_mutex_lock(&drv->lock);
    esp_err_t ret = esp_lcd_sim_sdl_save_png(drv->sdl_format, drv->width, drv->height, drv->bytes_per_pixel,
                                             drv->framebuffer, filepath);
    pthread_mutex_unlock(&drv->lock);
    return ret;
}
