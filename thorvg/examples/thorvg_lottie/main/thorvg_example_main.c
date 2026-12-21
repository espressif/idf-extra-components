/*
 * SPDX-FileCopyrightText: 2024-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * ThorVG Lottie animation example.
 */

#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "esp_pthread.h"
#include "esp_timer.h"
#include "esp_lcd_panel_ops.h"
#include "thorvg_capi.h"
#include "example_lcd.h"

static const char *TAG = "example";

// Like ESP_ERROR_CHECK(), but keeps the Tvg_Result of the failing call
// instead of collapsing every error into ESP_FAIL.
#define EXAMPLE_TVG_CHECK(call) do { \
        Tvg_Result tvg_res_ = (call); \
        if (tvg_res_ != TVG_RESULT_SUCCESS) { \
            ESP_LOGE(TAG, "%s failed: Tvg_Result=%d (%s:%d)", \
                     #call, (int)tvg_res_, __FILE__, __LINE__); \
            abort(); \
        } \
    } while (0)

#define EXAMPLE_FS_MOUNT_POINT      "/storage"
#define EXAMPLE_LOTTIE_FILENAME     EXAMPLE_FS_MOUNT_POINT "/emoji-animation.json"
// Keep the canvas size consistent with the panel area being updated.
#define EXAMPLE_LOTTIE_SIZE_HOR     368
#define EXAMPLE_LOTTIE_SIZE_VER     448

static inline uint16_t argb8888_to_rgb565_pixel(uint32_t argb)
{
    uint8_t r = (argb >> 16) & 0xFF;
    uint8_t g = (argb >> 8) & 0xFF;
    uint8_t b = argb & 0xFF;
    uint16_t rgb565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    return (rgb565 >> 8) | (rgb565 << 8);
}

// Convert ThorVG's ARGB8888 output to the panel's byte-swapped RGB565 format.
// Two pixels per iteration: packing both results into one 32-bit store halves
// the store traffic to PSRAM and the loop overhead. The output buffer is
// heap-allocated, so it is at least 4-byte aligned.
static void argb888_to_rgb565(const uint32_t *in, uint16_t *out, size_t num_pixels)
{
    uint32_t *out32 = (uint32_t *)out;
    const size_t pairs = num_pixels / 2;
    for (size_t i = 0; i < pairs; ++i) {
        uint32_t lo = argb8888_to_rgb565_pixel(in[2 * i]);
        uint32_t hi = argb8888_to_rgb565_pixel(in[2 * i + 1]);
        out32[i] = lo | (hi << 16);
    }
    if (num_pixels & 1) {
        out[num_pixels - 1] = argb8888_to_rgb565_pixel(in[num_pixels - 1]);
    }
}

typedef struct {
    example_lcd_t *lcd;
    uint32_t *canvas_buf_argb888;
    uint16_t *canvas_buf_rgb565;
} lottie_render_ctx_t;

// Render one frame through the ThorVG-to-LCD pipeline.
static void render_lottie_frame(Tvg_Canvas canvas, Tvg_Animation animation,
                                lottie_render_ctx_t *ctx, float frame)
{
    // Frame 0 is already selected after loading and is not an error.
    Tvg_Result frame_result = tvg_animation_set_frame(animation, frame);
    if (frame_result != TVG_RESULT_SUCCESS && frame_result != TVG_RESULT_INSUFFICIENT_CONDITION) {
        ESP_LOGE(TAG, "tvg_animation_set_frame(%.0f) failed: Tvg_Result=%d", frame, (int)frame_result);
        abort();
    }
    EXAMPLE_TVG_CHECK(tvg_canvas_update(canvas));
    EXAMPLE_TVG_CHECK(tvg_canvas_draw(canvas, false));
    // The ARGB8888 buffer must not be read before rendering has completed.
    EXAMPLE_TVG_CHECK(tvg_canvas_sync(canvas));

    // Wait before reusing the buffer submitted by the previous LCD transfer.
    xSemaphoreTake(ctx->lcd->flush_done_sem, portMAX_DELAY);
    argb888_to_rgb565(ctx->canvas_buf_argb888, ctx->canvas_buf_rgb565,
                      EXAMPLE_LOTTIE_SIZE_HOR * EXAMPLE_LOTTIE_SIZE_VER);
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(ctx->lcd->panel, 0, 0,
                                              EXAMPLE_LOTTIE_SIZE_HOR,
                                              EXAMPLE_LOTTIE_SIZE_VER,
                                              ctx->canvas_buf_rgb565));
}

