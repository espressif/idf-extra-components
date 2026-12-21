/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * SDL3 preview window and PNG export. This is the only code that includes SDL
 * headers; everything here runs on the GUI thread unless stated otherwise.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_lcd_sim.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct esp_lcd_sim_sdl esp_lcd_sim_sdl_t;

/**
 * @brief Map a framebuffer format to an SDL pixel format
 *
 * @param[out] ret_byteswap true if every 16-bit pixel must be byte swapped to be in host order
 */
esp_err_t esp_lcd_sim_sdl_pixel_format(esp_color_fourcc_t fourcc, uint32_t *ret_format, size_t *ret_bytes,
                                       bool *ret_byteswap);

/** @brief Initialize SDL video and open the preview window. Fails if there is no usable video driver. */
esp_err_t esp_lcd_sim_sdl_create(const esp_lcd_sim_config_t *config, uint32_t sdl_format, size_t bytes_per_pixel,
                                 esp_lcd_sim_sdl_t **ret_sdl);

void esp_lcd_sim_sdl_delete(esp_lcd_sim_sdl_t *sdl);

/** @brief Copy a whole host-order framebuffer into the preview texture; returns false on failure */
bool esp_lcd_sim_sdl_upload(esp_lcd_sim_sdl_t *sdl, const void *framebuffer);

/** @brief Render and present the preview if anything changed since the last call */
void esp_lcd_sim_sdl_present(esp_lcd_sim_sdl_t *sdl);

/**
 * @brief Wait for SDL events up to @p timeout_ms (or until esp_lcd_sim_sdl_wake()), then handle all queued ones
 *
 * @param[out] ret_pointer Pointer state after the handled events
 * @return true once the user closed the preview window
 */
bool esp_lcd_sim_sdl_poll_events(esp_lcd_sim_sdl_t *sdl, uint32_t timeout_ms, esp_lcd_sim_input_t *ret_pointer);

/** @brief Make a concurrent or later esp_lcd_sim_sdl_poll_events() return early. Any thread. */
void esp_lcd_sim_sdl_wake(void);

/** @brief Drop wake-ups queued so far, to be called right before presenting. GUI thread. */
void esp_lcd_sim_sdl_flush_wake(void);

/** @brief Atomically replace @p filepath with a host-order framebuffer PNG. Safe on any thread. */
esp_err_t esp_lcd_sim_sdl_save_png(uint32_t sdl_format, int width, int height, size_t bytes_per_pixel,
                                   const void *framebuffer, const char *filepath);

#ifdef __cplusplus
} // extern "C"
#endif
