/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * SDL3 preview window and PNG export of the esp_lcd_sim panel driver.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "esp_check.h"
#include "esp_log.h"
#include "SDL3/SDL.h"
#include "esp_lcd_sim_sdl_backend.h"

static const char *TAG = "lcd_sim.sdl";

#define SIM_DEFAULT_WINDOW_TITLE "esp_lcd_sim"
#define SIM_PNG_TEMP_PATH_EXTRA  48

#define SIM_BOARD_BG             0x0e1116u
#define SIM_BOARD_PCB            0x123b2au
#define SIM_BOARD_PCB_EDGE       0x0a2619u
#define SIM_BOARD_BEZEL          0x1b1f24u
#define SIM_BOARD_BEZEL_HI       0x2c3138u
#define SIM_BOARD_SCREEN         0x05070au
#define SIM_BOARD_SILK           0xc9d4cfu
#define SIM_BOARD_GOLD           0xd9b25au
#define SIM_BOARD_METAL          0x8a929cu
#define SIM_BOARD_DARK           0x1a1d22u
#define SIM_BOARD_LED            0x54e08au

#define SIM_BOARD_MARGIN_X       32
#define SIM_BOARD_MARGIN_TOP     56
#define SIM_BOARD_MARGIN_BOTTOM  56
#define SIM_BOARD_CORNER_RADIUS  14
#define SIM_BOARD_SHADOW_OFFSET  5
#define SIM_BOARD_NAME           "LCD Simulator"
#define SIM_BOARD_MARK           "Espressif Systems"

struct esp_lcd_sim_sdl {
    SDL_Window *window;
    SDL_WindowID window_id;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    SDL_Texture *board_texture;     /* NULL without board frame */
    SDL_FRect screen_rect;          /* LCD area in logical (unscaled window) coordinates */
    int width;
    int height;
    size_t bytes_per_pixel;
    bool dirty;                     /* something changed since the last present */
    bool closed;                    /* the user closed the window */
    bool on_glass;                  /* pointer is over the LCD area */
    esp_lcd_sim_input_t pointer;
};

/* Wake-up event; its type is registered once and kept for the process lifetime. */
static Uint32 s_wake_event_type = 0;

/* Prefer a real desktop driver, but make CI work without one unless the user selected a driver. */
static bool sim_sdl_init_video(void)
{
    if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        return true;
    }

    const char *requested = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    if (requested && *requested) {
        return false;
    }

    char original_error[256];
    snprintf(original_error, sizeof(original_error), "%s", SDL_GetError());
    if (!SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "dummy", SDL_HINT_OVERRIDE)) {
        return false;
    }
    bool initialized = SDL_InitSubSystem(SDL_INIT_VIDEO);
    SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);
    if (initialized) {
        ESP_LOGW(TAG, "no display available (%s), using SDL dummy driver", original_error);
    }
    return initialized;
}

esp_err_t esp_lcd_sim_sdl_pixel_format(esp_color_fourcc_t fourcc, uint32_t *ret_format, size_t *ret_bytes,
                                       bool *ret_byteswap)
{
    bool byteswap = false;
    switch (fourcc) {
    case ESP_COLOR_FOURCC_RGB16_BE:
        byteswap = SDL_BYTEORDER == SDL_LIL_ENDIAN;
        *ret_format = SDL_PIXELFORMAT_RGB565;
        *ret_bytes = 2;
        break;
    case ESP_COLOR_FOURCC_RGB16:
        byteswap = SDL_BYTEORDER == SDL_BIG_ENDIAN;
        *ret_format = SDL_PIXELFORMAT_RGB565;
        *ret_bytes = 2;
        break;
    case ESP_COLOR_FOURCC_RGB24:
        *ret_format = SDL_PIXELFORMAT_RGB24;
        *ret_bytes = 3;
        break;
    case ESP_COLOR_FOURCC_BGR24:
        *ret_format = SDL_PIXELFORMAT_BGR24;
        *ret_bytes = 3;
        break;
    case ESP_COLOR_FOURCC_BGRA32:
        /* An LCD has no alpha channel and BGRA32 is commonly used as XRGB8888:
         * ignore the alpha byte, in the preview as well as in PNG exports. */
        *ret_format = SDL_PIXELFORMAT_BGRX32;
        *ret_bytes = 4;
        break;
    default:
        ESP_LOGE(TAG, "unsupported color format 0x%" PRIx32, (uint32_t)fourcc);
        return ESP_ERR_NOT_SUPPORTED;
    }
    *ret_byteswap = byteswap;
    return ESP_OK;
}

