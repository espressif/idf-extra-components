# Display Configuration

Display integration in `esp_raylib.h` centers on [esp_raylib_add_display()](api.md#function-esp_raylib_add_display), [esp_raylib_flush_cb_t](api.md#typedef-esp_raylib_flush_cb_t), and [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready). This page explains how double-buffering, band staging, and coordinate mirroring work at runtime.

## Double buffering + band ping-pong pipeline

The component overlaps CPU rendering and LCD transfer at **two levels**:

1. **Frame-level double buffering:** When `EndDrawing()` finishes Frame *N*, the render task swaps the front and back color buffers, wakes the dedicated **present task**, and **immediately starts drawing Frame *N+1*** into the back buffer.
2. **Band-level DMA ping-pong (`chunk_rows > 0`):** The present task copies Frame *N* in horizontal strips of `chunk_rows` rows into **two internal-RAM staging buffers** (performing RGB565 byte-swapping in 32-bit words on the fly if `swap_bytes` is enabled). While DMA transfers Band *K* out of Buffer A, the present task fills Band *K+1* into Buffer B.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
sequenceDiagram
    participant RT as Render Task
    participant P as Present Task
    participant CB as flush_cb (your code)
    participant LCD as Panel / DMA ISR

    RT->>RT: Draw Frame N into Back FB
    RT->>P: EndDrawing() — swap Front/Back FB & signal
    par Render Frame N+1 in parallel
        RT->>RT: Draw Frame N+1 into new Back FB
    and Present Frame N in bands
        P->>P: Copy & swap Band 0 → Staging A
        P->>CB: flush_cb(Staging A, 0, 0, w, chunk)
        CB->>LCD: Start DMA (Staging A), return immediately
        P->>P: Wait 1 credit (pre-seeded), Copy Band 1 → Staging B
        P->>CB: flush_cb(Staging B, 0, chunk, w, chunk)
        CB->>LCD: Queue DMA (Staging B), return immediately
        LCD-->>P: esp_raylib_flush_ready() (Staging A done)
        P->>P: Reuse Staging A for Band 2...
    end
    RT->>P: EndDrawing() waits only if Frame N is still finishing
```

Because `InitWindow()` pre-seeds one transfer credit, up to **two** transfers can be in flight simultaneously (one active on DMA, one queued in `esp_lcd`).

## Choosing `chunk_rows`

| Panel interface | Recommended `chunk_rows` | How `pixels` is passed to `flush_cb` |
| --- | --- | --- |
| **SPI / I80** (e.g. ST7789, ILI9341) | `24`–`64` (divides panel height cleanly, e.g. `40` or `48` for 240 px) | Two internal DMA staging buffers (`2 × w × chunk_rows × bpp` bytes). Safe even when framebuffers are in PSRAM. |
| **RGB / MIPI-DSI** (full-frame direct scanout) | `0` (whole frame) | Passes the front color buffer directly with `(0, 0, w, h)` and zero staging copies. `swap_bytes` is ignored when `chunk_rows == 0`. |

> [!TIP]
> For a 320×240 RGB565 SPI display, `chunk_rows = 40` allocates `2 × 320 × 40 × 2 = 51.2 KiB` of internal DMA RAM (6 bands per frame). Tight on internal RAM? Drop `chunk_rows` to `20` (`25.6 KiB`, 12 bands per frame) — performance difference is usually negligible.

## Coordinate system and mirroring

OpenGL (and raylib's software rasteriser `rlsw`) stores framebuffer row `0` at the **bottom** of the image. Almost every embedded LCD scans row `0` at the **top**. Setting `mirror = ESP_RAYLIB_DISPLAY_MIRROR_Y` instructs the rasteriser to write vertically mirrored directly during rendering, so band copies stay linear in memory with **zero** extra flip pass.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
flowchart LR
    subgraph GL["mirror = 0 (OpenGL default)"]
        direction TB
        G1["Row H-1 (top on screen)"]
        G2["..."]
        G3["Row 0 (bottom in memory)"]
        G1 --- G2 --- G3
    end

    subgraph LCD["mirror = ESP_RAYLIB_DISPLAY_MIRROR_Y (typical LCD)"]
        direction TB
        L1["Row 0 (top on screen & top in memory)"]
        L2["..."]
        L3["Row H-1 (bottom in memory)"]
        L1 --- L2 --- L3
    end

    GL -->|"set ESP_RAYLIB_DISPLAY_MIRROR_Y"| LCD

    classDef box fill:#e8f0fe,stroke:#4285f4,color:#1a1a1a;
    class G1,G2,G3,L1,L2,L3 box;
```

Notes on `mirror`:
- You can bitwise-OR `ESP_RAYLIB_DISPLAY_MIRROR_X | ESP_RAYLIB_DISPLAY_MIRROR_Y` (safe in both C and C++).
- `mirror` affects **only** the screen framebuffer — off-screen `RenderTexture2D` (`BeginTextureMode()`) keeps standard raylib coordinates.

## The `flush_cb` & `flush_ready` contract

These are the details that matter most when wiring up your display driver:

- **Never block inside `flush_cb`:** Start the DMA transfer and return immediately. Wait for completion asynchronously via [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready). (If your driver is purely synchronous, calling `esp_raylib_flush_ready()` at the end of `flush_cb` is also valid.)
- **Match every `flush_cb` with exactly one `esp_raylib_flush_ready()`:**
  - For SPI / I80 (`chunk_rows > 0`): call it from `esp_lcd`'s `on_color_trans_done` ISR callback.
  - For full-frame panels (`chunk_rows == 0`): call it from the edge-triggered buffer-release event (not a free-running periodic VSYNC, which does not prove the previous buffer was swapped out).
  - A missing `esp_raylib_flush_ready()` will deadlock the present task on the next band/frame.
- **Buffer lifetime:**
  - `chunk_rows > 0`: `pixels` is valid until its matching `esp_raylib_flush_ready()`.
  - `chunk_rows == 0`: `pixels` is the front framebuffer itself (in PSRAM when `CONFIG_RAYLIB_USE_PSRAM` is enabled) and stays owned by the panel until a subsequent frame's release event.
- **IRAM safety:** [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) is marked `IRAM_ATTR` and touches only internal-RAM state. If your LCD ISR runs while flash cache is disabled, mark your ISR wrapper `IRAM_ATTR` and allocate `user_data` in internal RAM.
- **SPI queue depth:** Configure `trans_queue_depth >= 2` (or `>= 10` as in many ESP-IDF examples) on your `esp_lcd_panel_io_spi_config_t` so the second band can be queued without stalling.

## Rules the component does not check at runtime

- **`InitWindow(w, h)` must match the panel resolution:** `esp_raylib_display_config_t` intentionally holds no width/height; every band covers `(0, y, w, y + h)` in panel coordinates.
- **Single rendering task:** Every raylib call (`InitWindow()` through `CloseWindow()`) must come from the same FreeRTOS task.
- **Single display:** Only one display registration is currently supported; a second `esp_raylib_add_display()` returns `NULL` until the previous one is removed with [esp_raylib_del_display()](api.md#function-esp_raylib_del_display).
- **Lifetime:** Registration persists across `CloseWindow()` / `InitWindow()` cycles until `esp_raylib_del_display()` is called (which is only allowed while no window is open). `user_data` must remain valid until the display is deleted.
