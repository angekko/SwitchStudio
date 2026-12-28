#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <switch.h>
#include "studio_config.h"
#include "ui_gfx.h"

const char *live_tab_input(u64 down, bool up, bool dn, bool touching, int edge, int x, int y, bool poll, bool mic,
                           StudioConfig *cfg, bool *cfg_changed);
void live_tab_draw(UiGfx *ui, bool mic, const StudioConfig *cfg, int32_t peak, int fps); // peak: how loud the microphone is now
