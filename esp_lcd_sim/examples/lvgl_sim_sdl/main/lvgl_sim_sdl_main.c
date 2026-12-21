/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 *
 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_console.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_sim.h"
#include "lvgl.h"

#define EXAMPLE_LCD_H_RES         240
#define EXAMPLE_LCD_V_RES         320
#define EXAMPLE_DRAW_BUF_LINES    40
#define EXAMPLE_COLOR_FORMAT      LV_COLOR_FORMAT_RGB888
#define EXAMPLE_PIXEL_BYTES       LV_COLOR_FORMAT_GET_SIZE(EXAMPLE_COLOR_FORMAT)

#define UI_BG_TOP                 0x08111f
#define UI_BG_BOTTOM              0x10233a
#define UI_CARD                   0x111e31
#define UI_CARD_BOTTOM            0x16273f
#define UI_CARD_EDGE              0x243956
#define UI_TRACK                  0x1d2f49
#define UI_ACCENT                 0xf25c4a
#define UI_ACCENT_LIGHT           0xff7a62
#define UI_ACCENT_DARK            0xc94339
#define UI_MINT                   0x45e0b0
#define UI_GOLD                   0xf3b95a
#define UI_TEXT                   0xf5f8fc
#define UI_MUTED                  0x8ea5c0
#define UI_FAINT                  0x5b7390

static const char *TAG = "example";

typedef struct {
    lv_obj_t *status_label;
    lv_obj_t *pulse_led;
    int pulse_count;
} example_ui_t;

static uint32_t example_tick_cb(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static void example_delay_cb(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static void example_lvgl_flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel = lv_display_get_user_data(display);
    esp_err_t err = esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, px_map);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
    }
    /* The simulated panel has already copied the pixels when draw_bitmap() returns. */
    lv_display_flush_ready(display);
}

static lv_obj_t *ui_box(lv_obj_t *parent, int x, int y, int width, int height, uint32_t color, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, width, height);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(obj, radius, LV_PART_MAIN);
    return obj;
}

