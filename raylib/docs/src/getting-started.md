# Getting Started

Getting raylib running with a display and touchscreen on an ESP32 takes four steps:

## Step 1: Add the component

```bash
idf.py add-dependency "espressif/raylib^6.2.0"
```

Or add it directly to `main/idf_component.yml` (along with your touch driver if used, such as `espressif/esp_lcd_touch`):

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
} display_ctx_t;

/* Static lifetime: referenced by the DMA ISR and flush_cb for the whole run. */
static display_ctx_t s_display;

/* Called from the SPI/I80 DMA ISR when one transfer completes. */
static bool on_color_trans_done(esp_lcd_panel_io_handle_t io,
                                esp_lcd_panel_io_event_data_t *edata,
                                void *user_ctx)
{
    (void)io;
    (void)edata;
    display_ctx_t *ctx = (display_ctx_t *)user_ctx;
    esp_raylib_flush_ready(ctx->display);
    return false;
}

/* Called by raylib's present task to push one horizontal band to the LCD. */
static void panel_flush(esp_raylib_display_handle_t display, const void *pixels,
                        uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                        void *user_data)
{
    (void)display;
    display_ctx_t *ctx = (display_ctx_t *)user_data;
    /* Queue DMA and return immediately — never block inside flush_cb. */
    esp_lcd_panel_draw_bitmap(ctx->panel, x, y, x + w, y + h, pixels);
}

static void register_display(void)
{
    /* 1. Initialize your LCD panel and register on_color_trans_done(..., &s_display). */
    // s_display.panel = my_init_lcd(&s_display);

    /* 2. Register the display with raylib before calling InitWindow(). */
    const esp_raylib_display_config_t display_cfg = {
        .chunk_rows = 48,
        .swap_bytes = true,
        .mirror     = ESP_RAYLIB_DISPLAY_MIRROR_Y,
        .flush_cb   = panel_flush,
        .user_data  = &s_display,
    };
    s_display.display = esp_raylib_add_display(&display_cfg);
}
```

Key fields in [esp_raylib_display_config_t](api.md#struct-esp_raylib_display_config_t):

- **`chunk_rows`** (e.g. `40` or `48`): Splits each frame into horizontal strips of `chunk_rows` rows, copied into two small internal DMA buffers so SPI/I80 DMA runs from internal RAM even when the full framebuffer lives in PSRAM. Set `chunk_rows` to `0` only for panels (such as RGB or MIPI-DSI) that read pixels directly from the full framebuffer.
- **`swap_bytes`** (`true` for most SPI RGB565 panels): ESP32 CPUs are little-endian, while SPI panels like ST7789 and ILI9341 expect RGB565 high byte first.
- **`mirror`** ([ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t) for almost every LCD): OpenGL places row `0` at the **bottom** of the screen, whereas LCDs scan from the **top**. Setting [ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t) makes the rasteriser write top-to-bottom natively at zero extra copy cost.

See [Display](display.md) for double buffering, band staging details, and the full `flush_cb` / `flush_ready` contract.

## Step 3: Register touch input (optional)

If your board has a touchscreen, initialize your touch controller (for example with `esp_lcd_touch`), implement a short, non-blocking [esp_raylib_touch_input_poll_cb_t](api.md#typedef-esp_raylib_touch_input_poll_cb_t) callback, and register it with [esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input) **before** `InitWindow()`. Skip this step for a display-only project.

```c
#include "esp_lcd_touch.h"

/* Called once per frame on the raylib rendering task. */
static void touch_poll(esp_raylib_touch_input_handle_t input,
                       esp_raylib_touch_frame_t *frame, void *user_data)
{
    (void)input;
    esp_lcd_touch_handle_t touch = (esp_lcd_touch_handle_t)user_data;
    if (esp_lcd_touch_read_data(touch) != ESP_OK) {
        return; /* frame stays zeroed: no touches this frame */
    }

    esp_lcd_touch_point_data_t points[ESP_RAYLIB_MAX_TOUCH_POINTS];
    uint8_t count = 0;
    if (esp_lcd_touch_get_data(touch, points, &count,
                               ESP_RAYLIB_MAX_TOUCH_POINTS) != ESP_OK) {
        return;
    }

    frame->count = count; /* count == 0 when no finger is down */
    for (uint8_t i = 0; i < count; i++) {
        frame->points[i].x  = points[i].x;
        frame->points[i].y  = points[i].y;
        frame->points[i].id = points[i].track_id; /* exposed via GetTouchPointId() */
    }
}

