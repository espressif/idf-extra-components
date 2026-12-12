# Raylib Touch Pond Example

An interactive **Zen Koi Pond** for the **ESP-BOX**: three articulated koi swim around a glowing pond and dart toward your taps to nibble floating pellets; drag to paint a ribbon of light; touch with two fingers for multi-touch ripples; swipe left/right to switch color themes; pinch to zoom with `Camera2D`. It uses the [raylib](https://components.espressif.com/components/espressif/raylib) component's software renderer for the display and its **input glue** for the touchscreen.

`app_main()` creates both drivers with plain ESP-IDF APIs — an `esp_lcd` ST7789 panel over SPI and an `esp_lcd_touch` TT21100 controller over I2C — then registers the panel with `esp_raylib_add_display()` and the touch controller with `esp_raylib_add_touch_input()`. The raylib component never sees either driver.

Touch is sampled **interrupt-driven**: the TT21100's INT line wakes a task that reads I2C into a spinlock-protected snapshot; the `poll_cb` copies that snapshot, so the rendering task never touches the I2C bus. The scene in [`main/pond.c`](main/pond.c) uses no external asset files (small soft glow and disc sprites are baked in memory at startup and drawn with POINT filtering, which is visually equivalent to bilinear at this scale but much cheaper on the software renderer).

See the [Touch Input](../../docs/src/touch-input.md) and [Gestures](../../docs/src/gestures.md) programming guides for the glue contract. This example is one way to service the INT pin; the touch task here does not have to be copied as-is.

## How to Use Example

### Hardware Required

* An **ESP32-S3-BOX** (or ESP32-S3-BOX-3) with the 320x240 ST7789 display and TT21100 touch controller
* A USB cable for power supply and programming

The default pinout in [`raylib_example_main.c`](main/raylib_example_main.c) matches the ESP-BOX and its TT21100 touch controller, including its INT line. The example probes the I2C address at startup and, if no controller is present, still renders the koi pond (ambient animation only) instead of aborting — so it also builds and runs on a display-only board. (An ESP32-S3-BOX-3 can ship with a GT911 instead; swap `esp_lcd_touch_tt21100` for `esp_lcd_touch_gt911` in `main/idf_component.yml` and replace the init calls in `touch_init()`. The glue layer does not care which controller produced the points.)

### Configure the Example

Set the chip target before building:

```bash
idf.py set-target esp32s3
```

The example enables PSRAM in `sdkconfig.defaults` for the framebuffer. If the image or touch coordinates appear mirrored, adjust either `esp_lcd_panel_mirror()`, `esp_lcd_touch_config_t.flags`, or the input config's `transform` (`ESP_RAYLIB_INPUT_SWAP_XY` / `ESP_RAYLIB_INPUT_MIRROR_X` / `ESP_RAYLIB_INPUT_MIRROR_Y`).

### Build and Flash

```bash
idf.py -p PORT build flash monitor
```

(To exit the serial monitor, type `Ctrl-]`.)

See the [Getting Started Guide](https://docs.espressif.com/projects/esp-idf/en/latest/get-started/index.html) for full steps to configure and use ESP-IDF.

## Example Output

Three procedural koi swim lazily through a moonlit pond with drifting fireflies:

* **Tap** anywhere to bloom a ripple and drop a glowing pellet — the koi swim over to eat it.
* **Double-tap** to drop a ring of pellets.
* **Drag** to paint a fading light ribbon.
* **Two fingers** bloom simultaneous multi-touch ripples.
* **Swipe left / right** to cycle through Moonlit Teal, Sakura Dusk and Emerald Jade themes.
* **Pinch in / out** to zoom the pond camera.

The console reports startup and a one-time 60-frame readiness line, then stays quiet:

```text
I (763) main_task: Started on CPU0
I (766) esp_psram: Reserving pool of 32K of internal memory for DMA/internal allocations
I (774) main_task: Calling app_main()
I (901) raylib.idf: display 320x240, software renderer, 16 bpp framebuffer
INFO: RLSW: Software renderer initialized successfully
I (974) main_task: Returned from app_main()
I (3848) pond: rendered 60 frames (21 fps)
```

## Troubleshooting

For any technical queries, please open an [issue](https://github.com/espressif/idf-extra-components/issues) on GitHub. We will get back to you soon.
