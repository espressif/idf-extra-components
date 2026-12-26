/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_console.h"
#include "esp_err.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_sim.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "SDL3/SDL.h"
#include "unity.h"

#define TEST_PANEL_WIDTH     16
#define TEST_PANEL_HEIGHT    9
#define PIXEL_PATTERN_WIDTH  4
#define PIXEL_PATTERN_HEIGHT 4

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} test_rgb_t;

typedef struct {
    esp_color_fourcc_t format;
    const char *filename;
} pixel_format_case_t;

static const test_rgb_t COLOR_BLACK = {0x00, 0x00, 0x00};
static const test_rgb_t COLOR_RED = {0xff, 0x00, 0x00};
static const test_rgb_t COLOR_GREEN = {0x00, 0xff, 0x00};
static const test_rgb_t COLOR_BLUE = {0x00, 0x00, 0xff};
static const test_rgb_t COLOR_YELLOW = {0xff, 0xff, 0x00};
static const test_rgb_t COLOR_CYAN = {0x00, 0xff, 0xff};
static const test_rgb_t COLOR_MAGENTA = {0xff, 0x00, 0xff};
static const test_rgb_t COLOR_WHITE = {0xff, 0xff, 0xff};

static const pixel_format_case_t s_pixel_formats[] = {
    {ESP_COLOR_FOURCC_RGB16, "pattern_rgb16.png"},
    {ESP_COLOR_FOURCC_RGB16_BE, "pattern_rgb16_be.png"},
    {ESP_COLOR_FOURCC_RGB24, "pattern_rgb24.png"},
    {ESP_COLOR_FOURCC_BGR24, "pattern_bgr24.png"},
    {ESP_COLOR_FOURCC_BGRA32, "pattern_bgra32.png"},
};

static const char *const s_cli_command_names[] = {
    "touch",
    "screenshot",
    "quit",
};

static esp_lcd_panel_handle_t s_test_panel;

typedef struct {
    atomic_bool done;
    int down_ret;
    int up_ret;
} touch_worker_context_t;

static touch_worker_context_t s_touch_worker;

static size_t format_bytes_per_pixel(esp_color_fourcc_t format)
{
    switch (format) {
    case ESP_COLOR_FOURCC_RGB16:
    case ESP_COLOR_FOURCC_RGB16_BE:
        return 2;
    case ESP_COLOR_FOURCC_BGRA32:
        return 4;
    case ESP_COLOR_FOURCC_RGB24:
    case ESP_COLOR_FOURCC_BGR24:
        return 3;
    default:
        TEST_FAIL_MESSAGE("unexpected test color format");
        return 0;
    }
}

static const char *test_output_dir(void)
{
    const char *dir = getenv("ESP_LCD_SIM_TEST_OUTPUT_DIR");
    TEST_ASSERT_NOT_NULL_MESSAGE(dir, "ESP_LCD_SIM_TEST_OUTPUT_DIR is not set");
    return dir;
}

static void make_output_path(char *buffer, size_t buffer_size, const char *filename)
{
    int written = snprintf(buffer, buffer_size, "%s/%s", test_output_dir(), filename);
    TEST_ASSERT_TRUE(written > 0 && (size_t)written < buffer_size);
}

/* SDL3 caches environment variables in SDL_environment after first init, so
 * save/restore through SDL's env APIs rather than libc setenv()/unsetenv(). */
typedef struct {
    const char *name;
    bool was_set;
    char *value;
} saved_env_t;

static saved_env_t s_saved_env[] = {
    {.name = "SDL_VIDEODRIVER"},
    {.name = "SDL_VIDEO_DRIVER"},
    {.name = "DISPLAY"},
    {.name = "WAYLAND_DISPLAY"},
};

static void save_sdl_env(void)
{
    for (size_t i = 0; i < sizeof(s_saved_env) / sizeof(s_saved_env[0]); i++) {
        free(s_saved_env[i].value);
        s_saved_env[i].value = NULL;
        s_saved_env[i].was_set = false;
        const char *value = SDL_getenv_unsafe(s_saved_env[i].name);
        if (value) {
            char *copy = strdup(value);
            TEST_ASSERT_NOT_NULL(copy);
            s_saved_env[i].value = copy;
            s_saved_env[i].was_set = true;
        }
    }
}

static void restore_sdl_env(void)
{
    for (size_t i = 0; i < sizeof(s_saved_env) / sizeof(s_saved_env[0]); i++) {
        if (s_saved_env[i].was_set) {
            (void)SDL_setenv_unsafe(s_saved_env[i].name, s_saved_env[i].value, 1);
        } else {
            (void)SDL_unsetenv_unsafe(s_saved_env[i].name);
        }
        free(s_saved_env[i].value);
        s_saved_env[i].value = NULL;
        s_saved_env[i].was_set = false;
    }
}

