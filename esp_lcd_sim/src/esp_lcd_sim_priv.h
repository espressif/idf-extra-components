/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Internal services shared by the panel core and the console commands.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Whether @p panel is the active simulated panel */
bool esp_lcd_sim_panel_is_valid(esp_lcd_panel_handle_t panel);

/** @brief Write the framebuffer after the latest completed draw call as PNG */
esp_err_t esp_lcd_sim_panel_save_png(esp_lcd_panel_handle_t panel, const char *filepath);

/**
 * @brief Inject a touch and wait until the GUI has sampled and settled it
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG for an invalid position,
 *         ESP_ERR_INVALID_STATE if the panel stopped, or ESP_ERR_TIMEOUT if the
 *         GUI did not sample and settle the touch within @p timeout_ms
 */
esp_err_t esp_lcd_sim_panel_inject_touch(esp_lcd_panel_handle_t panel, int x, int y, bool pressed,
                                         uint32_t timeout_ms);

/** @brief Stop the simulation loop, like closing the preview window */
void esp_lcd_sim_panel_request_stop(esp_lcd_panel_handle_t panel);

/** @brief Remove CLI commands registered for @p panel, if any */
void esp_lcd_sim_cli_commands_unregister(esp_lcd_panel_handle_t panel);

#ifdef __cplusplus
}
#endif
