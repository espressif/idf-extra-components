/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 */
/*
 * An interactive Zen Koi pond built with pure immediate-mode raylib:
 *
 *   tap          -> luminous ripple + floating food pellet (koi swim over to eat)
 *   double tap   -> ring of pellets + burst of orbs
 *   drag         -> glowing light ribbon that follows your finger
 *   two fingers  -> simultaneous multi-touch ripples (GetTouchPosition)
 *   swipe L / R  -> switch pond theme (Moonlit Teal / Sakura Dusk / Emerald Jade)
 *   pinch in/out -> zoom camera smoothly with Camera2D
 *   idle         -> articulated koi swim lazily while fireflies drift
 *
 * Zero external asset files: small radial glow and smooth disc sprites are
 * baked into Texture2Ds at init so every firefly, orb, pellet, trail point
 * and koi body segment draws as a single quad instead of multi-triangle
 * circles or octagons. The sprites are baked at 32x32 and drawn with POINT
 * filtering: at the near-1:1 texel-to-pixel scale this scene uses, nearest
 * sampling looks the same as bilinear but skips the 4-texel fetch + lerp per
 * pixel, which is the software renderer's most expensive per-pixel path.
 *
 * Zero ESP-IDF dependencies: compile this same file on a PC against desktop
 * raylib to iterate on visuals before flashing your ESP32.
 */

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "raylib.h"
#include "pond.h"

#define MAX_RIPPLES     20
#define MAX_PELLETS     10
#define MAX_ORBS        14
#define MAX_TRAIL       40
#define MAX_FIREFLIES   16
#define MAX_KOI         3
#define KOI_SEGMENTS    6
#define GLOW_TEX_SIZE   32
#define DISC_TEX_SIZE   32
#define DISC_AA_TEXELS  2.5f
#define TRAIL_LIFE      0.65f

/* The scene reads at most this many points from GetTouchPointCount(). It
 * stays pure upstream raylib -- no dependency on esp_raylib.h. */
#define POND_MAX_POINTS 5

typedef struct {
    const char *name;
    Color bg;
    Color vignette;
    Color shimmer;
    Color firefly;
    float ripple_hue_base;
} theme_t;

static const theme_t s_themes[] = {
    {
        .name = "Moonlit Teal",
        .bg = { 6, 18, 28, 255 },
        .vignette = { 10, 34, 48, 22 },
        .shimmer = { 46, 102, 124, 34 },
        .firefly = { 160, 235, 195, 255 },
        .ripple_hue_base = 185.0f,
    },
    {
        .name = "Sakura Dusk",
        .bg = { 26, 12, 24, 255 },
        .vignette = { 48, 20, 42, 24 },
        .shimmer = { 130, 68, 102, 34 },
        .firefly = { 255, 195, 215, 255 },
        .ripple_hue_base = 330.0f,
    },
    {
        .name = "Emerald Jade",
        .bg = { 6, 24, 18, 255 },
        .vignette = { 12, 46, 34, 22 },
        .shimmer = { 56, 126, 92, 34 },
        .firefly = { 215, 245, 150, 255 },
        .ripple_hue_base = 135.0f,
    },
};

#define THEME_COUNT ((int)(sizeof(s_themes) / sizeof(s_themes[0])))

typedef struct {
    Vector2 pos;
    float age;
    float life;
    Color color;
} ripple_t;

typedef struct {
    Vector2 pos;
    float life;
    float hue;
    Color color;
} pellet_t;

typedef struct {
    Vector2 pos;
    Vector2 vel;
    float radius;
    float phase;
    float life;
    Color color;
} orb_t;

typedef struct {
    Vector2 pos;
    float life;
    Color color;
} trail_t;

typedef struct {
    Vector2 pos;
    Vector2 vel;
    float phase;
    float size;
} firefly_t;

typedef struct {
    Vector2 seg[KOI_SEGMENTS];
    float heading;
    float speed;
    float swim_phase;
    float scale;
    Color body;
    Color accent;
} koi_t;

static int s_w;
static int s_h;
static int s_theme;
static int s_prev_ids[POND_MAX_POINTS];
static int s_prev_id_count;
static float s_time;
static float s_zoom;
static float s_zoom_target;
static float s_pinch_dist;
static bool s_pinch_valid;
static int s_trail_head;
static Vector2 s_trail_last;
static bool s_trail_last_valid;
static Texture2D s_glow_tex;
static Texture2D s_disc_tex;

