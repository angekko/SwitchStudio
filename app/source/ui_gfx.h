#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <SDL.h>
#include <SDL_ttf.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UI_SCREEN_W 1280
#define UI_SCREEN_H 720

typedef enum {
    FONT_XL = 0, // 26px titles
    FONT_LG = 1, // 20px section headers
    FONT_MD = 2, // 17px body / option labels
    FONT_SM = 3, // 14px secondary / pills / hints
    FONT_XS = 4, // 12px metadata / timestamps
    FONT_COUNT
} UiFontId;

typedef struct {
    uint8_t r, g, b, a;
} UiColor;

// Switch OLED Neon Dark Studio Palette
static const UiColor COL_BG          = {  10,  13,  20, 255 };
static const UiColor COL_HEADER      = {  14,  19,  30, 255 };
static const UiColor COL_FOOTER      = {  13,  17,  27, 255 };
static const UiColor COL_CARD        = {  20,  27,  42, 255 };
static const UiColor COL_CARD_HI     = {  28,  39,  62, 255 };
static const UiColor COL_SURFACE     = {  14,  19,  31, 255 };
static const UiColor COL_BORDER      = {  40,  53,  79, 255 };
static const UiColor COL_BORDER_HI   = {  34, 211, 238, 255 };
static const UiColor COL_CYAN        = {  34, 211, 238, 255 };
static const UiColor COL_CYAN_DARK   = {  14,  68,  86, 255 };
static const UiColor COL_CORAL       = { 255,  59,  92, 255 };
static const UiColor COL_CORAL_DARK  = {  94,  22,  39, 255 };
static const UiColor COL_GREEN       = {  34, 197,  94, 255 };
static const UiColor COL_GREEN_DARK  = {  18,  66,  42, 255 };
static const UiColor COL_AMBER       = { 245, 158,  11, 255 };
static const UiColor COL_AMBER_DARK  = {  84,  54,  14, 255 };
static const UiColor COL_TEXT        = { 243, 246, 251, 255 };
static const UiColor COL_MUTED       = { 148, 163, 189, 255 };
static const UiColor COL_DIM         = {  90, 105, 134, 255 };
static const UiColor COL_WHITE       = { 255, 255, 255, 255 };
static const UiColor COL_BLACK       = {   0,   0,   0, 255 };

typedef struct {
    SDL_Window   *window;
    SDL_Renderer *renderer;
    TTF_Font     *fonts[FONT_COUNT];

    // Pre-baked supersampled AA GPU primitives
    SDL_Texture  *tex_rrect_fill;
    SDL_Texture  *tex_rrect_border;
    SDL_Texture  *tex_circle;
    SDL_Texture  *tex_vfade_down; // transparent top -> opaque bottom
    SDL_Texture  *tex_vfade_up;   // opaque top -> transparent bottom
    SDL_Texture  *tex_logo;       // embedded rounded SwitchStudio icon
    bool          pl_initialized;
} UiGfx;

bool ui_gfx_init(UiGfx *g);
void ui_gfx_shutdown(UiGfx *g);

void ui_begin_frame(UiGfx *g, UiColor clear_col);
void ui_end_frame(UiGfx *g);

// Basic GPU-accelerated AA shapes
void ui_fill_rect(UiGfx *g, int x, int y, int w, int h, UiColor c);
void ui_fill_rrect(UiGfx *g, int x, int y, int w, int h, int radius, UiColor c);
void ui_stroke_rrect(UiGfx *g, int x, int y, int w, int h, int radius, UiColor c);
void ui_fill_circle(UiGfx *g, int cx, int cy, int radius, UiColor c);
void ui_fill_hgrad(UiGfx *g, int x, int y, int w, int h, UiColor left, UiColor right);
void ui_fill_vfade(UiGfx *g, int x, int y, int w, int h, UiColor c, bool opaque_bottom);

// Cached crisp Switch system font rendering (full UTF-8 PT-BR support)
int  ui_text_width(UiGfx *g, UiFontId fid, const char *text);
int  ui_text_height(UiGfx *g, UiFontId fid);
void ui_text(UiGfx *g, UiFontId fid, int x, int y, UiColor c, const char *text);
void ui_text_right(UiGfx *g, UiFontId fid, int right_x, int y, UiColor c, const char *text);
void ui_text_center(UiGfx *g, UiFontId fid, int cx, int y, UiColor c, const char *text);
void ui_text_mid(UiGfx *g, UiFontId fid, int x, int cy, UiColor c, const char *text);
void ui_text_mid_right(UiGfx *g, UiFontId fid, int right_x, int cy, UiColor c, const char *text);
void ui_text_center_xy(UiGfx *g, UiFontId fid, int cx, int cy, UiColor c, const char *text);
void ui_text_clipped(UiGfx *g, UiFontId fid, int x, int y, int max_w, UiColor c, const char *text);
void ui_text_clipped_mid(UiGfx *g, UiFontId fid, int x, int cy, int max_w, UiColor c, const char *text);
void ui_text_wrap(UiGfx *g, UiFontId fid, int x, int y, int max_w, int lines, UiColor c, const char *text);

// Studio UI components
void ui_draw_card(UiGfx *g, int x, int y, int w, int h, int r, bool focused);
void ui_draw_toggle(UiGfx *g, int x, int y, bool on, bool focused);
void ui_draw_slider(UiGfx *g, int x, int y, int w, float frac, UiColor fill_col, bool focused);
int  ui_draw_pill(UiGfx *g, int x, int y, UiFontId fid, const char *text, UiColor bg, UiColor fg);
int  ui_draw_pill_h(UiGfx *g, int x, int y, int h, UiFontId fid, const char *text, UiColor bg, UiColor border, UiColor fg);
void ui_draw_action_btn(UiGfx *g, int x, int y, int w, int h, int r, UiFontId fid,
                        const char *key, const char *label, UiColor bg, UiColor border, UiColor fg);
int  ui_draw_btn_hint(UiGfx *g, int x, int y, const char *btn, const char *label);
void ui_draw_play_triangle(UiGfx *g, int cx, int cy, int size, UiColor c);
void ui_draw_pause_bars(UiGfx *g, int cx, int cy, int size, UiColor c);
void ui_draw_mic_icon(UiGfx *g, int cx, int cy, UiColor c);
void ui_draw_row(UiGfx *g, int x, int y, int w, int h, bool big, bool focused);              // A line of a list; big = one that matters
void ui_draw_keys(UiGfx *g, int cx, int cy, int size, const char *keys);                      // "L+R+↑" as buttons to press together
void ui_draw_step(UiGfx *g, int x, int cy, int max_w, const char *num, const char *text);

static inline UiColor ui_alpha(UiColor c, uint8_t a) {
    c.a = a;
    return c;
}

static inline bool ui_pt_in_rect(int px, int py, int x, int y, int w, int h) {
    return px >= x && px < (x + w) && py >= y && py < (y + h);
}

#ifdef __cplusplus
}
#endif
