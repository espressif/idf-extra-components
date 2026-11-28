# Raylib, a simple 2D game programming library, running with software renderer

[![Component Registry](https://components.espressif.com/components/espressif/raylib/badge.svg)](https://components.espressif.com/components/espressif/raylib)

[Raylib](https://www.raylib.com/) is a small library for 2D graphics built around a plain C API (`InitWindow()`, `BeginDrawing()`, `DrawText()`, `EndDrawing()`). This component packages raylib for ESP-IDF and runs it on raylib's **software renderer**, so it works on any ESP chip — no GPU required. The 2D drawing API is the upstream one, including its input functions (`GetMousePosition()`, `IsMouseButtonPressed()`, `GetTouchPosition()`, ...): touch input from an `esp_lcd_touch`-style controller is wired in through a poll callback you write. Optional gesture detection (tap, swipe, pinch, ...) can be enabled in `menuconfig`.

> [!NOTE]
> Audio (`raudio`) and 3D models (`rmodels`) are not adapted yet.

## Add it to your project

```bash
idf.py add-dependency "espressif/raylib^6.2.0"
```

Then include the upstream header plus the component's own:

```c
#include "raylib.h"
#include "esp_raylib.h"
```

## Documentation

The full programming guide — getting started, display double-buffering and band staging, touch input, gestures, `menuconfig` options, performance tuning and the generated API reference — lives in the online documentation:

- **Programming Guide & API Reference**: [Raylib ESP-IDF Documentation](https://espressif.github.io/idf-extra-components/latest/raylib/index.html)

For the upstream 2D drawing API itself, see the [raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html).

## Examples

- [examples/raylib-fireworks](examples/raylib-fireworks) drives an ST7789 panel over SPI on an ESP32-S3 with a self-playing fireworks show (peony, ring & willow bursts, sky flash and shimmering waterfront reflection) over a night skyline.
- [examples/raylib-touch-pond](examples/raylib-touch-pond) drives both the ST7789 display and the TT21100 touchscreen on the ESP-BOX: an interactive Zen Koi Pond with articulated swimming koi, pre-baked radial glow textures, multi-touch ripples, `Camera2D` pinch-to-zoom, double-tap feeding frenzy, and swipe theme cycling. It is the reference for interrupt-driven touch input and gestures.

## License

Upstream raylib (`raylib/`) is [zlib](LICENSE). ESP-IDF packaging and the platform port (`src/`, `include/`) are Apache-2.0.
