#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The console's own recorder picks 30 or 60 fps from three system settings, which Atmosphere
// lets us override in system_settings.ini. They are read when the console starts.
#define SYSFPS_SECTION      "am.debug"
#define SYSFPS_KEY_FPS      "continuous_recording_fps"
#define SYSFPS_KEY_BITRATE  "continuous_recording_video_bit_rate"
#define SYSFPS_KEY_IDR      "continuous_recording_key_frame_count"

#define SYSFPS_INI          "sdmc:/atmosphere/config/system_settings.ini"
// Some packs copy this file over the one above at every boot (hekate "system_settings=cfw").
#define SYSFPS_INI_CFW      "sdmc:/atmosphere/config/cfw_system_settings.ini"

#define SYSFPS_30_KBPS 5000u
#define SYSFPS_60_KBPS 7864u // 0x780000

typedef struct { uint32_t fps, bitrate, idr; } SysFps; // 0 = not set in the file

// Reads the three values from the text of a system_settings.ini.
void sysfps_parse(const char *text, size_t len, SysFps *out);

// Writes the same text to out with the three values set for 60 fps, or removed (30 fps, console default).
// Every other line is kept byte for byte. Returns false when out is too small.
bool sysfps_edit(const char *text, size_t len, bool sixty, char *out, size_t cap, size_t *out_len);
