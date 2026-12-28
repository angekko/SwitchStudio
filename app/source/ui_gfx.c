#include "ui_gfx.h"
#include "icon_data.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL_image.h>
#include <switch.h>

// ---------------------------------------------------------------------------
// Fast 320-slot LRU UTF-8 Text Texture Cache (zero per-frame FreeType stalls!)
// ---------------------------------------------------------------------------
#define TEXT_CACHE_SIZE 320

typedef struct {
    uint64_t     key;
    uint32_t     last_used;
    SDL_Texture *tex;
    int          w;
    int          h;
    UiFontId     fid;
    uint8_t      r, g, b;
    char         text[160];
} TextCacheEntry;

static TextCacheEntry g_tcache[TEXT_CACHE_SIZE];
static uint32_t       g_tcache_tick = 1;

static uint64_t fnv1a_hash(UiFontId fid, UiColor c, const char *s) {
    uint64_t h = 14695981039346656037ULL;
    h ^= (uint64_t)fid; h *= 1099511628211ULL;
    h ^= (uint64_t)c.r; h *= 1099511628211ULL;
    h ^= (uint64_t)c.g; h *= 1099511628211ULL;
    h ^= (uint64_t)c.b; h *= 1099511628211ULL;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static void text_cache_clear(void) {
    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        if (g_tcache[i].tex) {
            SDL_DestroyTexture(g_tcache[i].tex);
            g_tcache[i].tex = NULL;
        }
        g_tcache[i].key = 0;
        g_tcache[i].last_used = 0;
    }
    g_tcache_tick = 1;
}

static TextCacheEntry *text_cache_get(UiGfx *g, UiFontId fid, UiColor c, const char *text) {
    if (!g || !g->renderer || fid < 0 || fid >= FONT_COUNT || !g->fonts[fid] || !text || !text[0]) {
        return NULL;
    }
    uint64_t key = fnv1a_hash(fid, c, text);
    g_tcache_tick++;

    int empty_slot = -1;
    int lru_slot   = 0;
    uint32_t lru_tick = 0xFFFFFFFFU;

    for (int i = 0; i < TEXT_CACHE_SIZE; i++) {
        if (g_tcache[i].key == key &&
            g_tcache[i].fid == fid &&
            g_tcache[i].r == c.r && g_tcache[i].g == c.g && g_tcache[i].b == c.b &&
            strncmp(g_tcache[i].text, text, sizeof(g_tcache[i].text) - 1) == 0) {
            g_tcache[i].last_used = g_tcache_tick;
            return &g_tcache[i];
        }
        if (g_tcache[i].key == 0 && empty_slot < 0) {
            empty_slot = i;
        }
        if (g_tcache[i].last_used < lru_tick) {
            lru_tick = g_tcache[i].last_used;
            lru_slot = i;
        }
    }

    int slot = (empty_slot >= 0) ? empty_slot : lru_slot;
    if (g_tcache[slot].tex) {
        SDL_DestroyTexture(g_tcache[slot].tex);
        g_tcache[slot].tex = NULL;
    }

    SDL_Color sc = { c.r, c.g, c.b, 255 };
    SDL_Surface *surf = TTF_RenderUTF8_Blended(g->fonts[fid], text, sc);
    if (!surf) return NULL;

    SDL_Texture *tex = SDL_CreateTextureFromSurface(g->renderer, surf);
    int w = surf->w;
    int h = surf->h;
    SDL_FreeSurface(surf);
    if (!tex) return NULL;

    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);

    g_tcache[slot].key       = key;
    g_tcache[slot].last_used = g_tcache_tick;
    g_tcache[slot].tex       = tex;
    g_tcache[slot].w         = w;
    g_tcache[slot].h         = h;
    g_tcache[slot].fid       = fid;
    g_tcache[slot].r         = c.r;
    g_tcache[slot].g         = c.g;
    g_tcache[slot].b         = c.b;
    strncpy(g_tcache[slot].text, text, sizeof(g_tcache[slot].text) - 1);
    g_tcache[slot].text[sizeof(g_tcache[slot].text) - 1] = '\0';
    return &g_tcache[slot];
}