static ripple_t s_ripples[MAX_RIPPLES];
static pellet_t s_pellets[MAX_PELLETS];
static orb_t s_orbs[MAX_ORBS];
static trail_t s_trail[MAX_TRAIL];
static firefly_t s_fireflies[MAX_FIREFLIES];
static koi_t s_koi[MAX_KOI];

static const char *s_banner_text;
static float s_banner_age;

static float rnd(float lo, float hi)
{
    return lo + (hi - lo) * ((float)GetRandomValue(0, 10000) / 10000.0f);
}

static float wrap_angle(float a)
{
    while (a > PI) {
        a -= 2.0f * PI;
    }
    while (a < -PI) {
        a += 2.0f * PI;
    }
    return a;
}

static void show_banner(const char *text)
{
    s_banner_text = text;
    s_banner_age = 0.0f;
}

static void bake_glow_texture(void)
{
    uint8_t pixels[GLOW_TEX_SIZE * GLOW_TEX_SIZE * 4];
    const float center = (GLOW_TEX_SIZE - 1) * 0.5f;
    const float inv_r = 1.0f / center;

    for (int y = 0; y < GLOW_TEX_SIZE; y++) {
        for (int x = 0; x < GLOW_TEX_SIZE; x++) {
            const float dx = (float)x - center;
            const float dy = (float)y - center;
            const float d = sqrtf(dx * dx + dy * dy) * inv_r;
            float a = (d < 1.0f) ? (1.0f - d) : 0.0f;
            a = a * a;   /* soft quadratic falloff; border texels stay 0 */
            const int idx = (y * GLOW_TEX_SIZE + x) * 4;
            pixels[idx + 0] = 255;
            pixels[idx + 1] = 255;
            pixels[idx + 2] = 255;
            pixels[idx + 3] = (uint8_t)(a * 255.0f);
        }
    }

    const Image img = {
        .data = pixels,
        .width = GLOW_TEX_SIZE,
        .height = GLOW_TEX_SIZE,
        .mipmaps = 1,
        .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
    };
    s_glow_tex = LoadTextureFromImage(img);
    /* Soft baked falloff + near-1:1 scale: POINT is visually equivalent to
     * bilinear here and much cheaper per pixel on the software renderer. */
    SetTextureFilter(s_glow_tex, TEXTURE_FILTER_POINT);
}

static void bake_disc_texture(void)
{
    uint8_t pixels[DISC_TEX_SIZE * DISC_TEX_SIZE * 4];
    const float center = (DISC_TEX_SIZE - 1) * 0.5f;
    const float outer_r = center;
    const float inner_r = outer_r - DISC_AA_TEXELS;

    for (int y = 0; y < DISC_TEX_SIZE; y++) {
        for (int x = 0; x < DISC_TEX_SIZE; x++) {
            const float dx = (float)x - center;
            const float dy = (float)y - center;
            const float d = sqrtf(dx * dx + dy * dy);
            float a = 1.0f;
            if (d >= outer_r) {
                a = 0.0f;
            } else if (d > inner_r) {
                a = (outer_r - d) / DISC_AA_TEXELS;
            }
            const int idx = (y * DISC_TEX_SIZE + x) * 4;
            pixels[idx + 0] = 255;
            pixels[idx + 1] = 255;
            pixels[idx + 2] = 255;
            pixels[idx + 3] = (uint8_t)(a * 255.0f);
        }
    }

    const Image img = {
        .data = pixels,
        .width = DISC_TEX_SIZE,
        .height = DISC_TEX_SIZE,
        .mipmaps = 1,
        .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8,
    };
    s_disc_tex = LoadTextureFromImage(img);
    /* The 2.5-texel AA band baked above survives POINT sampling at the koi's
     * on-screen size (a few to ~17 px), so edges stay smooth without bilinear. */
    SetTextureFilter(s_disc_tex, TEXTURE_FILTER_POINT);
}

static void draw_glow(Vector2 pos, float radius, Color tint)
{
    const Rectangle src = { 0.0f, 0.0f, (float)GLOW_TEX_SIZE, (float)GLOW_TEX_SIZE };
    const Rectangle dst = { pos.x - radius, pos.y - radius, radius * 2.0f, radius * 2.0f };
    DrawTexturePro(s_glow_tex, src, dst, (Vector2) {
        0.0f, 0.0f
    }, 0.0f, tint);
}

