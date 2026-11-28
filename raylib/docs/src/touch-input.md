# Touch Input

Touch integration in `esp_raylib.h` centers on [esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input), [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) and the [esp_raylib_touch_input_poll_cb_t](api.md#typedef-esp_raylib_touch_input_poll_cb_t) callback. Your application keeps full ownership of the touch driver (`esp_lcd_touch` over I2C or SPI); the component simply asks your callback for the current touch points once per frame.

## Architecture and per-frame lifecycle

Every frame, `EndDrawing()` calls raylib's `PollInputEvents()` on the rendering task. The port snapshots the previous frame's state, invokes your `poll_cb` for every registered device in registration order, applies coordinate transforms and clamping, and updates raylib's touch, mouse, and (optionally) gesture state.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
sequenceDiagram
    participant APP as Your Scene Loop
    participant RL as raylib (EndDrawing / PollInputEvents)
    participant IN as touch input glue
    participant CB as poll_cb (your code)

    APP->>APP: Read GetTouch* / GetMouse* / GetGesture*
    APP->>RL: BeginDrawing() ... EndDrawing()
    RL->>RL: SwapScreenBuffer() + frame pacing
    RL->>IN: PollInputEvents() — snapshot prev state
    IN->>CB: poll_cb(&frame, user_data)
    CB-->>IN: true + points, or false to repeat the last sample
    IN->>IN: swap XY → scale → mirror → clamp → merge
    IN->>RL: update CORE.Input.Touch, Mouse & Gestures
    RL-->>APP: next frame begins with fresh input!
```

Polling happens synchronously at one well-defined point per frame on the render task, so `IsMouseButtonPressed()` / `IsMouseButtonReleased()` / `GetMouseDelta()` behave identically to desktop raylib.

## Registering a touch device

Register your input device **before** `InitWindow()`, alongside `esp_raylib_add_display()`:

```c
#include "raylib.h"
#include "esp_raylib.h"

/* Called once per frame on the raylib rendering task. Must be short and non-blocking.
 * Return false on a bus error so the previous sample is kept. Return true with
 * count 0 when the fingers have actually lifted. */
static bool touch_poll(esp_raylib_touch_frame_t *frame, void *user_data)
{
    my_ctx_t *ctx = (my_ctx_t *)user_data;
    if (esp_lcd_touch_read_data(ctx->touch) != ESP_OK) {
        return false;
    }

    esp_lcd_touch_point_data_t points[ESP_RAYLIB_MAX_TOUCH_POINTS];
    uint8_t count = 0;
    if (esp_lcd_touch_get_data(ctx->touch, points, &count,
                               ESP_RAYLIB_MAX_TOUCH_POINTS) != ESP_OK) {
        return false;
    }

    frame->count = count;
    for (uint8_t i = 0; i < count; i++) {
        frame->points[i].x  = points[i].x;
        frame->points[i].y  = points[i].y;
        frame->points[i].id = points[i].track_id; /* exposed via GetTouchPointId() */
    }
    return true;
}

...
const esp_raylib_touch_input_config_t input_cfg = {
    .native_width  = 0,        /* 0 = controller already reports screen pixels */
    .native_height = 0,
    .transform     = 0,        /* OR ESP_RAYLIB_INPUT_* flags if needed */
    .poll_cb       = touch_poll,
    .user_data     = ctx,
};
esp_raylib_touch_input_handle_t input = esp_raylib_add_touch_input(&input_cfg);
if (input == NULL) {
    /* invalid config or out of memory */
}
```

The component zero-initializes `frame` before calling `poll_cb`. Return `true` with `count == 0` when no finger is down. Return `false` only when the read failed: that repeats the previous sample instead of synthesizing a release and a new press on the next good frame.

## Where the points come from

`poll_cb` only answers what is touching at this frame. How the application found that out is its own choice: a read inside the callback, a dedicated task, or a job on a task that already exists. The component never sees that task. `examples/raylib-touch-pond` is one interrupt-driven arrangement for the ESP-BOX. Take the idea that fits the rest of the firmware.

| | Read the bus inside `poll_cb` | Refresh a snapshot when INT fires |
| --- | --- | --- |
| When it fits | The INT pin is not wired, or one short transaction per frame is cheap enough. | The transaction is long enough to steal time from drawing, the bus should stay idle until a touch, or the INT line is also a wakeup source. |
| What you gain | No second task and no snapshot to publish. The points are this frame's own read. | The rendering task only copies memory. The bus transfer runs on whatever task you give the work to. |
| What it costs | The transfer sits on the frame path, and the bus is touched even while the screen is idle. A tap that goes down and back up between two frames is missed. | You publish the points yourself, with a lock, a queue, or whatever the rest of the app already uses. Some controllers clear their points after a read and interrupt only on the next change, so the snapshot has to hold that report. A controller that holds INT active until that read is different: if the edge already happened before the ISR was enabled, the line stays active and later touches produce no new edge until one read lets it idle. | |

Raylib still asks once per frame either way, so the scene sees the sample on the following frame. When a tap shorter than that gap matters, remember the press until the next `poll_cb`. The pond example keeps such a press for one frame.

## Reading touch and mouse state in your scene

All points are available through raylib's multi-touch API. The primary finger is **also** mirrored to raylib's left mouse button (`MOUSE_BUTTON_LEFT`), so single-touch apps and existing desktop raylib examples work without modification. A second finger does not assert `MOUSE_BUTTON_RIGHT`; read it with `GetTouchPosition()`.

```c
/* Single-touch via mouse API */
Vector2 pos = GetMousePosition();
if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
    /* finger just touched down */
}
if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
    Vector2 delta = GetMouseDelta();
}