/* Keep the temporary file beside the destination for an atomic renameat().
 * Use stdio and the *at APIs because the Linux target's VFS wraps open/unlink/
 * rename for ESP filesystem paths, while SDL and these calls use native host paths. */
static char *sim_create_png_temp_file(const char *filepath)
{
    size_t filepath_len = strlen(filepath);
    if (filepath_len > SIZE_MAX - SIM_PNG_TEMP_PATH_EXTRA) {
        errno = ENAMETOOLONG;
        return NULL;
    }

    size_t path_size = filepath_len + SIM_PNG_TEMP_PATH_EXTRA;
    char *temp_path = malloc(path_size);
    if (!temp_path) {
        errno = ENOMEM;
        return NULL;
    }

    static atomic_uint temp_sequence;
    for (unsigned i = 0; i < 1000; i++) {
        unsigned sequence = atomic_fetch_add_explicit(&temp_sequence, 1, memory_order_relaxed);
        int written = snprintf(temp_path, path_size, "%s.tmp.%lu.%u", filepath, (unsigned long)getpid(), sequence);
        if (written < 0 || (size_t)written >= path_size) {
            errno = ENAMETOOLONG;
            break;
        }

        FILE *file = fopen(temp_path, "wbx");
        if (file) {
            if (fclose(file) == 0) {
                return temp_path;
            }
            int err = errno;
            (void)unlinkat(AT_FDCWD, temp_path, 0);
            free(temp_path);
            errno = err;
            return NULL;
        }
        if (errno != EEXIST) {
            break;
        }
    }

    int err = errno;
    free(temp_path);
    errno = err ? err : EEXIST;
    return NULL;
}

static void sim_board_set_color(SDL_Renderer *r, Uint32 rgb, Uint8 a)
{
    SDL_SetRenderDrawColor(r, (Uint8)(rgb >> 16), (Uint8)(rgb >> 8), (Uint8)rgb, a);
}

static void sim_board_fill(SDL_Renderer *r, int x, int y, int w, int h, Uint32 rgb, Uint8 a)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    sim_board_set_color(r, rgb, a);
    SDL_FRect rect = {(float)x, (float)y, (float)w, (float)h};
    SDL_RenderFillRect(r, &rect);
}

static void sim_board_rounded(SDL_Renderer *r, int x, int y, int w, int h, int rad, Uint32 rgb, Uint8 a)
{
    if (rad <= 0) {
        sim_board_fill(r, x, y, w, h, rgb, a);
        return;
    }
    rad = SDL_min(rad, SDL_min(w, h) / 2);
    sim_board_set_color(r, rgb, a);
    for (int dy = 0; dy < h; dy++) {
        int dist = dy < rad ? (rad - dy) : (dy >= h - rad ? dy - (h - rad) + 1 : 0);
        int inset = dist > 0 ? rad - (int)SDL_sqrt((double)rad * rad - (dist - 0.5) * (dist - 0.5)) : 0;
        SDL_FRect span = {(float)(x + inset), (float)(y + dy), (float)(w - 2 * inset), 1.0f};
        SDL_RenderFillRect(r, &span);
    }
}

