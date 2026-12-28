#pragma once

// A list taller than its window. It follows the focus of the controller, and the finger.
#include "ui_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int   x, y, w, h;  // The window
    int   content;     // Height of everything inside
    float pos;         // What is at the top of the window now, on its way to...
    int   target;
    int   finger;      // What the finger is doing (see ui_list_touch)
    int   sx, sy;      // Where it came down
    int   lx;          // Where it is now, sideways
    int   start;       // pos when it came down
} UiList;

typedef enum { UI_TOUCH_NONE, UI_TOUCH_TAP, UI_TOUCH_SLIDE } UiTouch; // TAP = came down and up in place; SLIDE = moving sideways

void    ui_list_show(UiList *l, int top, int h);                              // Keep this part in sight, and a bit of what is next to it
UiTouch ui_list_touch(UiList *l, bool touching, int edge, int x, int y);      // edge: +1 = the finger came down now, -1 = it left now
int     ui_list_touched(const UiList *l);                                     // Which height of the content the finger came down on
int     ui_list_begin(UiGfx *g, UiList *l);                                   // Gives the screen y where the content starts
void    ui_list_end(UiGfx *g, UiList *l, UiColor behind);

#ifdef __cplusplus
}
#endif
