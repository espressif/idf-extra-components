/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Self-playing fireworks over a night waterfront skyline: starry gradient sky,
 * peony/ring/willow bursts, sky flash and shimmering water reflection.
 * Pure immediate-mode raylib: zero assets, zero ESP-IDF dependencies — compile
 * this same file on a desktop PC to preview before flashing your ESP32.
 */

#include <math.h>
#include <stddef.h>
#include <string.h>
#include "raylib.h"
#include "fireworks.h"

#define GRAVITY              90.0f
#define MAX_ROCKETS          4
#define MAX_PARTICLES        240
#define MAX_STARS            42
#define MAX_BUILDINGS        16
#define MAX_WINDOWS_PER_BLDG 4

typedef enum {
    BURST_PEONY = 0,
    BURST_RING,
    BURST_WILLOW,
} burst_kind_t;

typedef struct {
    Vector2 pos;
    Vector2 vel;
    float fuse;    /* seconds of ascent left */
    float hue;
    burst_kind_t kind;
} rocket_t;

typedef struct {
    Vector2 pos;
    Vector2 vel;
    float life;
    float max_life;
    Color color;
    float radius;
    float drag;
} particle_t;

typedef struct {
    int x, y;
    float phase;
} window_t;

typedef struct {
    int x, w, h;
    int window_count;
    window_t windows[MAX_WINDOWS_PER_BLDG];
} building_t;

typedef struct {
    int x, y;
    float phase, speed;
} star_t;

/* Fixed-step simulation clock: the show advances with wall time regardless of FPS. */
#define SIM_STEP      (1.0f / 30.0f)
#define SIM_MAX_STEPS 8

static int s_width;
static int s_height;
static int s_water_y;

static rocket_t s_rockets[MAX_ROCKETS];
static particle_t s_particles[MAX_PARTICLES];
static building_t s_buildings[MAX_BUILDINGS];
static star_t s_stars[MAX_STARS];
static int s_building_count;
static int s_particle_cursor;
static float s_next_launch;
static float s_sim_accum;
static float s_sky_flash;
static float s_flash_hue;
static Color s_silhouette;
static Color s_window_color;

