/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque handle to a display registered with esp_raylib_add_display().
 */
typedef struct esp_raylib_display_t *esp_raylib_display_handle_t;

/**
 * @brief Scanout transform applied to the screen color buffer.
 *
 * Zero follows OpenGL: NDC +X/+Y are right and up, so row 0 is the bottom of
 * the scene. OR the flags for panels that cannot flip in hardware. Applies only
 * to the screen color buffer; a RenderTexture (BeginTextureMode) keeps API
 * orientation.
 */
typedef enum {
    ESP_RAYLIB_DISPLAY_MIRROR_X = 1 << 0, /**< Column 0 is the right of the scene */
    ESP_RAYLIB_DISPLAY_MIRROR_Y = 1 << 1, /**< Row 0 is the top of the scene (typical LCD scanout) */
} esp_raylib_display_transform_t;

/**
 * @brief Hand one band of a finished frame, or the whole frame, to the panel.
 *
 * @param display  The display delivering the frame -- the handle returned by
 *                 esp_raylib_add_display(). It identifies which display is calling.
 * @param pixels  w*h pixels in CONFIG_RAYLIB_FRAMEBUFFER_FORMAT, i.e.
 *                w*h*bytes_per_pixel bytes (1, 2, 3 or 4 per the selected format).
 * @param x,y     Origin of this slice in the color buffer (y is the first row)
 * @param w,h     Rectangle size
 * @param user_data  Opaque context from esp_raylib_display_config_t, passed
 *                   back untouched on every call
 *
 * @note Start the transfer and return; do not wait inside the callback.
 *       Call esp_raylib_flush_ready() exactly once when the display has
 *       finished reading `pixels`. Up to two transfers can be in flight at
 *       once, so report completions in the order the transfers were started.
 *
 *       With chunk_rows > 0, `pixels` is one of two staging bands in internal
 *       RAM and stays valid only until that flush_ready. With chunk_rows == 0,
 *       `pixels` is the color buffer itself and stays owned by the panel until
 *       a later frame reports it done; the driver must not keep reading it
 *       after that ready.
 */
typedef void (*esp_raylib_flush_cb_t)(esp_raylib_display_handle_t display, const void *pixels,
                                      uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                                      void *user_data);

/**
 * @brief How a display's frames are delivered to its panel.
 *
 * chunk_rows > 0: frames are delivered once per horizontal band of that many
 * rows. The component stages each band into one of two internal buffers of
 * w * chunk_rows * bpp bytes of internal RAM. A band taller than the screen
 * is cut down to the screen height.
 *
 * chunk_rows == 0: no staging buffers. flush_cb receives the whole color
 * buffer in one call (x=0, y=0, w, h). swap_bytes is ignored; the pixels are
 * native-endian in CONFIG_RAYLIB_FRAMEBUFFER_FORMAT.
 *
 * Both modes overlap the next write with the transfer still in flight: after
 * flush_cb returns, raylib waits for one flush_ready (InitWindow() posts the
 * first one), then fills the other band or draws the other color buffer.
 */
typedef struct {
    uint16_t chunk_rows;                     /**< Rows per band, or 0 to hand the full color buffer to flush_cb */
    bool swap_bytes;                         /**< Swap the two bytes of each pixel; RGB565 only; needs an even framebuffer width; ignored when chunk_rows is 0 */
    esp_raylib_display_transform_t mirror;   /**< Bitwise OR of display mirror flags; 0 = OpenGL; RenderTexture is not flipped */
    esp_raylib_flush_cb_t flush_cb;          /**< Receives one band, or the whole frame; required */
    void *user_data;                         /**< Opaque context, passed back to flush_cb untouched */
} esp_raylib_display_config_t;

/**
 * @brief Register a display for raylib to render to, and return its handle.
 *
 * Call before InitWindow(). The component never sees the LCD panel driver:
 * create and initialise it yourself and let flush_cb reach it through user_data.
 * Only one display is currently supported: a second call returns NULL.
 *
 * The registration lasts until esp_raylib_del_display() is called: CloseWindow()
 * tears down the render and present machinery but leaves the display registered,
 * so InitWindow() can be called again without repeating add_display().
 * user_data must outlive the registration.
 *
 * Conventions the component does not defend at runtime:
 *  - InitWindow(w, h) must match the panel resolution: every band covers
 *    (0, y, w, y+h) in panel coordinates.
 *  - All raylib calls, CloseWindow() included, come from the one rendering
 *    task (raylib's own threading model).
 *
 * @param config Raylib platform display driver configuration
 * @return An opaque display handle, or NULL on a bad config or when a display has already been added.
 */
