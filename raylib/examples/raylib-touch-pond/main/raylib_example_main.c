/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
/*
 * Interactive Zen Koi pond for the ESP-BOX (320x240 ST7789 + TT21100 touch).
 *
 * The display and the touch controller are created here, in app_main(), with
 * the plain esp_lcd / esp_lcd_touch drivers -- exactly as any ESP-IDF app
 * would. The raylib component only provides thin glue:
 *
 *   - esp_raylib_add_display()  ... frames out through panel_flush()
 *   - esp_raylib_add_touch_input()    ... touch state in through touch_poll()
 *
 * touch_poll() is deliberately tiny: it copies the latest touch snapshot into
 * an esp_raylib_touch_frame_t. It knows nothing about raylib, CORE or tasks.
 * The component samples it once per frame on the rendering task, maps the
 * points into GetTouchPosition()/GetMousePosition(), and derives pressed/
 * released edges and gestures. The scene in pond.c uses only upstream raylib
 * APIs and compiles unchanged on a desktop PC.
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_attr.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_tt21100.h"

#include "raylib.h"
#include "esp_raylib.h"
#include "pond.h"

static const char *TAG = "pond";

/* ---- ESP-BOX pinout (ST7789 over SPI, TT21100 over I2C) ---- */
#define LCD_HOST        SPI3_HOST
#define LCD_MOSI        GPIO_NUM_6
#define LCD_SCLK        GPIO_NUM_7
#define LCD_CS          GPIO_NUM_5
#define LCD_DC          GPIO_NUM_4
#define LCD_RST         GPIO_NUM_48
#define LCD_BACKLIGHT   GPIO_NUM_45

#define TOUCH_I2C_SCL   GPIO_NUM_18
#define TOUCH_I2C_SDA   GPIO_NUM_8
#define TOUCH_I2C_PORT  0
#define TOUCH_INT       GPIO_NUM_3   /* ESP-BOX TT21100 INT (active low) */

#define LCD_H_RES       320
#define LCD_V_RES       240
#define LCD_PIXEL_CLOCK (40 * 1000 * 1000)
#define LCD_BAND_ROWS   48

/* Everything the display callback and the touch driver need, in one place. */
typedef struct {
    esp_lcd_panel_handle_t panel;
    esp_raylib_display_handle_t display;
    esp_raylib_touch_input_handle_t input;
    esp_lcd_touch_handle_t touch;
    TaskHandle_t touch_task;                 /* notified by the touch ISR */
    portMUX_TYPE snapshot_lock;              /* guards latest/latched snapshots */
    esp_lcd_touch_point_data_t latest_points[ESP_RAYLIB_MAX_TOUCH_POINTS];
    uint8_t latest_count;
    esp_lcd_touch_point_data_t latched_points[ESP_RAYLIB_MAX_TOUCH_POINTS];
    uint8_t latched_count;
    bool press_pending;                      /* 1-frame latch for sub-frame taps */
} board_t;

/* ------------------------------------------------------------------ display */

/* Queue one band of the finished frame and return; the ISR reports when the
 * SPI transfer that read those pixels has completed. */
static void panel_flush(esp_raylib_display_handle_t display, const void *pixels,
                        uint16_t x, uint16_t y, uint16_t w, uint16_t h, void *user_data)
{
    (void)display;
    board_t *board = user_data;
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(board->panel, x, y, x + w, y + h, pixels));
}

static IRAM_ATTR bool color_trans_done_cb(esp_lcd_panel_io_handle_t io,
                                          esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    (void)io;
    (void)edata;
    board_t *board = user_ctx;
    esp_raylib_flush_ready(board->display);
    return pdFALSE;
}

static void display_init(board_t *board)
{
    const spi_bus_config_t bus_config = {
        .mosi_io_num = LCD_MOSI,
        .sclk_io_num = LCD_SCLK,
        .miso_io_num = GPIO_NUM_NC,
        .quadwp_io_num = GPIO_NUM_NC,
        .quadhd_io_num = GPIO_NUM_NC,
        .max_transfer_sz = LCD_H_RES * LCD_BAND_ROWS * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus_config, SPI_DMA_CH_AUTO));

    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = LCD_CS,
        .dc_gpio_num = LCD_DC,
        .pclk_hz = LCD_PIXEL_CLOCK,
        .trans_queue_depth = 10,   /* >= 2: next band queues while the previous DMA runs */
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &io));

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,   /* CONFIG_RAYLIB_FRAMEBUFFER_FORMAT_RGB565 */
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_config, &board->panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(board->panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(board->panel));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(board->panel, true, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(board->panel, true));

    const gpio_config_t backlight = {
        .pin_bit_mask = (1ULL << LCD_BACKLIGHT),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&backlight));
    ESP_ERROR_CHECK(gpio_set_level(LCD_BACKLIGHT, 1));

    const esp_lcd_panel_io_callbacks_t cbs = {
        .on_color_trans_done = color_trans_done_cb,
    };
    ESP_ERROR_CHECK(esp_lcd_panel_io_register_event_callbacks(io, &cbs, board));
}

