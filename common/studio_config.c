#include "studio_config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

void studio_config_defaults(StudioConfig *cfg) {
    if (!cfg) return;
    cfg->trigger_capture_doubletap = true;
    cfg->combo_preset              = STUDIO_COMBO_L_R_UP;
    cfg->mic_enabled               = true;
    cfg->mic_gain_pct              = 200;
    cfg->game_vol_pct              = 85;
    cfg->noise_gate_pct            = 1;
    cfg->auto_duck_pct             = 20;
    cfg->voice_pro_dsp             = true;
    cfg->dual_audio_track          = true;
    cfg->led_indicator             = true;
    cfg->record_all                = true;
    cfg->auto_stop_idle_sec        = 120;
    cfg->usb_mic_universal         = true;
    cfg->usb_mic_vid               = 0;
    cfg->usb_mic_pid               = 0;
    cfg->usb_mic_if                = 0;
    cfg->lang_mode                 = STUDIO_LANG_AUTO;
    cfg->live_platform             = 0;
    cfg->live_custom_url[0]        = '\0';
}

const char *studio_combo_name(StudioComboPreset preset) {
    switch (preset) {
        case STUDIO_COMBO_L_R_UP:       return "L+R+UP";
        case STUDIO_COMBO_ZL_ZR_MINUS:  return "ZL+ZR+MINUS";
        case STUDIO_COMBO_L_R_MINUS:    return "L+R+MINUS";
        case STUDIO_COMBO_L_R_STICKL:   return "L+R+LS";
        case STUDIO_COMBO_DISABLED:     return "OFF";
        default:                        return "L+R+UP";
    }
}

static StudioComboPreset parse_combo(const char *s) {
    if (!s) return STUDIO_COMBO_L_R_UP;
    if (strcmp(s, "L+R+UP") == 0)      return STUDIO_COMBO_L_R_UP;
    if (strcmp(s, "ZL+ZR+MINUS") == 0) return STUDIO_COMBO_ZL_ZR_MINUS;
    if (strcmp(s, "L+R+MINUS") == 0)   return STUDIO_COMBO_L_R_MINUS;
    if (strcmp(s, "L+R+LS") == 0)      return STUDIO_COMBO_L_R_STICKL;
    if (strcmp(s, "OFF") == 0)         return STUDIO_COMBO_DISABLED;
    return STUDIO_COMBO_L_R_UP;
}