esp_raylib_display_handle_t esp_raylib_add_display(const esp_raylib_display_config_t *config);

/**
 * @brief Unregister and free a display previously added with esp_raylib_add_display().
 *
 * Call only when no window is open (before InitWindow() or after CloseWindow()).
 * Calling this while a window is active is rejected and leaves the display
 * registered. Passing NULL is a no-op.
 *
 * @param display Handle returned by esp_raylib_add_display()
 */
void esp_raylib_del_display(esp_raylib_display_handle_t display);

/**
 * @brief Notify raylib that one flush_cb() transfer has finished.
 *
 * Call exactly once for every flush_cb, when the display is done reading
 * that call's `pixels`. Raylib waits for this before starting the next band
 * copy, or before recycling a color buffer.
 *
 * Where to call it:
 *  - SPI band DMA: from on_color_trans_done (this function is ISR-safe).
 *  - A synchronous copy inside flush_cb: call it before returning.
 *  - A full-frame (chunk_rows == 0) panel that swaps its own frame buffers:
 *    from the event that says the previous frame buffer is no longer being
 *    scanned (e.g. on_frame_buf_complete), once per flush_cb. The event must
 *    be edge-triggered per flush; a periodic VSYNC does not express "this
 *    buffer is free" and must not be used here.
 *
 * The callback and every object it touches live on the driver side: if the
 * LCD ISR is IRAM-safe, mark the callback IRAM_ATTR and allocate its user context from
 * internal RAM. esp_raylib_flush_ready() itself is IRAM_ATTR and only touches
 * internal-RAM state.
 *
 * Calls before InitWindow() and after CloseWindow() are ignored, so a
 * panel_init transfer or a late DMA cannot credit the next session.
 * Missing a call during a window deadlocks the present task.
 *
 * @param display The handle from esp_raylib_add_display()
 */
void esp_raylib_flush_ready(esp_raylib_display_handle_t display);

/**
 * @brief Maximum number of simultaneous touch points reported to raylib.
 *
 * Small capacitive panels rarely track more than a handful of fingers, and
 * esp_lcd_touch defaults to five. Extra points reported by poll_cb, or by
 * several devices together, are dropped.
 */
#define ESP_RAYLIB_MAX_TOUCH_POINTS 5

/**
 * @brief Coordinate fix-up applied by the component to every touch point.
 *
 * Transform order:
 *  1. If ESP_RAYLIB_INPUT_SWAP_XY is set, exchange X and Y (and swap
 *     native_width / native_height alongside them).
 *  2. If native_width / native_height are non-zero, map the controller span
 *     onto the window. The span is the number of discrete samples on that
 *     axis before SWAP_XY (maximum sample + 1): sample 0 lands on pixel 0
 *     and sample span-1 lands on the last pixel. A 12-bit pad that reports
 *     0..4095 uses 4096. A controller that reports X in 0..239 and Y in
 *     0..319, shown on a 320x240 panel with swapped axes, uses
 *     native_width = 240, native_height = 320 and ESP_RAYLIB_INPUT_SWAP_XY.
 *     SWAP_XY with both spans left at 0 does not rescale, so the longer axis
 *     is clamped.
 *  3. Apply ESP_RAYLIB_INPUT_MIRROR_X and/or ESP_RAYLIB_INPUT_MIRROR_Y.
 *  4. Clamp into [0, screen_width - 1] x [0, screen_height - 1].
 *
 * OR these flags together in the `transform` field of
 * esp_raylib_touch_input_config_t. Zero passes controller coordinates straight
 * through (clamped to the window). Apply swap/mirror here or in
 * esp_lcd_touch_config_t, not in both. esp_lcd_touch's software mirror is
 * `x_max - x`, so x_max there is the maximum sample (resolution - 1), not the
 * pixel count.
 */
typedef enum {
    ESP_RAYLIB_INPUT_SWAP_XY  = 1 << 0, /**< Exchange X and Y (landscape panels whose touch axes are rotated) */
    ESP_RAYLIB_INPUT_MIRROR_X = 1 << 1, /**< x = screen_width  - 1 - x */
    ESP_RAYLIB_INPUT_MIRROR_Y = 1 << 2, /**< y = screen_height - 1 - y */
} esp_raylib_input_transform_t;

/**
 * @brief Opaque handle to a touch input registered with esp_raylib_add_touch_input().
 */
typedef struct esp_raylib_touch_input_t *esp_raylib_touch_input_handle_t;

/**
 * @brief One touch point, in controller coordinates.
 */