// ---------------------------------------------------------------------------
// 4x4 Supersampled SDF Primitive Texture Generators (Zero Jagged Edges!)
// ---------------------------------------------------------------------------
static SDL_Texture *make_rgba_texture(SDL_Renderer *ren, int w, int h, const uint32_t *pixels) {
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (!tex) return NULL;
    SDL_UpdateTexture(tex, NULL, pixels, w * (int)sizeof(uint32_t));
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    return tex;
}

static float sdf_rounded_box(float px, float py, float bx, float by, float r) {
    float qx = fabsf(px) - bx + r;
    float qy = fabsf(py) - by + r;
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(ox * ox + oy * oy);
    float inside  = (qx > qy ? qx : qy);
    if (inside > 0.0f) inside = 0.0f;
    return outside + inside - r;
}

// 48x48 9-slice rounded box: corner patch = 16x16, center stretch = 16x16
static SDL_Texture *create_rrect_texture(SDL_Renderer *ren, bool border_only) {
    const int S = 48;
    const float half = S * 0.5f;
    const float radius = 15.0f;
    const float border_w = 1.8f;
    uint32_t px[48 * 48];

    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            float cov = 0.0f;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    float fx = ((float)x + (sx + 0.5f) * 0.25f) - half;
                    float fy = ((float)y + (sy + 0.5f) * 0.25f) - half;
                    float d = sdf_rounded_box(fx, fy, half - 0.5f, half - 0.5f, radius);
                    if (border_only) {
                        if (d <= 0.0f && d >= -border_w) cov += 1.0f;
                    } else {
                        if (d <= 0.0f) cov += 1.0f;
                    }
                }
            }
            uint8_t a = (uint8_t)(cov * (255.0f / 16.0f) + 0.5f);
            px[y * S + x] = ((uint32_t)a << 24) | 0x00FFFFFFU;
        }
    }
    return make_rgba_texture(ren, S, S, px);
}

static SDL_Texture *create_circle_texture(SDL_Renderer *ren) {
    const int S = 48;
    const float half = S * 0.5f;
    const float r = half - 1.0f;
    uint32_t px[48 * 48];

    for (int y = 0; y < S; y++) {
        for (int x = 0; x < S; x++) {
            float cov = 0.0f;
            for (int sy = 0; sy < 4; sy++) {
                for (int sx = 0; sx < 4; sx++) {
                    float fx = ((float)x + (sx + 0.5f) * 0.25f) - half;
                    float fy = ((float)y + (sy + 0.5f) * 0.25f) - half;
                    if (fx * fx + fy * fy <= r * r) cov += 1.0f;
                }
            }
            uint8_t a = (uint8_t)(cov * (255.0f / 16.0f) + 0.5f);
            px[y * S + x] = ((uint32_t)a << 24) | 0x00FFFFFFU;
        }
    }
    return make_rgba_texture(ren, S, S, px);
}

static SDL_Texture *create_vfade_texture(SDL_Renderer *ren, bool opaque_bottom) {
    const int H = 64;
    uint32_t px[64];
    for (int y = 0; y < H; y++) {
        float t = (float)y / (float)(H - 1);
        float a_f = opaque_bottom ? (t * t) : ((1.0f - t) * (1.0f - t));
        uint8_t a = (uint8_t)(a_f * 255.0f + 0.5f);
        px[y] = ((uint32_t)a << 24) | 0x00FFFFFFU;
    }
    return make_rgba_texture(ren, 1, H, px);
}

