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
 * @note flush_cb runs on the component's internal present task (a 4 KiB
 *       stack), not on the rendering task; keep it light and do not call
 *       raylib APIs from it.
 *
 *       Queue the transfer and return without waiting for it to finish.
 *       Call esp_raylib_flush_ready() exactly once when the display has
 *       finished reading `pixels`. The component allows up to two transfers
 *       to be outstanding and expects completions in the order the transfers
 *       were started. A driver that serializes transfers internally (for
 *       example esp_lcd's SPI draw_bitmap, which waits for earlier queued
 *       transactions before issuing panel commands) is still valid; it just
 *       runs one transfer at a time.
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
 * registered. Passing NULL is a no-op; an unknown handle is rejected and
 * leaves the registration untouched.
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
 * Small capacitive panels rarely track more than a handful of fingers.
 * Extra points reported by poll_cb (count above this value, or slots beyond it) are dropped.
 */
#define ESP_RAYLIB_MAX_TOUCH_POINTS 5

/**
 * @brief Coordinate transform flags applied to each touch point.
 *
 * OR these flags together in the `transform` field of
 * esp_raylib_touch_input_config_t (0 passes raw coordinates through,
 * scaled if `native_width` / `native_height` are non-zero and clamped to the
 * window). Applied in order: SWAP_XY (before scaling), scaling, clamping to
 * the window bounds, MIRROR_X / MIRROR_Y.
 */
typedef enum {
    ESP_RAYLIB_INPUT_SWAP_XY  = 1 << 0, /**< Exchange X and Y (also swaps native_width and native_height before scaling) */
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
    int id;     /**< Track id from the controller, stable and unique among active points */
} esp_raylib_touch_point_t;

/**
 * @brief Touch state for one frame.
 *
 * Populate count and points[0..count-1]; entries beyond count (or exceeding
 * ESP_RAYLIB_MAX_TOUCH_POINTS) are ignored.
 */
typedef struct {
    uint8_t count;                                                 /**< Number of active touch points in points[] */
    esp_raylib_touch_point_t points[ESP_RAYLIB_MAX_TOUCH_POINTS];  /**< Active touch points */
} esp_raylib_touch_frame_t;

/**
 * @brief Report the current touch state of the registered touch device.
 *
 * Called once per frame from PollInputEvents(), on the raylib rendering task.
 * If the device uses one controller with several fingers, report all active
 * points in points[0..count-1]. Keep it short and non-blocking: it runs on the
 * frame's critical path. How the state is acquired is up to you: a short
 * read_data() here, or a copy of a snapshot an INT-driven task already
 * prepared.
 *
 * The component always uses the frame as filled by this callback: set count
 * to 0 when no finger is down, and keep/republish your previous sample if a
 * transient read failure must not look like a release. The component keeps no
 * cached copy.
 *
 * Do not call esp_raylib_add_touch_input() or esp_raylib_del_touch_input()
 * from this callback.
 *
 * @param input     The touch input being polled (the handle returned by
 *                  esp_raylib_add_touch_input()). It identifies the device.
 * @param frame     Zeroed by the component; fill count and points[0..count-1]
 * @param user_data Opaque context from esp_raylib_touch_input_config_t
 */
typedef void (*esp_raylib_touch_input_poll_cb_t)(esp_raylib_touch_input_handle_t input,
                                                 esp_raylib_touch_frame_t *frame,
                                                 void *user_data);

/**
 * @brief How a touch input device is wired into raylib.
 *
 * The component never sees the touch controller: create and initialise it
 * yourself (esp_lcd_touch in app_main, for example) and let poll_cb reach it
 * through user_data.
 */
typedef struct {
    uint16_t native_width;                       /**< X sample count before SWAP_XY (max sample + 1), or 0 if points are already in screen pixels */
    uint16_t native_height;                      /**< Y sample count before SWAP_XY (max sample + 1), or 0 if points are already in screen pixels */
    uint32_t transform;                          /**< Bitwise OR of esp_raylib_input_transform_t flags; 0 = pass-through */
    esp_raylib_touch_input_poll_cb_t poll_cb;    /**< Required: reports the frame's touch state */
    void *user_data;                             /**< Opaque context, passed to poll_cb untouched */
} esp_raylib_touch_input_config_t;

/**
 * @brief Register the touch input device with raylib, and return its handle.
 *
 * Call before InitWindow(), typically next to esp_raylib_add_display(); it may
 * also be called from the rendering task between frames. The component never
 * sees the touch controller: create and initialise it yourself (esp_lcd_touch
 * in app_main, for example) and let poll_cb reach it through user_data. Only
 * one touch input is currently supported: a second call returns NULL.
 *
 * The registration lasts until esp_raylib_del_touch_input() is called:
 * CloseWindow() tears down the render and present machinery but leaves the
 * touch input registered, so InitWindow() can be called again without
 * repeating this call.
 *
 * Every frame, the component calls poll_cb, applies the coordinate transform,
 * and exposes up to ESP_RAYLIB_MAX_TOUCH_POINTS points in raylib's input state:
 *  - GetTouchPointCount() / GetTouchPosition(i) / GetTouchPointId(i) expose
 *    the points, keeping active fingers in slot order and passing their ids
 *    through;
 *  - the primary active point also drives GetMousePosition() and
 *    MOUSE_BUTTON_LEFT (no other mouse button is asserted).
 *
 * @param config Touch input configuration (poll_cb is required)
 * @return An opaque input handle, or NULL on a bad config or when a touch input has already been added.
 */
esp_raylib_touch_input_handle_t esp_raylib_add_touch_input(const esp_raylib_touch_input_config_t *config);

/**
 * @brief Unregister and free the touch input device previously added with esp_raylib_add_touch_input().
 *
 * Call only when no frame is actively polling (before InitWindow(), after
 * CloseWindow(), or from the rendering task between frames). The next
 * PollInputEvents() releases the left button and the touch points. Passing
 * NULL is a no-op; an unknown handle is rejected and leaves the registration
 * untouched. Do not call this from poll_cb or concurrently with
 * PollInputEvents().
 *
 * @param input Handle returned by esp_raylib_add_touch_input()
 */
void esp_raylib_del_touch_input(esp_raylib_touch_input_handle_t input);

#ifdef __cplusplus
}
#endif