static void use_dummy_sdl_driver(void)
{
    TEST_ASSERT_EQUAL_INT(0, SDL_unsetenv_unsafe("SDL_VIDEODRIVER"));
    TEST_ASSERT_EQUAL_INT(0, SDL_setenv_unsafe("SDL_VIDEO_DRIVER", "dummy", 1));
}

static void deregister_cli_commands(void)
{
    for (size_t i = 0; i < sizeof(s_cli_command_names) / sizeof(s_cli_command_names[0]); i++) {
        (void)esp_console_cmd_deregister(s_cli_command_names[i]);
    }
}

static esp_lcd_sim_config_t test_panel_config(esp_color_fourcc_t format, int width, int height)
{
    const esp_lcd_sim_config_t config = {
        .width = width,
        .height = height,
        .color_format = format,
        .scale = 2,
        .show_board_frame = true,
        .window_title = "esp_lcd_sim host test",
    };
    return config;
}

static esp_lcd_panel_handle_t create_test_panel(esp_color_fourcc_t format, int width, int height)
{
    const esp_lcd_sim_config_t config = test_panel_config(format, width, height);
    esp_lcd_panel_handle_t panel = NULL;
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_new_panel_sim(&config, &panel));
    TEST_ASSERT_NOT_NULL(panel);
    s_test_panel = panel;
    return panel;
}

static void delete_test_panel(void)
{
    TEST_ASSERT_NOT_NULL(s_test_panel);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_del(s_test_panel));
    s_test_panel = NULL;
}

static bool wait_for_atomic(atomic_bool *flag, uint32_t timeout_ms)
{
    TickType_t start = xTaskGetTickCount();
    while (!atomic_load(flag)) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(timeout_ms)) {
            return false;
        }
        vTaskDelay(1);
    }
    return true;
}

static void run_console_command(const char *command, int expected_ret)
{
    int command_ret = -1;
    TEST_ASSERT_EQUAL(ESP_OK, esp_console_run(command, &command_ret));
    TEST_ASSERT_EQUAL_INT(expected_ret, command_ret);
}

static void write_rgb_pixel(uint8_t *buffer, esp_color_fourcc_t format, size_t stride,
                            int x, int y, test_rgb_t color)
{
    size_t bpp = format_bytes_per_pixel(format);
    uint8_t *pixel = buffer + (size_t)y * stride + (size_t)x * bpp;
    switch (format) {
    case ESP_COLOR_FOURCC_RGB16: {
        uint16_t value = (uint16_t)(((uint16_t)(color.r >> 3) << 11)
                                    | ((uint16_t)(color.g >> 2) << 5)
                                    | (color.b >> 3));
        pixel[0] = (uint8_t)value;
        pixel[1] = (uint8_t)(value >> 8);
        break;
    }
    case ESP_COLOR_FOURCC_RGB16_BE: {
        uint16_t value = (uint16_t)(((uint16_t)(color.r >> 3) << 11)
                                    | ((uint16_t)(color.g >> 2) << 5)
                                    | (color.b >> 3));
        pixel[0] = (uint8_t)(value >> 8);
        pixel[1] = (uint8_t)value;
        break;
    }
    case ESP_COLOR_FOURCC_RGB24:
        pixel[0] = color.r;
        pixel[1] = color.g;
        pixel[2] = color.b;
        break;
    case ESP_COLOR_FOURCC_BGR24:
        pixel[0] = color.b;
        pixel[1] = color.g;
        pixel[2] = color.r;
        break;
    case ESP_COLOR_FOURCC_BGRA32:
        pixel[0] = color.b;
        pixel[1] = color.g;
        pixel[2] = color.r;
        pixel[3] = 0x00; /* alpha must be ignored */
        break;
    default:
        TEST_FAIL_MESSAGE("unexpected pixel color format");
    }
}

