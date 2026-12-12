# Gestures

raylib's gesture engine recognizes higher-level touch interactions — tap, double-tap, hold, drag, swipe, and pinch — from the touch points your `poll_cb` already supplies.

It is **off by default** to save flash when unused. Enable `CONFIG_RAYLIB_ENABLE_GESTURES` under **Component config → Raylib** in `menuconfig` to compile it in — no extra `esp_raylib` API calls are needed.

## Enabling and handling gestures

At runtime, use raylib's standard upstream gesture API:

```c
#include "raylib.h"

InitWindow(320, 240, NULL);

/* Optionally restrict detection to the gestures your UI uses (default: all). */
SetGesturesEnabled(GESTURE_TAP | GESTURE_DOUBLETAP |
                   GESTURE_SWIPE_LEFT | GESTURE_SWIPE_RIGHT |
                   GESTURE_PINCH_IN | GESTURE_PINCH_OUT);

while (!WindowShouldClose()) {
    switch (GetGestureDetected()) {
        case GESTURE_TAP:
            /* single quick tap */
            break;
        case GESTURE_DOUBLETAP:
            /* two taps in quick succession */
            break;
        case GESTURE_SWIPE_LEFT:
            /* next page / theme */
            break;
        case GESTURE_SWIPE_RIGHT:
            /* previous page / theme */
            break;
        default:
            break;
    }

    if (IsGestureDetected(GESTURE_HOLD)) {
        float held_sec = GetGestureHoldDuration();
        (void)held_sec;
    }

    if (IsGestureDetected(GESTURE_PINCH_IN) || IsGestureDetected(GESTURE_PINCH_OUT)) {
        Vector2 pinch = GetGesturePinchVector();
        (void)pinch;
    }

    BeginDrawing();
    /* ... */
    EndDrawing();
}
```

## Gesture reference

| Gesture constant | Trigger | Companion query API |
| --- | --- | --- |
| `GESTURE_TAP` | Finger down. raylib reports this on contact, then promotes it to HOLD | `GetTouchPosition(0)` |
| `GESTURE_DOUBLETAP` | Two quick taps in the same area | `GetTouchPosition(0)` |
| `GESTURE_HOLD` | Finger held stationary past hold threshold | `GetGestureHoldDuration()` |
| `GESTURE_DRAG` | Single finger dragged across screen | `GetGestureDragVector()`, `GetGestureDragAngle()` |
| `GESTURE_SWIPE_LEFT/RIGHT/UP/DOWN` | Fast directional flick | `GetGestureDragVector()` |
| `GESTURE_PINCH_IN` / `GESTURE_PINCH_OUT` | Two fingers moving closer / farther apart | `GetGesturePinchVector()`, `GetGesturePinchAngle()` |

Because touch state is sampled once per frame, a tap whose press and release both fall inside a single frame interval is not seen unless the application remembers that press until the next sample. See [Where the points come from](touch-input.md#where-the-points-come-from).

Lifting one finger of a pinch ends that gesture and starts a new one-finger gesture on the finger that remains. `GESTURE_PINCH_IN` / `GESTURE_PINCH_OUT` stay set until the fingers lift, including while they are still, so a zoom or scale should follow `GetGesturePinchVector()` rather than stepping for every frame the flag is up.

See `examples/raylib-touch-pond` for a live demo of tap, swipe and pinch.