static void draw_disc(Vector2 pos, float radius, Color tint)
{
    /* Match the 50%-alpha contour of the anti-aliased edge to `radius`. */
    const float half_alpha_r = (DISC_TEX_SIZE - 1) * 0.5f - 0.5f * DISC_AA_TEXELS;
    const float r = radius * ((DISC_TEX_SIZE * 0.5f) / half_alpha_r);
    const Rectangle src = { 0.0f, 0.0f, (float)DISC_TEX_SIZE, (float)DISC_TEX_SIZE };
    const Rectangle dst = { pos.x - r, pos.y - r, r * 2.0f, r * 2.0f };
    DrawTexturePro(s_disc_tex, src, dst, (Vector2) {
        0.0f, 0.0f
    }, 0.0f, tint);
}

static void spawn_ripple(float x, float y, float hue)
{
    int slot = 0;
    float oldest = -1.0f;
    for (int i = 0; i < MAX_RIPPLES; i++) {
        if (s_ripples[i].life <= 0.0f) {
            slot = i;
            break;
        }
        if (s_ripples[i].age > oldest) {
            oldest = s_ripples[i].age;
            slot = i;
        }
    }
    s_ripples[slot].pos = (Vector2) {
        x, y
    };
    s_ripples[slot].age = 0.0f;
    s_ripples[slot].life = 1.5f;
    s_ripples[slot].color = ColorFromHSV(hue, 0.6f, 1.0f);
}

static void spawn_pellet(float x, float y, float hue)
{
    int slot = 0;
    float min_life = 1e9f;
    for (int i = 0; i < MAX_PELLETS; i++) {
        if (s_pellets[i].life <= 0.0f) {
            slot = i;
            break;
        }
        if (s_pellets[i].life < min_life) {
            min_life = s_pellets[i].life;
            slot = i;
        }
    }
    s_pellets[slot].pos = (Vector2) {
        x, y
    };
    s_pellets[slot].life = 8.0f;
    s_pellets[slot].hue = hue;
    s_pellets[slot].color = ColorFromHSV(hue, 0.35f, 1.0f);
}

static void spawn_orb(float x, float y, float hue)
{
    for (int i = 0; i < MAX_ORBS; i++) {
        if (s_orbs[i].life > 0.0f) {
            continue;
        }
        s_orbs[i].pos = (Vector2) {
            x, y
        };
        s_orbs[i].vel = (Vector2) {
            rnd(-18.0f, 18.0f), rnd(-26.0f, -10.0f)
        };
        s_orbs[i].radius = rnd(5.0f, 10.0f);
        s_orbs[i].phase = rnd(0.0f, 6.28f);
        s_orbs[i].life = 2.0f;
        s_orbs[i].color = ColorFromHSV(hue, 0.5f, 1.0f);
        return;
    }
}

static void push_trail(float x, float y, float hue)
{
    s_trail[s_trail_head].pos = (Vector2) {
        x, y
    };
    s_trail[s_trail_head].life = TRAIL_LIFE;
    s_trail[s_trail_head].color = ColorFromHSV(hue, 0.55f, 1.0f);
    s_trail_head = (s_trail_head + 1) % MAX_TRAIL;
}

static Camera2D pond_camera(void)
{
    const Camera2D cam = {
        .offset = { s_w * 0.5f, s_h * 0.5f },
        .target = { s_w * 0.5f, s_h * 0.5f },
        .rotation = 0.0f,
        .zoom = s_zoom,
    };
    return cam;
}