static unsigned hash32(unsigned x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static void sim_step(float dt);

static void spawn_rocket(rocket_t *r)
{
    const float speed = (float)GetRandomValue(145, 200);
    const int margin = (s_width > 80) ? 40 : (s_width / 4);
    const int max_x = (s_width > margin) ? (s_width - margin) : s_width;
    r->pos.x = (float)GetRandomValue(margin, (max_x > margin) ? max_x : margin);
    r->pos.y = (float)s_water_y - 4.0f;
    r->vel = (Vector2) {
        (float)GetRandomValue(-20, 20), -speed
    };
    r->hue = (float)GetRandomValue(0, 359);
    r->fuse = speed / GRAVITY * (float)GetRandomValue(80, 98) / 100.0f;
    r->kind = (burst_kind_t)GetRandomValue(0, 2);
}

static particle_t *free_particle(void)
{
    for (int n = 0; n < MAX_PARTICLES; n++) {
        const int idx = (s_particle_cursor + n) % MAX_PARTICLES;
        if (s_particles[idx].life <= 0.0f) {
            s_particle_cursor = (idx + 1) % MAX_PARTICLES;
            return &s_particles[idx];
        }
    }
    return NULL;
}

static void burst(Vector2 at, float hue, burst_kind_t kind)
{
    s_sky_flash = 0.22f;
    s_flash_hue = hue;

    /* Fast white core sparks read as the initial detonation flash; allocate
     * these first so a near-full pool still shows the burst core. */
    for (int i = 0; i < 10; i++) {
        particle_t *p = free_particle();
        if (p == NULL) {
            return;
        }
        const float angle = (2.0f * PI * (float)i) / 10.0f;
        p->pos = at;
        p->vel = (Vector2) {
            cosf(angle) * 145.0f, sinf(angle) * 145.0f
        };
        p->life = p->max_life = 0.14f;
        p->color = RAYWHITE;
        p->radius = 2.0f;
        p->drag = 1.6f;
    }

    const int count = (kind == BURST_RING) ? 36 : GetRandomValue(44, 60);
    const float speed = (float)GetRandomValue(58, 96);

    for (int i = 0; i < count; i++) {
        particle_t *p = free_particle();
        if (p == NULL) {
            return;
        }
        const float angle = (2.0f * PI * (float)i) / (float)count +
                            ((kind == BURST_RING) ? 0.0f : (float)GetRandomValue(-60, 60) / 1000.0f);
        float v = speed;
        if (kind == BURST_PEONY) {
            v *= (0.45f + (float)GetRandomValue(0, 100) / 100.0f);
        } else if (kind == BURST_RING) {
            v *= (0.92f + (float)GetRandomValue(0, 16) / 100.0f);
        } else {
            /* Willow: slow, golden-tinted drooping trails. */
            v *= (0.35f + (float)GetRandomValue(0, 80) / 100.0f);
        }

        const float raw_hue = (kind == BURST_WILLOW)
                              ? (38.0f + (float)GetRandomValue(-10, 10))
                              : (hue + (float)GetRandomValue(-16, 16));
        p->pos = at;
        p->vel = (Vector2) {
            cosf(angle) * v, sinf(angle) * v
        };
        p->life = p->max_life = (kind == BURST_WILLOW)
                                ? ((float)GetRandomValue(160, 230) / 100.0f)
                                : ((float)GetRandomValue(115, 190) / 100.0f);
        p->color = ColorFromHSV(fmodf(raw_hue + 360.0f, 360.0f), 0.72f, 1.0f);
        p->radius = (float)GetRandomValue(14, 28) / 10.0f;
        p->drag = (kind == BURST_WILLOW) ? 2.2f : 1.5f;
    }
}

void fireworks_init(int width, int height)
{
    s_width = width;
    s_height = height;
    s_water_y = (height * 5) / 6;   /* bottom 1/6 is shimmering waterfront reflection */
    s_building_count = 0;
    s_particle_cursor = 0;
    s_next_launch = 0.0f;
    s_sim_accum = 0.0f;
    s_sky_flash = 0.0f;
    s_flash_hue = 220.0f;
    s_silhouette = ColorFromHSV(228.0f, 0.45f, 0.05f);
    s_window_color = ColorFromHSV(42.0f, 0.55f, 1.0f);

    /* The default font is a 10 px pixel font: POINT keeps it crisp at the
     * HUD/title sizes and skips bilinear's 4-texel fetch per glyph pixel,
     * the software renderer's most expensive per-pixel path. */
    SetTextureFilter(GetFontDefault().texture, TEXTURE_FILTER_POINT);
    memset(s_rockets, 0, sizeof(s_rockets));
    memset(s_particles, 0, sizeof(s_particles));

    for (int i = 0; i < MAX_STARS; i++) {
        s_stars[i].x = GetRandomValue(0, (s_width > 1) ? (s_width - 1) : 0);
        s_stars[i].y = GetRandomValue(0, s_water_y / 2);
        s_stars[i].phase = (float)GetRandomValue(0, 628) / 100.0f;
        s_stars[i].speed = (float)GetRandomValue(4, 20) / 10.0f;
    }

    int x = 0;
    while ((x < s_width) && (s_building_count < MAX_BUILDINGS)) {
        int w = GetRandomValue(22, 48);
        int h = GetRandomValue(34, 78);
        if (x + w > s_width) {
            w = s_width - x;
            if ((w < 14) && (s_building_count > 0)) {
                /* A sliver cannot hold windows; fold it into the neighbour. */
                s_buildings[s_building_count - 1].w += w;
                break;
            }
        }
        s_buildings[s_building_count++] = (building_t) {
            .x = x, .w = w, .h = h
        };
        x += w;
    }

    for (int i = 0; i < s_building_count; i++) {
        building_t *b = &s_buildings[i];
        b->window_count = 0;
        if ((b->w <= 9) || (b->h <= 12)) {
            continue;
        }
        for (int k = 0; k < MAX_WINDOWS_PER_BLDG; k++) {
            const unsigned seed = hash32((unsigned)(i * 97 + k * 31));
            if ((seed & 3u) == 0u) {
                continue;
            }
            window_t *win = &b->windows[b->window_count++];
            win->x = b->x + 4 + (int)(seed % (unsigned)(b->w - 9));
            win->y = s_water_y - b->h + 5 + (int)(hash32(seed + 7) % (unsigned)(b->h - 12));
            win->phase = (float)(seed & 63u);
        }
    }
}

void fireworks_update(float dt)
{
    if (dt <= 0.0f) {
        return;
    }
    s_sim_accum += dt;
    if (s_sim_accum > SIM_STEP * (float)SIM_MAX_STEPS) {
        s_sim_accum = SIM_STEP * (float)SIM_MAX_STEPS;
    }
    while (s_sim_accum >= SIM_STEP) {
        s_sim_accum -= SIM_STEP;
        sim_step(SIM_STEP);
    }
}

static void sim_step(float dt)
{
    if (s_sky_flash > 0.0f) {
        s_sky_flash -= dt * 0.9f;
        if (s_sky_flash < 0.0f) {
            s_sky_flash = 0.0f;
        }
    }

    s_next_launch -= dt;
    if (s_next_launch <= 0.0f) {
        for (int i = 0; i < MAX_ROCKETS; i++) {
            if (s_rockets[i].fuse <= 0.0f) {
                spawn_rocket(&s_rockets[i]);
                break;
            }
        }
        s_next_launch = (float)GetRandomValue(25, 105) / 100.0f;
    }

    for (int i = 0; i < MAX_ROCKETS; i++) {
        rocket_t *r = &s_rockets[i];
        if (r->fuse <= 0.0f) {
            continue;
        }
        r->pos.x += r->vel.x * dt;
        r->pos.y += r->vel.y * dt;
        r->vel.y += GRAVITY * dt;
        r->fuse -= dt;
        if (r->fuse <= 0.0f) {
            burst(r->pos, r->hue, r->kind);
        }
    }

    for (int i = 0; i < MAX_PARTICLES; i++) {
        particle_t *p = &s_particles[i];
        if (p->life <= 0.0f) {
            continue;
        }
        p->pos.x += p->vel.x * dt;
        p->pos.y += p->vel.y * dt;
        p->vel.y += GRAVITY * 0.55f * dt;
        const float damp = fmaxf(0.0f, 1.0f - p->drag * dt);
        p->vel.x *= damp;
        p->vel.y *= damp;
        p->life -= dt;
    }
}

void fireworks_draw(float t)
{
    /* Night sky vertical gradient in a single quad. */
    const float hue = 226.0f + (s_flash_hue - 226.0f) * s_sky_flash * 0.4f;
    const Color sky_top = ColorFromHSV(hue, 0.65f, 0.10f + s_sky_flash * 0.35f);
    const Color sky_bot = ColorFromHSV(hue, 0.55f, 0.04f + s_sky_flash * 0.175f);
    DrawRectangleGradientV(0, 0, s_width, s_water_y, sky_top, sky_bot);

    /* Harbor water base below the skyline. */
    DrawRectangle(0, s_water_y, s_width, s_height - s_water_y, (Color) {
        5, 11, 22, 255
    });

    /* Stars: 2x2 quads instead of 36-triangle circles make them ~25x cheaper. */
    for (int i = 0; i < MAX_STARS; i++) {
        const float twinkle = 0.5f + 0.5f * sinf(t * s_stars[i].speed + s_stars[i].phase);
        DrawRectangle(s_stars[i].x, s_stars[i].y, 2, 2,
                      Fade(RAYWHITE, 0.2f + 0.5f * twinkle));
    }

    for (int i = 0; i < MAX_ROCKETS; i++) {
        const rocket_t *r = &s_rockets[i];
        if (r->fuse <= 0.0f) {
            continue;
        }
        const Vector2 tail = { r->pos.x - r->vel.x * 0.06f, r->pos.y - r->vel.y * 0.06f };
        DrawLineEx(tail, r->pos, 2.0f, Fade(ORANGE, 0.8f));
        DrawRectangleV((Vector2) {
            r->pos.x - 1.5f, r->pos.y - 1.5f
        },
        (Vector2) {
            3.0f, 3.0f
        }, Fade(RAYWHITE, 0.9f));
    }

    for (int i = 0; i < MAX_PARTICLES; i++) {
        const particle_t *p = &s_particles[i];
        if (p->life <= 0.0f) {
            continue;
        }
        const float alpha = p->life / p->max_life;
        const Vector2 tail = { p->pos.x - p->vel.x * 0.05f, p->pos.y - p->vel.y * 0.05f };
        DrawLineEx(tail, p->pos, 1.5f, Fade(p->color, alpha * 0.5f));
        const float size = p->radius * 2.0f;
        DrawRectangleV((Vector2) {
            p->pos.x - p->radius, p->pos.y - p->radius
        },
        (Vector2) {
            size, size
        }, Fade(p->color, alpha));

        /* Shimmering reflection of high sparks on the harbor water. */
        if ((p->pos.y < (float)s_water_y) && (alpha > 0.25f) && ((i & 1) == 0)) {
            const float ry = (float)s_water_y + ((float)s_water_y - p->pos.y) * 0.22f;
            if (ry < (float)s_height) {
                const float wave = sinf(t * 5.0f + ry * 0.4f) * 2.5f;
                DrawRectangleV((Vector2) {
                    p->pos.x + wave - 2.0f, ry
                },
                (Vector2) {
                    4.0f, 1.0f
                }, Fade(p->color, alpha * 0.30f));
            }
        }
    }

    /* City skyline + warm lit windows + reflected window glints in the water. */
    for (int i = 0; i < s_building_count; i++) {
        const building_t *b = &s_buildings[i];
        DrawRectangle(b->x, s_water_y - b->h, b->w, b->h, s_silhouette);
        DrawRectangle(b->x, s_water_y, b->w, (b->h / 4) + 4, (Color) {
            4, 8, 16, 170
        });

        for (int k = 0; k < b->window_count; k++) {
            const window_t *win = &b->windows[k];
            const float glow = 0.35f + 0.35f * sinf(t * 0.6f + win->phase);
            const Color wc = Fade(s_window_color, glow);
            DrawRectangle(win->x, win->y, 2, 3, wc);

            const int rwy = s_water_y + (s_water_y - win->y) / 3;
            if (rwy < s_height) {
                const float shimmer_dx = sinf(t * 3.0f + (float)k + (float)i) * 1.5f;
                DrawRectangleV((Vector2) {
                    (float)win->x + shimmer_dx, (float)rwy
                },
                (Vector2) {
                    3.0f, 1.0f
                }, Fade(wc, 0.38f));
            }
        }
    }

    /* Subtle shoreline divider. */
    DrawRectangle(0, s_water_y, s_width, 1, (Color) {
        60, 100, 130, 80
    });

    if ((t >= 0.0f) && (t < 4.0f)) {
        const int w = MeasureText("raylib fireworks", 28);
        DrawText("raylib fireworks", (s_width - w) / 2, 84, 28,
                 Fade(RAYWHITE, 1.0f - t / 4.0f));
    } else {
        DrawText("raylib fireworks", 8, 6, 12, Fade(RAYWHITE, 0.45f));
    }

    const char *fps = TextFormat("%d fps", GetFPS());
    const int fw = MeasureText(fps, 10);
    DrawText(fps, s_width - fw - 6, 6, 10, Fade(RAYWHITE, 0.45f));
}
