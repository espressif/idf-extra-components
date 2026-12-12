# Raylib on ESP-IDF

[Raylib](https://www.raylib.com/) is a friendly 2D graphics library built around a plain C API (`InitWindow()`, `BeginDrawing()`, `DrawText()`, `EndDrawing()`). This component packages raylib for ESP-IDF on top of raylib's **software renderer (`rlsw`)**, so it runs on any ESP chip — no GPU required.

Your scene draws into an in-memory framebuffer using standard upstream raylib calls. The component bridges that framebuffer to your LCD panel through one **flush callback**, and pulls touch coordinates from your touch driver through one **poll callback**. Your hardware drivers stay completely in your application.

## At a glance

- **What works:** Upstream raylib's 2D drawing API (`rlsw` software renderer), multi-touch + mouse bridging, optional touch gestures (tap, double-tap, hold, drag, swipe, pinch), `esp-dsp` acceleration, and `menuconfig`-selectable asset decoders (QOI, PNG, BMP, TGA, JPG, GIF, TTF, BMFont).
- **Not adapted yet:** Audio (`raudio`) and 3D model loading (`rmodels`) are disabled.
- **Hardware & RAM:** Runs on any ESP chip with any `esp_lcd` panel (SPI, I80, RGB, MIPI-DSI) and optional `esp_lcd_touch` controller. Plan for two framebuffers plus an 8-bit depth buffer (`2 × W × H × bpp + W × H` — 375 KiB at 320×240 RGB565; PSRAM is recommended for 320×240 and up, see [Performance & Troubleshooting](performance-and-troubleshooting.md)).
- **Task model:** Call all raylib functions (`InitWindow()` through `CloseWindow()`) from **one** FreeRTOS task with at least **16 KiB** of stack (not `app_main`).

## How a frame reaches the screen

The diagram below shows the clean boundary between **your application** (blue) and the **raylib component** (green). Your app initializes the LCD and touch drivers and runs the raylib loop; the component manages framebuffers, dual-band DMA staging, input scaling and gesture events.

```mermaid
%%{init: {
  "theme": "base",
  "themeVariables": {
    "lineColor": "#7b8794",
    "clusterBkg": "#f8f9fa",
    "clusterBorder": "#d0d7de",
    "edgeLabelBackground": "#ffffff",
    "tertiaryColor": "#f8f9fa",
    "fontSize": "14px"
  },
  "flowchart": {
    "nodeSpacing": 28,
    "rankSpacing": 36,
    "padding": 10
  }
}}%%
flowchart TD
    subgraph APP["Your application"]
        direction TB
        INIT["Init hardware drivers<br/>(esp_lcd panel + esp_lcd touch)"]
        TASK["Render task (your scene)<br/>BeginDrawing / Draw* / EndDrawing"]
        CB["flush_cb()<br/>start LCD DMA transfer"]
        READY["esp_raylib_flush_ready()<br/>from DMA-done ISR"]
        POLLCB["poll_cb()<br/>read latest touch points"]
        INIT ~~~ TASK
    end

    subgraph COMP["raylib component"]
        direction TB
        REG["esp_raylib_add_display()<br/>esp_raylib_add_touch_input()"]
        FB["Double Framebuffer<br/>Back (draw) / Front (present)<br/>optional PSRAM"]
        BAND["Present Task & Band Staging<br/>2 internal DMA buffers<br/>(chunk_rows > 0)"]
        INPUT["Input & Gestures<br/>swap / scale / clamp / mirror<br/>CORE.Input.Touch + Mouse"]
        REG ~~~ FB
    end

    INIT --> REG
    REG -.->|"user_data"| CB
    REG -.->|"user_data"| POLLCB
    TASK -->|"draw Frame N+1"| FB
    FB -->|"swap at EndDrawing()<br/>copy bands of Frame N"| BAND
    BAND -->|"pixels of (0, y, w, y+h)"| CB
    CB -->|"DMA done"| READY
    READY -->|"credit staging buffer"| BAND
    TASK -->|"once per frame<br/>PollInputEvents()"| INPUT
    INPUT -->|"call poll_cb()"| POLLCB
    POLLCB -->|"raw touch frame"| INPUT
    INPUT -->|"GetTouch* / GetMouse* /<br/>GetGesture*"| TASK

    classDef app fill:#e8f0fe,stroke:#4285f4,color:#1a1a1a;
    classDef comp fill:#e6f4ea,stroke:#34a853,color:#1a1a1a;
    class INIT,TASK,CB,READY,POLLCB app;
    class REG,FB,BAND,INPUT comp;
```

See [Display](display.md#window-lifecycle) for the full `InitWindow()` / frame / `CloseWindow()` lifecycle and DMA hand-off, and [Touch Input](touch-input.md#architecture-and-per-frame-lifecycle) for the per-frame `PollInputEvents()` sequence.

## Where to go next

- [Getting Started](getting-started.md) — add the dependency, register your display and touch input, and draw your first frame
- [Display](display.md) — double buffering, band staging, mirroring and the flush callback contract
- [Touch Input](touch-input.md) — polling strategies, coordinate calibration and multi-touch/mouse bridging
- [Gestures](gestures.md) — enable and handle tap, double-tap, hold, drag, swipe and pinch
- [Configuration Options](configuration.md) — `menuconfig` options for pixel format, PSRAM, ESP-DSP acceleration, gestures and asset loaders
- [Performance & Troubleshooting](performance-and-troubleshooting.md) — RAM budgets, 60 FPS tuning tips and fixes for common issues
- [API Reference](api.md) — full C API reference generated from `esp_raylib.h`

> [!NOTE]
> This guide covers the ESP-IDF integration layer. For all upstream 2D drawing, color, math and texture functions, keep the [raylib cheatsheet](https://www.raylib.com/cheatsheet/cheatsheet.html) handy.