static void register_touch(void)
{
    /* 1. Initialize your touch controller with esp_lcd_touch. */
    esp_lcd_touch_handle_t touch = NULL;
    // touch = my_init_touch();

    /* 2. Register the touch device with raylib before calling InitWindow(). */
    const esp_raylib_touch_input_config_t input_cfg = {
        .native_width  = 0,
        .native_height = 0,
        .transform     = 0,
        .poll_cb       = touch_poll,
        .user_data     = touch,
    };
    esp_raylib_add_touch_input(&input_cfg);
}
```

Key fields in [esp_raylib_touch_input_config_t](api.md#struct-esp_raylib_touch_input_config_t):

- **`native_width` / `native_height`**: Set both to `0` if your driver already outputs screen pixels; otherwise set the controller's raw sample count per axis (e.g. `4096` for a 12-bit ADC).
- **`transform`**: Set to `0` if the touch axes already match the display, or bitwise-OR [ESP_RAYLIB_INPUT_SWAP_XY](api.md#enum-esp_raylib_input_transform_t), [ESP_RAYLIB_INPUT_MIRROR_X](api.md#enum-esp_raylib_input_transform_t), and [ESP_RAYLIB_INPUT_MIRROR_Y](api.md#enum-esp_raylib_input_transform_t) as needed.
- **`poll_cb` & `user_data`**: Called once per frame to fill `frame`. Set `count` (`0` when released) and populate the points; on a failed read, republish your previous sample if a release is not wanted (the component keeps no cached copy).

See [Touch Input](touch-input.md) for interrupt-driven acquisition, coordinate calibration, and multi-touch/mouse bridging.

## Step 4: Run raylib in its own FreeRTOS task

> [!IMPORTANT]
> **Do not run `InitWindow()` directly on `app_main()`'s default stack!**
> `app_main()` defaults to only ~3.5 KiB of stack, which will overflow inside the rasteriser or `snprintf`/`DrawText`. Always create a dedicated FreeRTOS task with at least **16 KiB** of stack (32–64 KiB if you decode large PNGs or TTF fonts).

```c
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
        /* Draws a red dot at the touch point when Step 3 is enabled. */
        if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
            DrawCircleV(GetMousePosition(), 12, RED);
        }
        DrawFPS(8, 8);
        EndDrawing();
    }

    CloseWindow();
    vTaskDelete(NULL);
}

void app_main(void)
{
    register_display();
    register_touch(); /* Omit if your project has no touchscreen. */

    /* Launch the raylib render task (all raylib calls stay on this task). */
    xTaskCreate(raylib_task, "raylib", 16 * 1024, NULL, 5, NULL);
}
```

All raylib calls (`InitWindow()`, `BeginDrawing()`, `EndDrawing()`, `CloseWindow()`) must run on the **same single task**, matching raylib's threading model.

> [!TIP]
> **Frame pacing & FreeRTOS tick rate:** `SetTargetFPS(60)` paces with `vTaskDelay()`. For smooth 60 FPS pacing, set `CONFIG_FREERTOS_HZ=1000` (1 ms tick) in `menuconfig` — the default 100 Hz (10 ms tick) quantizes sleeps coarsely.

## First-boot sanity check

If something looks off on your first flash:

- **Striped / wrong colors:** Check `swap_bytes` and `CONFIG_RAYLIB_FRAMEBUFFER_FORMAT` (default: RGB565).
- **Upside-down image:** Toggle [ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t).
- **Black screen / hung after frame 1:** Verify [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) is actually being called once per `flush_cb`.
- **Touch dot offset, mirrored, or rotated:** Check `native_width`/`native_height` and `transform` ([ESP_RAYLIB_INPUT_*](api.md#enum-esp_raylib_input_transform_t)) — see [Coordinate alignment & transforms](touch-input.md#coordinate-alignment--transforms).

See [Performance & Troubleshooting](performance-and-troubleshooting.md) for a complete diagnostic table.
