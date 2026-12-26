/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include "esp_check.h"
#include "esp_console.h"
#include "unity_test_runner.h"

void app_main(void)
{
    printf("Running esp_lcd_sim component host tests\n");
    esp_console_config_t console_config = ESP_CONSOLE_CONFIG_DEFAULT();
    console_config.max_cmdline_length = 512;
    ESP_ERROR_CHECK(esp_console_init(&console_config));
    unity_run_menu();
    ESP_ERROR_CHECK(esp_console_deinit());
}
