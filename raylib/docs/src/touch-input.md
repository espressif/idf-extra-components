# Touch Input

Touch integration in `esp_raylib.h` centers on [esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input), [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) and the [esp_raylib_touch_input_poll_cb_t](api.md#typedef-esp_raylib_touch_input_poll_cb_t) callback. Your application keeps full ownership of the touch driver (`esp_lcd_touch` or any custom controller); the component simply asks your callback for the current touch points once per frame.

For basic registration and a minimal runnable example, see [Getting Started](getting-started.md#step-3-register-touch-input-optional). This page covers the per-frame polling lifecycle, sampling strategies, coordinate calibration, and multi-touch/mouse bridging.

## Architecture and per-frame lifecycle

Every frame, `EndDrawing()` calls raylib's `PollInputEvents()` on the rendering task. The port snapshots the previous frame's state, invokes the registered device's `poll_cb`, applies coordinate transforms and clamping, and updates raylib's touch, mouse, and (optionally) gesture state.

Registration is process-lifetime: call [esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input) before `InitWindow()` (or from the rendering task between frames). `CloseWindow()` / `InitWindow()` cycles leave the input registered; `InitPlatform()` resets the per-window touch history (previous track IDs, primary finger and gesture state) so a new window starts clean. [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) unregisters and frees it, and the next `PollInputEvents()` releases the touch points and left mouse button.

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
sequenceDiagram
    participant APP as Your Scene Loop
    participant RL as raylib (EndDrawing / PollInputEvents)
    participant IN as touch input glue
    participant CB as poll_cb (your code)

    APP->>APP: Read GetTouch* / GetMouse* / GetGesture* from previous poll
    APP->>RL: BeginDrawing() ... EndDrawing()
    RL->>RL: SwapScreenBuffer() + frame pacing (display path)
    RL->>RL: PollInputEvents(): snapshot previous input, UpdateGestures() if enabled
    RL->>IN: poll registered touch input, if any
    IN->>CB: poll_cb(input, frame, user_data)
    CB-->>IN: fill frame (zeroed by component, count 0 = no fingers)
    IN->>IN: cap count at ESP_RAYLIB_MAX_TOUCH_POINTS, then SWAP_XY → scale → clamp → mirror
    IN-->>RL: transformed frame
    RL->>RL: stabilize surviving finger slots and write CORE.Input.Touch
    RL->>RL: diff track IDs into DOWN / UP / MOVE edges (if SUPPORT_GESTURES_SYSTEM)
    RL->>RL: primary-finger mouse bridge (GetMousePosition / left button)
    RL-->>APP: next frame reads fresh input
```

Polling happens synchronously at one well-defined point per frame on the render task, so `IsMouseButtonPressed()` / `IsMouseButtonReleased()` / `GetMouseDelta()` behave identically to desktop raylib. When no input is registered, `poll_cb` and coordinate transformation are skipped; `PollInputEvents()` still performs its normal per-frame update and writes an empty input state (`GetTouchPointCount() == 0`, left mouse button up). This only matters after a device that was down is unregistered; if no input was ever registered the state was already empty, so no release event is observed.

## The `poll_cb` contract

The component zero-initializes `frame` before calling `poll_cb`, and expects your callback to fill it quickly without blocking:

- Set `frame->count` (`0` to [ESP_RAYLIB_MAX_TOUCH_POINTS](api.md#define-esp_raylib_max_touch_points)) and populate `frame->points[0..count-1]`. A `count` of `0` signals a real release.
- Reading errors are yours to represent: the component keeps no cached copy and uses exactly the frame you filled. If a transient bus glitch must not split an active drag into a false release, keep and republish the last valid sample (as `examples/raylib-touch-pond` does with its snapshot); otherwise report `count = 0`.

## Where the points come from

`poll_cb` only answers what is touching at this frame. How the application found that out is its own choice: a read inside the callback, a dedicated task, or a job on a task that already exists. The component never sees that task. `examples/raylib-touch-pond` is one interrupt-driven arrangement for the ESP-BOX. Take the idea that fits the rest of the firmware.

| | Read the bus inside `poll_cb` | Refresh a snapshot when INT fires |
| --- | --- | --- |
| When it fits | The INT pin is not wired, or one short transaction per frame is cheap enough. | The transaction is long enough to steal time from drawing, the bus should stay idle until a touch, or the INT line is also a wakeup source. |
| What you gain | No second task and no snapshot to publish. The points are this frame's own read. | The rendering task only copies memory. The bus transfer runs on whatever task you give the work to. |
| What it costs | The transfer sits on the frame path, and the bus is touched even while the screen is idle. A tap that goes down and back up between two frames is missed. | You publish the points yourself, with a lock, a queue, or whatever the rest of the app already uses. Some controllers clear their points after a read and interrupt only on the next change, so the snapshot has to hold that report. A controller that holds INT active until that read is different: if the edge already happened before the ISR was enabled, the line stays active and later touches produce no new edge until one read lets it idle. |

Raylib still polls once per frame either way (during `EndDrawing()`), so the scene sees the sampled state on the following frame. Because `poll_cb` reports one state snapshot per frame — not an event queue — a single brief tap whose press and release both happen between two frames is missed unless an interrupt-driven task latches that press until the next `poll_cb` runs (after which the following frame sees the release). `examples/raylib-touch-pond` uses a one-frame latch for this; multiple separate taps inside a single frame interval cannot be represented in one snapshot.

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
- **No device registered:** `poll_cb` is skipped and the frame's input state is written empty (no touch points, left button up). After [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input), the first `PollInputEvents()` therefore releases any touch or held left button instead of leaving it stuck down.

## Coordinate alignment & transforms

Touch controllers frequently have a different native resolution or orientation from the LCD panel (for example, a portrait 240×320 touch IC mounted over a rotated 320×240 landscape LCD, or a resistive ADC returning `0..4095`). The component normalizes every raw point in this pipeline:

```mermaid
%%{init: {"theme": "base", "themeVariables": {"lineColor": "#7b8794", "fontSize": "13px"}}}%%
flowchart LR
    RAW["Raw (x, y)<br/>from poll_cb"] --> SWAP["Step 1: SWAP_XY<br/>(swaps x↔y and<br/>native_w↔native_h)"]
    SWAP --> SCALE["Step 2: Scale to screen<br/>(if native_w/h > 0)"]
    SCALE --> CLAMP["Step 3: Clamp to<br/>[0..w-1, 0..h-1]"]
    CLAMP --> MIRROR["Step 4: MIRROR_X /<br/>MIRROR_Y"]

    classDef pipe fill:#e6f4ea,stroke:#34a853,color:#1a1a1a;
    class RAW,SWAP,SCALE,CLAMP,MIRROR pipe;
```

- `native_width` / `native_height`: Number of discrete samples on that axis **before** `SWAP_XY` (maximum sample + 1). Sample 0 maps to pixel 0 and sample `span - 1` maps to the last pixel. Leave `0` if the controller already outputs screen pixels. A 12-bit pad reporting `0..4095` uses `4096`. A controller reporting X in `0..239` and Y in `0..319`, on a 320×240 panel with the axes swapped, uses `native_width = 240`, `native_height = 320` and [ESP_RAYLIB_INPUT_SWAP_XY](api.md#enum-esp_raylib_input_transform_t). `SWAP_XY` alone does not rescale a non-square panel.
- [ESP_RAYLIB_INPUT_SWAP_XY](api.md#enum-esp_raylib_input_transform_t): Exchange X and Y (and swap `native_width` with `native_height` before scaling).
- [ESP_RAYLIB_INPUT_MIRROR_X](api.md#enum-esp_raylib_input_transform_t): `x = screen_width - 1 - x`
- [ESP_RAYLIB_INPUT_MIRROR_Y](api.md#enum-esp_raylib_input_transform_t): `y = screen_height - 1 - y`

`esp_lcd_touch`'s software mirror is `x_max - x`, so `x_max` / `y_max` there are the maximum sample (resolution − 1), not the pixel count. Do that mirror in the driver **or** here, not both.

> [!TIP]
> Tap the top-left corner and draw a circle at `GetTouchPosition(0)`: dot at top-right → add [ESP_RAYLIB_INPUT_MIRROR_X](api.md#enum-esp_raylib_input_transform_t); dot at bottom-left → add [ESP_RAYLIB_INPUT_MIRROR_Y](api.md#enum-esp_raylib_input_transform_t); moving right moves the dot vertically → add [ESP_RAYLIB_INPUT_SWAP_XY](api.md#enum-esp_raylib_input_transform_t) first. Do not apply the same swap/mirror in **both** `esp_lcd_touch_config_t` and [esp_raylib_touch_input_config_t](api.md#struct-esp_raylib_touch_input_config_t), or they cancel out.

## Single device and touch point IDs

Only one touch input device is currently supported. A second [esp_raylib_add_touch_input()](api.md#function-esp_raylib_add_touch_input) call returns `NULL`, matching the single-display rule.

Set `frame->points[i].id` from your driver's track ID (any `int` value). IDs are passed through unchanged to `GetTouchPointId()`, so currently active points must have stable, distinct IDs; this lets the primary-finger handoff and gesture edge synthesis match fingers across frames. Points beyond [ESP_RAYLIB_MAX_TOUCH_POINTS](api.md#define-esp_raylib_max_touch_points) are dropped.

## Unregistering

Call [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) to unregister and free the input handle during teardown. Unknown handles are ignored with an error log.

## Rules the component does not check at runtime

- Register and remove the device before `InitWindow()` / after `CloseWindow()`, or from the rendering task between frames. Never from `poll_cb`, and never concurrently with `PollInputEvents()`.
- Keep `poll_cb` short and non-blocking — it runs on the frame's critical path. Set `count = 0` when no finger is down; republish your previous sample on a failed read if a release is not wanted.
- `user_data` must outlive the registration until [esp_raylib_del_touch_input()](api.md#function-esp_raylib_del_touch_input) is called.

See `examples/raylib-touch-pond` for a complete working example on ESP-BOX (ST7789 + TT21100).