static void init_koi(void)
{
    static const Color bodies[MAX_KOI] = {
        { 245, 118, 62, 235 },   /* Kohaku vermilion */
        { 246, 240, 232, 235 },  /* Shiro white */
        { 252, 198, 72, 235 },   /* Yamabuki gold */
    };
    static const Color accents[MAX_KOI] = {
        { 255, 242, 224, 240 },
        { 232, 68, 52, 240 },
        { 255, 244, 190, 240 },
    };

    for (int i = 0; i < MAX_KOI; i++) {
        koi_t *k = &s_koi[i];
        k->heading = rnd(-PI, PI);
        k->speed = rnd(26.0f, 36.0f);
        k->swim_phase = rnd(0.0f, 6.28f);
        k->scale = 0.85f + 0.14f * (float)i;
        k->body = bodies[i];
        k->accent = accents[i];

        const Vector2 start = {
            rnd(s_w * 0.2f, s_w * 0.8f),
            rnd(s_h * 0.2f, s_h * 0.8f),
        };
        const float step = 5.5f * k->scale;
        for (int s = 0; s < KOI_SEGMENTS; s++) {
            k->seg[s] = (Vector2) {
                start.x - cosf(k->heading) * step * s,
                        start.y - sinf(k->heading) * step * s,
            };
        }
    }
}

void pond_init(int width, int height)
{
    pond_deinit();

    s_w = width;
    s_h = height;
    s_theme = 0;
    s_prev_id_count = 0;
    s_time = 0.0f;
    s_zoom = 1.0f;
    s_zoom_target = 1.0f;
    s_pinch_dist = 0.0f;
    s_pinch_valid = false;
    s_trail_head = 0;
    s_trail_last_valid = false;
    s_banner_text = NULL;
    s_banner_age = 0.0f;

    memset(s_ripples, 0, sizeof(s_ripples));
    memset(s_pellets, 0, sizeof(s_pellets));
    memset(s_orbs, 0, sizeof(s_orbs));
    memset(s_trail, 0, sizeof(s_trail));

    SetGesturesEnabled(GESTURE_TAP | GESTURE_DOUBLETAP | GESTURE_SWIPE_LEFT |
                       GESTURE_SWIPE_RIGHT | GESTURE_SWIPE_UP | GESTURE_SWIPE_DOWN |
                       GESTURE_PINCH_IN | GESTURE_PINCH_OUT);

    for (int i = 0; i < MAX_FIREFLIES; i++) {
        s_fireflies[i].pos = (Vector2) {
            rnd(0.0f, (float)s_w), rnd(0.0f, (float)s_h)
        };
        s_fireflies[i].vel = (Vector2) {
            rnd(-9.0f, 9.0f), rnd(-9.0f, 9.0f)
        };
        s_fireflies[i].phase = rnd(0.0f, 6.28f);
        s_fireflies[i].size = rnd(3.0f, 5.5f);
    }

    init_koi();
    bake_glow_texture();
    bake_disc_texture();

    /* The default font is a 10 px pixel font: POINT keeps it crisp at the
     * HUD sizes and skips bilinear's 4-texel fetch per glyph pixel. */
    SetTextureFilter(GetFontDefault().texture, TEXTURE_FILTER_POINT);
}

void pond_deinit(void)
{
    if (s_glow_tex.id != 0) {
        UnloadTexture(s_glow_tex);
        s_glow_tex = (Texture2D) {
            0
        };
    }
    if (s_disc_tex.id != 0) {
        UnloadTexture(s_disc_tex);
        s_disc_tex = (Texture2D) {
            0
        };
    }
}