// Keep rendering off the application task and replay the animation.
static void *lottie_render_thread(void *arg)
{
    lottie_render_ctx_t *ctx = (lottie_render_ctx_t *)arg;

    // ThorVG creates std::thread workers; keep their stacks separate and smaller.
    esp_pthread_cfg_t worker_cfg = esp_pthread_get_default_config();
    worker_cfg.stack_size = 8 * 1024;
    ESP_ERROR_CHECK(esp_pthread_set_cfg(&worker_cfg));

    // One worker provides the best balance for the current animation and target.
    EXAMPLE_TVG_CHECK(tvg_engine_init(1));
    Tvg_Canvas canvas = tvg_swcanvas_create(TVG_ENGINE_OPTION_DEFAULT);
    ESP_ERROR_CHECK(canvas ? ESP_OK : ESP_ERR_NO_MEM);
    // Stride is measured in pixels, not bytes.
    EXAMPLE_TVG_CHECK(tvg_swcanvas_set_target(canvas, ctx->canvas_buf_argb888,
                                              EXAMPLE_LOTTIE_SIZE_HOR,
                                              EXAMPLE_LOTTIE_SIZE_HOR,
                                              EXAMPLE_LOTTIE_SIZE_VER,
                                              TVG_COLORSPACE_ARGB8888));

    Tvg_Animation animation = tvg_lottie_animation_new();
    ESP_ERROR_CHECK(animation ? ESP_OK : ESP_ERR_NO_MEM);

    Tvg_Paint picture = tvg_animation_get_picture(animation);
    EXAMPLE_TVG_CHECK(tvg_picture_load(picture, EXAMPLE_LOTTIE_FILENAME));
    EXAMPLE_TVG_CHECK(tvg_picture_set_size(picture, EXAMPLE_LOTTIE_SIZE_HOR,
                                           EXAMPLE_LOTTIE_SIZE_VER));
    EXAMPLE_TVG_CHECK(tvg_canvas_add(canvas, picture));

    float total_frames = 0;
    float duration = 0;
    EXAMPLE_TVG_CHECK(tvg_animation_get_total_frame(animation, &total_frames));
    EXAMPLE_TVG_CHECK(tvg_animation_get_duration(animation, &duration));
    ESP_ERROR_CHECK(duration > 0 && total_frames > 0 ? ESP_OK : ESP_FAIL);

    // Use elapsed time rather than render speed to keep playback rate stable.
    const int64_t duration_us = (int64_t)(duration * 1000000.0f);
    const float frame_period_us = duration * 1000000.0f / total_frames;
    int64_t loop_start_us = esp_timer_get_time();
    int last_frame = -1;

    // Playback statistics, logged once per second.
    int stat_frames = 0;
    int64_t stat_pipeline_us = 0;
    int64_t stat_log_us = loop_start_us;

    while (1) {
        int64_t elapsed_us = esp_timer_get_time() - loop_start_us;
        if (elapsed_us >= duration_us) {
            // Restart the time base every loop so the float conversion below
            // keeps sub-frame precision even after days of playback.
            loop_start_us += duration_us * (elapsed_us / duration_us);
            elapsed_us %= duration_us;
        }
        int frame = (int)((float)elapsed_us / frame_period_us);
        if (frame >= (int)total_frames) {
            frame = (int)total_frames - 1;   // guard against float rounding
        }
        if (frame != last_frame) {
            const int64_t frame_start_us = esp_timer_get_time();
            render_lottie_frame(canvas, animation, ctx, (float)frame);
            stat_pipeline_us += esp_timer_get_time() - frame_start_us;
            stat_frames++;
            last_frame = frame;
        }

        const int64_t now_us = esp_timer_get_time();
        if (now_us - stat_log_us >= 1000000) {
            ESP_LOGI(TAG, "playback: %d fps, avg frame pipeline %.1f ms",
                     stat_frames,
                     stat_frames ? (float)stat_pipeline_us / stat_frames / 1000.0f : 0.0f);
            stat_frames = 0;
            stat_pipeline_us = 0;
            stat_log_us = now_us;
        }

        // Sleep until the next frame boundary instead of polling every tick.
        const int64_t sleep_us = loop_start_us + (int64_t)((frame + 1) * frame_period_us)
                                 - esp_timer_get_time();
        if (sleep_us > 0) {
            TickType_t delay_ticks = pdMS_TO_TICKS(sleep_us / 1000);
            vTaskDelay(delay_ticks ? delay_ticks : 1);
        }
    }
}

// Mount the partition containing the bundled Lottie file.
static esp_err_t example_init_fs(void)
{
    esp_vfs_littlefs_conf_t conf = {
        .base_path = EXAMPLE_FS_MOUNT_POINT,
        .partition_label = "storage",
        .format_if_mount_failed = true,
    };
    esp_err_t ret = esp_vfs_littlefs_register(&conf);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize LittleFS (%s)", esp_err_to_name(ret));
        return ret;
    }

    size_t total = 0;
    size_t used = 0;
    ESP_ERROR_CHECK(esp_littlefs_info(conf.partition_label, &total, &used));
    ESP_LOGI(TAG, "Partition size: total: %zu, used: %zu", total, used);
    return ESP_OK;
}

void app_main(void)
{
    const size_t pixel_count = EXAMPLE_LOTTIE_SIZE_HOR * EXAMPLE_LOTTIE_SIZE_VER;
    // ThorVG renders to ARGB8888; the LCD receives a converted RGB565 frame.
    uint32_t *canvas_buf_argb888 = heap_caps_calloc(pixel_count, sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    uint16_t *canvas_buf_rgb565 = heap_caps_calloc(pixel_count, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    ESP_ERROR_CHECK(!canvas_buf_argb888 || !canvas_buf_rgb565 ? ESP_ERR_NO_MEM : ESP_OK);

    ESP_ERROR_CHECK(example_init_fs());

    // LCD details are isolated in example_lcd.c so this file focuses on ThorVG.
    static example_lcd_t lcd = {};
    ESP_ERROR_CHECK(example_init_lcd(&lcd, EXAMPLE_LOTTIE_SIZE_HOR, EXAMPLE_LOTTIE_SIZE_VER));

    // Keep the context alive after app_main() returns.
    static lottie_render_ctx_t render_ctx = {};
    render_ctx.lcd = &lcd;
    render_ctx.canvas_buf_argb888 = canvas_buf_argb888;
    render_ctx.canvas_buf_rgb565 = canvas_buf_rgb565;

    // ThorVG rendering uses a dedicated task with a larger stack.
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.thread_name = "lottie_render";
    cfg.stack_size = 30 * 1024;
    ESP_ERROR_CHECK(esp_pthread_set_cfg(&cfg));

    pthread_t thread;
    int ret = pthread_create(&thread, NULL, lottie_render_thread, &render_ctx);
    if (ret != 0) {
        ESP_LOGE(TAG, "Failed to create render thread: %d", ret);
        abort();
    }
    pthread_detach(thread);
}