static void draw_pixel_pattern(esp_lcd_panel_handle_t panel, esp_color_fourcc_t format)
{
    const size_t bpp = format_bytes_per_pixel(format);
    const size_t stride2 = 2 * bpp;
    const size_t stride4 = PIXEL_PATTERN_WIDTH * bpp;
    uint8_t *source2 = calloc(4, bpp);
    uint8_t *source4 = calloc((size_t)PIXEL_PATTERN_WIDTH * PIXEL_PATTERN_HEIGHT, bpp);
    TEST_ASSERT_NOT_NULL(source2);
    TEST_ASSERT_NOT_NULL(source4);

    const test_rgb_t source2_pixels[2][2] = {
        {COLOR_BLACK, COLOR_RED},
        {COLOR_GREEN, COLOR_BLUE},
    };
    for (int y = 0; y < 2; y++) {
        for (int x = 0; x < 2; x++) {
            write_rgb_pixel(source2, format, stride2, x, y, source2_pixels[y][x]);
        }
    }

    const test_rgb_t source4_pixels[4][4] = {
        {COLOR_BLACK, COLOR_RED, COLOR_GREEN, COLOR_BLUE},
        {COLOR_YELLOW, COLOR_CYAN, COLOR_MAGENTA, COLOR_WHITE},
        {COLOR_RED, COLOR_GREEN, COLOR_BLUE, COLOR_YELLOW},
        {COLOR_CYAN, COLOR_MAGENTA, COLOR_WHITE, COLOR_BLACK},
    };
    for (int y = 0; y < PIXEL_PATTERN_HEIGHT; y++) {
        for (int x = 0; x < PIXEL_PATTERN_WIDTH; x++) {
            write_rgb_pixel(source4, format, stride4, x, y, source4_pixels[y][x]);
        }
    }

    /* Only the bottom-right source pixel remains visible at panel (0, 0). */
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_draw_bitmap(panel, -1, -1, 1, 1, source2));
    /* Copy source rows/columns 1..4, clipping the rightmost destination column. */
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_draw_bitmap_2d(panel, 2, 1, 5, 4, source4,
                                                           PIXEL_PATTERN_WIDTH, PIXEL_PATTERN_HEIGHT,
                                                           1, 1, 4, 4));
    free(source2);
    free(source4);
}

static void touch_worker(void *arg)
{
    touch_worker_context_t *context = arg;
    int command_ret;

    (void)esp_console_run("touch 3 4 down", &command_ret);
    context->down_ret = command_ret;
    if (command_ret == 0) {
        (void)esp_console_run("touch 3 4 up", &command_ret);
        context->up_ret = command_ret;
    } else {
        context->up_ret = -1;
    }
    atomic_store(&context->done, true);
    vTaskDelete(NULL);
}

void setUp(void)
{
    s_test_panel = NULL;
    save_sdl_env();
}

void tearDown(void)
{
    if (s_test_panel) {
        (void)esp_lcd_panel_del(s_test_panel);
        s_test_panel = NULL;
    }
    deregister_cli_commands();
    restore_sdl_env();
}

TEST_CASE("esp_lcd_sim: empty SDL video driver hint falls back to dummy", "[esp_lcd_sim]")
{
    TEST_ASSERT_EQUAL_INT(0, SDL_unsetenv_unsafe("SDL_VIDEODRIVER"));
    TEST_ASSERT_EQUAL_INT(0, SDL_setenv_unsafe("DISPLAY", ":esp_lcd_sim_missing_display", 1));
    TEST_ASSERT_EQUAL_INT(0, SDL_setenv_unsafe("WAYLAND_DISPLAY", "esp_lcd_sim_missing_wayland", 1));
    TEST_ASSERT_EQUAL_INT(0, SDL_setenv_unsafe("SDL_VIDEO_DRIVER", "", 1));

    esp_lcd_panel_handle_t panel = create_test_panel(ESP_COLOR_FOURCC_BGR24, TEST_PANEL_WIDTH, TEST_PANEL_HEIGHT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_init(panel));
    TEST_ASSERT_TRUE(esp_lcd_sim_is_running(panel));
    delete_test_panel();
}

TEST_CASE("esp_lcd_sim: panel lifecycle and single instance", "[esp_lcd_sim]")
{
    use_dummy_sdl_driver();
    esp_lcd_panel_handle_t panel = create_test_panel(ESP_COLOR_FOURCC_BGR24, TEST_PANEL_WIDTH, TEST_PANEL_HEIGHT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_init(panel));

    const esp_lcd_sim_config_t duplicate_config = test_panel_config(ESP_COLOR_FOURCC_BGR24,
                                                                    TEST_PANEL_WIDTH, TEST_PANEL_HEIGHT);
    esp_lcd_panel_handle_t duplicate = NULL;
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_lcd_new_panel_sim(&duplicate_config, &duplicate));

    esp_lcd_sim_pump(panel, 0);
    esp_lcd_sim_input_t input = {0};
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_sim_get_input(panel, &input));
    TEST_ASSERT_FALSE(input.pressed);
    TEST_ASSERT_TRUE(esp_lcd_sim_is_running(panel));

    delete_test_panel();
}

