# Simulate a Display: SDL-Backed Virtual `esp_lcd` Panel

[![Component Registry](https://components.espressif.com/components/espressif/esp_lcd_sim/badge.svg)](https://components.espressif.com/components/espressif/esp_lcd_sim)

`esp_lcd_sim` is a virtual [`esp_lcd`](https://docs.espressif.com/projects/esp-idf/en/latest/esp32/api-reference/peripherals/lcd.html) panel that renders into an [SDL3](https://www.libsdl.org/) window on the host, so a GUI can be developed and tested without display hardware. SDL3 is built statically from source; X11/Wayland are loaded dynamically when available.

- **Standard API:** Implements `esp_lcd_panel_t`, so GUI application code stays unchanged.
- **Mouse as touch:** The host mouse drives a single touch contact, with live panel coordinates shown on the optional green PCB frame.
- **Optional CLI & headless CI:** When `console` is in the build, `esp_lcd_sim_register_cli_commands()` adds `touch`, `screenshot`, and `quit` commands via `esp_console`. Without a display (or with `SDL_VIDEO_DRIVER=dummy`), the panel falls back to SDL's dummy driver so rendering, touch injection, and screenshots keep working in CI.

## Add to Your Project

Requires the ESP-IDF host (`linux`) target (`idf.py set-target linux`) and ESP-IDF `>= 6.0.0`.

```bash
idf.py add-dependency "espressif/esp_lcd_sim^0.1.0"
```

Or add it to your project's `idf_component.yml`:

```yaml
dependencies:
  espressif/esp_lcd_sim: "^0.1.0"
```

## Quick Start

Minimal main loop with LVGL:

```c
#include "esp_lcd_sim.h"

const esp_lcd_sim_config_t config = {
    .width = 240,
    .height = 320,
    .color_format = ESP_COLOR_FOURCC_BGR24,  // LVGL RGB888: B, G, R in memory
    .show_board_frame = true,
    .window_title = "My GUI",
};

esp_lcd_panel_handle_t panel = NULL;
ESP_ERROR_CHECK(esp_lcd_new_panel_sim(&config, &panel));
ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

// Draw calls copy synchronously, so the LVGL flush callback can call
// lv_display_flush_ready() immediately.

while (esp_lcd_sim_is_running(panel)) {
    uint32_t wait_ms = lv_timer_handler();
    esp_lcd_sim_pump(panel, wait_ms);
}

ESP_ERROR_CHECK(esp_lcd_panel_del(panel));
```

## Example

[`examples/lvgl_sim_sdl`](examples/lvgl_sim_sdl) renders an LVGL dashboard into the panel and uses pytest with the CLI commands to capture a golden image and verify a touch interaction.

## Key Limitations

- **Supported formats:** RGB565 (little-endian and big-endian), RGB888, BGR888, and BGRA8888 (alpha ignored).
- **Hardware-only operations:** Panel settings such as mirror, swap, gap, and color inversion are accepted as no-ops.
- **Single instance:** Only one simulated panel can exist at a time because SDL state is process-wide.
- **Thread ownership:** Create, pump, and delete the panel on the same thread; see [`include/esp_lcd_sim.h`](include/esp_lcd_sim.h) for full thread-safety details.

## License

The component contains separately licensed parts:

- Espressif-authored component code, documentation, and build integration are licensed under Apache-2.0.
- SDL3 under `SDL/` remains licensed under the zlib license; its upstream notice is retained in [`SDL/LICENSE.txt`](SDL/LICENSE.txt).
- Example and host-test code uses `Unlicense OR CC0-1.0`, as identified by the SPDX headers in those files.

See [`LICENSE`](LICENSE) for the Apache License 2.0 text and [`SDL/LICENSE.txt`](SDL/LICENSE.txt) for the SDL zlib license notice.
