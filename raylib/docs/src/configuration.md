# Configuration Options

Run `idf.py menuconfig` and open **Component config → Raylib**.

## Framebuffer and memory

| Option | Default | Effect |
| --- | --- | --- |
| `CONFIG_RAYLIB_FRAMEBUFFER_FORMAT` | `RGB565` | Pixel format of the framebuffer and of the pixels your callback receives. 16 bpp is what panels take natively; RGBA8888 is raylib's own format and needs no conversion. |
| `CONFIG_RAYLIB_USE_PSRAM` | on when PSRAM is available | Place large buffers (framebuffer, textures) in PSRAM instead of internal RAM; smaller ones stay internal. |

### Pixel formats

| Format | Bytes per pixel | Layout |
| --- | --- | --- |
| `RGB565` | 2 | R in bits 15:11, G in 10:5, B in 4:0 |
| `RGB888` | 3 | R, then G, then B |
| `RGBA8888` | 4 | R, then G, then B, then A |
| `RGB332` | 1 | R in bits 7:5, G in 4:2, B in 1:0 |

The pixel format must agree with what your panel expects. If colors look striped or shifted, check this option and the [swap_bytes](api.md#struct-esp_raylib_display_config_t) flag first.

## Renderer acceleration

| Option | Default | Effect |
| --- | --- | --- |
| `CONFIG_RAYLIB_USE_ESP_DSP` | on | Route the software renderer's 4x4 matrix multiply and per-vertex transform through [esp-dsp](https://components.espressif.com/components/espressif/esp-dsp)'s hand-vectorized kernels instead of rlsw's scalar code. |

Each target gets its own kernel: LX7 SIMD on ESP32-S3, a dedicated LX6 assembly routine on ESP32, the RISC-V vector extension on ESP32-P4. Chips without an optimized kernel fall back to plain C inside esp-dsp: correct, but no faster than the scalar code, so disabling it there saves the dependency.

## Gestures

| Option | Default | Effect |
| --- | --- | --- |
| `CONFIG_RAYLIB_ENABLE_GESTURES` | off | Compile raylib's gesture recognizer (`rgestures.h`) for tap, double-tap, hold, drag, swipe and pinch detection from touch input. See [Gestures](gestures.md). |

## Resource loaders

Loaders are independently combinable and all off by default — with all off, assets come from memory, for example data embedded in the binary.

| Option | Effect |
| --- | --- |
| `CONFIG_RAYLIB_FILEFORMAT_QOI` | QOI image — raylib's own format and the cheapest. |
| `CONFIG_RAYLIB_FILEFORMAT_PNG` | PNG image — raylib carries its own decoder, so this does not need zlib. Worth a couple of kilobytes of flash. |
| `CONFIG_RAYLIB_FILEFORMAT_BMP` | BMP image — uncompressed pixels: tiny decoder, larger files. |
| `CONFIG_RAYLIB_FILEFORMAT_TGA` | TGA image — uncompressed via stb_image; a format art tools export without options to get wrong. |
| `CONFIG_RAYLIB_FILEFORMAT_JPG` | JPG image — via stb_image, worth a few kilobytes: the format for photographic assets. |
| `CONFIG_RAYLIB_FILEFORMAT_GIF` | GIF image — palette-based, at most 8 bpp, and the only loader here that also reads animations (`LoadImageAnim`). |
| `CONFIG_RAYLIB_FILEFORMAT_TTF` | TTF font — `LoadFontEx()`, rasterised into a texture atlas at load time through stb_truetype. |
| `CONFIG_RAYLIB_FILEFORMAT_FNT` | BMFont (`.fnt`) — `LoadFont()`, glyphs pre-rasterised in an atlas image. Needs an image loader (usually PNG) enabled alongside. |
