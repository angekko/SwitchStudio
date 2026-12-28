#pragma once
#include <stdbool.h>

// 30 or 60 fps for recordings and lives. The choice lives in Atmosphere's system_settings.ini
// and the console only reads it when it starts.

void fps_setting_recover(void);        // Finishes a change that was cut in the middle (call once, when the app opens)
int  fps_setting_saved(void);          // What the files say for the next start: 30 or 60
bool fps_setting_write(bool sixty);    // Everything else in the files is kept; the first original is kept as a copy