uint64_t studio_combo_mask(StudioComboPreset preset) {
#ifdef __SWITCH__
    switch (preset) {
        case STUDIO_COMBO_L_R_UP:       return HidNpadButton_L | HidNpadButton_R | HidNpadButton_Up;
        case STUDIO_COMBO_ZL_ZR_MINUS:  return HidNpadButton_ZL | HidNpadButton_ZR | HidNpadButton_Minus;
        case STUDIO_COMBO_L_R_MINUS:    return HidNpadButton_L | HidNpadButton_R | HidNpadButton_Minus;
        case STUDIO_COMBO_L_R_STICKL:   return HidNpadButton_L | HidNpadButton_R | HidNpadButton_StickL;
        case STUDIO_COMBO_DISABLED:     return 0;
        default:                        return HidNpadButton_L | HidNpadButton_R | HidNpadButton_Up;
    }
#else
    (void)preset;
    return 0;
#endif
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

bool studio_config_load(StudioConfig *cfg) {
    if (!cfg) return false;
    studio_config_defaults(cfg);

    FILE *f = fopen(STUDIO_CONFIG_PATH, "r");
    if (!f) {
        return false;
    }

    char line[160];
    // Bounded: the sysmodule reads this during boot, so a damaged or huge file must not hold it.
    for (int n = 0; n < 256 && fgets(line, sizeof(line), f); n++) {
        // Strip newline/CR
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == ';' || line[0] == '#') continue;

        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;

        if (strcmp(k, "trigger_capture_doubletap") == 0) cfg->trigger_capture_doubletap = (atoi(v) != 0);
        else if (strcmp(k, "trigger_combo") == 0)        cfg->combo_preset = parse_combo(v);
        else if (strcmp(k, "mic_enabled") == 0)          cfg->mic_enabled = (atoi(v) != 0);
        else if (strcmp(k, "mic_gain_pct") == 0)         cfg->mic_gain_pct = clamp_int(atoi(v), 0, 600);
        else if (strcmp(k, "game_vol_pct") == 0)         cfg->game_vol_pct = clamp_int(atoi(v), 0, 200);
        else if (strcmp(k, "noise_gate_pct") == 0)       cfg->noise_gate_pct = clamp_int(atoi(v), 0, 20);
        else if (strcmp(k, "auto_duck_pct") == 0)        cfg->auto_duck_pct = clamp_int(atoi(v), 0, 60);
        else if (strcmp(k, "voice_pro_dsp") == 0)        cfg->voice_pro_dsp = (atoi(v) != 0);
        else if (strcmp(k, "dual_audio_track") == 0)     cfg->dual_audio_track = (atoi(v) != 0);
        else if (strcmp(k, "led_indicator") == 0)        cfg->led_indicator = (atoi(v) != 0);
        else if (strcmp(k, "record_all") == 0)           cfg->record_all = (atoi(v) != 0);
        else if (strcmp(k, "auto_stop_idle_sec") == 0)   cfg->auto_stop_idle_sec = clamp_int(atoi(v), 30, 600);
        else if (strcmp(k, "usb_mic_universal") == 0)    cfg->usb_mic_universal = (atoi(v) != 0);
        else if (strcmp(k, "usb_mic_learned") == 0) {
            // VVVV:PPPP:interface (strtoul on purpose: sscanf would add ~40 KB to the sysmodule)
            char *p1 = NULL, *p2 = NULL, *p3 = NULL;
            unsigned long vid = strtoul(v, &p1, 16), pid = 0, ifn = 0;
            if (*p1 == ':')       pid = strtoul(p1 + 1, &p2, 16);
            if (p2 && *p2 == ':') ifn = strtoul(p2 + 1, &p3, 10);
            bool complete = p3 && p2 > p1 + 1 && p3 > p2 + 1;
            if (complete && vid && vid <= 0xFFFF && pid <= 0xFFFF && ifn < 32) {
                cfg->usb_mic_vid = (uint16_t)vid;
                cfg->usb_mic_pid = (uint16_t)pid;
                cfg->usb_mic_if  = (uint8_t)ifn;
            }
        }
        else if (strcmp(k, "lang_mode") == 0)            cfg->lang_mode = clamp_int(atoi(v), 0, STUDIO_LANG_COUNT - 1);
        else if (strcmp(k, "live_platform") == 0)        cfg->live_platform = clamp_int(atoi(v), 0, 3);
        else if (strcmp(k, "live_custom_url") == 0) {
            size_t vl = strlen(v);
            if (vl >= sizeof(cfg->live_custom_url)) vl = sizeof(cfg->live_custom_url) - 1;
            memcpy(cfg->live_custom_url, v, vl);
            cfg->live_custom_url[vl] = '\0';
        }
    }

    fclose(f);
    return true;
}

bool studio_config_save(const StudioConfig *cfg) {
    if (!cfg) return false;
    mkdir("sdmc:/config", 0777);
    mkdir(STUDIO_DIR_CONFIG, 0777);

    FILE *f = fopen(STUDIO_CONFIG_PATH, "w");
    if (!f) return false;

    fprintf(f, "; SwitchStudio v1.0 Configuration\n");
    fprintf(f, "trigger_capture_doubletap=%d\n", cfg->trigger_capture_doubletap ? 1 : 0);
    fprintf(f, "trigger_combo=%s\n", studio_combo_name(cfg->combo_preset));
    fprintf(f, "mic_enabled=%d\n", cfg->mic_enabled ? 1 : 0);
    fprintf(f, "mic_gain_pct=%d\n", cfg->mic_gain_pct);
    fprintf(f, "game_vol_pct=%d\n", cfg->game_vol_pct);
    fprintf(f, "noise_gate_pct=%d\n", cfg->noise_gate_pct);
    fprintf(f, "auto_duck_pct=%d\n", cfg->auto_duck_pct);
    fprintf(f, "voice_pro_dsp=%d\n", cfg->voice_pro_dsp ? 1 : 0);
    fprintf(f, "dual_audio_track=%d\n", cfg->dual_audio_track ? 1 : 0);
    fprintf(f, "led_indicator=%d\n", cfg->led_indicator ? 1 : 0);
    fprintf(f, "record_all=%d\n", cfg->record_all ? 1 : 0);
    fprintf(f, "auto_stop_idle_sec=%d\n", cfg->auto_stop_idle_sec);
    fprintf(f, "usb_mic_universal=%d\n", cfg->usb_mic_universal ? 1 : 0);
    if (cfg->usb_mic_vid) {
        fprintf(f, "usb_mic_learned=%04X:%04X:%u\n", cfg->usb_mic_vid, cfg->usb_mic_pid, cfg->usb_mic_if);
    }
    fprintf(f, "lang_mode=%d\n", cfg->lang_mode);
    fprintf(f, "live_platform=%d\n", cfg->live_platform);
    if (cfg->live_custom_url[0]) {
        fprintf(f, "live_custom_url=%s\n", cfg->live_custom_url);
    }

    bool ok = fflush(f) == 0 && !ferror(f);
    return fclose(f) == 0 && ok;
}
