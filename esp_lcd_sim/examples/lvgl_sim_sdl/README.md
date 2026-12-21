# LVGL Simulation on an SDL Panel

This example renders an LVGL 9 dashboard into an `esp_lcd_sim` panel. The GUI port follows a normal `esp_lcd` + LVGL application and is unaware that the display is simulated.

## What It Demonstrates

1. A 240 x 320 `ESP_COLOR_FOURCC_BGR24` panel displayed inside the optional green PCB frame. The bottom silkscreen shows live panel coordinates while the mouse is over the LCD.
2. An LVGL partial draw buffer with a synchronous flush callback that calls `lv_display_flush_ready()` immediately.
3. A deterministic dashboard with a signal panel, status LED and a `SEND PULSE` button. Clicking the button updates the status text and LED.
4. A main-thread loop that pairs `lv_timer_handler()` with `esp_lcd_sim_pump()`, plus an `esp_console` REPL running in its own task.
5. Automated smoke verification of the rendered screenshot and a touch-driven frame update through the console command interface.

## Build and Run

```bash
idf.py build flash monitor
```

A preview window appears on a desktop; close it or type `quit` to stop. On a headless machine, the panel falls back to SDL's dummy driver.

## Automated Verification

```bash
pytest pytest_lvgl_sim_sdl.py --target linux
```

The pytest smoke test sets `SDL_VIDEO_DRIVER=dummy`, captures before/after screenshots to a temporary directory and checks:

- that the initial frame matches [`golden_result.png`](golden_result.png) pixel-for-pixel;
- that a touch at the `SEND PULSE` button changes the captured frame.

## Console Commands

When `console` is linked, `esp_lcd_sim_register_cli_commands()` is compiled in automatically (`ESP_LCD_SIM_WITH_CONSOLE`):

| Command | Effect |
|---|---|
| `touch <x> <y> <down\|up>` | inject a touch and wait for the GUI to sample and settle it |
| `screenshot [path]` | save the latest panel pixels as PNG (default: `screenshot.png`) |
| `quit` | stop the GUI loop and tear down |
| `help` | list commands and arguments (provided by `esp_console`) |

The example registers these commands before starting the REPL. Registration fails with `ESP_ERR_INVALID_STATE` if another `esp_console` command already uses one of these names; existing commands are never replaced.

