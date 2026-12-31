# Yoga: Cross-Platform Flexbox Layout Engine

[![Component Registry](https://components.espressif.com/components/espressif/yogalayout/badge.svg)](https://components.espressif.com/components/espressif/yogalayout)

[Yoga](https://github.com/react/yoga) is the cross-platform **Flexbox layout engine** behind React Native. This component packages it for ESP-IDF as a static library, so a C or C++ application can describe a UI as a tree of flex containers and items, and let Yoga compute every node's final position and size.

## What it does

You describe how the nodes relate to each other — as a tree of flex containers and items — give each node a style (size, margin, padding, alignment, `flexGrow`, `flexShrink`, …), and Yoga returns the rectangle of every node. The layout math is completely separate from drawing, so the layout engine never touches a pixel and works with any renderer.

- **Full Flexbox** — direction, wrapping, percentages, absolute positioning, baselines, `gap`, pixel-grid rounding.
- **The upstream C API** — `#include "yoga/Yoga.h"`; create a tree, set styles, run layout, read the computed rectangles.
- **Text measurement hook** — a node without a fixed size asks your measure callback, so text is sized by the font you actually draw with.
- **Incremental layout** — only the subtree marked dirty is recalculated; the rest comes from Yoga's cache.

## When to use it

It fits any device UI where hard-coded pixel coordinates stop scaling:

- **Declarative HMI** — a view described once (XML, JSON, a table) is turned into a Yoga tree and laid out automatically, and the renderer (LVGL, a direct LCD driver) only draws the resulting rectangles.
- **Responsive panels** — the same view reflows when the screen, font size or a data value changes, instead of needing a new set of coordinates per resolution.
- **UI that must stay portable** — the layout lives in Yoga, so swapping the renderer or the display does not change the layout code.

## Add it to your project

```bash
idf.py add-dependency "espressif/yogalayout^3.2.1"
```

or in `idf_component.yml`:

```yaml
dependencies:
  espressif/yogalayout: "^3.2.1"
```

Then `#include "yoga/Yoga.h"` and write the layout with the Yoga C API — create nodes, set their styles, call `YGNodeCalculateLayout()` and read the rectangles back.

## What this port adds on top of upstream Yoga

- **Aligned with ESP-IDF build settings:**
  - C++ exceptions follow `CONFIG_COMPILER_CXX_EXCEPTIONS`.
  - Position-independent code is disabled on chip targets and kept on for the `linux` host target.
  - Frame pointers follow `CONFIG_ESP_SYSTEM_USE_FRAME_POINTER`.
  - `-fno-rtti` is unconditionally enabled for Yoga (even if `CONFIG_COMPILER_CXX_RTTI=y`).
- **Optional ESP-IDF log adapter:** Upstream logs to `stdout`/`stderr`, bypassing ESP-IDF tag and level filtering. `esp_yogalayout.h` provides `esp_yogalayout_logger` for `YGConfigSetLogger()`, forwarding diagnostics via `esp_log_writev()` under the tag `yoga`:

```c
#include "esp_yogalayout.h"

YGConfigRef config = YGConfigNew();
YGConfigSetLogger(config, esp_yogalayout_logger);   /* route logs to ESP-IDF */
YGNodeRef root = YGNodeNewWithConfig(config);
/* … */
YGNodeFreeRecursive(root);
YGConfigFree(config);                               /* free after the nodes */
```

Runtime filtering via `esp_log_level_set("yoga", ESP_LOG_DEBUG)` only takes effect up to `CONFIG_LOG_MAXIMUM_LEVEL` (default: `ESP_LOG_INFO`).

Two upstream config knobs are especially useful on embedded displays:

```c
/* Pixels per layout point, for a scaled or rotated framebuffer. Default 1.0
 * (one point per pixel, as on small SPI panels); 0.0f disables rounding. */
YGConfigSetPointScaleFactor(config, 2.0f);

/* CSS defaults instead of Yoga's: most visibly flexShrink becomes 1. */
YGConfigSetUseWebDefaults(config, true);
```

## Error handling and C++ exceptions

Yoga does not return error codes. Invalid arguments (for example, a negative `pointScaleFactor` or inserting a node that already has a parent) throw `std::logic_error` when `CONFIG_COMPILER_CXX_EXCEPTIONS=y`, and call `std::terminate()` otherwise. Allocation failures behave the same way (`std::bad_alloc` or `std::terminate()`).

- **Validate untrusted input before calling Yoga** (such as layout descriptions loaded from JSON or XML). That lets you keep `CONFIG_COMPILER_CXX_EXCEPTIONS=n` (the default) for a smaller image.
- **Enable `CONFIG_COMPILER_CXX_EXCEPTIONS=y`** only if your application needs to catch invalid arguments or out-of-memory errors at runtime.

## Best practices for ESP chips

- **Budget ~520 bytes of RAM per node.** On 32-bit ESP targets, each `YGNode` takes about 520 bytes (before heap metadata and child lists), and each `YGConfig` takes about 32 bytes. Keep node counts modest on RAM-constrained chips (100 nodes already exceed 50 KB), and reuse trees instead of recreating them every frame.
- **Prefer integer styles in `[-2047, 2047]`.** Yoga stores small integers inline inside the node. Storing more than 4 fractional values (such as `1.5f`) or integers outside `[-2047, 2047]` on a single node triggers an extra heap allocation for that node. Using integer sizes, margins, and padding keeps memory usage predictable and reduces heap fragmentation.
- **Only run layout when needed, and leave heap headroom.** Yoga allocates with global `new`/`delete` (no custom allocator hook); adding children and running `YGNodeCalculateLayout()` both perform temporary/dynamic heap allocations. Run layout only when state or constraints change so Yoga's cache handles unchanged subtrees.
- **Size the FreeRTOS task stack for tree depth.** Layout calculation, pixel-grid rounding, dirty propagation, and `YGNodeFreeRecursive()` all recurse without a built-in depth limit. Keep UI trees shallow on small stacks and check headroom with `uxTaskGetStackHighWaterMark()`.
- **Install `esp_yogalayout_logger` if you want to avoid `stderr` side effects.** With the default logger, Error/Fatal messages go to `stderr`, bypassing ESP-IDF log filtering and lazily allocating the `stderr` stream lock on the first error (under picolibc).

## Learning the Yoga API

This README does not duplicate the API documentation. Yoga's concepts and C API are documented upstream:

- **Yoga programming guide**: <https://yogalayout.com/>
- **Flexbox fundamentals**: <https://developer.mozilla.org/en-US/docs/Web/CSS/CSS_flexible_box_layout/Basic_concepts_of_flexbox>

## License

ESP-IDF packaging and the porting layer (`CMakeLists.txt`, `port/`, `include/`) are Apache-2.0. Upstream Yoga (`yoga/`) stays MIT — see [LICENSE](LICENSE).