static SDL_Texture *create_rounded_logo_texture(SDL_Renderer *ren) {
    SDL_RWops *rw = SDL_RWFromConstMem(k_studio_icon_jpg, (int)sizeof(k_studio_icon_jpg));
    if (!rw) return NULL;
    SDL_Surface *raw = IMG_Load_RW(rw, 1);
    if (!raw) return NULL;

    SDL_Surface *rgba = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ABGR8888, 0);
    SDL_FreeSurface(raw);
    if (!rgba) return NULL;

    int w = rgba->w, h = rgba->h;
    float hw = w * 0.5f, hh = h * 0.5f;
    float r = w * 0.20f;
    uint32_t *pix = (uint32_t *)rgba->pixels;
    int pitch_px = rgba->pitch / 4;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float d = sdf_rounded_box((float)x + 0.5f - hw, (float)y + 0.5f - hh, hw - 1.0f, hh - 1.0f, r);
            float alpha = 1.0f;
            if (d > 0.75f) alpha = 0.0f;
            else if (d > -0.75f) alpha = 0.5f - (d / 1.5f);
            uint32_t p = pix[y * pitch_px + x];
            uint8_t a = (uint8_t)(alpha * 255.0f + 0.5f);
            pix[y * pitch_px + x] = (p & 0x00FFFFFFU) | ((uint32_t)a << 24);
        }
    }

    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, rgba);
    SDL_FreeSurface(rgba);
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    return tex;
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------
bool ui_gfx_init(UiGfx *g) {
    if (!g) return false;
    memset(g, 0, sizeof(*g));
    memset(g_tcache, 0, sizeof(g_tcache));

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) return false;
    if (TTF_Init() != 0) {
        SDL_Quit();
        return false;
    }
    IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    g->window = SDL_CreateWindow("SwitchStudio",
                                 SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                 UI_SCREEN_W, UI_SCREEN_H, SDL_WINDOW_SHOWN);
    if (!g->window) {
        ui_gfx_shutdown(g);
        return false;
    }

    g->renderer = SDL_CreateRenderer(g->window, -1,
                                     SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!g->renderer) {
        g->renderer = SDL_CreateRenderer(g->window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!g->renderer) {
        ui_gfx_shutdown(g);
        return false;
    }

    SDL_RenderSetLogicalSize(g->renderer, UI_SCREEN_W, UI_SCREEN_H);
    SDL_SetRenderDrawBlendMode(g->renderer, SDL_BLENDMODE_BLEND);

    // Load native Nintendo Switch system font via pl:u
    if (R_SUCCEEDED(plInitialize(PlServiceType_User))) {
        g->pl_initialized = true;
        PlFontData font_data;
        memset(&font_data, 0, sizeof(font_data));
        if (R_SUCCEEDED(plGetSharedFontByType(&font_data, PlSharedFontType_Standard)) &&
            font_data.address && font_data.size > 0) {
            static const int k_sizes[FONT_COUNT] = { 26, 20, 17, 14, 12 };
            for (int i = 0; i < FONT_COUNT; i++) {
                SDL_RWops *rw = SDL_RWFromConstMem(font_data.address, (int)font_data.size);
                if (rw) {
                    g->fonts[i] = TTF_OpenFontRW(rw, 1, k_sizes[i]);
                    if (g->fonts[i]) {
                        TTF_SetFontHinting(g->fonts[i], TTF_HINTING_LIGHT);
                    }
                }
            }
        }
    }

    g->tex_rrect_fill   = create_rrect_texture(g->renderer, false);
    g->tex_rrect_border = create_rrect_texture(g->renderer, true);
    g->tex_circle       = create_circle_texture(g->renderer);
    g->tex_vfade_down   = create_vfade_texture(g->renderer, true);
    g->tex_vfade_up     = create_vfade_texture(g->renderer, false);
    g->tex_logo         = create_rounded_logo_texture(g->renderer);

    return true;
}

void ui_gfx_shutdown(UiGfx *g) {
    if (!g) return;
    text_cache_clear();

    if (g->tex_logo)         SDL_DestroyTexture(g->tex_logo);
    if (g->tex_vfade_up)     SDL_DestroyTexture(g->tex_vfade_up);
    if (g->tex_vfade_down)   SDL_DestroyTexture(g->tex_vfade_down);
    if (g->tex_circle)       SDL_DestroyTexture(g->tex_circle);
    if (g->tex_rrect_border) SDL_DestroyTexture(g->tex_rrect_border);
    if (g->tex_rrect_fill)   SDL_DestroyTexture(g->tex_rrect_fill);

    for (int i = 0; i < FONT_COUNT; i++) {
        if (g->fonts[i]) TTF_CloseFont(g->fonts[i]);
    }
    if (g->pl_initialized) plExit();

    if (g->renderer) SDL_DestroyRenderer(g->renderer);
    if (g->window)   SDL_DestroyWindow(g->window);

    IMG_Quit();
    TTF_Quit();
    SDL_Quit();
    memset(g, 0, sizeof(*g));
}