static void update_koi(float dt)
{
    const float margin = 24.0f;

    for (int i = 0; i < MAX_KOI; i++) {
        koi_t *k = &s_koi[i];
        Vector2 head = k->seg[0];

        /* Steer toward the nearest floating food pellet, if any. */
        int target_pellet = -1;
        float best_d2 = 1e9f;
        for (int p = 0; p < MAX_PELLETS; p++) {
            if (s_pellets[p].life <= 0.0f) {
                continue;
            }
            const float dx = s_pellets[p].pos.x - head.x;
            const float dy = s_pellets[p].pos.y - head.y;
            const float d2 = dx * dx + dy * dy;
            if (d2 < best_d2) {
                best_d2 = d2;
                target_pellet = p;
            }
        }

        float desired_speed = 30.0f;
        if (target_pellet >= 0) {
            const float dx = s_pellets[target_pellet].pos.x - head.x;
            const float dy = s_pellets[target_pellet].pos.y - head.y;
            const float desired_angle = atan2f(dy, dx);
            const float diff = wrap_angle(desired_angle - k->heading);
            k->heading = wrap_angle(k->heading + diff * fminf(1.0f, 4.5f * dt));
            desired_speed = 62.0f;

            if (best_d2 < 100.0f) {
                /* Nibble the pellet and send out a tiny celebratory ripple. */
                spawn_ripple(s_pellets[target_pellet].pos.x,
                             s_pellets[target_pellet].pos.y,
                             s_pellets[target_pellet].hue);
                s_pellets[target_pellet].life = 0.0f;
            }
        } else {
            /* Gentle wandering + soft wall avoidance. */
            float turn = sinf(s_time * 0.8f + (float)i * 2.1f) * 0.65f;
            if ((head.x < margin) || (head.x > s_w - margin) ||
                    (head.y < margin) || (head.y > s_h - margin)) {
                const float to_center = atan2f(s_h * 0.5f - head.y, s_w * 0.5f - head.x);
                turn = wrap_angle(to_center - k->heading) * 2.4f;
            }
            k->heading = wrap_angle(k->heading + turn * dt);
        }

        k->speed += (desired_speed - k->speed) * fminf(1.0f, 3.0f * dt);
        k->swim_phase += dt * (4.0f + k->speed * 0.08f);

        const float wiggle = sinf(k->swim_phase) * 0.14f;
        const float move_angle = k->heading + wiggle;
        head.x += cosf(move_angle) * k->speed * dt;
        head.y += sinf(move_angle) * k->speed * dt;
        k->seg[0] = head;

        /* Follow-the-leader chain constraint along the spine. */
        const float seg_len = 5.5f * k->scale;
        for (int s = 1; s < KOI_SEGMENTS; s++) {
            const float dx = k->seg[s].x - k->seg[s - 1].x;
            const float dy = k->seg[s].y - k->seg[s - 1].y;
            const float dist = sqrtf(dx * dx + dy * dy);
            if (dist > 0.001f) {
                const float inv = seg_len / dist;
                k->seg[s].x = k->seg[s - 1].x + dx * inv;
                k->seg[s].y = k->seg[s - 1].y + dy * inv;
            }
        }
    }
}

static bool pond_id_held(int id)
{
    for (int i = 0; i < s_prev_id_count; i++) {
        if (s_prev_ids[i] == id) {
            return true;
        }
    }
    return false;
}