TEST_CASE("esp_lcd_sim: framebuffer pixels match every supported format", "[esp_lcd_sim]")
{
    use_dummy_sdl_driver();
    deregister_cli_commands();

    for (size_t i = 0; i < sizeof(s_pixel_formats) / sizeof(s_pixel_formats[0]); i++) {
        esp_lcd_panel_handle_t panel = create_test_panel(s_pixel_formats[i].format,
                                                         PIXEL_PATTERN_WIDTH, PIXEL_PATTERN_HEIGHT);
        TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_init(panel));
        TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_sim_register_cli_commands(panel));
        draw_pixel_pattern(panel, s_pixel_formats[i].format);

        char path[512];
        char command[560];
        make_output_path(path, sizeof(path), s_pixel_formats[i].filename);
        int written = snprintf(command, sizeof(command), "screenshot %s", path);
        TEST_ASSERT_TRUE(written > 0 && (size_t)written < sizeof(command));
        run_console_command(command, 0);
        delete_test_panel();
    }
}

TEST_CASE("esp_lcd_sim: CLI quit stops the loop and delete removes commands", "[esp_lcd_sim]")
{
    use_dummy_sdl_driver();
    deregister_cli_commands();
    esp_lcd_panel_handle_t panel = create_test_panel(ESP_COLOR_FOURCC_RGB24, TEST_PANEL_WIDTH, TEST_PANEL_HEIGHT);

    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_sim_register_cli_commands(panel));
    run_console_command("quit", 0);
    TEST_ASSERT_FALSE(esp_lcd_sim_is_running(panel));
    delete_test_panel();

    int command_ret = -1;
    for (size_t i = 0; i < sizeof(s_cli_command_names) / sizeof(s_cli_command_names[0]); i++) {
        TEST_ASSERT_EQUAL(ESP_ERR_NOT_FOUND, esp_console_run(s_cli_command_names[i], &command_ret));
    }
}

TEST_CASE("esp_lcd_sim: CLI touch reports down, release once and then returns to mouse", "[esp_lcd_sim]")
{
    use_dummy_sdl_driver();
    deregister_cli_commands();
    esp_lcd_panel_handle_t panel = create_test_panel(ESP_COLOR_FOURCC_BGR24, TEST_PANEL_WIDTH, TEST_PANEL_HEIGHT);
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_panel_init(panel));
    TEST_ASSERT_EQUAL(ESP_OK, esp_lcd_sim_register_cli_commands(panel));

    memset(&s_touch_worker, 0, sizeof(s_touch_worker));
    atomic_store(&s_touch_worker.done, false);
    TEST_ASSERT_EQUAL(pdPASS, xTaskCreate(touch_worker, "touch_cli", 4096, &s_touch_worker, 1, NULL));

    esp_lcd_sim_input_t observed[8] = {0};
    size_t observed_count = 0;
    esp_lcd_sim_input_t previous = {0};
    TickType_t start = xTaskGetTickCount();
    while (!atomic_load(&s_touch_worker.done) && xTaskGetTickCount() - start < pdMS_TO_TICKS(3000)) {
        esp_lcd_sim_input_t input = {0};
        if (esp_lcd_sim_get_input(panel, &input) == ESP_OK
                && (input.pressed != previous.pressed || input.x != previous.x || input.y != previous.y)) {
            TEST_ASSERT_TRUE(observed_count < sizeof(observed) / sizeof(observed[0]));
            observed[observed_count++] = input;
            previous = input;
        }
        esp_lcd_sim_pump(panel, 1);
    }

    if (!atomic_load(&s_touch_worker.done)) {
        run_console_command("quit", 0);
        TEST_ASSERT_TRUE(wait_for_atomic(&s_touch_worker.done, 500));
    }
    TEST_ASSERT_TRUE(atomic_load(&s_touch_worker.done));
    TEST_ASSERT_EQUAL_INT(0, s_touch_worker.down_ret);
    TEST_ASSERT_EQUAL_INT(0, s_touch_worker.up_ret);
    TEST_ASSERT_EQUAL_UINT32(3, observed_count);
    TEST_ASSERT_TRUE(observed[0].pressed);
    TEST_ASSERT_EQUAL_INT(3, observed[0].x);
    TEST_ASSERT_EQUAL_INT(4, observed[0].y);
    TEST_ASSERT_FALSE(observed[1].pressed);
    TEST_ASSERT_EQUAL_INT(3, observed[1].x);
    TEST_ASSERT_EQUAL_INT(4, observed[1].y);
    TEST_ASSERT_FALSE(observed[2].pressed);
    TEST_ASSERT_EQUAL_INT(0, observed[2].x);
    TEST_ASSERT_EQUAL_INT(0, observed[2].y);

    delete_test_panel();
}