void ui_begin_frame(UiGfx *g, UiColor clear_col) {
    SDL_SetRenderDrawColor(g->renderer, clear_col.r, clear_col.g, clear_col.b, clear_col.a);
    SDL_RenderClear(g->renderer);
}

void ui_end_frame(UiGfx *g) {
    SDL_RenderPresent(g->renderer);
}

// ---------------------------------------------------------------------------
// 9-Slice GPU Primitive Drawing
// ---------------------------------------------------------------------------
static void draw_9slice(SDL_Renderer *ren, SDL_Texture *tex,
                        int x, int y, int w, int h, int radius, UiColor c) {
    if (!tex || w <= 0 || h <= 0 || c.a == 0) return;

    int r = radius;
    if (r < 1) r = 1;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r < 1) r = 1;

    SDL_SetTextureColorMod(tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(tex, c.a);

    const int cs = 16; // corner patch size in 48x48 source texture
    int cw = w - 2 * r;
    int ch = h - 2 * r;

    // 4 Corners
    SDL_Rect sTL = { 0, 0, cs, cs },          dTL = { x, y, r, r };
    SDL_Rect sTR = { 48 - cs, 0, cs, cs },    dTR = { x + w - r, y, r, r };
    SDL_Rect sBL = { 0, 48 - cs, cs, cs },    dBL = { x, y + h - r, r, r };
    SDL_Rect sBR = { 48 - cs, 48 - cs, cs, cs }, dBR = { x + w - r, y + h - r, r, r };
    SDL_RenderCopy(ren, tex, &sTL, &dTL);
    SDL_RenderCopy(ren, tex, &sTR, &dTR);
    SDL_RenderCopy(ren, tex, &sBL, &dBL);
    SDL_RenderCopy(ren, tex, &sBR, &dBR);

    // Top & Bottom edges
    if (cw > 0) {
        SDL_Rect sT = { cs, 0, 48 - 2 * cs, cs },       dT = { x + r, y, cw, r };
        SDL_Rect sB = { cs, 48 - cs, 48 - 2 * cs, cs }, dB = { x + r, y + h - r, cw, r };
        SDL_RenderCopy(ren, tex, &sT, &dT);
        SDL_RenderCopy(ren, tex, &sB, &dB);
    }

    // Left & Right edges
    if (ch > 0) {
        SDL_Rect sL = { 0, cs, cs, 48 - 2 * cs },       dL = { x, y + r, r, ch };
        SDL_Rect sR = { 48 - cs, cs, cs, 48 - 2 * cs }, dR = { x + w - r, y + r, r, ch };
        SDL_RenderCopy(ren, tex, &sL, &dL);
        SDL_RenderCopy(ren, tex, &sR, &dR);
    }

    // Center fill
    if (cw > 0 && ch > 0) {
        SDL_Rect sC = { cs, cs, 48 - 2 * cs, 48 - 2 * cs };
        SDL_Rect dC = { x + r, y + r, cw, ch };
        SDL_RenderCopy(ren, tex, &sC, &dC);
    }
}

void ui_fill_rect(UiGfx *g, int x, int y, int w, int h, UiColor c) {
    if (w <= 0 || h <= 0 || c.a == 0) return;
    SDL_SetRenderDrawColor(g->renderer, c.r, c.g, c.b, c.a);
    SDL_Rect r = { x, y, w, h };
    SDL_RenderFillRect(g->renderer, &r);
}

void ui_fill_rrect(UiGfx *g, int x, int y, int w, int h, int radius, UiColor c) {
    if (radius <= 0) {
        ui_fill_rect(g, x, y, w, h, c);
        return;
    }
    draw_9slice(g->renderer, g->tex_rrect_fill, x, y, w, h, radius, c);
}

