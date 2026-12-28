#include "ui_list.h"
#include <stdlib.h>

enum { F_UP = 0, F_DOWN, F_SCROLL, F_SLIDE, F_OUTSIDE };

static int last_pos(const UiList *l) { return l->content > l->h ? l->content - l->h : 0; }

static int inside(const UiList *l, int p) { return p < 0 ? 0 : p > last_pos(l) ? last_pos(l) : p; }

void ui_list_show(UiList *l, int top, int h) {
    const int peek = 64;
    if (l->target < top + h + peek - l->h) l->target = top + h + peek - l->h;
    if (l->target > top - peek)            l->target = top - peek;
    l->target = inside(l, l->target);
}

UiTouch ui_list_touch(UiList *l, bool touching, int edge, int x, int y) {
    if (!touching) {
        bool tap = l->finger == F_DOWN && edge < 0; // Left while another tab was open: not a tap here
        l->finger = F_UP;
        return tap ? UI_TOUCH_TAP : UI_TOUCH_NONE;
    }
    l->lx = x;
    if (edge > 0) {
        l->finger = ui_pt_in_rect(x, y, l->x, l->y, l->w, l->h) ? F_DOWN : F_OUTSIDE;
        l->sx     = x;
        l->sy     = y;
        l->start  = (int)l->pos;
    }
    int dx = abs(x - l->sx), dy = abs(y - l->sy);
    if (l->finger == F_DOWN && (dx > 12 || dy > 12)) l->finger = dy >= dx ? F_SCROLL : F_SLIDE;
    if (l->finger == F_SCROLL) l->pos = (float)(l->target = inside(l, l->start + l->sy - y));
    return l->finger == F_SLIDE ? UI_TOUCH_SLIDE : UI_TOUCH_NONE;
}

int ui_list_touched(const UiList *l) { return l->start + l->sy - l->y; }

int ui_list_begin(UiGfx *g, UiList *l) {
    l->target = inside(l, l->target); // The content may have become shorter
    float d = (float)l->target - l->pos;
    l->pos = d > -1.0f && d < 1.0f ? (float)l->target : l->pos + d * 0.28f;
    SDL_Rect r = { l->x - 2, l->y, l->w + 4, l->h };
    SDL_RenderSetClipRect(g->renderer, &r);
    return l->y - (int)l->pos;
}

void ui_list_end(UiGfx *g, UiList *l, UiColor behind) {
    int pos = (int)l->pos, last = last_pos(l);
    if (pos > 0)    ui_fill_vfade(g, l->x - 2, l->y, l->w + 4, pos < 28 ? pos : 28, behind, false);
    if (pos < last) ui_fill_vfade(g, l->x - 2, l->y + l->h - 56, l->w + 4, 56, behind, true);
    SDL_RenderSetClipRect(g->renderer, NULL);
    if (last > 0) {
        int bar = l->h * l->h / l->content;
        ui_fill_rrect(g, l->x + l->w + 8, l->y, 4, l->h, 2, COL_SURFACE);
        ui_fill_rrect(g, l->x + l->w + 8, l->y + (l->h - bar) * pos / last, 4, bar, 2, (UiColor){ 78, 98, 134, 255 });
    }
}