typedef struct {
    uint16_t x; /**< X coordinate */
    uint16_t y; /**< Y coordinate */
    int id;     /**< Stable track id from the controller, unique within this device
                     in 0..255. The component namespaces it across devices before
                     exposing it via GetTouchPointId() */
} esp_raylib_touch_point_t;

/**
 * @brief The touch state for one frame, filled in by poll_cb.
 *
 * The component zeroes this before each poll_cb call: only set the points
 * you have and write count. Points beyond count are ignored. Return true
 * from poll_cb after filling it. Return false (the contents are ignored) to
 * repeat this device's previous sample.
 */
typedef struct {
    uint8_t count;                                                 /**< Number of active touch points in points[] */
    esp_raylib_touch_point_t points[ESP_RAYLIB_MAX_TOUCH_POINTS];  /**< Active touch points */
} esp_raylib_touch_frame_t;

/**
 * @brief Report the current touch state for one frame.
 *
 * Called once per frame from PollInputEvents(), on the raylib rendering task.
 * Keep it short and non-blocking: it runs on the frame's critical path.
 * How the state is acquired is up to you: a short read_data() here, or a copy
 * of a snapshot an INT-driven task already prepared.
 *
 * Do not call esp_raylib_add_touch_input() or esp_raylib_del_touch_input()
 * from this callback.
 *
 * @param frame     Zeroed by the component; fill count and points[0..count-1]
 * @param user_data Opaque context from esp_raylib_touch_input_config_t
 * @return true if @p frame is a new sample. A count of 0 is a real release.
 *         false if this device has no new sample (bus error, controller
 *         busy): the component repeats this device's previous sample.
 *         false does not mean "no fingers".
 */
typedef bool (*esp_raylib_touch_input_poll_cb_t)(esp_raylib_touch_frame_t *frame, void *user_data);

/**
 * @brief How a touch input device is wired into raylib.
 *
 * The component never sees the touch controller: create and initialise it
 * yourself (esp_lcd_touch in app_main, for example) and let poll_cb reach it
 * through user_data. This is the mirror image of the display config: there
 * the component hands pixels to a callback, here it asks a callback for state.
 */
typedef struct {
    uint16_t native_width;                       /**< X sample count before SWAP_XY (max sample + 1), or 0 if points are already in screen pixels */
    uint16_t native_height;                      /**< Y sample count before SWAP_XY (max sample + 1), or 0 if points are already in screen pixels */
    uint32_t transform;                          /**< Bitwise OR of esp_raylib_input_transform_t flags; 0 = pass-through */
    esp_raylib_touch_input_poll_cb_t poll_cb;    /**< Required: reports the frame's touch state */
    void *user_data;                             /**< Opaque context, passed to poll_cb untouched */
} esp_raylib_touch_input_config_t;

/**
 * @brief Register a touch input device with raylib, and return its handle.
 *
 * Call before InitWindow(), typically in app_main() next to
 * esp_raylib_add_display(). It may be called more than once to register
 * several touch controllers; every frame the component polls all of them in
 * registration order and merges their points into one touch frame.
 *
 * The merged points are written to raylib's input state:
 *  - up to ESP_RAYLIB_MAX_TOUCH_POINTS points into GetTouchPointCount() /
 *    GetTouchPosition(i) / GetTouchPointId(i). Fingers that were already down
 *    keep their relative order; new fingers are appended. Each device's raw
 *    track id is namespaced so ids stay unique across devices. Within one
 *    device the raw id must be stable and unique in 0..255, or ordering and
 *    the primary-finger handoff fall back to slot index;
 *  - the primary active point is also mirrored to the mouse position and
 *    MOUSE_BUTTON_LEFT, so single-touch code works without delta spikes when
 *    another finger lifts. No other mouse button is asserted: extra fingers
 *    are visible only through the touch API.
 *
 * @param config Touch input configuration (poll_cb is required)
 * @return An opaque input handle, or NULL on a bad config or out of memory.
 */
esp_raylib_touch_input_handle_t esp_raylib_add_touch_input(const esp_raylib_touch_input_config_t *config);

/**
 * @brief Unregister and free a touch input device previously added with esp_raylib_add_touch_input().
 *
 * Call only when no frame is actively polling (before InitWindow(), after
 * CloseWindow(), or from the rendering task between frames). The next
 * PollInputEvents() releases the left button and the touch points. Passing
 * NULL is a no-op. Calling this from poll_cb is refused.
 *
 * @param input Handle returned by esp_raylib_add_touch_input()
 */
void esp_raylib_del_touch_input(esp_raylib_touch_input_handle_t input);

#ifdef __cplusplus
}
#endif
