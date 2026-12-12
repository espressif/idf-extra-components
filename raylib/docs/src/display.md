# Display

Display integration in `esp_raylib.h` centers on [esp_raylib_add_display()](api.md#function-esp_raylib_add_display), [esp_raylib_flush_cb_t](api.md#typedef-esp_raylib_flush_cb_t), and [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready). For basic display registration, see [Getting Started](getting-started.md#step-2-register-your-display). This page is the reference for the display lifecycle (`InitWindow()` to `CloseWindow()`), double-buffering, band staging, coordinate mirroring, and the full callback contract.

## Window lifecycle

[esp_raylib_add_display()](api.md#function-esp_raylib_add_display) registers the panel for the process lifetime; `InitWindow()` starts the per-window render and present machinery, and `CloseWindow()` tears it down in an order that keeps panel DMA from reading freed buffers.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "actorBorder": "#cbd5e1", "labelBoxBorderColor": "#94a3b8", "noteBkgColor": "#eef4ff", "noteBorderColor": "#93c5fd", "fontSize": "13px"}}}%%
sequenceDiagram
    participant APP as app_main
    participant RT as Render Task
    participant R as raylib port
    participant P as Present Task
    participant DMA as Panel DMA / ISR

    APP->>R: esp_raylib_add_display(config)
    Note over APP,R: registration persists across CloseWindow()<br/>until esp_raylib_del_display()
    APP->>RT: create render task (16 KiB+ stack)
    RT->>R: InitWindow(w, h, title)
    R->>R: InitPlatform(): check display and swap config,<br/>reset touch and gesture history
    R->>P: present_start(): create queues, semaphores and bands,<br/>seed one flush credit, spawn present task
    R->>R: rlglInit(): swInit() allocates color buffers + depth
    loop Every frame
        RT->>RT: BeginDrawing() ... draw into back buffer
        RT->>R: EndDrawing() → SwapScreenBuffer()
        R->>P: queue finished color buffer
        R->>R: wait color_free credit, swSwapColorBuffers(),<br/>pace to target FPS
    end
    RT->>R: CloseWindow()
    R->>R: UnloadFontDefault()
    R->>P: rlglClose() wrapper → present_quiesce():<br/>drain queued frames, send quit, wait gone
    P->>DMA: wait for last transfer (flush_ready semaphore)
    P->>R: accept_ready = false, exit, signal gone
    R->>R: swClose() frees color buffers (DMA is idle)
    R->>R: ClosePlatform() → present_teardown():<br/>free queues, semaphores and staging bands
```

If `InitPlatform()` rejects the configuration (for example an active display with an odd `swap_bytes` width), `InitWindow()` returns without starting the present task or a window.

## Double buffering + band ping-pong pipeline

The component overlaps CPU rendering and LCD transfer at **two levels**:

1. **Frame-level double buffering:** When `EndDrawing()` finishes Frame *N*, `SwapScreenBuffer()` queues the finished color buffer to the present task, waits for the `color_free` credit, swaps the draw/present color buffers, and then paces the frame to the target FPS. The render task starts Frame *N+1* in the other color buffer while the present task sends Frame *N*.
2. **Band-level DMA ping-pong (`chunk_rows > 0`):** The present task copies Frame *N* in horizontal strips of `chunk_rows` rows into **two internal-RAM staging buffers** (performing RGB565 byte-swapping in 32-bit words on the fly if `swap_bytes` is enabled). While DMA transfers Band *K* out of Buffer A, the present task fills Band *K+1* into Buffer B.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "actorBorder": "#cbd5e1", "labelBoxBorderColor": "#94a3b8", "noteBkgColor": "#eef4ff", "noteBorderColor": "#93c5fd", "fontSize": "13px"}}}%%
sequenceDiagram
    participant RT as Render Task
    participant P as Present Task
    participant CB as flush_cb (your code)
    participant LCD as Panel / DMA ISR

    RT->>RT: Draw Frame N into back buffer
    RT->>P: EndDrawing() → SwapScreenBuffer(): queue color buffer N
    RT->>RT: wait color_free, swSwapColorBuffers(), frame pacing
    par Render Frame N+1
        Note over RT: Draw into the other color buffer
    and Present Frame N
        alt chunk_rows > 0 (band staging)
            loop each band y = 0, chunk_rows, ...
                P->>P: copy band into free staging buffer (+ swap_bytes)
                P->>CB: flush_cb(staging, 0, y, w, rows)
                CB->>LCD: start DMA and return
                P->>P: wait previous transfer credit (flush_ready)
            end
            P-->>RT: all bands copied → give color_free
        else chunk_rows == 0 (full frame)
            P->>CB: flush_cb(color buffer N, 0, 0, w, h)
            CB->>LCD: start DMA and return
            P->>P: wait previous frame DMA → give color_free
        end
        LCD-->>P: esp_raylib_flush_ready() once per flush_cb()
    end
```

`InitWindow()` seeds one transfer credit, so the wait right after the first `flush_cb()` returns immediately. After that, each `flush_cb()` is followed by waiting for the completion of the transfer issued one call earlier: the component allows up to two transfers to be outstanding and expects `esp_raylib_flush_ready()` calls in the order the transfers were started. A driver that serializes transfers internally is still valid; it simply runs one transfer at a time. In the band path, the color buffer becomes reusable as soon as all bands have been **copied** into staging buffers; only the last band DMA remains in flight on a staging buffer. In the full-frame path, a color buffer is recycled only after the previous frame's DMA has actually completed.

## Choosing `chunk_rows`

| Panel interface | Recommended `chunk_rows` | How `pixels` is passed to `flush_cb` |
| --- | --- | --- |
| **SPI / I80** (e.g. ST7789, ILI9341) | `24`–`64` (divides panel height cleanly, e.g. `40` or `48` for 240 px) | Two internal DMA staging buffers (`2 × w × chunk_rows × bpp` bytes). Safe even when framebuffers are in PSRAM. |
| **RGB / MIPI-DSI** (full-frame direct scanout) | `0` (whole frame) | Passes the front color buffer directly with `(0, 0, w, h)` and zero staging copies. `swap_bytes` is ignored when `chunk_rows == 0`. |

> [!TIP]
> For a 320×240 RGB565 SPI display, `chunk_rows = 40` allocates `2 × 320 × 40 × 2 = 51.2 KiB` of internal DMA RAM (6 bands per frame). Tight on internal RAM? Drop `chunk_rows` to `20` (`25.6 KiB`, 12 bands per frame) — performance difference is usually negligible.

## Coordinate system and mirroring

OpenGL (and raylib's software rasteriser `rlsw`) stores framebuffer row `0` at the **bottom** of the image. Almost every embedded LCD scans row `0` at the **top**. Setting `mirror` to [ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t) instructs the rasteriser to write vertically mirrored directly during rendering, so band copies stay linear in memory with **zero** extra flip pass.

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
- You can bitwise-OR [ESP_RAYLIB_DISPLAY_MIRROR_X](api.md#enum-esp_raylib_display_transform_t) `|` [ESP_RAYLIB_DISPLAY_MIRROR_Y](api.md#enum-esp_raylib_display_transform_t) (safe in both C and C++).
- `mirror` affects **only** the screen framebuffer — off-screen `RenderTexture2D` (`BeginTextureMode()`) keeps standard raylib coordinates.

## The `flush_cb` & `flush_ready` contract

These are the details that matter most when wiring up your display driver:

- **Task context:** `flush_cb` runs on the component's internal present task (priority one above the task that called `InitWindow()`, fixed 4 KiB stack), not on your rendering task. Keep it light; do not call raylib APIs from it.
- **Never wait for the transfer you just started inside `flush_cb`:** Queue it and return so the next buffer can be prepared. Wait for completion asynchronously via [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready). (If your driver is purely synchronous, calling [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) at the end of `flush_cb` is also valid).
- **Match every `flush_cb` with exactly one [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready):**
  - For SPI / I80 (`chunk_rows > 0`): call it from `esp_lcd`'s `on_color_trans_done` ISR callback.
  - For full-frame panels (`chunk_rows == 0`): call it from the edge-triggered buffer-release event (not a free-running periodic VSYNC, which does not prove the previous buffer was swapped out).
  - A missing [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) will deadlock the present task on the next band/frame.
- **Buffer lifetime:**
  - `chunk_rows > 0`: `pixels` is valid until its matching [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready).
  - `chunk_rows == 0`: `pixels` is the front framebuffer itself (in PSRAM when `CONFIG_RAYLIB_USE_PSRAM` is enabled) and stays owned by the panel until a subsequent frame's release event.
- **IRAM safety:** [esp_raylib_flush_ready()](api.md#function-esp_raylib_flush_ready) is marked `IRAM_ATTR` and touches only internal-RAM state. If your LCD ISR runs while flash cache is disabled, mark your ISR wrapper `IRAM_ATTR` and allocate `user_data` in internal RAM.

## Rules the component does not check at runtime

- **`InitWindow(w, h)` must match the panel resolution:** [esp_raylib_display_config_t](api.md#struct-esp_raylib_display_config_t) intentionally holds no width/height; every band covers `(0, y, w, y + h)` in panel coordinates.
- **Single rendering task:** Every raylib call (`InitWindow()` through `CloseWindow()`) must come from the same FreeRTOS task.
- **Single display:** Only one display registration is currently supported; a second [esp_raylib_add_display()](api.md#function-esp_raylib_add_display) returns `NULL` until the previous one is removed with [esp_raylib_del_display()](api.md#function-esp_raylib_del_display).
- **Lifetime:** Registration persists across `CloseWindow()` / `InitWindow()` cycles until [esp_raylib_del_display()](api.md#function-esp_raylib_del_display) is called (which is only allowed while no window is open). `user_data` must remain valid until the display is deleted.