void pond_update(float dt, float time_now)
{
    s_time = time_now;
    const Camera2D cam = pond_camera();
    const float hue_base = s_themes[s_theme].ripple_hue_base;

    const int gesture = GetGestureDetected();
    if (gesture != GESTURE_NONE) {
        switch (gesture) {
        case GESTURE_TAP:
            show_banner("tap");
            break;
        case GESTURE_DOUBLETAP: {
            show_banner("double tap - feeding frenzy!");
            const Vector2 wpos = GetScreenToWorld2D(GetMousePosition(), cam);
            for (int k = 0; k < 4; k++) {
                const float a = (float)k * (PI * 0.5f) + s_time;
                spawn_pellet(wpos.x + cosf(a) * 18.0f, wpos.y + sinf(a) * 18.0f,
                             fmodf(hue_base + k * 35.0f, 360.0f));
            }
            break;
        }
        case GESTURE_SWIPE_LEFT:
            s_theme = (s_theme + 1) % THEME_COUNT;
            show_banner(s_themes[s_theme].name);
            break;
        case GESTURE_SWIPE_RIGHT:
            s_theme = (s_theme + THEME_COUNT - 1) % THEME_COUNT;
            show_banner(s_themes[s_theme].name);
            break;
        case GESTURE_SWIPE_UP:
            show_banner("swipe up");
            break;
        case GESTURE_SWIPE_DOWN:
            show_banner("swipe down");
            break;
        case GESTURE_PINCH_IN:
            show_banner("pinch in");
            break;
        case GESTURE_PINCH_OUT:
            show_banner("pinch out");
            break;
        default:
            break;
        }
    }

    /* PINCH stays set until the fingers lift, including while they are still.
     * Follow the separation instead of zooming for as long as the flag is up.
     * The vector is in normalized screen units. */
    if ((gesture == GESTURE_PINCH_IN) || (gesture == GESTURE_PINCH_OUT)) {
        const Vector2 span = GetGesturePinchVector();
        const float dist = sqrtf(span.x * span.x + span.y * span.y);
        if (s_pinch_valid) {
            s_zoom_target += (dist - s_pinch_dist) * 1.6f;
            if (s_zoom_target < 0.85f) {
                s_zoom_target = 0.85f;
            } else if (s_zoom_target > 1.45f) {
                s_zoom_target = 1.45f;
            }
        }
        s_pinch_dist = dist;
        s_pinch_valid = true;
    } else {
        s_pinch_valid = false;
    }

    s_zoom += (s_zoom_target - s_zoom) * fminf(1.0f, 6.0f * dt);

    if (s_banner_text != NULL) {
        s_banner_age += dt;
        if (s_banner_age > 1.4f) {
            s_banner_text = NULL;
        }
    }

    const bool down = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
    const bool pressed = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    const Vector2 mouse_world = GetScreenToWorld2D(GetMousePosition(), cam);
    const int points = GetTouchPointCount();

    if (pressed) {
        const float hue = fmodf(hue_base + s_time * 35.0f, 360.0f);
        spawn_ripple(mouse_world.x, mouse_world.y, hue);
        spawn_pellet(mouse_world.x, mouse_world.y, hue);
        spawn_orb(mouse_world.x, mouse_world.y, hue);
    }
    if (down && (points <= 1)) {
        /* Distance-gated emission: at 60 fps a per-frame push piles up ~40
         * overlapping glow quads; one push per 3 px of travel halves that
         * overdraw with no visible gap in the ribbon. */
        const float tdx = mouse_world.x - s_trail_last.x;
        const float tdy = mouse_world.y - s_trail_last.y;
        if (!s_trail_last_valid || ((tdx * tdx + tdy * tdy) >= 9.0f)) {
            push_trail(mouse_world.x, mouse_world.y, fmodf(hue_base + s_time * 35.0f, 360.0f));
            s_trail_last = mouse_world;
            s_trail_last_valid = true;
        }
    } else if (!down) {
        s_trail_last_valid = false;
    }

    /* Extra fingers, matched by track id so a driver that reorders slots does
     * not bloom a ripple on the finger that was already down. The primary
     * finger's press is the mouse edge above. */
    const int n = (points < POND_MAX_POINTS) ? points : POND_MAX_POINTS;
    const int primary_id = (pressed && (n > 0)) ? GetTouchPointId(0) : -1;
    for (int i = 0; i < n; i++) {
        const int id = GetTouchPointId(i);
        if ((id == primary_id) || pond_id_held(id)) {
            continue;
        }
        const Vector2 p = GetScreenToWorld2D(GetTouchPosition(i), cam);
        spawn_ripple(p.x, p.y, fmodf(hue_base + 120.0f + s_time * 40.0f, 360.0f));
        spawn_pellet(p.x, p.y, fmodf(hue_base + 120.0f, 360.0f));
    }
    s_prev_id_count = n;
    for (int i = 0; i < n; i++) {
        s_prev_ids[i] = GetTouchPointId(i);
    }

    update_koi(dt);

    for (int i = 0; i < MAX_RIPPLES; i++) {
        if (s_ripples[i].life > 0.0f) {
            s_ripples[i].age += dt;
            if (s_ripples[i].age >= s_ripples[i].life) {
                s_ripples[i].life = 0.0f;
            }
        }
    }
    for (int i = 0; i < MAX_PELLETS; i++) {
        if (s_pellets[i].life > 0.0f) {
            s_pellets[i].life -= dt;
        }
    }
    for (int i = 0; i < MAX_ORBS; i++) {
        if (s_orbs[i].life <= 0.0f) {
            continue;
        }
        s_orbs[i].life -= dt;
        s_orbs[i].pos.x += s_orbs[i].vel.x * dt;
        s_orbs[i].pos.y += s_orbs[i].vel.y * dt;
        s_orbs[i].vel.y += 14.0f * dt;
    }
    for (int i = 0; i < MAX_TRAIL; i++) {
        if (s_trail[i].life > 0.0f) {
            s_trail[i].life -= dt;
        }
    }
    for (int i = 0; i < MAX_FIREFLIES; i++) {
        firefly_t *f = &s_fireflies[i];
        f->pos.x += f->vel.x * dt;
        f->pos.y += f->vel.y * dt;
        if (f->pos.x < 0.0f) {
            f->pos.x = 0.0f;
            f->vel.x = fabsf(f->vel.x);
        } else if (f->pos.x > (float)s_w) {
            f->pos.x = (float)s_w;
            f->vel.x = -fabsf(f->vel.x);
        }
        if (f->pos.y < 0.0f) {
            f->pos.y = 0.0f;
            f->vel.y = fabsf(f->vel.y);
        } else if (f->pos.y > (float)s_h) {
            f->pos.y = (float)s_h;
            f->vel.y = -fabsf(f->vel.y);
        }
    }
}

