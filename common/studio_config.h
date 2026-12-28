#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STUDIO_DIR_CONFIG    "sdmc:/config/switchstudio"
#define STUDIO_CONFIG_PATH   "sdmc:/config/switchstudio/config.ini"
#define STUDIO_LOG_PATH      "sdmc:/config/switchstudio/status.log"
#define STUDIO_REPORT_PATH   "sdmc:/config/switchstudio/capture_report.log"
#define STUDIO_DIR_VIDEOS    "sdmc:/videos"
#define STUDIO_DIR_OUTPUT    "sdmc:/videos/SwitchStudio"

typedef enum {
    STUDIO_COMBO_L_R_UP = 0,       // L + R + DPad Up (default, no Tesla conflict)
    STUDIO_COMBO_ZL_ZR_MINUS = 1,  // ZL + ZR + Minus
    STUDIO_COMBO_L_R_MINUS = 2,    // L + R + Minus
    STUDIO_COMBO_L_R_STICKL = 3,   // L + R + Left Stick Click
    STUDIO_COMBO_DISABLED = 4,     // Combo disabled (use Capture double-tap only)
    STUDIO_COMBO_COUNT
} StudioComboPreset;

typedef enum {
    STUDIO_LANG_AUTO = 0,
    STUDIO_LANG_PT   = 1,
    STUDIO_LANG_EN   = 2,
    STUDIO_LANG_COUNT
} StudioLangMode;

typedef struct {
    bool trigger_capture_doubletap; // Double-tap Capture button within 650ms
    StudioComboPreset combo_preset; // Clean silent button combo
    bool mic_enabled;               // Capture USB/headset mic via USB direct or audin:u
    int mic_gain_pct;               // 0..600 (default 120)
    int game_vol_pct;               // 0..200 (default 85 = clean headroom for voice)
    int noise_gate_pct;             // 0..20 (percent of full scale threshold, default 1 -> ~-40dB, 0=off)
    int auto_duck_pct;              // 0..60 (reduce game audio by X% when speaking, default 20)
    bool voice_pro_dsp;             // 80 Hz High-Pass (kills breath/plosives) + Soft Vocal Compressor
    bool dual_audio_track;          // Track 2 = Mixed, Track 3 = Isolated Mic Mono
    bool led_indicator;             // Right Joy-Con / Pro Controller HOME Blue LED
    bool record_all;                // HOME, homebrew and menus too, not only games (see record_all.h)
    int auto_stop_idle_sec;         // Auto-save & stop if no frames for N sec (Sleep/Home)
    bool usb_mic_universal;         // Auto-unlock any UAC1 USB headset mic in usb:hs MITM
    uint16_t usb_mic_vid;           // Learned headset whose mic is not where the default rule expects (0 = none)
    uint16_t usb_mic_pid;
    uint8_t  usb_mic_if;
    int lang_mode;                  // 0=Auto, 1=PT-BR, 2=English
    int live_platform;              // 0=YouTube, 1=Twitch, 2=Kick, 3=Custom
    char live_custom_url[104];      // Non-secret server URL for Kick / Custom RTMP(S)
} StudioConfig;

void studio_config_defaults(StudioConfig *cfg);
bool studio_config_load(StudioConfig *cfg);
bool studio_config_save(const StudioConfig *cfg);
const char *studio_combo_name(StudioComboPreset preset);
uint64_t studio_combo_mask(StudioComboPreset preset);

#ifdef __cplusplus
}
#endif
