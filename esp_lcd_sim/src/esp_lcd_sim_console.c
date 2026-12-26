/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * esp_console command interface of the simulated panel.
 */
#include "esp_err.h"
#include "esp_lcd_sim.h"

#ifdef ESP_LCD_SIM_WITH_CONSOLE

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_console.h"
#include "esp_log.h"
#include "linenoise/linenoise.h"
#include "esp_lcd_sim_priv.h"

static const char *TAG = "lcd_sim.cli";

/* Longest wait for the GUI to read an injected touch, as it does not if no pointer device is set up. */
#define SIM_CLI_TOUCH_TIMEOUT_MS    1000
#define SIM_DEFAULT_SCREENSHOT_PATH "screenshot.png"
#define SIM_CLI_CMD_TOUCH           "touch"
#define SIM_CLI_CMD_SCREENSHOT      "screenshot"
#define SIM_CLI_CMD_QUIT            "quit"

static const char *const s_command_names[] = {
    SIM_CLI_CMD_TOUCH,
    SIM_CLI_CMD_SCREENSHOT,
    SIM_CLI_CMD_QUIT,
};

/* Remember which panel owns the command entries so deletion can remove them. */
static esp_lcd_panel_handle_t s_registered_panel = NULL;

/* esp_console_cmd_register() replaces an existing command, so probe the public
 * completion callback before registering anything. */
static bool sim_command_is_registered(const char *name)
{
    linenoiseCompletions completions = {0};
    esp_console_get_completion(name, &completions);

    bool found = false;
    for (size_t i = 0; i < completions.len; i++) {
        if (strcmp(completions.cvec[i], name) == 0) {
            found = true;
        }
        linenoiseFree(completions.cvec[i]);
    }
    linenoiseFree(completions.cvec);
    return found;
}

static bool sim_parse_int(const char *s, int *out)
{
    if (!s || s[0] == '\0') {
        return false;
    }
    char *end = NULL;
    errno = 0;
    long val = strtol(s, &end, 10);
    if (errno == ERANGE || *end != '\0' || val < INT_MIN || val > INT_MAX) {
        return false;
    }
    *out = (int)val;
    return true;
}

static bool sim_parse_touch_action(const char *s, bool *pressed)
{
    if (strcmp(s, "down") == 0) {
        *pressed = true;
        return true;
    }
    if (strcmp(s, "up") == 0) {
        *pressed = false;
        return true;
    }
    return false;
}

static int sim_cli_touch(void *ctx, int argc, char **argv)
{
    int x = 0;
    int y = 0;
    bool pressed = false;
    if (argc != 4 || !sim_parse_int(argv[1], &x) || !sim_parse_int(argv[2], &y)
            || !sim_parse_touch_action(argv[3], &pressed)) {
        printf("Usage: touch <x> <y> <down|up>\n");
        return 1;
    }

    esp_err_t err = esp_lcd_sim_panel_inject_touch(ctx, x, y, pressed, SIM_CLI_TOUCH_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "touch: %s", esp_err_to_name(err));
        return 1;
    }
    ESP_LOGI(TAG, "injected touch (%d, %d) %s", x, y, pressed ? "pressed" : "released");
    return 0;
}

static int sim_cli_screenshot(void *ctx, int argc, char **argv)
{
    if (argc > 2) {
        printf("Usage: screenshot [path]\n");
        return 1;
    }
    const char *path = (argc == 2) ? argv[1] : SIM_DEFAULT_SCREENSHOT_PATH;
    esp_err_t err = esp_lcd_sim_panel_save_png(ctx, path);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "screenshot: %s", esp_err_to_name(err));
        return 1;
    }
    return 0;
}

static int sim_cli_quit(void *ctx, int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        printf("Usage: quit\n");
        return 1;
    }
    esp_lcd_sim_panel_request_stop(ctx);
    return 0;
}

esp_err_t esp_lcd_sim_register_cli_commands(esp_lcd_panel_handle_t panel)
{
    ESP_RETURN_ON_FALSE(esp_lcd_sim_panel_is_valid(panel),
                        ESP_ERR_INVALID_ARG, TAG, "invalid panel handle");
    if (s_registered_panel == panel) {
        return ESP_OK;
    }

    for (size_t i = 0; i < sizeof(s_command_names) / sizeof(s_command_names[0]); i++) {
        if (sim_command_is_registered(s_command_names[i])) {
            ESP_LOGE(TAG, "console command '%s' is already registered", s_command_names[i]);
            return ESP_ERR_INVALID_STATE;
        }
    }

    const esp_console_cmd_t cmds[] = {
        {
            .command = SIM_CLI_CMD_TOUCH,
            .hint = "<x> <y> <down|up>",
            .help = "Inject a touch and wait for the GUI to react",
            .func_w_context = &sim_cli_touch,
            .context = panel,
        },
        {
            .command = SIM_CLI_CMD_SCREENSHOT,
            .hint = "[path]",
            .help = "Save the current frame as PNG (default: screenshot.png)",
            .func_w_context = &sim_cli_screenshot,
            .context = panel,
        },
        {
            .command = SIM_CLI_CMD_QUIT,
            .help = "Stop the application loop",
            .func_w_context = &sim_cli_quit,
            .context = panel,
        },
    };

    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        esp_err_t err = esp_console_cmd_register(&cmds[i]);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "register %s: %s", cmds[i].command, esp_err_to_name(err));
            while (i > 0) {
                i--;
                (void)esp_console_cmd_deregister(s_command_names[i]);
            }
            return err;
        }
    }

    s_registered_panel = panel;
    return ESP_OK;
}

void esp_lcd_sim_cli_commands_unregister(esp_lcd_panel_handle_t panel)
{
    if (s_registered_panel != panel) {
        return;
    }
    for (size_t i = 0; i < sizeof(s_command_names) / sizeof(s_command_names[0]); i++) {
        (void)esp_console_cmd_deregister(s_command_names[i]);
    }
    s_registered_panel = NULL;
}

#else /* !ESP_LCD_SIM_WITH_CONSOLE */

esp_err_t esp_lcd_sim_register_cli_commands(esp_lcd_panel_handle_t panel)
{
    (void)panel;
    return ESP_ERR_NOT_SUPPORTED;
}

void esp_lcd_sim_cli_commands_unregister(esp_lcd_panel_handle_t panel)
{
    (void)panel;
}

#endif /* ESP_LCD_SIM_WITH_CONSOLE */