static void draw_water(void)
{
    const theme_t *th = &s_themes[s_theme];
    ClearBackground(th->bg);

    /* Blended gradient overdraw is costly per pixel on the software
     * renderer; a /12 rim reads the same as /8 at this alpha (<= 44). */
    int edge = s_h / 12;
    if (edge > s_w / 12) {
        edge = s_w / 12;
    }
    if (edge > 0) {
        const Color rim = { th->vignette.r, th->vignette.g, th->vignette.b, (unsigned char)(th->vignette.a * 2) };
        const Color clear = { th->vignette.r, th->vignette.g, th->vignette.b, 0 };
        DrawRectangleGradientV(0, 0, s_w, edge, rim, clear);
        DrawRectangleGradientV(0, s_h - edge, s_w, edge, clear, rim);
        if (s_h > 2 * edge) {
            DrawRectangleGradientH(0, edge, edge, s_h - 2 * edge, rim, clear);
            DrawRectangleGradientH(s_w - edge, edge, edge, s_h - 2 * edge, clear, rim);
        }
    }

    for (int i = 0; i < 5; i++) {
        const float y = (float)s_h * (0.18f + 0.16f * i) + sinf(s_time * 0.55f + (float)i) * 6.0f;
        DrawRectangle(0, (int)y, s_w, 1, th->shimmer);
    }
}

static void draw_koi(void)
{
    static const float radii[KOI_SEGMENTS] = { 5.2f, 5.8f, 4.9f, 3.7f, 2.5f, 1.5f };

    for (int i = 0; i < MAX_KOI; i++) {
        const koi_t *k = &s_koi[i];
        const float sc = k->scale;

        /* Soft drop shadow beneath the fish for water depth. Every other
         * segment at a slightly wider radius reads the same at alpha 55
         * and halves the blended sprite count. */
        for (int s = 0; s < KOI_SEGMENTS; s += 2) {
            const Vector2 sh = { k->seg[s].x + 3.0f, k->seg[s].y + 5.0f };
            draw_disc(sh, radii[s] * sc * 1.25f, (Color) {
                0, 0, 0, 55
            });
        }

        /* Flowing tail fin (CCW in screen space). */
        const Vector2 t0 = k->seg[KOI_SEGMENTS - 2];
        const Vector2 t1 = k->seg[KOI_SEGMENTS - 1];
        const float ta = atan2f(t1.y - t0.y, t1.x - t0.x);
        const float sway = sinf(k->swim_phase * 1.1f) * 0.35f;
        const Vector2 tail_l = { t1.x + cosf(ta + 0.55f + sway) * 9.0f * sc,
                                 t1.y + sinf(ta + 0.55f + sway) * 9.0f * sc
                               };
        const Vector2 tail_r = { t1.x + cosf(ta - 0.55f + sway) * 9.0f * sc,
                                 t1.y + sinf(ta - 0.55f + sway) * 9.0f * sc
                               };
        DrawTriangle(t1, tail_l, tail_r, Fade(k->accent, 0.7f));

        /* Pectoral fins at segment 1. */
        const float ha = k->heading;
        const Vector2 fin_l = { k->seg[1].x + cosf(ha + 1.9f) * 8.5f * sc,
                                k->seg[1].y + sinf(ha + 1.9f) * 8.5f * sc
                              };
        const Vector2 fin_r = { k->seg[1].x + cosf(ha - 1.9f) * 8.5f * sc,
                                k->seg[1].y + sinf(ha - 1.9f) * 8.5f * sc
                              };
        DrawLineEx(k->seg[1], fin_l, 2.2f * sc, Fade(k->accent, 0.65f));
        DrawLineEx(k->seg[1], fin_r, 2.2f * sc, Fade(k->accent, 0.65f));

        /* Tapered articulated body (1 quad per segment via baked disc sprite). */
        for (int s = KOI_SEGMENTS - 1; s >= 0; s--) {
            const Color c = (s == 1 || s == 3) ? k->accent : k->body;
            draw_disc(k->seg[s], radii[s] * sc, c);
        }
    }
}