/* Pre-render the static green PCB board frame once into a target texture.
 * The bottom silkscreen text is drawn dynamically at present time so live
 * pointer coordinates can replace it cleanly on tiling and floating WMs alike. */
static SDL_Texture *sim_board_create_texture(SDL_Renderer *r, int panel_w, int panel_h,
                                             int board_w, int board_h, int screen_x, int screen_y)
{
    SDL_Texture *tex = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, board_w, board_h);
    if (!tex) {
        return NULL;
    }
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    if (!SDL_SetRenderTarget(r, tex)) {
        SDL_DestroyTexture(tex);
        return NULL;
    }

    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 0, 0, 0);
    SDL_RenderClear(r);

    int pcb_x = 3;
    int pcb_y = 3;
    int pcb_w = board_w - pcb_x - (SIM_BOARD_SHADOW_OFFSET + 3);
    int pcb_h = board_h - pcb_y - (SIM_BOARD_SHADOW_OFFSET + 3);
    int rad = SIM_BOARD_CORNER_RADIUS;

    sim_board_rounded(r, pcb_x + SIM_BOARD_SHADOW_OFFSET - 2, pcb_y + SIM_BOARD_SHADOW_OFFSET - 2,
                      pcb_w + 4, pcb_h + 4, rad + 2, 0x000000u, 40);
    sim_board_rounded(r, pcb_x + SIM_BOARD_SHADOW_OFFSET, pcb_y + SIM_BOARD_SHADOW_OFFSET,
                      pcb_w, pcb_h, rad, 0x000000u, 90);
    sim_board_rounded(r, pcb_x, pcb_y, pcb_w, pcb_h, rad, SIM_BOARD_PCB_EDGE, 255);
    sim_board_rounded(r, pcb_x + 2, pcb_y + 2, pcb_w - 4, pcb_h - 4, rad - 2, SIM_BOARD_PCB, 255);

    sim_board_rounded(r, screen_x - 12, screen_y - 12, panel_w + 24, panel_h + 24, 3, SIM_BOARD_BEZEL_HI, 255);
    sim_board_rounded(r, screen_x - 10, screen_y - 10, panel_w + 20, panel_h + 20, 2, SIM_BOARD_BEZEL, 255);
    sim_board_fill(r, screen_x - 2, screen_y - 2, panel_w + 4, panel_h + 4, SIM_BOARD_SILK, 255);
    sim_board_fill(r, screen_x, screen_y, panel_w, panel_h, SIM_BOARD_SCREEN, 255);

    int accent_w = (int)((float)panel_w * 0.35f);
    sim_board_fill(r, screen_x, screen_y - 10, accent_w, 3, SIM_BOARD_GOLD, 255);
    sim_board_fill(r, screen_x + panel_w - accent_w, screen_y + panel_h + 7, accent_w, 3, SIM_BOARD_GOLD, 255);

    int led_x = board_w / 2 - 8;
    sim_board_rounded(r, led_x - 3, 9, 22, 14, 5, SIM_BOARD_LED, 60);
    sim_board_fill(r, led_x, 12, 16, 8, SIM_BOARD_DARK, 255);
    sim_board_fill(r, led_x + 2, 14, 12, 4, SIM_BOARD_LED, 255);

    const int hole = 8;
    const int inset = 16;
    const int holes[4][2] = {
        {pcb_x + inset, pcb_y + inset},
        {pcb_x + pcb_w - inset - hole, pcb_y + inset},
        {pcb_x + inset, pcb_y + pcb_h - inset - hole},
        {pcb_x + pcb_w - inset - hole, pcb_y + pcb_h - inset - hole},
    };
    for (int i = 0; i < 4; i++) {
        sim_board_fill(r, holes[i][0] - 1, holes[i][1] - 1, hole + 2, hole + 2, SIM_BOARD_METAL, 255);
        sim_board_fill(r, holes[i][0], holes[i][1], hole, hole, SIM_BOARD_BG, 255);
    }

    sim_board_set_color(r, SIM_BOARD_SILK, 255);
    int name_px = (int)strlen(SIM_BOARD_NAME) * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
    float name_scale = (board_w >= name_px * 2 + 48) ? 2.0f : 1.0f;
    SDL_SetRenderScale(r, name_scale, name_scale);
    SDL_RenderDebugText(r, ((float)board_w / name_scale - (float)name_px) * 0.5f,
                        28.0f / name_scale, SIM_BOARD_NAME);

    SDL_SetRenderScale(r, 1.0f, 1.0f);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
    SDL_SetRenderTarget(r, NULL);
    return tex;
}

