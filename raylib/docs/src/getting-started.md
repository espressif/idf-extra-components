# Getting Started

Getting raylib running on an ESP32 takes three steps:

```mermaid
%%{init: {
  "theme": "base",
  "themeVariables": {
    "lineColor": "#7b8794",
    "fontSize": "14px"
  }
}}%%
flowchart LR
    S1["Step 1: Init LCD panel<br/>(esp_lcd / BSP)"] --> S2["Step 2: Register display<br/>esp_raylib_add_display()"]
    S2 --> S3["Step 3: Start render task<br/>InitWindow → loop → CloseWindow"]

    classDef step fill:#e8f0fe,stroke:#4285f4,color:#1a1a1a;
    class S1,S2,S3 step;
```

## Step 1: Add the component

```bash
idf.py add-dependency "espressif/raylib^6.2.0"
```

Or add it directly to `main/idf_component.yml`:

```yaml
dependencies:
  espressif/raylib: "^6.2.0"
```

Include both the upstream raylib header and the ESP-IDF bridge header:

```c
#include "raylib.h"
#include "esp_raylib.h"
```

## Step 2: Register your display

Initialize your panel with `esp_lcd` (or a Board Support Package), wire up its transfer-done callback to call [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready), and register a display configuration with [esp_raylib_add_display()](api.md#function-esp_raylib_add_display) **before** calling `InitWindow()`.

```c
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "raylib.h"
#include "esp_raylib.h"

typedef struct {
    esp_lcd_panel_handle_t panel;
    esp_raylib_display_handle_t display;
} app_lcd_t;

/* Called from the SPI/I80 DMA ISR when one transfer completes. */
static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)io;
    (void)edata;
    app_lcd_t *lcd = (app_lcd_t *)user_ctx;
    esp_raylib_flush_ready(lcd->display);
    return false;
}

/* Called by raylib's present task to push one horizontal band to the LCD. */
static void panel_flush(esp_raylib_display_handle_t display, const void *pixels,
                        uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                        void *user_data)
{
    (void)display;
    app_lcd_t *lcd = (app_lcd_t *)user_data;
    /* Queue DMA and return immediately — never block inside flush_cb. */
    esp_lcd_panel_draw_bitmap(lcd->panel, x, y, x + w, y + h, pixels);
}
```

Here is what the key fields in [esp_raylib_display_config_t](api.md#struct-esp_raylib_display_config_t) mean in plain terms:

- **`chunk_rows`** (e.g. `40` or `48`): Splits each frame into horizontal strips of `chunk_rows` rows, copied into two small internal DMA buffers. This lets SPI/I80 DMA run directly from internal RAM even when the full framebuffer lives in PSRAM. Use `0` only for panels that can DMA directly from the full framebuffer (such as RGB/MIPI-DSI panels).
- **`swap_bytes`** (`true` for most SPI RGB565 panels): ESP32 CPUs are little-endian, while SPI panels like ST7789 and ILI9341 expect RGB565 high byte first. If your colors look rainbow-striped or shifted, toggle this flag first.
- **`mirror`** (`ESP_RAYLIB_DISPLAY_MIRROR_Y` for almost every LCD): OpenGL puts row `0` at the **bottom** of the screen, whereas LCDs scan from the **top**. Setting `ESP_RAYLIB_DISPLAY_MIRROR_Y` makes the software renderer write top-to-bottom natively at zero extra copy cost.

## Step 3: Run raylib in its own FreeRTOS task

> [!IMPORTANT]
> **Do not run `InitWindow()` directly on `app_main()`'s default stack!**
> `app_main()` defaults to only ~3.5 KiB of stack, which will overflow inside the rasteriser or `snprintf`/`DrawText`. Always create a dedicated FreeRTOS task with at least **16 KiB** of stack (32–64 KiB if you decode large PNGs or TTF fonts).

```c
static app_lcd_t s_lcd;

static void raylib_task(void *arg)
{
    (void)arg;

    /* Must match your panel resolution. */
    InitWindow(320, 240, NULL);
    SetTargetFPS(60);

    while (!WindowShouldClose()) {
        BeginDrawing();
        ClearBackground(RAYWHITE);
        DrawText("Hello raylib!", 72, 108, 24, DARKGRAY);
        DrawFPS(8, 8);
        EndDrawing();
    }

    CloseWindow();
    vTaskDelete(NULL);
}

void app_main(void)
{
    /* 1. Initialize your SPI bus, panel IO (with on_color_trans_done), and panel. */
    // s_lcd.panel = my_init_lcd(&s_lcd);

    /* 2. Register the display before InitWindow(). */
    const esp_raylib_display_config_t display_cfg = {
        .chunk_rows = 48,
        .swap_bytes = true,
        .mirror     = ESP_RAYLIB_DISPLAY_MIRROR_Y,
        .flush_cb   = panel_flush,
        .user_data  = &s_lcd,
    };
    s_lcd.display = esp_raylib_add_display(&display_cfg);

    /* 3. Launch the raylib render task (all raylib calls stay on this task). */
    xTaskCreate(raylib_task, "raylib", 16 * 1024, NULL, 5, NULL);
}
```

All raylib calls (`InitWindow()`, `BeginDrawing()`, `EndDrawing()`, `CloseWindow()`) must run on the **same single task**, matching raylib's threading model.

> [!TIP]
> **Frame pacing & FreeRTOS tick rate:** `SetTargetFPS(60)` paces with `vTaskDelay()`. For smooth 60 FPS pacing, set `CONFIG_FREERTOS_HZ=1000` (1 ms tick) in `menuconfig` — the default 100 Hz (10 ms tick) quantizes sleeps coarsely.

## First-boot sanity check

If something looks off on your first flash:

- **Striped / wrong colors:** Check `swap_bytes` and `CONFIG_RAYLIB_FRAMEBUFFER_FORMAT` (default: RGB565).
- **Upside-down image:** Toggle `ESP_RAYLIB_DISPLAY_MIRROR_Y`.
- **Black screen / hung after frame 1:** Verify `esp_raylib_flush_ready()` is actually being called once per `flush_cb`.

See [Performance & Troubleshooting](performance-and-troubleshooting.md) for a complete diagnostic table.