static void draw_pellets(void)
{
    for (int i = 0; i < MAX_PELLETS; i++) {
        if (s_pellets[i].life <= 0.0f) {
            continue;
        }
        const float pulse = 0.8f + 0.2f * sinf(s_time * 5.0f + (float)i);
        draw_glow(s_pellets[i].pos, 5.0f * pulse, Fade(s_pellets[i].color, 0.9f));
    }
}

static void draw_fireflies(void)
{
    const Color base = s_themes[s_theme].firefly;
    for (int i = 0; i < MAX_FIREFLIES; i++) {
        const firefly_t *f = &s_fireflies[i];
        const float glow = 0.45f + 0.55f * sinf(s_time * 1.7f + f->phase);
        draw_glow(f->pos, f->size + glow * 2.5f, Fade(base, 0.35f + glow * 0.55f));
    }
}

static void draw_trail(void)
{
    for (int i = 0; i < MAX_TRAIL; i++) {
        if (s_trail[i].life <= 0.0f) {
            continue;
        }
        const float k = s_trail[i].life / TRAIL_LIFE;
        draw_glow(s_trail[i].pos, 2.5f + k * 5.0f, Fade(s_trail[i].color, k * 0.75f));
    }
}

static void draw_ripples(void)
{
    for (int i = 0; i < MAX_RIPPLES; i++) {
        if (s_ripples[i].life <= 0.0f) {
            continue;
        }
        const float k = s_ripples[i].age / s_ripples[i].life;
        const float radius = 4.0f + k * 66.0f;
        for (int r = 0; r < 2; r++) {
            const float rr = radius - r * 7.0f;
            if (rr <= 0.0f) {
                continue;
            }
            /* The trailing ring is below ~16% alpha past k = 0.6; dropping
             * it there trims line rasterization without a visible change. */
            if ((r == 1) && (k >= 0.6f)) {
                continue;
            }
            DrawPolyLines(s_ripples[i].pos, 16, rr, 0.0f,
                          Fade(s_ripples[i].color, (1.0f - k) * (0.60f - 0.20f * r)));
        }
        if (k < 0.25f) {
            draw_glow(s_ripples[i].pos, (0.25f - k) * 32.0f + 3.0f,
                      Fade(WHITE, (0.25f - k) * 2.4f));
        }
    }
}

static void draw_orbs(void)
{
    for (int i = 0; i < MAX_ORBS; i++) {
        if (s_orbs[i].life <= 0.0f) {
            continue;
        }
        const float k = s_orbs[i].life / 2.0f;
        const float bob = sinf(s_time * 3.0f + s_orbs[i].phase) * 1.5f;
        const Vector2 p = { s_orbs[i].pos.x, s_orbs[i].pos.y + bob };
        draw_glow(p, s_orbs[i].radius * 1.6f, Fade(s_orbs[i].color, k * 0.85f));
        draw_glow(p, s_orbs[i].radius * 0.6f, Fade(WHITE, k * 0.75f));
    }
}

static void draw_hud(void)
{
    const char *hint = "tap to feed  |  swipe theme  |  pinch zoom";
    const int w = MeasureText(hint, 10);
    DrawText(hint, (s_w - w) / 2, s_h - 15, 10, (Color) {
        150, 195, 210, 165
    });

    const char *fps = TextFormat("%d fps", GetFPS());
    const int fw = MeasureText(fps, 10);
    DrawText(fps, s_w - fw - 6, 6, 10, (Color) {
        180, 220, 235, 145
    });

    if (s_banner_text != NULL) {
        const float alpha = 1.0f - s_banner_age / 1.4f;
        const int bw = MeasureText(s_banner_text, 12);
        DrawText(s_banner_text, (s_w - bw) / 2, 10, 12,
        Fade((Color) {
            230, 248, 255, 255
        }, (215.0f / 255.0f) * alpha));
    }
}

void pond_draw(void)
{
    draw_water();

    BeginMode2D(pond_camera());
    draw_koi();
    draw_pellets();
    draw_fireflies();
    draw_trail();
    draw_ripples();
    draw_orbs();
    EndMode2D();

    draw_hud();
}