/* -------------------------------------------------------------------- touch */

/* Interrupt-driven sampling: the TT21100 asserts INT (GPIO3, active low) when
 * a touch state changes. The ISR only wakes touch_task via user_data stored in
 * the esp_lcd_touch handle (no global pointer), and touch_task reads the I2C
 * bus off the rendering path into a spinlock-guarded snapshot. Keeping our own
 * snapshot also preserves held fingers across frames on controllers like the
 * TT21100 whose get_xy() invalidates its internal point count after each read. */

/* Runs on the GPIO ISR. Notify only; no bus access, no logging, no allocation. */
static IRAM_ATTR void touch_isr_callback(esp_lcd_touch_handle_t tp)
{
    board_t *board = tp->config.user_data;
    if ((board != NULL) && (board->touch_task != NULL)) {
        BaseType_t higher_priority_woken = pdFALSE;
        vTaskNotifyGiveFromISR(board->touch_task, &higher_priority_woken);
        portYIELD_FROM_ISR(higher_priority_woken);
    }
}

/* Woken once per INT: drain the controller while INT stays asserted (active
 * low). INT is edge-triggered, so a read error or an exhausted drain leaves
 * it low with no further falling edge coming: retry on a short timeout while
 * INT is still low so the wake path cannot wedge. */
static void touch_task(void *arg)
{
    board_t *board = arg;
    bool retry = false;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, retry ? pdMS_TO_TICKS(10) : portMAX_DELAY);
        retry = false;
        if (board->touch == NULL) {
            continue;
        }
        for (int iter = 0; iter < 8; iter++) {
            esp_lcd_touch_point_data_t points[ESP_RAYLIB_MAX_TOUCH_POINTS];
            uint8_t count = 0;
            if ((esp_lcd_touch_read_data(board->touch) != ESP_OK) ||
                    (esp_lcd_touch_get_data(board->touch, points, &count,
                                            ESP_RAYLIB_MAX_TOUCH_POINTS) != ESP_OK)) {
                break;
            }
            if (count > ESP_RAYLIB_MAX_TOUCH_POINTS) {
                count = ESP_RAYLIB_MAX_TOUCH_POINTS;
            }
            portENTER_CRITICAL(&board->snapshot_lock);
            if (count > 0) {
                /* Latch a fresh 0 -> >0 press so even an ultra-short tap that
                 * releases before the next frame is still delivered once. */
                if ((board->latest_count == 0) || board->press_pending) {
                    board->latched_count = count;
                    memcpy(board->latched_points, points, count * sizeof(points[0]));
                    board->press_pending = true;
                }
            }
            board->latest_count = count;
            memcpy(board->latest_points, points, count * sizeof(points[0]));
            portEXIT_CRITICAL(&board->snapshot_lock);

            if (gpio_get_level(TOUCH_INT) != 0) {
                break;
            }
        }
        retry = (gpio_get_level(TOUCH_INT) == 0);
    }
}

static void touch_init(board_t *board)
{
    board->snapshot_lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;

    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = TOUCH_I2C_PORT,
        .sda_io_num = TOUCH_I2C_SDA,
        .scl_io_num = TOUCH_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
    };
    i2c_master_bus_handle_t i2c_bus = NULL;
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &i2c_bus));

    if (i2c_master_probe(i2c_bus, ESP_LCD_TOUCH_IO_I2C_TT21100_ADDRESS, 200) != ESP_OK) {
        ESP_LOGW(TAG, "no TT21100 on I2C: running without touch input");
        ESP_ERROR_CHECK(i2c_del_master_bus(i2c_bus));
        return;   /* board->touch stays NULL */
    }

    const esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_TT21100_CONFIG();
    esp_lcd_panel_io_handle_t io = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus, &io_config, &io));

    /* Create the touch device without enabling the ISR yet so touch_task is
     * guaranteed to exist before the first interrupt can arrive. */
    const esp_lcd_touch_config_t tp_cfg = {
        /* Software mirror is `x_max - x`, so this is the largest sample the
         * controller returns, not the pixel count. 320 would map raw 0 to
         * 320 and leave pixel 0 unreachable. */
        .x_max = LCD_H_RES - 1,
        .y_max = LCD_V_RES - 1,
        .rst_gpio_num = GPIO_NUM_NC,   /* shared with the LCD */
        .int_gpio_num = TOUCH_INT,
        .levels = { .interrupt = 0 },  /* active low */
        .flags = { .swap_xy = 0, .mirror_x = 1, .mirror_y = 0 },
        .user_data = board,
    };
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_tt21100(io, &tp_cfg, &board->touch));

    /* Higher priority than the raylib task so a freshly read snapshot is
     * ready before the next frame samples it. */
    ESP_ERROR_CHECK(xTaskCreate(touch_task, "touch", 4096, board, 6,
                                &board->touch_task) == pdPASS ? ESP_OK : ESP_FAIL);

    ESP_ERROR_CHECK(esp_lcd_touch_register_interrupt_callback_with_data(
                        board->touch, touch_isr_callback, board));

    /* Clear any boot-time pending interrupt on the TT21100 so falling-edge
     * interrupts stay armed. */
    xTaskNotifyGive(board->touch_task);
}

