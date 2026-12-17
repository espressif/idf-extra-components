# Performance & Troubleshooting

This page helps you plan RAM budgets, squeeze smooth 60 FPS out of the software renderer, and quickly diagnose the most common bring-up issues.

## RAM budget at a glance

In default `RGB565` mode, raylib allocates:

- **2 × Color buffers** (front + back): `2 × W × H × 2` bytes
- **1 × Depth buffer (`D8`)**: `W × H` bytes
- **2 × Internal DMA staging bands** (when `chunk_rows > 0`): `2 × W × chunk_rows × 2` bytes (always internal DMA RAM)

| Resolution | 2× RGB565 FB + D8 Depth | Example Staging (`chunk_rows = 40`) | PSRAM recommended? |
| --- | --- | --- | --- |
| **128 × 160** | 100 KiB | 20 KiB | No — fits comfortably in internal SRAM |
| **240 × 240** | 281 KiB | 37.5 KiB | Optional (recommended if Wi-Fi/BLE enabled) |
| **320 × 240** | 375 KiB | 50 KiB | Yes (or internal SRAM on ESP32-P4) |
| **480 × 320** | 750 KiB | 75 KiB | Yes |
| **800 × 480** | 1,875 KiB | 0 KiB (RGB/MIPI-DSI, `chunk_rows = 0`) | Yes (Octal / Hex PSRAM) |

## 60 FPS tuning checklist

1. **Set `CONFIG_FREERTOS_HZ=1000` in `menuconfig`:** ESP-IDF defaults to a 100 Hz tick (10 ms granularity), which makes 16.6 ms frame sleeps jittery. A 1 ms tick gives finer `SetTargetFPS(60)` pacing.
2. **Maximize bus & memory bandwidth:**
   - Enable **Octal PSRAM at 80 MHz** (or the highest stable clock for your module) when framebuffers live in PSRAM.
   - Clock your SPI LCD at **40–80 MHz**. At 320×240 RGB565, one full frame is `153.6 KiB`; at 40 MHz SPI the wire transfer takes ~31 ms, at 80 MHz ~15.5 ms.
3. **Replace per-frame `DrawCircle()` spam with pre-baked `Texture2D` sprites:** each `DrawCircle()` rasterizes a triangle fan, so drawing many glowing particles is expensive. Generate a tiny soft-glow `Image` once, upload it with `LoadTextureFromImage()`, and draw each particle as a single tinted quad with `DrawTexturePro()`. See `examples/raylib-touch-pond/main/pond.c` for this technique.
4. **Enable `CONFIG_RAYLIB_USE_ESP_DSP`:** on ESP32, ESP32-S3 and ESP32-P4 this routes 4×4 matrix and per-vertex transforms through esp-dsp's vectorized kernels instead of rlsw's scalar code.
5. **Prefer `TEXTURE_FILTER_POINT` where it looks the same:** bilinear sampling costs four texel fetches plus lerps per pixel in the software renderer. The default 10 px pixel font stays crisp with `SetTextureFilter(GetFontDefault().texture, TEXTURE_FILTER_POINT)`, and soft sprites baked at ~2× their on-screen size (see the pond example's 32×32 glow/disc) look identical with POINT at near-1:1 scale.
6. **Build the app with `-O2`:** `CONFIG_COMPILER_OPTIMIZATION_PERF=y` speeds up your scene's float-heavy simulation and draw-call setup (the component already compiles the rasteriser at `-O2`).

The component compiles the upstream rasteriser at `-O2` regardless of your app's global optimization level.

## Troubleshooting

| Symptom | Likely Cause | Fix |
| --- | --- | --- |
| **Rainbow-striped or shifted colors** | Byte order or pixel format mismatch | Toggle [display_cfg.swap_bytes](api.md#struct-esp_raylib_display_config_t) (usually `true` for SPI RGB565 panels) and verify `CONFIG_RAYLIB_FRAMEBUFFER_FORMAT` matches your LCD init. |
| **Image is upside down (or mirrored left-to-right)** | OpenGL bottom-up vs LCD top-down origin | Set `display_cfg.mirror` to [ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t) (and/or [ESP_RAYLIB_DISPLAY_MIRROR_X](api.md#enum-esp_raylib_display_transform_t)). |
| **Black screen or freezes after the first frame** | Missing [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) | Ensure your LCD transfer-done ISR (or synchronous `flush_cb`) calls [esp_raylib_flush_ready(display)](api.md#function-esp_raylib_flush_ready) **once for every `flush_cb` call**, and that `display` is assigned before `InitWindow()`. |
| **Stack overflow / Guru Meditation inside `InitWindow` or `DrawText`** | Running raylib on `app_main`'s tiny default stack | Create a dedicated FreeRTOS task with at least **16 KiB** stack (32–64 KiB when decoding large PNG/TTF files). |
| **Touch dot appears mirrored, rotated, or clamped to half the screen** | Touch IC orientation or coordinate range mismatch | `native_width` / `native_height` are the sample count (maximum sample + 1), not the maximum sample. [ESP_RAYLIB_INPUT_SWAP_XY](api.md#enum-esp_raylib_input_transform_t) on a non-square panel needs those spans set. `esp_lcd_touch`'s software mirror is `x_max - x`, so `x_max` is the maximum sample (resolution − 1). Mirror in the driver or in [esp_raylib_touch_input_config_t](api.md#struct-esp_raylib_touch_input_config_t), not both. |
| **Touch stops responding after boot** | The controller holds INT active until the host reads the report, and the GPIO interrupt is edge-triggered. An edge that happened before the ISR was enabled leaves the line sitting active, so later touches make no new edge | After the ISR is installed, read the controller once so INT can return idle. |
| **Task Watchdog (`IDLE0` / `IDLE1`) triggered** | Tight render loop starving the IDLE task | Use `SetTargetFPS(60)` (or lower) and `CONFIG_FREERTOS_HZ=1000`. A task that reads the touch bus should block while idle, rather than spin. |
| **`InitWindow()` fails / returns out-of-memory** | Framebuffers do not fit in internal RAM | Enable `CONFIG_SPIRAM` + `CONFIG_RAYLIB_USE_PSRAM`, lower `chunk_rows`, or switch to `RGB565` / `RGB332`. |