esp_err_t esp_lcd_sim_sdl_create(const esp_lcd_sim_config_t *config, uint32_t sdl_format, size_t bytes_per_pixel,
                                 esp_lcd_sim_sdl_t **ret_sdl)
{
    esp_err_t ret = ESP_OK;
    int scale = config->scale > 0 ? config->scale : 1;

    esp_lcd_sim_sdl_t *sdl = calloc(1, sizeof(esp_lcd_sim_sdl_t));
    ESP_RETURN_ON_FALSE(sdl, ESP_ERR_NO_MEM, TAG, "no mem for SDL backend");
    if (!sim_sdl_init_video()) {
        free(sdl);
        ESP_LOGE(TAG, "failed to initialize SDL video: %s (set SDL_VIDEO_DRIVER=dummy to force headless mode)",
                 SDL_GetError());
        return ESP_FAIL;
    }
    if (s_wake_event_type == 0) {
        /* Registered once: SDL's user-event counter is process-wide and survives
         * SDL_QuitSubSystem(SDL_INIT_VIDEO) / panel recreation. */
        s_wake_event_type = SDL_RegisterEvents(1);
    }
    if (s_wake_event_type == 0) {
        ESP_LOGE(TAG, "failed to register SDL wake-up event: %s", SDL_GetError());
        esp_lcd_sim_sdl_delete(sdl);
        return ESP_FAIL;
    }

    sdl->width = config->width;
    sdl->height = config->height;
    sdl->bytes_per_pixel = bytes_per_pixel;
    sdl->screen_rect = (SDL_FRect) {
        0.0f, 0.0f, (float)config->width, (float)config->height
    };
    int logical_w = config->width;
    int logical_h = config->height;
    int board_w = config->width + 2 * SIM_BOARD_MARGIN_X;
    int board_h = config->height + SIM_BOARD_MARGIN_TOP + SIM_BOARD_MARGIN_BOTTOM;
    if (config->show_board_frame) {
        logical_w = board_w;
        logical_h = board_h;
        sdl->screen_rect.x = (float)SIM_BOARD_MARGIN_X;
        sdl->screen_rect.y = (float)SIM_BOARD_MARGIN_TOP;
    }

    const char *title = config->window_title ? config->window_title : SIM_DEFAULT_WINDOW_TITLE;
    /* Create hidden so position, constraints and renderer are configured before first show. */
    sdl->window = SDL_CreateWindow(title, logical_w * scale, logical_h * scale,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN);
    ESP_GOTO_ON_FALSE(sdl->window, ESP_FAIL, err, TAG, "failed to create preview window: %s", SDL_GetError());
    sdl->window_id = SDL_GetWindowID(sdl->window);
    (void)SDL_SetWindowPosition(sdl->window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    (void)SDL_SetWindowMinimumSize(sdl->window, logical_w, logical_h);
    (void)SDL_SetWindowAspectRatio(sdl->window, (float)logical_w / (float)logical_h,
                                   (float)logical_w / (float)logical_h);

    sdl->renderer = SDL_CreateRenderer(sdl->window, NULL);
    ESP_GOTO_ON_FALSE(sdl->renderer, ESP_FAIL, err, TAG, "failed to create preview renderer: %s", SDL_GetError());
    (void)SDL_SetRenderVSync(sdl->renderer, SDL_RENDERER_VSYNC_DISABLED);

    if (config->show_board_frame) {
        sdl->board_texture = sim_board_create_texture(sdl->renderer, config->width, config->height,
                                                      board_w, board_h, SIM_BOARD_MARGIN_X, SIM_BOARD_MARGIN_TOP);
        if (!sdl->board_texture) {
            ESP_LOGW(TAG, "board frame skipped, showing LCD only: %s", SDL_GetError());
            logical_w = config->width;
            logical_h = config->height;
            sdl->screen_rect = (SDL_FRect) {
                0.0f, 0.0f, (float)config->width, (float)config->height
            };
            (void)SDL_SetWindowSize(sdl->window, logical_w * scale, logical_h * scale);
            (void)SDL_SetWindowMinimumSize(sdl->window, logical_w, logical_h);
            (void)SDL_SetWindowAspectRatio(sdl->window, (float)logical_w / (float)logical_h,
                                           (float)logical_w / (float)logical_h);
        }
    }

    /* After the board texture: it is rendered in unscaled coordinates. */
    (void)SDL_SetRenderLogicalPresentation(sdl->renderer, logical_w, logical_h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
    sdl->texture = SDL_CreateTexture(sdl->renderer, (SDL_PixelFormat)sdl_format, SDL_TEXTUREACCESS_STREAMING,
                                     config->width, config->height);
    ESP_GOTO_ON_FALSE(sdl->texture, ESP_FAIL, err, TAG, "failed to create preview texture: %s", SDL_GetError());
    (void)SDL_SetTextureScaleMode(sdl->texture, SDL_SCALEMODE_NEAREST);
    (void)SDL_ShowWindow(sdl->window);

    sdl->dirty = true;
    ESP_LOGI(TAG, "preview window '%s' created (%s, %s)", title, SDL_GetCurrentVideoDriver(),
             sdl->board_texture ? "with board frame" : "LCD only");
    *ret_sdl = sdl;
    return ESP_OK;

err:
    esp_lcd_sim_sdl_delete(sdl);
    return ret;
}

void esp_lcd_sim_sdl_delete(esp_lcd_sim_sdl_t *sdl)
{
    if (!sdl) {
        return;
    }
    SDL_DestroyTexture(sdl->board_texture);
    SDL_DestroyTexture(sdl->texture);
    SDL_DestroyRenderer(sdl->renderer);
    SDL_DestroyWindow(sdl->window);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    free(sdl);
}

bool esp_lcd_sim_sdl_upload(esp_lcd_sim_sdl_t *sdl, const void *framebuffer)
{
    if (!SDL_UpdateTexture(sdl->texture, NULL, framebuffer, (int)((size_t)sdl->width * sdl->bytes_per_pixel))) {
        ESP_LOGE(TAG, "failed to upload frame: %s", SDL_GetError());
        return false;
    }
    sdl->dirty = true;
    return true;
}

void esp_lcd_sim_sdl_present(esp_lcd_sim_sdl_t *sdl)
{
    if (!sdl->dirty || sdl->closed) {
        return;
    }
    sdl->dirty = false;

    sim_board_set_color(sdl->renderer, SIM_BOARD_BG, 255);
    bool ok = SDL_RenderClear(sdl->renderer);
    if (ok && sdl->board_texture) {
        ok = SDL_RenderTexture(sdl->renderer, sdl->board_texture, NULL, NULL);
    }
    ok = ok && SDL_RenderTexture(sdl->renderer, sdl->texture, NULL, &sdl->screen_rect);
    if (ok && sdl->board_texture) {
        /* The silkscreen below the LCD doubles as a live pointer read-out. */
        char text[48] = SIM_BOARD_MARK;
        if (sdl->on_glass || sdl->pointer.pressed) {
            snprintf(text, sizeof(text), sdl->pointer.pressed ? "(%d, %d) [DOWN]" : "(%d, %d)",
                     sdl->pointer.x, sdl->pointer.y);
        }
        int board_w = sdl->width + 2 * SIM_BOARD_MARGIN_X;
        sim_board_set_color(sdl->renderer, (sdl->on_glass || sdl->pointer.pressed) ? SIM_BOARD_GOLD : SIM_BOARD_SILK,
                            255);
        ok = SDL_RenderDebugText(sdl->renderer,
                                 (float)(board_w - (int)strlen(text) * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE) * 0.5f,
                                 (float)(SIM_BOARD_MARGIN_TOP + sdl->height + 28), text);
    }
    if (!ok || !SDL_RenderPresent(sdl->renderer)) {
        ESP_LOGE(TAG, "failed to present frame: %s", SDL_GetError());
    }
}

static void sim_sdl_set_pointer(esp_lcd_sim_sdl_t *sdl, bool on_glass, int x, int y, bool pressed)
{
    /* Off the LCD (when not dragging) the last position stays, so a GUI still gets hover info. */
    esp_lcd_sim_input_t next = {
        .pressed = pressed,
        .x = (on_glass || pressed) ? x : sdl->pointer.x,
        .y = (on_glass || pressed) ? y : sdl->pointer.y,
    };
    if (on_glass != sdl->on_glass || next.pressed != sdl->pointer.pressed
            || next.x != sdl->pointer.x || next.y != sdl->pointer.y) {
        sdl->on_glass = on_glass;
        sdl->pointer = next;
        /* The pointer is only drawn as the read-out of the board frame. */
        if (sdl->board_texture) {
            sdl->dirty = true;
        }
    }
}

static void sim_sdl_handle_mouse(esp_lcd_sim_sdl_t *sdl, float window_x, float window_y,
                                 bool left_down, bool is_button_down)
{
    float fx = 0.0f;
    float fy = 0.0f;
    if (!SDL_RenderCoordinatesFromWindow(sdl->renderer, window_x, window_y, &fx, &fy)) {
        sim_sdl_set_pointer(sdl, false, 0, 0, false);
        return;
    }

    fx -= sdl->screen_rect.x;
    fy -= sdl->screen_rect.y;
    bool on_glass = fx >= 0.0f && fy >= 0.0f && fx < (float)sdl->width && fy < (float)sdl->height;
    /* Start a press only on the LCD, but keep a held drag clamped to panel bounds
     * when the pointer leaves the LCD area, matching touch-screen behavior. */
    bool pressed = left_down && (on_glass || (!is_button_down && sdl->pointer.pressed));
    int x = (int)SDL_clamp(fx, 0.0f, (float)(sdl->width - 1));
    int y = (int)SDL_clamp(fy, 0.0f, (float)(sdl->height - 1));
    sim_sdl_set_pointer(sdl, on_glass, x, y, pressed);
}

static bool sim_sdl_window_event(const esp_lcd_sim_sdl_t *sdl, const SDL_Event *event)
{
    if (event->type >= SDL_EVENT_WINDOW_FIRST && event->type <= SDL_EVENT_WINDOW_LAST) {
        return event->window.windowID == sdl->window_id;
    }
    return true;
}

static void sim_sdl_dispatch_event(esp_lcd_sim_sdl_t *sdl, const SDL_Event *event)
{
    if (!sim_sdl_window_event(sdl, event)) {
        return;
    }

    switch (event->type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        if (!sdl->closed) {
            /* Hide right away, the application may take a while to wind down. */
            sdl->closed = true;
            SDL_HideWindow(sdl->window);
            ESP_LOGI(TAG, "preview window closed by the user");
        }
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        sdl->dirty = true;
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        if (!sdl->pointer.pressed) {
            sim_sdl_set_pointer(sdl, false, 0, 0, false);
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        sim_sdl_set_pointer(sdl, false, 0, 0, false);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (event->motion.windowID == sdl->window_id) {
            sim_sdl_handle_mouse(sdl, event->motion.x, event->motion.y,
                                 (event->motion.state & SDL_BUTTON_LMASK) != 0, false);
        } else if (event->motion.windowID == 0 && sdl->pointer.pressed) {
            /* windowID 0 means no focused/hovered window; release to avoid a stuck press. */
            sim_sdl_set_pointer(sdl, false, 0, 0, false);
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event->button.button != SDL_BUTTON_LEFT) {
            break;
        }
        if (event->button.windowID == sdl->window_id) {
            sim_sdl_handle_mouse(sdl, event->button.x, event->button.y, event->button.down, event->button.down);
        } else if (event->button.windowID == 0 && !event->button.down) {
            sim_sdl_set_pointer(sdl, false, 0, 0, false);
        }
        break;
    default:
        /* s_wake_event_type intentionally lands here: it carries no payload
         * and only unblocks SDL_WaitEventTimeout() so the loop re-checks state. */
        break;
    }
}

bool esp_lcd_sim_sdl_poll_events(esp_lcd_sim_sdl_t *sdl, uint32_t timeout_ms, esp_lcd_sim_input_t *ret_pointer)
{
    SDL_Event event;
    if (SDL_WaitEventTimeout(&event, timeout_ms > INT32_MAX ? INT32_MAX : (Sint32)timeout_ms)) {
        do {
            sim_sdl_dispatch_event(sdl, &event);
        } while (SDL_PollEvent(&event));
    }
    *ret_pointer = sdl->pointer;
    return sdl->closed;
}

/* Push an empty user event solely to wake SDL_WaitEventTimeout(); the actual
 * draw, touch or stop state lives in the panel struct under its mutex. */
void esp_lcd_sim_sdl_wake(void)
{
    SDL_Event event = {.type = s_wake_event_type};
    (void)SDL_PushEvent(&event);
}

void esp_lcd_sim_sdl_flush_wake(void)
{
    SDL_FlushEvent(s_wake_event_type);
}

esp_err_t esp_lcd_sim_sdl_save_png(uint32_t sdl_format, int width, int height, size_t bytes_per_pixel,
                                   const void *framebuffer, const char *filepath)
{
    SDL_Surface *surface = SDL_CreateSurfaceFrom(width, height, (SDL_PixelFormat)sdl_format, (void *)framebuffer,
                                                 (int)((size_t)width * bytes_per_pixel));
    ESP_RETURN_ON_FALSE(surface, ESP_FAIL, TAG, "failed to create surface for PNG: %s", SDL_GetError());

    char *temp_path = sim_create_png_temp_file(filepath);
    if (!temp_path) {
        SDL_DestroySurface(surface);
        ESP_LOGE(TAG, "failed to create temporary PNG for '%s': %s", filepath, strerror(errno));
        return ESP_FAIL;
    }

    /* SDL_SavePNG (built-in stb/miniz) encodes non-indexed surfaces as 4-channel RGBA PNGs
     * (alpha 255 for opaque formats), avoiding an external libpng dependency. */
    bool ok = SDL_SavePNG(surface, temp_path);
    SDL_DestroySurface(surface);
    if (!ok) {
        ESP_LOGE(TAG, "failed to save PNG '%s': %s", filepath, SDL_GetError());
        (void)unlinkat(AT_FDCWD, temp_path, 0);
        free(temp_path);
        return ESP_FAIL;
    }
    if (renameat(AT_FDCWD, temp_path, AT_FDCWD, filepath) != 0) {
        int err = errno;
        ESP_LOGE(TAG, "failed to replace PNG '%s': %s", filepath, strerror(err));
        (void)unlinkat(AT_FDCWD, temp_path, 0);
        free(temp_path);
        return ESP_FAIL;
    }
    free(temp_path);
    ESP_LOGI(TAG, "Saved %dx%d PNG image to '%s'", width, height, filepath);
    return ESP_OK;
}