static lv_obj_t *ui_card(lv_obj_t *parent, int y, int height)
{
    lv_obj_t *card = ui_box(parent, 16, y, 208, height, UI_CARD, 16);
    lv_obj_set_style_bg_grad_color(card, lv_color_hex(UI_CARD_BOTTOM), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(card, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_border_width(card, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(card, lv_color_hex(UI_CARD_EDGE), LV_PART_MAIN);
    lv_obj_set_style_border_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    return card;
}

static lv_obj_t *ui_label(lv_obj_t *parent, const char *text, uint32_t color, const lv_font_t *font)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_color(label, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_style_text_font(label, font, LV_PART_MAIN);
    return label;
}

static void example_button_event(lv_event_t *event)
{
    if (lv_event_get_code(event) != LV_EVENT_CLICKED) {
        return;
    }
    example_ui_t *ui = lv_event_get_user_data(event);
    ui->pulse_count++;
    lv_label_set_text_fmt(ui->status_label, "Pulse %d received", ui->pulse_count);
    lv_obj_set_style_bg_color(ui->pulse_led,
                              lv_color_hex((ui->pulse_count & 1) ? UI_MINT : UI_GOLD), LV_PART_MAIN);
}

static void example_create_ui(example_ui_t *ui)
{
    static const uint8_t signal_heights[] = {14, 22, 18, 30, 24, 34, 20, 28, 22, 12};

    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_scrollable(screen, false);
    lv_obj_set_style_bg_color(screen, lv_color_hex(UI_BG_TOP), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(screen, lv_color_hex(UI_BG_BOTTOM), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(screen, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN);

    lv_obj_t *live = ui_box(screen, 16, 14, 64, 22, 0x15364b, 11);
    ui_box(live, 8, 7, 8, 8, UI_MINT, 4);
    lv_obj_t *live_label = ui_label(live, "LIVE", UI_MINT, &lv_font_montserrat_14);
    lv_obj_set_pos(live_label, 23, 2);

    lv_obj_t *title = ui_label(screen, "Display Lab", UI_TEXT, &lv_font_montserrat_22);
    lv_obj_set_pos(title, 16, 39);
    lv_obj_set_style_text_letter_space(title, 1, LV_PART_MAIN);

    lv_obj_t *sim_badge = ui_box(screen, 174, 38, 50, 32, UI_ACCENT, 10);
    lv_obj_t *sim_label = ui_label(sim_badge, "SIM", UI_TEXT, &lv_font_montserrat_14);
    lv_obj_center(sim_label);

    lv_obj_t *subtitle = ui_label(screen, "SDL3 virtual panel", UI_MUTED, &lv_font_montserrat_14);
    lv_obj_set_pos(subtitle, 16, 69);
    ui_box(screen, 16, 89, 34, 3, UI_GOLD, 2);

    lv_obj_t *signal_card = ui_card(screen, 96, 88);
    lv_obj_t *signal_title = ui_label(signal_card, "FRAME SIGNAL", UI_MUTED, &lv_font_montserrat_14);
    lv_obj_set_pos(signal_title, 14, 9);
    lv_obj_set_style_text_letter_space(signal_title, 1, LV_PART_MAIN);
    ui->pulse_led = ui_box(signal_card, 184, 16, 10, 10, UI_GOLD, 5);

    for (size_t i = 0; i < sizeof(signal_heights); i++) {
        lv_obj_t *track = ui_box(signal_card, 18 + (int)i * 18, 34, 10, 44, UI_TRACK, 5);
        int height = signal_heights[i];
        ui_box(track, 0, 44 - height, 10, height, i >= sizeof(signal_heights) - 2 ? UI_GOLD : UI_MINT, 5);
    }

    lv_obj_t *feedback_card = ui_card(screen, 196, 104);
    lv_obj_t *feedback_title = ui_label(feedback_card, "TOUCH FEEDBACK", UI_MUTED, &lv_font_montserrat_14);
    lv_obj_set_pos(feedback_title, 14, 9);
    lv_obj_set_style_text_letter_space(feedback_title, 1, LV_PART_MAIN);

    ui->status_label = ui_label(feedback_card, "Tap to send a pulse", UI_TEXT, &lv_font_montserrat_14);
    lv_obj_set_pos(ui->status_label, 14, 29);

    lv_obj_t *button = lv_button_create(feedback_card);
    lv_obj_remove_style_all(button);
    lv_obj_set_pos(button, 14, 54);
    lv_obj_set_size(button, 180, 38);
    lv_obj_set_style_bg_color(button, lv_color_hex(UI_ACCENT), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(button, lv_color_hex(UI_ACCENT_LIGHT), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(button, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(button, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_color(button, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_shadow_width(button, 12, LV_PART_MAIN);
    lv_obj_set_style_shadow_opa(button, 90, LV_PART_MAIN);
    lv_obj_set_style_shadow_offset_y(button, 5, LV_PART_MAIN);
    lv_obj_set_style_bg_color(button, lv_color_hex(UI_ACCENT_DARK), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_bg_grad_color(button, lv_color_hex(UI_ACCENT_DARK), LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_width(button, 5, LV_PART_MAIN | LV_STATE_PRESSED);
    lv_obj_set_style_shadow_offset_y(button, 2, LV_PART_MAIN | LV_STATE_PRESSED);

    lv_obj_t *button_label = ui_label(button, "SEND PULSE", UI_TEXT, &lv_font_montserrat_14);
    lv_obj_center(button_label);
    lv_obj_set_style_text_letter_space(button_label, 1, LV_PART_MAIN);
    lv_obj_add_event_cb(button, example_button_event, LV_EVENT_CLICKED, ui);

    lv_obj_t *footer = ui_label(screen, "240 x 320 / RGB888", UI_FAINT, &lv_font_montserrat_14);
    lv_obj_align(footer, LV_ALIGN_TOP_MID, 0, 302);
}

static void example_mouse_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    esp_lcd_panel_handle_t panel = lv_indev_get_user_data(indev);
    esp_lcd_sim_input_t input = {0};
    if (esp_lcd_sim_get_input(panel, &input) == ESP_OK) {
        data->point.x = input.x;
        data->point.y = input.y;
        data->state = input.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Install the SDL simulated LCD panel driver");
    const esp_lcd_sim_config_t panel_config = {
        .width = EXAMPLE_LCD_H_RES,
        .height = EXAMPLE_LCD_V_RES,
        .color_format = ESP_COLOR_FOURCC_BGR24,
        .scale = 1,
        .show_board_frame = true,
        .window_title = "LVGL Display Lab",
    };
    esp_lcd_panel_handle_t panel = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_sim(&panel_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();
    lv_tick_set_cb(example_tick_cb);
    lv_delay_set_cb(example_delay_cb);

    ESP_LOGI(TAG, "Register display driver to LVGL");
    lv_display_t *display = lv_display_create(EXAMPLE_LCD_H_RES, EXAMPLE_LCD_V_RES);
    lv_display_set_color_format(display, EXAMPLE_COLOR_FORMAT);
    lv_display_set_user_data(display, panel);
    lv_display_set_flush_cb(display, example_lvgl_flush_cb);

    static uint8_t draw_buf[EXAMPLE_LCD_H_RES * EXAMPLE_DRAW_BUF_LINES * EXAMPLE_PIXEL_BYTES];
    lv_display_set_buffers(display, draw_buf, NULL, sizeof(draw_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);

    lv_indev_t *mouse_indev = lv_indev_create();
    lv_indev_set_type(mouse_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(mouse_indev, display);
    lv_indev_set_user_data(mouse_indev, panel);
    lv_indev_set_read_cb(mouse_indev, example_mouse_read_cb);

    ESP_LOGI(TAG, "Create the demo UI and render it once");
    example_ui_t ui = {0};
    example_create_ui(&ui);
    lv_refr_now(display);

    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "lvgl_sim>";
    esp_console_repl_t *repl = NULL;
    ESP_ERROR_CHECK(esp_console_new_repl_stdio(&repl_config, &repl));
    ESP_ERROR_CHECK(esp_lcd_sim_register_cli_commands(panel));
    ESP_ERROR_CHECK(esp_console_start_repl(repl));

    ESP_LOGI(TAG, "Run the GUI loop (close the window or type 'quit' to stop)");
    while (esp_lcd_sim_is_running(panel)) {
        uint32_t wait_ms = lv_timer_handler();
        esp_lcd_sim_pump(panel, wait_ms);
    }

    ESP_ERROR_CHECK(esp_console_stop_repl(repl));
    ESP_ERROR_CHECK(esp_lcd_panel_del(panel));
    ESP_LOGI(TAG, "LVGL sim SDL example done.");
}
