/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file esp_lcd_sim.h
 * @brief SDL-backed virtual esp_lcd panel for the ESP-IDF host target.
 *
 * Create, pump and delete the panel on one thread: SDL video, window and event
 * APIs must stay on the thread that initialized them.
 * Panel drawing, input reads and status polling may run on other tasks while
 * the panel exists; stop those tasks before deleting the panel.
 */

/**
 * @brief Virtual panel configuration
 */
typedef struct {
    int width;                       /*!< Panel width in pixels, 1 to 8192 */
    int height;                      /*!< Panel height in pixels, 1 to 8192 */
    esp_color_fourcc_t color_format; /*!< RGB565 little-endian (`ESP_COLOR_FOURCC_RGB16`), RGB565
                                          big-endian (`ESP_COLOR_FOURCC_RGB16_BE`), RGB888
                                          (`ESP_COLOR_FOURCC_RGB24`), BGR888 (`ESP_COLOR_FOURCC_BGR24`)
                                          or BGRA8888 (`ESP_COLOR_FOURCC_BGRA32`); alpha is ignored */
    int scale;                       /*!< Initial window scale: 0 or 1 selects 1:1, 2 to 16 scale up.
                                          The window stays resizable and preserves the aspect ratio */
    bool show_board_frame;           /*!< Draw a development-board frame around the LCD. Preview only;
                                          PNG captures contain only panel pixels */
    const char *window_title;        /*!< Window title, NULL selects "esp_lcd_sim" */
} esp_lcd_sim_config_t;

/**
 * @brief Create an SDL-backed esp_lcd panel
 *
 * The returned panel implements `esp_lcd_panel_t`. Draw calls copy the submitted
 * pixels synchronously and clip them to the panel, so a flush callback can call
 * `lv_display_flush_ready()` immediately after drawing.
 *
 * Reset, mirror, swap_xy, gap, invert_color, disp_on_off, disp_sleep and
 * set_brightness are accepted as no-ops. Configure the width, height and
 * orientation that the GUI ends up rendering.
 *
 * If SDL cannot find a display and no video driver was requested, the panel
 * falls back to SDL's dummy driver. Rendering, input and PNG capture continue
 * to work without a window, which is useful for CI.
 *
 * @note Only one simulated panel can exist at a time, and it owns the process-wide SDL
 *       event queue.
 * @note SDL main thread only. Delete the panel from the same thread.
 *
 * @param[in]  config     Panel configuration
 * @param[out] ret_panel  Returned panel handle
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if a pointer is NULL or width, height or scale is out of range
 *      - ESP_ERR_NOT_SUPPORTED if the color format is not supported
 *      - ESP_ERR_INVALID_STATE if another simulated panel already exists
 *      - ESP_ERR_NO_MEM if memory allocation fails
 *      - ESP_FAIL if SDL initialization fails
 */
esp_err_t esp_lcd_new_panel_sim(const esp_lcd_sim_config_t *config, esp_lcd_panel_handle_t *ret_panel);

/**
 * @brief Check whether the simulation loop should keep running
 *
 * Returns false after the preview window is closed or the console `quit`
 * command runs, and for a handle that is not the active simulated panel.
 *
 * @param[in] panel Panel created by esp_lcd_new_panel_sim()
 * @return true if the loop should continue
 */
bool esp_lcd_sim_is_running(esp_lcd_panel_handle_t panel);

/**
 * @brief Present pending pixels, wait for an event and process input
 *
 * Call this after the GUI library on every iteration of its loop, passing the
 * delay the GUI wants to sleep:
 *
 * ```c
 * while (esp_lcd_sim_is_running(panel)) {
 *     uint32_t wait_ms = lv_timer_handler();
 *     esp_lcd_sim_pump(panel, wait_ms);
 * }
 * ```
 *
 * The call presents dirty panel pixels, then waits until a mouse or window
 * event, a draw from another task, a console touch or quit command, or
 * `timeout_ms` arrives.
 * Pending SDL events are handled before returning, updating
 * esp_lcd_sim_get_input(). It returns immediately when the panel is stopped or
 * is not the active simulated panel.
 *
 * @note SDL main thread only.
 *
 * @param[in] panel      Panel created by esp_lcd_new_panel_sim()
 * @param[in] timeout_ms Maximum wait in milliseconds; 0 does not wait
 */
void esp_lcd_sim_pump(esp_lcd_panel_handle_t panel, uint32_t timeout_ms);

/**
 * @brief Pointer state in panel pixels
 */
typedef struct {
    bool pressed;   /*!< True while an injected touch is held, or after a left-button press
                         starts on the LCD until released (stays held while dragging outside) */
    int x;          /*!< Panel column (0 to width - 1). Clamped during a drag; otherwise the
                         last position on the LCD is kept (0 before the pointer first enters) */
    int y;          /*!< Panel row (0 to height - 1), matching `x` */
} esp_lcd_sim_input_t;

/**
 * @brief Read the latest pointer state
 *
 * The host mouse acts as a touch screen. A console `touch` command temporarily
 * overrides it until the injected touch is released.
 *
 * @param[in]  panel Panel created by esp_lcd_new_panel_sim()
 * @param[out] input Returned pointer state
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if `input` is NULL or `panel` is not the active simulated panel
 */
esp_err_t esp_lcd_sim_get_input(esp_lcd_panel_handle_t panel, esp_lcd_sim_input_t *input);

/**
 * @brief Register esp_console commands for interactive and automated control
 *
 * ```text
 * touch <x> <y> <down|up>  Inject a touch and wait for the GUI to react
 * screenshot [path]        Save the current frame as PNG (default: "screenshot.png")
 * quit                     Stop the simulation loop
 * ```
 *
 * These command names are reserved while the panel commands are registered.
 * Registration does not replace an existing `esp_console` command with the
 * same name and fails with ESP_ERR_INVALID_STATE instead.
 *
 * `touch` fails when the position is outside the panel, the panel stops, or the
 * GUI does not sample and settle the new state within one second. It returns
 * once the GUI has reacted, so a following `screenshot` shows the response.
 * `screenshot` captures the latest completed draw call without waiting for the
 * GUI; for an animated UI, let it settle first.
 *
 * The commands are registered in the `esp_console` command table, not in a
 * specific REPL. Stop the REPL before deleting the panel; deleting the panel
 * removes the commands automatically.
 *
 * @param[in] panel Panel created by esp_lcd_new_panel_sim()
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if `panel` is not the active simulated panel
 *      - ESP_ERR_NOT_SUPPORTED if the `console` component is not part of the build
 *      - ESP_ERR_INVALID_STATE if one of the command names is already registered
 *      - other errors from esp_console_cmd_register()
 */
esp_err_t esp_lcd_sim_register_cli_commands(esp_lcd_panel_handle_t panel);

#ifdef __cplusplus
}
#endif