void ui_stroke_rrect(UiGfx *g, int x, int y, int w, int h, int radius, UiColor c) {
    draw_9slice(g->renderer, g->tex_rrect_border, x, y, w, h, radius, c);
}

void ui_fill_circle(UiGfx *g, int cx, int cy, int radius, UiColor c) {
    if (!g->tex_circle || radius <= 0 || c.a == 0) return;
    SDL_SetTextureColorMod(g->tex_circle, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(g->tex_circle, c.a);
    SDL_Rect dst = { cx - radius, cy - radius, radius * 2, radius * 2 };
    SDL_RenderCopy(g->renderer, g->tex_circle, NULL, &dst);
}

void ui_fill_hgrad(UiGfx *g, int x, int y, int w, int h, UiColor left, UiColor right) {
    if (w <= 0 || h <= 0) return;
    // Fast 32-band GPU gradient (visually smooth across 1280px, <0.05ms)
    const int steps = (w < 32) ? w : 32;
    for (int i = 0; i < steps; i++) {
        int x0 = x + (i * w) / steps;
        int x1 = x + ((i + 1) * w) / steps;
        float t = (steps > 1) ? ((float)i / (float)(steps - 1)) : 0.0f;
        uint8_t r = (uint8_t)(left.r + (right.r - left.r) * t);
        uint8_t gg = (uint8_t)(left.g + (right.g - left.g) * t);
        uint8_t b = (uint8_t)(left.b + (right.b - left.b) * t);
        uint8_t a = (uint8_t)(left.a + (right.a - left.a) * t);
        SDL_SetRenderDrawColor(g->renderer, r, gg, b, a);
        SDL_Rect band = { x0, y, x1 - x0, h };
        SDL_RenderFillRect(g->renderer, &band);
    }
}

void ui_fill_vfade(UiGfx *g, int x, int y, int w, int h, UiColor c, bool opaque_bottom) {
    SDL_Texture *tex = opaque_bottom ? g->tex_vfade_down : g->tex_vfade_up;
    if (!tex || w <= 0 || h <= 0 || c.a == 0) return;
    SDL_SetTextureColorMod(tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(tex, c.a);
    SDL_Rect dst = { x, y, w, h };
    SDL_RenderCopy(g->renderer, tex, NULL, &dst);
}

// ---------------------------------------------------------------------------
// Typography
// ---------------------------------------------------------------------------
int ui_text_width(UiGfx *g, UiFontId fid, const char *text) {
    if (!g || fid < 0 || fid >= FONT_COUNT || !g->fonts[fid] || !text || !text[0]) return 0;
    int w = 0, h = 0;
    TTF_SizeUTF8(g->fonts[fid], text, &w, &h);
    return w;
}

int ui_text_height(UiGfx *g, UiFontId fid) {
    if (!g || fid < 0 || fid >= FONT_COUNT || !g->fonts[fid]) return 16;
    return TTF_FontHeight(g->fonts[fid]);
}

void ui_text(UiGfx *g, UiFontId fid, int x, int y, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { x, y, e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_right(UiGfx *g, UiFontId fid, int right_x, int y, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { right_x - e->w, y, e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_center(UiGfx *g, UiFontId fid, int cx, int y, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { cx - (e->w / 2), y, e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_mid(UiGfx *g, UiFontId fid, int x, int cy, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { x, cy - (e->h / 2), e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_mid_right(UiGfx *g, UiFontId fid, int right_x, int cy, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { right_x - e->w, cy - (e->h / 2), e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_center_xy(UiGfx *g, UiFontId fid, int cx, int cy, UiColor c, const char *text) {
    TextCacheEntry *e = text_cache_get(g, fid, c, text);
    if (!e || !e->tex) return;
    SDL_SetTextureAlphaMod(e->tex, c.a);
    SDL_Rect dst = { cx - (e->w / 2), cy - (e->h / 2), e->w, e->h };
    SDL_RenderCopy(g->renderer, e->tex, NULL, &dst);
}

void ui_text_clipped(UiGfx *g, UiFontId fid, int x, int y, int max_w, UiColor c, const char *text) {
    if (!text || !text[0] || max_w <= 0) return;
    if (ui_text_width(g, fid, text) <= max_w) {
        ui_text(g, fid, x, y, c, text);
        return;
    }
    char buf[160];
    size_t len = strlen(text);
    if (len >= sizeof(buf) - 4) len = sizeof(buf) - 4;
    memcpy(buf, text, len);
    buf[len] = '\0';

    while (len > 2) {
        // Step back cleanly across UTF-8 continuation bytes
        len--;
        while (len > 0 && ((uint8_t)buf[len] & 0xC0) == 0x80) len--;
        buf[len] = '\0';
        char cand[164];
        snprintf(cand, sizeof(cand), "%s...", buf);
        if (ui_text_width(g, fid, cand) <= max_w) {
            ui_text(g, fid, x, y, c, cand);
            return;
        }
    }
    ui_text(g, fid, x, y, c, "...");
}

void ui_text_clipped_mid(UiGfx *g, UiFontId fid, int x, int cy, int max_w, UiColor c, const char *text) {
    if (!text || !text[0] || max_w <= 0) return;
    if (ui_text_width(g, fid, text) <= max_w) {
        ui_text_mid(g, fid, x, cy, c, text);
        return;
    }
    char buf[160];
    size_t len = strlen(text);
    if (len >= sizeof(buf) - 4) len = sizeof(buf) - 4;
    memcpy(buf, text, len);
    buf[len] = '\0';

    while (len > 2) {
        len--;
        while (len > 0 && ((uint8_t)buf[len] & 0xC0) == 0x80) len--;
        buf[len] = '\0';
        char cand[164];
        snprintf(cand, sizeof(cand), "%s...", buf);
        if (ui_text_width(g, fid, cand) <= max_w) {
            ui_text_mid(g, fid, x, cy, c, cand);
            return;
        }
    }
    ui_text_mid(g, fid, x, cy, c, "...");
}

// Breaks at spaces; what does not fit in the last line is cut
void ui_text_wrap(UiGfx *g, UiFontId fid, int x, int y, int max_w, int lines, UiColor c, const char *text) {
    const int step = ui_text_height(g, fid) + 4;
    while (text && *text && lines-- > 0) {
        char line[160];
        size_t fit = 0;
        for (size_t i = 1; lines > 0 && i < sizeof(line); i++) {
            if (text[i] && text[i] != ' ') continue;
            memcpy(line, text, i);
            line[i] = '\0';
            if (fit && ui_text_width(g, fid, line) > max_w) break;
            fit = i;
            if (!text[i]) break;
        }
        if (!fit) { // Last line, or a word longer than the line
            ui_text_clipped(g, fid, x, y, max_w, c, text);
            return;
        }
        memcpy(line, text, fit);
        line[fit] = '\0';
        ui_text_clipped(g, fid, x, y, max_w, c, line);
        text += fit;
        while (*text == ' ') text++;
        y += step;
    }
}

// ---------------------------------------------------------------------------
// Studio UI Widgets
// ---------------------------------------------------------------------------
void ui_draw_card(UiGfx *g, int x, int y, int w, int h, int r, bool focused) {
    if (focused) {
        // Subtle outer cyan glow halo
        ui_fill_rrect(g, x - 2, y - 2, w + 4, h + 4, r + 2, ui_alpha(COL_CYAN, 48));
        ui_fill_rrect(g, x, y, w, h, r, COL_CARD_HI);
        ui_stroke_rrect(g, x, y, w, h, r, COL_CYAN);
    } else {
        ui_fill_rrect(g, x, y, w, h, r, COL_CARD);
        ui_stroke_rrect(g, x, y, w, h, r, COL_BORDER);
    }
}

void ui_draw_toggle(UiGfx *g, int x, int y, bool on, bool focused) {
    const int w = 50, h = 26, r = 13;
    UiColor track = on ? COL_CYAN : (UiColor){ 46, 58, 82, 255 };
    if (focused && on) {
        ui_fill_rrect(g, x - 2, y - 2, w + 4, h + 4, r + 2, ui_alpha(COL_CYAN, 70));
    }
    ui_fill_rrect(g, x, y, w, h, r, track);
    int kx = on ? (x + w - 13) : (x + 13);
    ui_fill_circle(g, kx, y + h / 2, 9, COL_WHITE);
}

void ui_draw_slider(UiGfx *g, int x, int y, int w, float frac, UiColor fill_col, bool focused) {
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    const int th = 8;
    int ty = y - th / 2;

    ui_fill_rrect(g, x, ty, w, th, 4, (UiColor){ 36, 47, 70, 255 });
    int fw = (int)(frac * (float)w + 0.5f);
    if (fw >= 6) {
        ui_fill_rrect(g, x, ty, fw, th, 4, fill_col);
    }

    int kx = x + fw;
    if (kx < x + 6) kx = x + 6;
    if (kx > x + w - 6) kx = x + w - 6;

    if (focused) {
        ui_fill_circle(g, kx, y, 11, ui_alpha(fill_col, 90));
        ui_fill_circle(g, kx, y, 8, COL_WHITE);
    } else {
        ui_fill_circle(g, kx, y, 7, COL_WHITE);
    }
}

int ui_draw_pill(UiGfx *g, int x, int y, UiFontId fid, const char *text, UiColor bg, UiColor fg) {
    int tw = ui_text_width(g, fid, text);
    int th = ui_text_height(g, fid);
    int pw = tw + 20;
    int ph = th + 6;
    ui_fill_rrect(g, x, y, pw, ph, ph / 2, bg);
    ui_text_center_xy(g, fid, x + pw / 2, y + ph / 2, fg, text);
    return pw;
}

int ui_draw_pill_h(UiGfx *g, int x, int y, int h, UiFontId fid, const char *text, UiColor bg, UiColor border, UiColor fg) {
    int tw = ui_text_width(g, fid, text);
    int pw = tw + 22;
    ui_fill_rrect(g, x, y, pw, h, h / 2, bg);
    if (border.a > 0) {
        ui_stroke_rrect(g, x, y, pw, h, h / 2, border);
    }
    ui_text_center_xy(g, fid, x + pw / 2, y + h / 2, fg, text);
    return pw;
}

void ui_draw_action_btn(UiGfx *g, int x, int y, int w, int h, int r, UiFontId fid,
                        const char *key, const char *label, UiColor bg, UiColor border, UiColor fg) {
    ui_fill_rrect(g, x, y, w, h, r, bg);
    if (border.a > 0) {
        ui_stroke_rrect(g, x, y, w, h, r, border);
    }
    int cy = y + h / 2;
    if (key && key[0]) {
        int kw = ui_text_width(g, FONT_XS, key) + 14;
        if (kw < 24) kw = 24;
        const int kh = 22;
        int lw = ui_text_width(g, fid, label);
        const int gap = 10;
        int total_w = kw + gap + lw;
        int sx = x + (w - total_w) / 2;

        ui_fill_rrect(g, sx, cy - kh / 2, kw, kh, kh / 2, (UiColor){ 255, 255, 255, 34 });
        ui_stroke_rrect(g, sx, cy - kh / 2, kw, kh, kh / 2, ui_alpha(fg, 120));
        ui_text_center_xy(g, FONT_XS, sx + kw / 2, cy, fg, key);
        ui_text_mid(g, fid, sx + kw + gap, cy, fg, label);
    } else {
        ui_text_center_xy(g, fid, x + w / 2, cy, fg, label);
    }
}

int ui_draw_btn_hint(UiGfx *g, int x, int y, const char *btn, const char *label) {
    int bw = ui_text_width(g, FONT_XS, btn) + 16;
    if (bw < 26) bw = 26;
    const int bh = 24;
    int cy = y + bh / 2;
    ui_fill_rrect(g, x, y, bw, bh, 12, (UiColor){ 36, 48, 72, 255 });
    ui_stroke_rrect(g, x, y, bw, bh, 12, (UiColor){ 78, 98, 134, 255 });
    ui_text_center_xy(g, FONT_XS, x + bw / 2, cy, COL_TEXT, btn);

    int lx = x + bw + 8;
    ui_text_mid(g, FONT_SM, lx, cy, COL_MUTED, label);
    int lw = ui_text_width(g, FONT_SM, label);
    return lx + lw + 20;
}

void ui_draw_play_triangle(UiGfx *g, int cx, int cy, int size, UiColor c) {
    SDL_SetRenderDrawColor(g->renderer, c.r, c.g, c.b, c.a);
    int half = size / 2;
    int x0 = cx - half + 2;
    int w  = size;
    for (int col = 0; col < w; col++) {
        float frac = 1.0f - ((float)col / (float)w);
        int hh = (int)(frac * (float)half + 0.5f);
        if (hh > 0) {
            SDL_RenderDrawLine(g->renderer, x0 + col, cy - hh, x0 + col, cy + hh);
        }
    }
}

void ui_draw_pause_bars(UiGfx *g, int cx, int cy, int size, UiColor c) {
    int bw = size / 3;
    if (bw < 4) bw = 4;
    int gap = bw / 2 + 2;
    ui_fill_rrect(g, cx - gap - bw, cy - size / 2, bw, size, 2, c);
    ui_fill_rrect(g, cx + gap,      cy - size / 2, bw, size, 2, c);
}

void ui_draw_mic_icon(UiGfx *g, int cx, int cy, UiColor c) {
    // Capsule
    ui_fill_rrect(g, cx - 5, cy - 11, 10, 15, 5, c);
    // Cradle
    ui_fill_rect(g, cx - 8, cy - 1, 2, 6, c);
    ui_fill_rect(g, cx + 6, cy - 1, 2, 6, c);
    ui_fill_rrect(g, cx - 8, cy + 4, 16, 3, 1, c);
    // Stem + base
    ui_fill_rect(g, cx - 1, cy + 7, 2, 4, c);
    ui_fill_rrect(g, cx - 5, cy + 10, 10, 2, 1, c);
}

void ui_draw_row(UiGfx *g, int x, int y, int w, int h, bool big, bool focused) {
    if (focused) {
        ui_fill_rrect(g, x, y, w, h, 14, COL_CARD_HI);
        ui_stroke_rrect(g, x, y, w, h, 14, COL_CYAN);
    } else if (big) {
        ui_fill_rrect(g, x, y, w, h, 14, COL_SURFACE);
        ui_stroke_rrect(g, x, y, w, h, 14, (UiColor){ 32, 44, 66, 255 });
    }
}

void ui_draw_keys(UiGfx *g, int cx, int cy, int size, const char *keys) {
    char name[5][16];
    int  w[5], n = 0, total = 0;
    const int gap = size / 2;
    for (const char *p = keys; *p && n < 5; n++) {
        size_t len = strcspn(p, "+");
        snprintf(name[n], sizeof(name[n]), "%.*s", (int)len, p);
        w[n] = ui_text_width(g, FONT_XL, name[n]) + 28;
        if (w[n] < size) w[n] = size;
        total += w[n] + (n ? gap : 0);
        p += len;
        if (*p == '+') p++;
    }
    int x = cx - total / 2;
    for (int i = 0; i < n; i++) {
        if (i) {
            ui_text_center_xy(g, FONT_LG, x + gap / 2, cy, COL_MUTED, "+");
            x += gap;
        }
        ui_fill_rrect(g, x, cy - size / 2, w[i], size, 14, (UiColor){ 36, 48, 72, 255 });
        ui_stroke_rrect(g, x, cy - size / 2, w[i], size, 14, (UiColor){ 98, 120, 160, 255 });
        ui_text_center_xy(g, FONT_XL, x + w[i] / 2, cy, COL_WHITE, name[i]);
        x += w[i];
    }
}

void ui_draw_step(UiGfx *g, int x, int cy, int max_w, const char *num, const char *text) {
    ui_fill_circle(g, x + 13, cy, 13, COL_CYAN_DARK);
    ui_stroke_rrect(g, x, cy - 13, 26, 26, 13, ui_alpha(COL_CYAN, 170));
    ui_text_center_xy(g, FONT_XS, x + 13, cy, COL_CYAN, num);
    ui_text_clipped_mid(g, FONT_MD, x + 38, cy, max_w - 38, COL_TEXT, text);
}
