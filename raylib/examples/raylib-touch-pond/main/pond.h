/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
/* An interactive Zen Koi pond. Uses only upstream raylib input/drawing calls
 * so the exact same scene compiles on desktop and ESP-IDF alike; all
 * ESP-specific wiring lives in raylib_example_main.c. */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Set the canvas size and bake procedural glow sprites. Call after InitWindow(). */
void pond_init(int width, int height);

/* Release GPU/renderer textures created in pond_init(). Call before CloseWindow(). */
void pond_deinit(void);

/* Advance the simulation by dt seconds; time_now drives ambient animation. */
void pond_update(float dt, float time_now);

/* Draw one frame. */
void pond_draw(void);

#ifdef __cplusplus
}
#endif