/* Multi-touch via touch API */
int n = GetTouchPointCount();
for (int i = 0; i < n; i++) {
    DrawCircleV(GetTouchPosition(i), 8, RED);
}
```

- **Primary finger tracking:** The mouse bridge follows the first finger by its `id` (`track_id`). Lifting the primary finger while a second finger remains down hands off cleanly without a `GetMouseDelta()` jump. Fingers that stay down keep their `GetTouchPosition()` slot; a new finger is appended.
- **Last position retained on release:** When all fingers lift, `GetMousePosition()` keeps the final touch coordinates, so `IsMouseButtonReleased(MOUSE_BUTTON_LEFT)` still knows where the tap ended.
- **No device registered:** polling is skipped and the next frame releases the left button and the touch points, so `esp_raylib_del_touch_input()` cannot leave a button stuck down.

## Coordinate alignment & transforms

Touch controllers frequently have a different native resolution or orientation from the LCD panel (for example, a portrait 240×320 touch IC mounted over a rotated 320×240 landscape LCD, or a resistive ADC returning `0..4095`). The component normalizes every raw point in this pipeline:

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
flowchart LR
    RAW["Raw (x, y)<br/>from poll_cb"] --> SWAP["Step 1: SWAP_XY<br/>(swaps x↔y and<br/>native_w↔native_h)"]
    SWAP --> SCALE["Step 2: Scale to screen<br/>(if native_w/h > 0)"]
    SCALE --> MIRROR["Step 3: MIRROR_X /<br/>MIRROR_Y"]
    MIRROR --> CLAMP["Step 4: Clamp to<br/>[0..w-1, 0..h-1]"]

    classDef pipe fill:#e6f4ea,stroke:#34a853,color:#1a1a1a;
    class RAW,SWAP,SCALE,MIRROR,CLAMP pipe;
```

- `native_width` / `native_height`: Number of discrete samples on that axis **before** `SWAP_XY` (maximum sample + 1). Sample 0 maps to pixel 0 and sample `span - 1` maps to the last pixel. Leave `0` if the controller already outputs screen pixels. A 12-bit pad reporting `0..4095` uses `4096`. A controller reporting X in `0..239` and Y in `0..319`, on a 320×240 panel with the axes swapped, uses `native_width = 240`, `native_height = 320` and `ESP_RAYLIB_INPUT_SWAP_XY`. `SWAP_XY` alone does not rescale a non-square panel.
- `ESP_RAYLIB_INPUT_SWAP_XY`: Exchange X and Y (and swap `native_width` with `native_height` before scaling).
- `ESP_RAYLIB_INPUT_MIRROR_X`: `x = screen_width - 1 - x`
- `ESP_RAYLIB_INPUT_MIRROR_Y`: `y = screen_height - 1 - y`

`esp_lcd_touch`'s software mirror is `x_max - x`, so `x_max` / `y_max` there are the maximum sample (resolution − 1), not the pixel count. Do that mirror in the driver **or** here, not both.

> [!TIP]
> Tap the top-left corner and draw a circle at `GetTouchPosition(0)`: dot at top-right → add `ESP_RAYLIB_INPUT_MIRROR_X`; dot at bottom-left → add `ESP_RAYLIB_INPUT_MIRROR_Y`; moving right moves the dot vertically → add `ESP_RAYLIB_INPUT_SWAP_XY` first. Do not apply the same swap/mirror in **both** `esp_lcd_touch_config_t` and `esp_raylib_touch_input_config_t`, or they cancel out.

## Multiple devices

[esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input) may be called more than once (for example, two touch controllers). Devices are polled in **registration order (FIFO)** and their points are merged into one frame up to `ESP_RAYLIB_MAX_TOUCH_POINTS` (5). Points beyond the cap are dropped.

Each controller's `track_id` is namespaced by the component before it becomes `GetTouchPointId()`, so two devices that both report `track_id == 0` still produce distinct, stable IDs. Set `frame->points[i].id` from the raw `track_id`. Within one device those ids must be stable and unique in `0..255`; the low 8 bits are what the component keeps, and duplicate ids make slot order and the primary-finger handoff follow the array index instead.

## Unregistering

Call [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) to unregister and free an input handle during teardown.

## Rules the component does not check at runtime

- Register and remove devices before `InitWindow()` / after `CloseWindow()`, or from the rendering task between frames. Never from `poll_cb`, and never concurrently with `PollInputEvents()`.
- Keep `poll_cb` short and non-blocking — it runs on the frame's critical path. Return `false` on a failed read; return `true` with `count == 0` for a real release.
- `user_data` must outlive the registration until `esp_raylib_del_touch_input()` is called.

See `examples/raylib-touch-pond` for a complete working example on ESP-BOX (ST7789 + TT21100).