/* The entire glue: copy the latest interrupt-fed snapshot into the frame.
 * No I2C here -- that happens in touch_task, off the rendering path.
 * latest_points keeps the previous snapshot on a failed read, so a transient
 * I2C error looks like held touches rather than a release. */
static void touch_poll(esp_raylib_touch_input_handle_t input,
                       esp_raylib_touch_frame_t *frame, void *user_data)
{
    (void)input;
    board_t *board = user_data;
    if (board->touch == NULL) {
        return;   /* no controller: the zeroed frame is the real state */
    }

    portENTER_CRITICAL(&board->snapshot_lock);
    const esp_lcd_touch_point_data_t *src = board->latest_points;
    uint8_t count = board->latest_count;
    if ((count == 0) && board->press_pending) {
        src = board->latched_points;
        count = board->latched_count;
    }
    board->press_pending = false;
    if (count > ESP_RAYLIB_MAX_TOUCH_POINTS) {
        count = ESP_RAYLIB_MAX_TOUCH_POINTS;
    }
    for (uint8_t i = 0; i < count; i++) {
        frame->points[i].x = src[i].x;
        frame->points[i].y = src[i].y;
        frame->points[i].id = src[i].track_id;
    }
    portEXIT_CRITICAL(&board->snapshot_lock);
    frame->count = count;
}

/* ------------------------------------------------------------------ raylib task */

static void raylib_task(void *arg)
{
    (void)arg;

    InitWindow(LCD_H_RES, LCD_V_RES, NULL);
    if (!IsWindowReady()) {
        ESP_LOGE(TAG, "InitWindow failed");
        vTaskDelete(NULL);
        return;
    }
    SetTargetFPS(60);
    SetRandomSeed((unsigned)esp_random());
    pond_init(LCD_H_RES, LCD_V_RES);

    uint32_t frames = 0;
    while (!WindowShouldClose()) {
        pond_update(GetFrameTime(), (float)GetTime());
        BeginDrawing();
        pond_draw();
        EndDrawing();

        frames++;
        if (frames == 60) {
            ESP_LOGI(TAG, "rendered %lu frames (%d fps)", (unsigned long)frames, GetFPS());
        }
    }

    pond_deinit();
    CloseWindow();
    vTaskDelete(NULL);
}

void app_main(void)
{
    /* Static: lives for the whole program and is read by the display/touch ISRs. */
    static board_t board = {};

    display_init(&board);
    touch_init(&board);

    const esp_raylib_display_config_t display_cfg = {
        .chunk_rows = LCD_BAND_ROWS,
        .swap_bytes = true,                     /* ST7789 over SPI is MSB first */
        .mirror = ESP_RAYLIB_DISPLAY_MIRROR_Y,          /* row 0 is the panel top */
        .flush_cb = panel_flush,
        .user_data = &board,
    };
    board.display = esp_raylib_add_display(&display_cfg);
    ESP_ERROR_CHECK(board.display != NULL ? ESP_OK : ESP_FAIL);

    /* native_width/height == 0: esp_lcd_touch already reports coordinates in
     * panel pixels (x_max/y_max above). transform == 0: the touch controller's
     * mirror_x flag already aligns it with the display. */
    const esp_raylib_touch_input_config_t input_cfg = {
        .native_width = 0,
        .native_height = 0,
        .transform = 0,
        .poll_cb = touch_poll,
        .user_data = &board,
    };
    board.input = esp_raylib_add_touch_input(&input_cfg);
    ESP_ERROR_CHECK(board.input != NULL ? ESP_OK : ESP_FAIL);

    /* 16 KiB stack is ample for 2D rendering; enlarge to 24-32 KiB if using
     * runtime PNG/JPG/TTF loaders. */
    ESP_ERROR_CHECK(xTaskCreate(raylib_task, "raylib", 16 * 1024,
                                NULL, 5, NULL) == pdPASS ? ESP_OK : ESP_FAIL);
}
