#include <dirent.h>
#include <math.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <switch.h>

#include "audio_out.h"
#include "fps_setting.h"
#include "gallery.h"
#include "i18n.h"
#include "live_control.h"
#include "live_tab.h"
#include "mic_capture.h"
#include "stop_reason.h"
#include "studio_config.h"
#include "system_fps.h"
#include "ui_gfx.h"
#include "video_player.h"

#define APP_VER_STR "3.3.1"

bool g_lang_pt     = true;
bool g_sys_lang_pt = true;

// 3-second playback test buffer at 48 kHz stereo (144,000 frames * 4 bytes = 576 KB)
#define TEST_PLAY_FRAMES  (48000 * 3)
#define TEST_PLAY_BYTES   (TEST_PLAY_FRAMES * 2 * sizeof(int16_t))
#define TEST_PLAY_ALIGNED ((TEST_PLAY_BYTES + 0xFFF) & ~0xFFF)

#define MAX_VIDEOS   64
#define MAX_THUMBS 24     // Cached thumbnails (saves RAM)
#define GALLERY_VISIBLE 6 // 3 columns x 2 rows
#define WAVE_BARS    56

static alignas(0x1000) uint8_t g_mic_pool[MIC_NUM_BUFS * MIC_BUF_BYTES];
static alignas(0x1000) uint8_t g_play_buf[TEST_PLAY_ALIGNED];

static UiGfx            g_ui;
static MicCapture       g_mic;
static StudioConfig     g_cfg;
static StudioMixerState g_mixer;
static VideoPlayer     *g_player = NULL;

typedef enum {
    TAB_STUDIO = 0,
    TAB_LIVE,
    TAB_VIDEOS,
    TAB_SYSTEM,
    TAB_COUNT
} AppTab;

typedef enum {
    OPT_CAP_2X = 0,
    OPT_COMBO,
    OPT_FPS,
    OPT_MIC_EN,
    OPT_USB_UNIV,
    OPT_MIC_GAIN,
    OPT_GAME_VOL,
    OPT_VOICE_DSP,
    OPT_NOISE_GATE,
    OPT_AUTO_DUCK,
    OPT_DUAL_TRACK,
    OPT_LED,
    OPT_LANG,
    OPT_COUNT
} MenuOption;

// Rows of the settings card: 13 rows between the title and the bottom edge
#define OPT_ROW_Y 137
#define OPT_ROW_STEP 39
#define OPT_ROW_H 37

typedef enum {
    VTEST_IDLE = 0,
    VTEST_RECORDING,
    VTEST_PLAYING
} VoiceTestPhase;

typedef struct {
    char         name[96];
    char         pretty_title[64];
    uint64_t     size_bytes;
    int          highlights;
    bool         probed;
    int64_t      duration_ms;
    int          audio_tracks;
    int          width;
    int          height;
    int          fps;
    SDL_Texture *thumb;
} VideoEntry;

static VideoEntry g_videos[MAX_VIDEOS];
static int        g_video_count = 0;

// Live scrolling waveform history (0.0 .. 1.0)
static float g_wave_hist[WAVE_BARS];
static int   g_wave_tick = 0;

// Non-blocking 3-second voice test state
static VoiceTestPhase g_vtest_phase = VTEST_IDLE;
static size_t         g_vtest_collected = 0;
static size_t         g_vtest_played = 0;
static int            g_vtest_peak_pct = 0;
static uint64_t       g_vtest_start_ms = 0;

// Floating toast banner
static char g_toast_msg[96] = "";
static int  g_toast_timer   = 0;

// Delete modal in Gallery
static bool g_confirm_delete = false;

// Sysmodule summary cache
static bool g_sys_found = false;
static char g_sys_state[64]  = "OFFLINE";
static char g_sys_uptime[32] = "-";
static char g_sys_mitm[128]  = "";
static char g_sys_mic[128]   = "";
static char g_sys_stop[96]   = "";
static unsigned g_cap_fps100, g_cap_frames, g_cap_lost; // Last recording, measured by sys-studio

static int g_fps_now   = 30; // What the console is using since it started
static int g_fps_saved = 30; // What it will use after the next start
static char g_xray_lines[18][112];
static int  g_xray_count = 0;

static void read_fps_setting(void) {
    uint32_t v = 0;
    u64 size   = 0;
    if (R_SUCCEEDED(setsysInitialize())) {
        if (R_FAILED(setsysGetSettingsItemValue(SYSFPS_SECTION, SYSFPS_KEY_FPS, &v, sizeof(v), &size)) || size != sizeof(v)) v = 0;
        setsysExit();
    }
    g_fps_now   = v == 60 ? 60 : 30;
    g_fps_saved = fps_setting_saved();
}

// ---------------------------------------------------------------------------
// Utility helpers
// ---------------------------------------------------------------------------
static void copy_str(char *dst, size_t dst_cap, const char *src) {
    if (!dst || dst_cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t len = strlen(src);
    if (len >= dst_cap) len = dst_cap - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void show_toast(const char *msg) {
    if (!msg) return;
    copy_str(g_toast_msg, sizeof(g_toast_msg), msg);
    g_toast_timer = 110; // ~1.8s
}

static void notify_sysmodule_reload(void) {
    mkdir("sdmc:/config", 0777);
    mkdir(STUDIO_DIR_CONFIG, 0777);
    FILE *f = fopen("sdmc:/config/switchstudio/cmd.txt", "w");
    if (f) {
        fprintf(f, "RELOAD\n");
        fflush(f);
        fclose(f);
    }
}

static void blink_home_led_test(void) {
    if (R_FAILED(hidsysInitialize())) return;
    HidsysNotificationLedPattern pat;
    memset(&pat, 0, sizeof(pat));
    pat.baseMiniCycleDuration = 0x4;
    pat.totalMiniCycles       = 0x1;
    pat.totalFullCycles       = 0x3;
    pat.startIntensity        = 0x0;
    pat.miniCycles[0].ledIntensity      = 0xF;
    pat.miniCycles[0].finalStepDuration = 0x2;
    pat.miniCycles[1].ledIntensity      = 0x0;
    pat.miniCycles[1].finalStepDuration = 0x2;

    HidNpadIdType ids[2] = { HidNpadIdType_No1, HidNpadIdType_Handheld };
    for (int k = 0; k < 2; k++) {
        HidsysUniquePadId pads[4];
        s32 total = 0;
        if (R_SUCCEEDED(hidsysGetUniquePadsFromNpad(ids[k], pads, 4, &total))) {
            for (s32 i = 0; i < total && i < 4; i++) {
                hidsysSetNotificationLedPattern(&pat, pads[i]);
            }
        }
    }
    hidsysExit();
    show_toast(T("LED azul do botão HOME testado!", "HOME button blue LED tested!"));
}

static uint64_t get_free_mb(void) {
    struct statvfs st;
    if (statvfs("sdmc:/", &st) != 0) return 0;
    uint64_t free_bytes = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
    return free_bytes / (1024ULL * 1024ULL);
}

static uint64_t get_total_mb(void) {
    struct statvfs st;
    if (statvfs("sdmc:/", &st) != 0) return 0;
    uint64_t tot_bytes = (uint64_t)st.f_blocks * (uint64_t)st.f_frsize;
    return tot_bytes / (1024ULL * 1024ULL);
}

static void format_pretty_video_name(const char *raw, char *out, size_t cap) {
    // Parse rec_YYYYMMDD_HHMMSS.mkv -> "DD/MM/YYYY • HH:MM:SS"
    unsigned yr = 0, mo = 0, dy = 0, hh = 0, mm = 0, ss = 0;
    if (sscanf(raw, "rec_%4u%2u%2u_%2u%2u%2u", &yr, &mo, &dy, &hh, &mm, &ss) == 6) {
        snprintf(out, cap, "%02u/%02u/%04u  •  %02u:%02u:%02u", dy, mo, yr, hh, mm, ss);
        return;
    }
    copy_str(out, cap, raw);
    size_t l = strlen(out);
    if (l > 4 && strcmp(out + l - 4, ".mkv") == 0) out[l - 4] = '\0';
}

static void format_dur_short(int64_t ms, char *out, size_t cap) {
    if (ms <= 0) {
        snprintf(out, cap, "--:--");
        return;
    }
    int64_t s = ms / 1000LL;
    int hh = (int)(s / 3600LL);
    int mm = (int)((s / 60LL) % 60LL);
    int ss = (int)(s % 60LL);
    if (hh > 0) snprintf(out, cap, "%d:%02d:%02d", hh, mm, ss);
    else        snprintf(out, cap, "%02d:%02d", mm, ss);
}

static int count_highlights_for(const char *mkv_name) {
    char path[220];
    snprintf(path, sizeof(path), "%s/%s", STUDIO_DIR_OUTPUT, mkv_name);
    size_t l = strlen(path);
    if (l > 4 && strcmp(path + l - 4, ".mkv") == 0) path[l - 4] = '\0';
    strncat(path, "_highlights.txt", sizeof(path) - strlen(path) - 1);

    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int cnt = 0;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] != '#' && line[0] != '\n' && line[0] != '\r') cnt++;
    }
    fclose(f);
    return cnt;
}

static void free_video_thumbs(void) {
    for (int i = 0; i < g_video_count; i++) {
        if (g_videos[i].thumb) {
            SDL_DestroyTexture(g_videos[i].thumb);
            g_videos[i].thumb = NULL;
        }
    }
}

static int cmp_video_desc(const void *a, const void *b) {
    const VideoEntry *va = (const VideoEntry *)a;
    const VideoEntry *vb = (const VideoEntry *)b;
    return strcmp(vb->name, va->name);
}

static __attribute__((noinline)) void fill_video_details(VideoEntry *v) {
    format_pretty_video_name(v->name, v->pretty_title, sizeof(v->pretty_title));

    char full[220];
    snprintf(full, sizeof(full), "%s/%s", STUDIO_DIR_OUTPUT, v->name);
    struct stat st;
    v->size_bytes = (stat(full, &st) == 0) ? (uint64_t)st.st_size : 0;
    v->highlights = count_highlights_for(v->name);
}

static void scan_videos(void) {
    free_video_thumbs();
    g_video_count = 0;

    DIR *d = opendir(STUDIO_DIR_OUTPUT);
    if (!d) return;

    struct dirent *ent;
    // Look at every file and keep the newest MAX_VIDEOS: the folder order is not by date,
    // so stopping at the first 64 could hide the recording that was just made.
    while ((ent = readdir(d)) != NULL) {
        size_t l = strlen(ent->d_name);
        if (l > 4 && strcmp(ent->d_name + l - 4, ".mkv") == 0) {
            int slot = newest_slot(g_videos[0].name, sizeof(VideoEntry), g_video_count, MAX_VIDEOS, ent->d_name);
            if (slot < 0) continue;
            memset(&g_videos[slot], 0, sizeof(g_videos[slot]));
            copy_str(g_videos[slot].name, sizeof(g_videos[slot].name), ent->d_name);
            if (slot == g_video_count) g_video_count++;
        }
    }
    closedir(d);

    for (int i = 0; i < g_video_count; i++) fill_video_details(&g_videos[i]);

    if (g_video_count > 1) {
        qsort(g_videos, (size_t)g_video_count, sizeof(VideoEntry), cmp_video_desc);
    }
}

// Lazily probes 1 unprobed video thumbnail per frame (keeps Gallery opening at 0ms lag!)
static void lazy_probe_one_thumbnail(int start_idx) {
    if (!g_ui.renderer || g_video_count <= 0) return;

    bool loaded[MAX_VIDEOS], tried[MAX_VIDEOS];
    for (int i = 0; i < g_video_count; i++) {
        loaded[i] = g_videos[i].thumb != NULL;
        tried[i]  = g_videos[i].probed;
    }
    int old = -1;
    int i   = thumb_next(loaded, tried, g_video_count, start_idx, GALLERY_VISIBLE, MAX_THUMBS, &old);
    if (i < 0) return;
    if (old >= 0) {
        SDL_DestroyTexture(g_videos[old].thumb);
        g_videos[old].thumb  = NULL;
        g_videos[old].probed = false;
    }

    g_videos[i].probed = true;
    char full[240];
    snprintf(full, sizeof(full), "%s/%s", STUDIO_DIR_OUTPUT, g_videos[i].name);
    VideoProbeInfo info;
    if (video_probe_thumbnail(g_ui.renderer, full, g_videos[i].size_bytes, &info)) {
        g_videos[i].duration_ms  = info.duration_ms;
        g_videos[i].audio_tracks = info.audio_tracks;
        g_videos[i].width        = info.width;
        g_videos[i].height       = info.height;
        g_videos[i].fps          = info.fps;
        g_videos[i].thumb        = info.thumb;
    }
}

// Reads the folder again without losing the user's place in the list.
static void rescan_videos(int *sel, int *scroll_row) {
    char keep[sizeof(g_videos[0].name)] = "";
    if (*sel >= 0 && *sel < g_video_count) copy_str(keep, sizeof(keep), g_videos[*sel].name);
    scan_videos();
    if (*sel >= g_video_count) *sel = g_video_count > 0 ? g_video_count - 1 : 0;
    for (int i = 0; i < g_video_count; i++) {
        if (strcmp(g_videos[i].name, keep) == 0) *sel = i;
    }
    if (*scroll_row > *sel / 3)     *scroll_row = *sel / 3;
    if (*scroll_row < *sel / 3 - 1) *scroll_row = *sel / 3 - 1;
}

static void delete_video_entry(int idx) {
    if (idx < 0 || idx >= g_video_count) return;
    char full[220];
    snprintf(full, sizeof(full), "%s/%s", STUDIO_DIR_OUTPUT, g_videos[idx].name);
    remove(full);

    size_t l = strlen(full);
    if (l > 4 && strcmp(full + l - 4, ".mkv") == 0) full[l - 4] = '\0';
    strncat(full, "_highlights.txt", sizeof(full) - strlen(full) - 1);
    remove(full);

    scan_videos();
    show_toast(T("Gravação removida do microSD", "Recording deleted from microSD"));
}

static void read_sysmodule_summary(void) {
    g_sys_found = false;
    copy_str(g_sys_state, sizeof(g_sys_state), T("NÃO DETECTADO", "NOT DETECTED"));
    copy_str(g_sys_uptime, sizeof(g_sys_uptime), "-");
    g_sys_mitm[0] = '\0';
    g_sys_mic[0]  = '\0';
    g_sys_stop[0] = '\0';
    g_cap_fps100 = g_cap_frames = g_cap_lost = 0;

    FILE *f = fopen(STUDIO_LOG_PATH, "r");
    if (!f) return;
    g_sys_found = true;

    char line[180];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (strncmp(line, "state=", 6) == 0) {
            copy_str(g_sys_state, sizeof(g_sys_state), line + 6);
        } else if (strncmp(line, "uptime_s=", 9) == 0) {
            copy_str(g_sys_uptime, sizeof(g_sys_uptime), line + 9);
        } else if (strncmp(line, "usbhs_mitm:", 11) == 0) {
            copy_str(g_sys_mitm, sizeof(g_sys_mitm), line + 11);
        } else if (strncmp(line, "mic_status=", 11) == 0) {
            copy_str(g_sys_mic, sizeof(g_sys_mic), line + 11);
        } else if (strncmp(line, "last_stop_reason=", 17) == 0) {
            copy_str(g_sys_stop, sizeof(g_sys_stop), line + 17);
        } else {
            unsigned a = 0, b = 0, n = 0, lost = 0, big = 0, skip = 0;
            if (sscanf(line, "last_capture: fps=%u.%u frames=%u lost=%u too_big=%u skipped=%u", &a, &b, &n, &lost, &big, &skip) == 6) {
                g_cap_fps100 = a * 100 + b;
                g_cap_frames = n;
                g_cap_lost   = lost + skip;
            }
        }
    }
    fclose(f);
}

static void load_xray_preview(void) {
    g_xray_count = 0;
    FILE *f = fopen("sdmc:/config/switchstudio/mic_xray.log", "r");
    if (!f) return;
    char line[160];
    while (fgets(line, sizeof(line), f) && g_xray_count < 18) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (l == 0) continue;
        copy_str(g_xray_lines[g_xray_count], sizeof(g_xray_lines[0]), line);
        g_xray_count++;
    }
    fclose(f);
}

static void write_mic_xray_log(u64 my_aruid) {
    mkdir("sdmc:/config", 0777);
    mkdir(STUDIO_DIR_CONFIG, 0777);
    FILE *f = fopen("sdmc:/config/switchstudio/mic_xray.log", "w");
    if (!f) return;

    fprintf(f, "SwitchStudio v%s  •  %s\n", APP_VER_STR,
            T("Diagnóstico de Áudio & USB", "Audio & USB Diagnostics"));
    fprintf(f, "Backend: %s | %s: %s | %uHz %uch %ubit\n",
            g_mic.using_usb_mic ? "USB_ISOC_DIRECT" : "OS_AUDIN",
            T("Ativo", "Active"),
            g_mic.is_started ? T("SIM", "YES") : T("NÃO", "NO"),
            (unsigned)g_mic.sample_rate, (unsigned)g_mic.channel_count,
            (unsigned)g_mic.pcm_format);
    if (g_mic.using_usb_mic) {
        fprintf(f, "USB Mic: %04X:%04X if#%u alt=%u EP=0x%02X maxPkt=%u\n",
                (unsigned)g_mic.usb.vid, (unsigned)g_mic.usb.pid,
                (unsigned)g_mic.usb.ifnum, (unsigned)g_mic.usb.alt_setting,
                (unsigned)g_mic.usb.ep_addr, (unsigned)g_mic.usb.max_pkt);
        fprintf(f, "HW Preamp: id=%u vol=%.1fdB (antes %.1fdB, max %.1fdB)\n",
                (unsigned)g_mic.usb.fu_id,
                (double)g_mic.usb.fu_vol_cur / 256.0,
                (double)g_mic.usb.fu_vol_before / 256.0,
                (double)g_mic.usb.fu_vol_max / 256.0);
        fprintf(f, "Stream: batches=%u urbs_err=%u first_err=0x%X\n",
                (unsigned)g_mic.usb.batches_ok, (unsigned)g_mic.usb.urbs_err,
                (unsigned)g_mic.usb.first_err);
    } else {
        fprintf(f, "OS Device: '%s' | bufs=%u | rc=0x%X\n",
                g_mic.device_name[0] ? g_mic.device_name : "default",
                (unsigned)g_mic.buffers_captured, (unsigned)g_mic.last_rc);
    }
    fprintf(f, "ARUID: 0x%llX | Listed: %u | Filtered: %u\n",
            (unsigned long long)my_aruid,
            (unsigned)g_mic.listed_count, (unsigned)g_mic.filtered_count);
    for (u32 i = 0; i < g_mic.listed_count && i < 4; i++) {
        fprintf(f, "  audin[%u]: %s\n", (unsigned)i, g_mic.listed_devices[i]);
    }
    fflush(f);
    fclose(f);
    load_xray_preview();
}

// ---------------------------------------------------------------------------
// Configuration modification
// ---------------------------------------------------------------------------
static void adjust_option(int sel, int delta) {
    switch (sel) {
        case OPT_CAP_2X:
            g_cfg.trigger_capture_doubletap = !g_cfg.trigger_capture_doubletap;
            break;
        case OPT_COMBO:
            g_cfg.combo_preset = (StudioComboPreset)(((int)g_cfg.combo_preset + delta + STUDIO_COMBO_COUNT) % STUDIO_COMBO_COUNT);
            break;
        case OPT_FPS: {
            static uint64_t last_ms;
            uint64_t now = SDL_GetTicks64();
            if (now - last_ms < 400) return; // Holding the button must not rewrite the card again and again
            bool sixty = g_fps_saved != 60;
            bool ok = fps_setting_write(sixty);
            g_fps_saved = fps_setting_saved();
            last_ms = SDL_GetTicks64();
            if (!ok)                             show_toast(T("Não consegui salvar no microSD. Tente de novo.", "Could not save to the microSD. Try again."));
            else if (g_fps_saved == g_fps_now)   show_toast(g_fps_now == 60 ? T("Continua em 60 fps", "Staying at 60 fps") : T("Continua em 30 fps", "Staying at 30 fps"));
            else                                 show_toast(sixty ? T("60 fps salvo. Reinicie o console para valer.", "60 fps saved. Reboot the console to apply.")
                                                                  : T("30 fps salvo. Reinicie o console para valer.", "30 fps saved. Reboot the console to apply."));
            return;
        }
        case OPT_MIC_EN:
            g_cfg.mic_enabled = !g_cfg.mic_enabled;
            break;
        case OPT_USB_UNIV:
            g_cfg.usb_mic_universal = !g_cfg.usb_mic_universal;
            break;
        case OPT_MIC_GAIN:
            g_cfg.mic_gain_pct += delta * 10;
            if (g_cfg.mic_gain_pct < 0)   g_cfg.mic_gain_pct = 0;
            if (g_cfg.mic_gain_pct > 600) g_cfg.mic_gain_pct = 600;
            break;
        case OPT_GAME_VOL:
            g_cfg.game_vol_pct += delta * 5;
            if (g_cfg.game_vol_pct < 0)   g_cfg.game_vol_pct = 0;
            if (g_cfg.game_vol_pct > 200) g_cfg.game_vol_pct = 200;
            break;
        case OPT_VOICE_DSP:
            g_cfg.voice_pro_dsp = !g_cfg.voice_pro_dsp;
            break;
        case OPT_NOISE_GATE:
            g_cfg.noise_gate_pct += delta;
            if (g_cfg.noise_gate_pct < 0)  g_cfg.noise_gate_pct = 0;
            if (g_cfg.noise_gate_pct > 15) g_cfg.noise_gate_pct = 15;
            break;
        case OPT_AUTO_DUCK:
            g_cfg.auto_duck_pct += delta * 5;
            if (g_cfg.auto_duck_pct < 0)  g_cfg.auto_duck_pct = 0;
            if (g_cfg.auto_duck_pct > 60) g_cfg.auto_duck_pct = 60;
            break;
        case OPT_DUAL_TRACK:
            g_cfg.dual_audio_track = !g_cfg.dual_audio_track;
            break;
        case OPT_LED:
            g_cfg.led_indicator = !g_cfg.led_indicator;
            break;
        case OPT_LANG:
            g_cfg.lang_mode = (g_cfg.lang_mode + delta + STUDIO_LANG_COUNT) % STUDIO_LANG_COUNT;
            i18n_apply(g_cfg.lang_mode);
            break;
        default:
            return;
    }
    studio_config_save(&g_cfg);
    notify_sysmodule_reload();
    show_toast(T("Salvo e aplicado ao vivo", "Saved and applied live"));
}

static void set_slider_by_fraction(int sel, float frac) {
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    switch (sel) {
        case OPT_MIC_GAIN:
            g_cfg.mic_gain_pct = ((int)(frac * 60.0f + 0.5f)) * 10;
            break;
        case OPT_GAME_VOL:
            g_cfg.game_vol_pct = ((int)(frac * 40.0f + 0.5f)) * 5;
            break;
        case OPT_NOISE_GATE:
            g_cfg.noise_gate_pct = (int)(frac * 15.0f + 0.5f);
            break;
        case OPT_AUTO_DUCK:
            g_cfg.auto_duck_pct = ((int)(frac * 12.0f + 0.5f)) * 5;
            break;
        default:
            return;
    }
    studio_config_save(&g_cfg);
    notify_sysmodule_reload();
}

// ---------------------------------------------------------------------------
// Non-blocking 3-second Broadcast Voice Test State Machine
// ---------------------------------------------------------------------------
static void voice_test_start(void) {
    if (!g_mic.is_started) {
        show_toast(T("Microfone não detectado", "Microphone not detected"));
        return;
    }
    int16_t drain[1024];
    while (mic_ring_read(&g_mic, drain, 1024) > 0) {}

    studio_mixer_init(&g_mixer);
    memset(g_play_buf, 0, sizeof(g_play_buf));
    g_vtest_collected = 0;
    g_vtest_played    = 0;
    g_vtest_peak_pct  = 0;
    g_vtest_start_ms  = SDL_GetTicks64();
    g_vtest_phase     = VTEST_RECORDING;
}

static void voice_test_cancel(void) {
    if (g_vtest_phase == VTEST_PLAYING) {
        audio_out_close();
    }
    g_vtest_phase = VTEST_IDLE;
}

static void voice_test_update(void) {
    if (g_vtest_phase == VTEST_RECORDING) {
        mic_poll_once(&g_mic, 10000000ULL);
        int16_t tmp_mic[1024];
        static int16_t zero_game[1024 * 2];
        int16_t *dst_stereo = (int16_t *)g_play_buf;

        while (g_vtest_collected < TEST_PLAY_FRAMES) {
            size_t need = TEST_PLAY_FRAMES - g_vtest_collected;
            if (need > 1024) need = 1024;
            size_t got = mic_ring_read(&g_mic, tmp_mic, need);
            if (got == 0) break;
            studio_mixer_process(&g_mixer, zero_game, tmp_mic, got,
                                 0, g_cfg.mic_gain_pct, g_cfg.noise_gate_pct, 0,
                                 g_cfg.voice_pro_dsp,
                                 dst_stereo + (g_vtest_collected * 2), NULL);
            g_vtest_collected += got;
        }

        uint64_t elapsed = SDL_GetTicks64() - g_vtest_start_ms;
        if (g_vtest_collected >= TEST_PLAY_FRAMES || elapsed >= 3600) {
            int32_t out_peak = 0;
            for (size_t i = 0; i < g_vtest_collected * 2; i++) {
                int32_t v = abs((int)dst_stereo[i]);
                if (v > out_peak) out_peak = v;
            }
            g_vtest_peak_pct = (int)((out_peak * 100) / 32767);

            if (g_vtest_collected >= 4800 && audio_out_open()) {
                g_vtest_played   = 0;
                g_vtest_start_ms = SDL_GetTicks64();
                g_vtest_phase    = VTEST_PLAYING;
            } else {
                g_vtest_phase = VTEST_IDLE;
                show_toast(T("Sem áudio capturado no teste", "No audio captured during test"));
            }
        }
    } else if (g_vtest_phase == VTEST_PLAYING) {
        audio_out_poll();
        const int16_t *src = (const int16_t *)g_play_buf;
        while (audio_out_can_accept() && g_vtest_played < g_vtest_collected) {
            size_t chunk = g_vtest_collected - g_vtest_played;
            if (chunk > 1024) chunk = 1024;
            if (!audio_out_push_stereo(src + g_vtest_played * 2, chunk)) break;
            g_vtest_played += chunk;
        }
        if (g_vtest_played >= g_vtest_collected && audio_out_queued_ms() == 0) {
            audio_out_close();
            g_vtest_phase = VTEST_IDLE;
            show_toast(T("Teste de voz finalizado", "Voice test finished"));
        }
    }
}

// ---------------------------------------------------------------------------
// UI Rendering: Header, Footer, Tabs, Modals
// ---------------------------------------------------------------------------
static void render_header(AppTab tab, uint64_t free_mb, uint64_t tick) {
    ui_fill_rect(&g_ui, 0, 0, UI_SCREEN_W, 72, COL_HEADER);
    ui_fill_hgrad(&g_ui, 0, 72, UI_SCREEN_W, 2, COL_CYAN, COL_CORAL);

    // Logo + Brand (dynamically measured version gap -> zero overlap!)
    if (g_ui.tex_logo) {
        SDL_Rect dst = { 24, 14, 44, 44 };
        SDL_RenderCopy(g_ui.renderer, g_ui.tex_logo, NULL, &dst);
    }
    ui_text_mid(&g_ui, FONT_LG, 78, 25, COL_TEXT, "SwitchStudio");
    const char *ver_txt = "v" APP_VER_STR;
    ui_text_mid(&g_ui, FONT_XS, 78, 48, COL_CYAN, ver_txt);
    int ver_w = ui_text_width(&g_ui, FONT_XS, ver_txt);
    ui_text_mid(&g_ui, FONT_XS, 78 + ver_w + 8, 48, COL_DIM, "• OLED");

    // Symmetrical Segmented 4-Tab Tray (L at 292..320, tray 328..880, R at 888..916)
    ui_fill_rrect(&g_ui, 292, 24, 28, 24, 12, COL_SURFACE);
    ui_stroke_rrect(&g_ui, 292, 24, 28, 24, 12, COL_BORDER);
    ui_text_center_xy(&g_ui, FONT_XS, 306, 36, COL_MUTED, "L");

    ui_fill_rrect(&g_ui, 328, 14, 552, 44, 22, COL_SURFACE);
    ui_stroke_rrect(&g_ui, 328, 14, 552, 44, 22, (UiColor){ 32, 44, 66, 255 });

    char tab_vid_lbl[32];
    snprintf(tab_vid_lbl, sizeof(tab_vid_lbl), T("Gravações (%d)", "Videos (%d)"), g_video_count);
    const char *tab_names[TAB_COUNT] = { T("Estúdio", "Studio"), "Live", tab_vid_lbl, T("Sistema", "System") };
    const int   tab_x[TAB_COUNT]     = { 334, 456, 566, 750 };
    const int   tab_w[TAB_COUNT]     = { 116, 104, 178, 124 };

    bool is_rec  = (g_sys_found && strstr(g_sys_state, "RECORDING") != NULL);
    bool is_live = (g_sys_found && strcmp(g_sys_state, "LIVE_SESSION") == 0);

    for (int i = 0; i < TAB_COUNT; i++) {
        bool active = (i == (int)tab);
        UiColor accent = (i == (int)TAB_LIVE) ? COL_CORAL : COL_CYAN;
        if (active) {
            ui_fill_rrect(&g_ui, tab_x[i], 18, tab_w[i], 36, 18, COL_CARD_HI);
            ui_stroke_rrect(&g_ui, tab_x[i], 18, tab_w[i], 36, 18, accent);
        }
        if (i == (int)TAB_LIVE) {
            int lw = ui_text_width(&g_ui, FONT_MD, tab_names[i]);
            int sx = tab_x[i] + (tab_w[i] - (lw + 14)) / 2;
            uint8_t da = (is_live && ((tick / 16) % 2 == 0)) ? 110 : 255;
            ui_fill_circle(&g_ui, sx + 4, 36, 4, ui_alpha(COL_CORAL, da));
            ui_text_mid(&g_ui, FONT_MD, sx + 14, 36, active ? COL_WHITE : COL_MUTED, tab_names[i]);
        } else {
            ui_text_center_xy(&g_ui, FONT_MD, tab_x[i] + tab_w[i] / 2, 36, active ? COL_WHITE : COL_MUTED, tab_names[i]);
        }
    }

    ui_fill_rrect(&g_ui, 888, 24, 28, 24, 12, COL_SURFACE);
    ui_stroke_rrect(&g_ui, 888, 24, 28, 24, 12, COL_BORDER);
    ui_text_center_xy(&g_ui, FONT_XS, 902, 36, COL_MUTED, "R");

    // Right status cluster: sys-studio live badge + SD free
    bool is_hot = is_rec || is_live;
    const char *st_label = !g_sys_found ? "OFFLINE"
                                        : (is_live ? T("AO VIVO", "LIVE")
                                                   : (is_rec ? T("GRAVANDO", "REC") : T("ATIVO", "ACTIVE")));
    UiColor st_bg  = !g_sys_found ? COL_AMBER_DARK : (is_hot ? COL_CORAL_DARK : COL_GREEN_DARK);
    UiColor st_dot = !g_sys_found ? COL_AMBER      : (is_hot ? COL_CORAL      : COL_GREEN);

    int pill_w = ui_text_width(&g_ui, FONT_SM, st_label) + 42;
    if (pill_w < 104) pill_w = 104;
    int pill_x = 1256 - pill_w;
    ui_fill_rrect(&g_ui, pill_x, 19, pill_w, 34, 17, st_bg);
    ui_stroke_rrect(&g_ui, pill_x, 19, pill_w, 34, 17, ui_alpha(st_dot, 185));
    uint8_t dot_a = (is_hot && ((tick / 16) % 2 == 0)) ? 100 : 255;
    ui_fill_circle(&g_ui, pill_x + 17, 36, 5, ui_alpha(st_dot, dot_a));
    ui_text_mid(&g_ui, FONT_SM, pill_x + 29, 36, COL_TEXT, st_label);

    char sd_str[40];
    snprintf(sd_str, sizeof(sd_str), "SD  %llu.%llu GB",
             (unsigned long long)(free_mb / 1024ULL),
             (unsigned long long)(((free_mb % 1024ULL) * 10ULL) / 1024ULL));
    ui_text_mid_right(&g_ui, FONT_SM, pill_x - 16, 36, COL_MUTED, sd_str);
}

static void render_footer(AppTab tab) {
    ui_fill_rect(&g_ui, 0, 672, UI_SCREEN_W, 1, COL_BORDER);
    ui_fill_rect(&g_ui, 0, 673, UI_SCREEN_W, 47, COL_FOOTER);

    int x = 24;
    const int y = 684; // 684 + 12 = 696 (exact midpoint of 672..720)
    x = ui_draw_btn_hint(&g_ui, x, y, "L / R", T("Abas", "Tabs"));
    if (tab == TAB_STUDIO) {
        x = ui_draw_btn_hint(&g_ui, x, y, T("Esq / Dir / A", "Left / Right / A"), T("Ajustar", "Adjust"));
        x = ui_draw_btn_hint(&g_ui, x, y, "Y", T("Testar Voz", "Voice Test"));
        x = ui_draw_btn_hint(&g_ui, x, y, "X", T("Re-escanear Mic", "Rescan Mic"));
        x = ui_draw_btn_hint(&g_ui, x, y, "ZR", T("LED Azul", "Blue LED"));
    } else if (tab == TAB_LIVE) {
        x = ui_draw_btn_hint(&g_ui, x, y, T("Esq/Dir", "Left/Right"), T("Plataforma", "Platform"));
        if (live_platform_needs_url((unsigned)g_cfg.live_platform)) {
            x = ui_draw_btn_hint(&g_ui, x, y, "ZL", T("Servidor", "Server"));
        }
        x = ui_draw_btn_hint(&g_ui, x, y, "A", T("Chave", "Key"));
        x = ui_draw_btn_hint(&g_ui, x, y, "X", T("Preparar", "Arm"));
        x = ui_draw_btn_hint(&g_ui, x, y, "Y", T("Ensaio 15s", "15s Test"));
        x = ui_draw_btn_hint(&g_ui, x, y, "B", T("Cancelar", "Cancel"));
        x = ui_draw_btn_hint(&g_ui, x, y, "-", T("Apagar", "Clear"));
    } else if (tab == TAB_VIDEOS) {
        x = ui_draw_btn_hint(&g_ui, x, y, "A", T("Assistir Vídeo", "Watch Video"));
        x = ui_draw_btn_hint(&g_ui, x, y, "X", T("Apagar", "Delete"));
        x = ui_draw_btn_hint(&g_ui, x, y, "Y", T("Atualizar", "Refresh"));
    } else {
        x = ui_draw_btn_hint(&g_ui, x, y, "X", T("Atualizar Raio-X", "Refresh X-Ray"));
    }
    ui_draw_btn_hint(&g_ui, UI_SCREEN_W - 118, y, "+", T("Sair", "Exit"));
}

static void render_tab_studio(int sel, bool mic_ok, int32_t vu_peak_hold, uint64_t free_mb, uint64_t total_mb) {
    // -----------------------------------------------------------------------
    // LEFT COLUMN: Live Microphone Cockpit (x=24, w=456)
    // -----------------------------------------------------------------------
    ui_draw_card(&g_ui, 24, 88, 456, 376, 16, false);

    // Card Title + Mic Badge
    ui_draw_mic_icon(&g_ui, 50, 118, mic_ok ? COL_CYAN : COL_CORAL);
    ui_text(&g_ui, FONT_LG, 68, 105, COL_TEXT, T("Microfone Ao Vivo", "Live Microphone"));

    const char *mic_badge = !mic_ok ? T("SEM MIC", "NO MIC") : (g_mic.using_usb_mic ? "USB 24-BIT" : "OS AUDIN");
    UiColor mb_bg = !mic_ok ? COL_CORAL_DARK : (g_mic.using_usb_mic ? COL_CYAN_DARK : COL_GREEN_DARK);
    UiColor mb_fg = !mic_ok ? COL_CORAL      : (g_mic.using_usb_mic ? COL_CYAN      : COL_GREEN);
    int bw = ui_text_width(&g_ui, FONT_XS, mic_badge) + 18;
    ui_draw_pill(&g_ui, 462 - bw, 106, FONT_XS, mic_badge, mb_bg, mb_fg);

    // Hardware details line
    char hw_line[96];
    if (mic_ok) {
        if (g_mic.using_usb_mic) {
            snprintf(hw_line, sizeof(hw_line), "USB %04X:%04X  •  48 kHz  •  Preamp %.1f dB  •  %u err",
                     (unsigned)g_mic.usb.vid, (unsigned)g_mic.usb.pid,
                     (double)g_mic.usb.fu_vol_cur / 256.0, (unsigned)g_mic.usb.urbs_err);
        } else {
            snprintf(hw_line, sizeof(hw_line), "%.24s  •  %u Hz %uch  •  %u buffers",
                     g_mic.device_name[0] ? g_mic.device_name : T("Headset padrão", "Default headset"),
                     (unsigned)g_mic.sample_rate, (unsigned)g_mic.channel_count,
                     (unsigned)g_mic.buffers_captured);
        }
    } else {
        snprintf(hw_line, sizeof(hw_line), "%s",
                 T("Conecte o headset USB no dock e aperte [X]",
                   "Connect USB headset on dock & press [X]"));
    }
    ui_text_clipped(&g_ui, FONT_XS, 42, 138, 420, COL_MUTED, hw_line);

    // Live Scrolling Voice Waveform Panel (x=42, y=164, w=420, h=116)
    const int wx = 42, wy = 164, ww = 420, wh = 116;
    ui_fill_rrect(&g_ui, wx, wy, ww, wh, 12, COL_SURFACE);
    ui_stroke_rrect(&g_ui, wx, wy, ww, wh, 12, (UiColor){ 30, 41, 63, 255 });
    // Center hairline + 25%/75% grid lines
    ui_fill_rect(&g_ui, wx + 8, wy + wh / 2, ww - 16, 1, (UiColor){ 34, 48, 72, 180 });
    ui_fill_rect(&g_ui, wx + 8, wy + wh / 4, ww - 16, 1, (UiColor){ 26, 36, 56, 110 });
    ui_fill_rect(&g_ui, wx + 8, wy + (3 * wh) / 4, ww - 16, 1, (UiColor){ 26, 36, 56, 110 });

    if (mic_ok) {
        int bar_step = (ww - 24) / WAVE_BARS; // ~7px
        int bar_w    = bar_step - 2;
        if (bar_w < 3) bar_w = 3;
        int start_x  = wx + (ww - bar_step * WAVE_BARS) / 2;
        int mid_y    = wy + wh / 2;

        for (int i = 0; i < WAVE_BARS; i++) {
            float v = g_wave_hist[i];
            if (v > 1.0f) v = 1.0f;
            int half_h = (int)(v * (float)(wh / 2 - 10));
            if (half_h < 2) half_h = 2;

            UiColor bc = (v > 0.82f) ? COL_CORAL : ((v > 0.56f) ? COL_AMBER : COL_CYAN);
            if (v < 0.03f) bc = (UiColor){ 42, 58, 86, 255 };
            ui_fill_rrect(&g_ui, start_x + i * bar_step, mid_y - half_h, bar_w, half_h * 2, 2, bc);
        }
    } else {
        ui_text_center_xy(&g_ui, FONT_SM, wx + ww / 2, wy + wh / 2, COL_DIM,
                          T("Aguardando microfone (Live só jogo OK!)",
                            "Waiting for mic (Game-Only Live OK!)"));
    }

    // Segmented Studio VU Meter (x=42, y=292, w=420)
    int32_t scaled  = mic_ok ? (g_mic.peak_vu * g_cfg.mic_gain_pct) / 100 : 0;
    if (scaled > 32767) scaled = 32767;
    int32_t hold_sc = mic_ok ? (vu_peak_hold * g_cfg.mic_gain_pct) / 100 : 0;
    if (hold_sc > 32767) hold_sc = 32767;
    int pct = (int)((scaled * 100) / 32767);
    int32_t gate_lvl = g_cfg.noise_gate_pct * 164;
    bool gate_open = mic_ok && (g_cfg.noise_gate_pct == 0 || g_mic.peak_vu >= gate_lvl);

    char vu_txt[48];
    snprintf(vu_txt, sizeof(vu_txt), T("Nível de Voz   %d%%", "Voice Level   %d%%"), pct);
    ui_text(&g_ui, FONT_SM, 42, 294, COL_TEXT, vu_txt);

    const char *gate_lbl = !mic_ok ? T("INATIVO", "IDLE")
                                   : (gate_open ? T("VOZ ATIVA", "VOICE ACTIVE") : T("SILÊNCIO", "QUIET"));
    UiColor gbg = !mic_ok ? COL_SURFACE : (gate_open ? COL_GREEN_DARK : COL_SURFACE);
    UiColor gfg = !mic_ok ? COL_DIM     : (gate_open ? COL_GREEN      : COL_DIM);
    int gw = ui_text_width(&g_ui, FONT_XS, gate_lbl) + 18;
    ui_draw_pill(&g_ui, 462 - gw, 292, FONT_XS, gate_lbl, gbg, gfg);

    // 32 LED VU Segments
    const int segs = 32;
    int seg_step = 420 / segs; // 13px
    int lit = (scaled * segs) / 32767;
    int hold_seg = (hold_sc * segs) / 32767;
    if (hold_seg >= segs) hold_seg = segs - 1;

    for (int i = 0; i < segs; i++) {
        UiColor sc;
        if (i < lit) {
            sc = (i >= 27) ? COL_CORAL : ((i >= 20) ? COL_AMBER : COL_GREEN);
        } else if (hold_sc > 800 && i == hold_seg) {
            sc = COL_WHITE;
        } else {
            sc = (UiColor){ 28, 38, 58, 255 };
        }
        ui_fill_rrect(&g_ui, 42 + i * seg_step, 324, seg_step - 3, 18, 3, sc);
    }

    // Action Buttons inside Mic Card (touchable, crisp key-caps + exact vertical centering!)
    ui_draw_action_btn(&g_ui, 42, 362, 420, 40, 12, FONT_MD, "Y",
                       T("Testar Minha Voz (3s com DSP)", "Test My Voice (3s with DSP)"),
                       mic_ok ? COL_CYAN_DARK : COL_SURFACE,
                       mic_ok ? COL_CYAN : COL_BORDER,
                       mic_ok ? COL_TEXT : COL_DIM);

    ui_draw_action_btn(&g_ui, 42, 412, 204, 36, 10, FONT_SM, "X",
                       T("Re-escanear Mic", "Rescan Mic"),
                       COL_SURFACE, COL_BORDER, COL_MUTED);

    ui_draw_action_btn(&g_ui, 258, 412, 204, 36, 10, FONT_SM, "ZR",
                       T("LED Azul", "Blue LED"),
                       COL_SURFACE, COL_BORDER, COL_MUTED);

    // -----------------------------------------------------------------------
    // LEFT BOTTOM CARD: Quick Controls & Recording Capacity (x=24, y=478, w=456, h=180)
    // -----------------------------------------------------------------------
    ui_draw_card(&g_ui, 24, 478, 456, 180, 16, false);
    ui_text(&g_ui, FONT_MD, 42, 494, COL_TEXT, T("Atalhos & Capacidade", "Shortcuts & Storage"));

    char up_lbl[56];
    snprintf(up_lbl, sizeof(up_lbl), "sys-studio  %.16ss", g_sys_uptime);
    ui_text_right(&g_ui, FONT_XS, 462, 498, g_sys_found ? COL_GREEN : COL_AMBER, up_lbl);

    // Shortcut rows
    ui_text(&g_ui, FONT_SM, 42, 528, COL_MUTED, T("Gravar / Parar", "Record / Stop"));
    char trig_txt[64];
    snprintf(trig_txt, sizeof(trig_txt), "%s%s",
             studio_combo_name(g_cfg.combo_preset),
             g_cfg.trigger_capture_doubletap ? T("  ou  Capture 2x", "  or  Capture 2x") : "");
    ui_text_right(&g_ui, FONT_SM, 462, 528, COL_CYAN, trig_txt);

    ui_text(&g_ui, FONT_SM, 42, 556, COL_MUTED, T("Marcar Highlight", "Mark Highlight"));
    ui_text_right(&g_ui, FONT_SM, 462, 556, COL_AMBER, T("L+R+Dir  ou  Capture 1x", "L+R+Right  or  Capture 1x"));

    // Capacity estimate bar
    uint64_t mb_per_min = (g_cfg.dual_audio_track ? 48ULL : 42ULL) + (g_fps_now == 60 ? 21ULL : 0ULL);
    uint64_t est_min = (free_mb > 200) ? ((free_mb - 200) / mb_per_min) : 0;
    double gb_30m = (double)(mb_per_min * 30ULL) / 1024.0;
    char cap_txt[80];
    snprintf(cap_txt, sizeof(cap_txt), T("~%lluh %02llum livres  •  ~%.2f GB / 30 min",
                                         "~%lluh %02llum free  •  ~%.2f GB / 30 min"),
             (unsigned long long)(est_min / 60ULL),
             (unsigned long long)(est_min % 60ULL),
             gb_30m);
    ui_text(&g_ui, FONT_SM, 42, 592, COL_TEXT, cap_txt);

    float used_frac = (total_mb > 0) ? (1.0f - ((float)free_mb / (float)total_mb)) : 0.3f;
    if (used_frac < 0.04f) used_frac = 0.04f;
    if (used_frac > 1.0f)  used_frac = 1.0f;
    ui_fill_rrect(&g_ui, 42, 622, 420, 10, 5, COL_SURFACE);
    ui_fill_hgrad(&g_ui, 42, 622, (int)(420.0f * used_frac), 10, COL_CYAN, COL_CORAL);
    ui_text(&g_ui, FONT_XS, 42, 636, COL_DIM, T("Salvo em /videos/SwitchStudio/*.mkv", "Saved to /videos/SwitchStudio/*.mkv"));

    // -----------------------------------------------------------------------
    // RIGHT COLUMN: Interactive Recorder Settings (x=498, y=88, w=758, h=570)
    // -----------------------------------------------------------------------
    ui_draw_card(&g_ui, 498, 88, 758, 570, 16, false);
    ui_text_mid(&g_ui, FONT_LG, 520, 114, COL_TEXT, T("Configurações do Gravador", "Recorder & Studio Settings"));
    const char *live_pill = T("Aplicadas ao vivo", "Applied live");
    int live_pw = ui_text_width(&g_ui, FONT_XS, live_pill) + 22;
    ui_draw_pill_h(&g_ui, 1236 - live_pw, 101, 26, FONT_XS, live_pill,
                   COL_GREEN_DARK, ui_alpha(COL_GREEN, 150), COL_GREEN);

    const char *titles[OPT_COUNT] = {
        T("Gatilho Capture 2x",        "Double-Tap Capture Trigger"),
        T("Combo Silencioso",          "Silent Button Combo"),
        T("Quadros por Segundo",       "Frames per Second"),
        T("Gravar Microfone",          "Record Microphone"),
        T("Headset USB Universal",     "Universal USB Headset Mic"),
        T("Ganho do Microfone",        "Microphone Gain"),
        T("Volume do Jogo na Mix",     "Game Volume in Mix"),
        T("Voz Pro DSP (Broadcast)",   "Voice Pro DSP (Broadcast)"),
        T("Noise Gate",                "Noise Gate"),
        T("Auto-Ducking",              "Auto-Ducking"),
        T("Áudio Duplo (2 Trilhas)",   "Dual Audio (2 Tracks)"),
        T("LED Azul no Botão HOME",    "HOME Button Blue LED"),
        T("Idioma / Language",         "Language / Idioma")
    };
    const char *subs[OPT_COUNT] = {
        T("Toque duplo rápido no botão Capture para iniciar/parar",    "Quick double-tap Capture button to start/stop recording"),
        T("Atalho sem tirar screenshot na galeria do Switch",          "Clean shortcut without taking a Switch screenshot"),
        g_fps_saved != g_fps_now
            ? (g_fps_saved == 60 ? T("Reinicie o console para passar a 60 fps", "Reboot the console to switch to 60 fps")
                                 : T("Reinicie o console para voltar a 30 fps", "Reboot the console to go back to 30 fps"))
            : (g_fps_now == 60   ? T("Gravação e live a 60 • jogos pesados podem ficar mais lentos", "Recording and live at 60 • heavy games may run slower")
                                 : T("60 deixa a gravação e a live mais fluidas • pede reinício",    "60 makes recording and live smoother • needs a reboot")),
        T("Captura voz (USB/P2) • Desligue para gravar/live só jogo",  "Capture voice (USB/3.5mm) • Turn OFF for game-only"),
        T("Libera mic de qualquer headset USB UAC1 (mantém som)",      "Auto-unlocks any UAC1 USB headset mic (keeps speaker)"),
        T("Amplificação da sua voz na mixagem (recomendado 100–140%)", "Voice boost in mix (recommended 100–140%)"),
        T("Nível do áudio do jogo na trilha principal",                "Game audio volume in main track & live stream"),
        T("Filtro 80 Hz anti-sopro + compressor vocal estilo estúdio", "80 Hz pop filter + studio broadcast vocal compressor"),
        T("Corta ruído de fundo quando você não está falando",         "Cuts background noise when you are not speaking"),
        T("Abaixa o som do jogo suavemente enquanto você fala",        "Smoothly lowers game volume while you speak"),
        T("Trilha 1: Jogo+Voz estéreo  •  Trilha 2: Voz isolada mono", "Track 1: Stereo Mix  •  Track 2: Isolated Mono Voice"),
        T("Anel azul respirando no Joy-Con direito ao gravar/live",    "Breathing blue HOME ring on Right Joy-Con while active"),
        T("Auto detecta o idioma do Switch • Muda instantaneamente",   "Auto detects Switch language • Switches instantly")
    };

    for (int i = 0; i < OPT_COUNT; i++) {
        int ry = OPT_ROW_Y + i * OPT_ROW_STEP;
        int rx = 514;
        int rw = 726;
        int rh = OPT_ROW_H;
        bool foc = (i == sel);

        if (foc) {
            ui_fill_rrect(&g_ui, rx, ry, rw, rh, 9, COL_CARD_HI);
            ui_stroke_rrect(&g_ui, rx, ry, rw, rh, 9, COL_CYAN);
            ui_fill_rrect(&g_ui, rx + 2, ry + 6, 4, rh - 12, 2, COL_CYAN);
        } else if (i % 2 == 1) {
            ui_fill_rrect(&g_ui, rx, ry, rw, rh, 8, (UiColor){ 17, 23, 36, 255 });
        }

        ui_text_mid(&g_ui, FONT_SM, rx + 16, ry + 11, foc ? COL_WHITE : COL_TEXT, titles[i]);
        ui_text_clipped_mid(&g_ui, FONT_XS, rx + 16, ry + 27, 412, (i == OPT_FPS && g_fps_saved != g_fps_now) ? COL_AMBER : COL_DIM, subs[i]);

        int right_edge = rx + rw - 16;

        // Render control widget per option type
        if (i == OPT_CAP_2X || i == OPT_MIC_EN || i == OPT_USB_UNIV ||
            i == OPT_VOICE_DSP || i == OPT_DUAL_TRACK || i == OPT_LED) {
            bool on = false;
            if (i == OPT_CAP_2X)     on = g_cfg.trigger_capture_doubletap;
            if (i == OPT_MIC_EN)     on = g_cfg.mic_enabled;
            if (i == OPT_USB_UNIV)   on = g_cfg.usb_mic_universal;
            if (i == OPT_VOICE_DSP)  on = g_cfg.voice_pro_dsp;
            if (i == OPT_DUAL_TRACK) on = g_cfg.dual_audio_track;
            if (i == OPT_LED)        on = g_cfg.led_indicator;

            ui_text_mid_right(&g_ui, FONT_SM, right_edge - 62, ry + rh / 2, on ? COL_CYAN : COL_DIM,
                              on ? T("LIGADO", "ON") : T("DESLIGADO", "OFF"));
            ui_draw_toggle(&g_ui, right_edge - 50, ry + (rh - 26) / 2, on, foc);
        } else if (i == OPT_COMBO || i == OPT_LANG || i == OPT_FPS) {
            char cbuf[48];
            if (i == OPT_COMBO) {
                snprintf(cbuf, sizeof(cbuf), "<   %s   >", studio_combo_name(g_cfg.combo_preset));
            } else if (i == OPT_FPS) {
                snprintf(cbuf, sizeof(cbuf), "<   %d fps   >", g_fps_saved);
            } else {
                const char *lname = (g_cfg.lang_mode == STUDIO_LANG_PT) ? "Português"
                                  : ((g_cfg.lang_mode == STUDIO_LANG_EN) ? "English"
                                                                         : (g_sys_lang_pt ? "Auto (PT-BR)" : "Auto (EN)"));
                snprintf(cbuf, sizeof(cbuf), "<  %s  >", lname);
            }
            int pw = ui_text_width(&g_ui, FONT_SM, cbuf) + 24;
            int px = right_edge - pw;
            int py = ry + (rh - 26) / 2;
            ui_fill_rrect(&g_ui, px, py, pw, 26, 13, foc ? COL_CYAN_DARK : COL_SURFACE);
            ui_stroke_rrect(&g_ui, px, py, pw, 26, 13, foc ? COL_CYAN : COL_BORDER);
            ui_text_center_xy(&g_ui, FONT_SM, px + pw / 2, ry + rh / 2, foc ? COL_WHITE : COL_CYAN, cbuf);
        } else {
            // Slider rows: slider track at x = right_edge - 254 .. right_edge - 76 (w=178), value pill on right
            float frac = 0.0f;
            char vbuf[24];
            UiColor scol = COL_CYAN;
            if (i == OPT_MIC_GAIN) {
                frac = (float)g_cfg.mic_gain_pct / 600.0f;
                snprintf(vbuf, sizeof(vbuf), "%d%%", g_cfg.mic_gain_pct);
                scol = (g_cfg.mic_gain_pct > 260) ? COL_AMBER : COL_CYAN;
            } else if (i == OPT_GAME_VOL) {
                frac = (float)g_cfg.game_vol_pct / 200.0f;
                snprintf(vbuf, sizeof(vbuf), "%d%%", g_cfg.game_vol_pct);
            } else if (i == OPT_NOISE_GATE) {
                frac = (float)g_cfg.noise_gate_pct / 15.0f;
                if (g_cfg.noise_gate_pct == 0) snprintf(vbuf, sizeof(vbuf), "OFF");
                else snprintf(vbuf, sizeof(vbuf), "%d%%", g_cfg.noise_gate_pct);
                scol = COL_GREEN;
            } else {
                frac = (float)g_cfg.auto_duck_pct / 60.0f;
                if (g_cfg.auto_duck_pct == 0) snprintf(vbuf, sizeof(vbuf), "OFF");
                else snprintf(vbuf, sizeof(vbuf), "%d%%", g_cfg.auto_duck_pct);
                scol = COL_AMBER;
            }

            ui_draw_slider(&g_ui, right_edge - 254, ry + rh / 2, 178, frac, scol, foc);
            ui_fill_rrect(&g_ui, right_edge - 64, ry + (rh - 24) / 2, 64, 24, 12, foc ? COL_CYAN_DARK : COL_SURFACE);
            ui_text_center_xy(&g_ui, FONT_SM, right_edge - 32, ry + rh / 2, foc ? COL_WHITE : COL_TEXT, vbuf);
        }
    }
}

static void render_tab_videos(int vid_sel, int scroll_row) {
    // Summary bar
    uint64_t total_bytes = 0;
    for (int i = 0; i < g_video_count; i++) total_bytes += g_videos[i].size_bytes;

    const char *gal_title = T("Galeria de Gravações", "Recording Gallery");
    ui_text(&g_ui, FONT_LG, 28, 90, COL_TEXT, gal_title);
    int gx = 28 + ui_text_width(&g_ui, FONT_LG, gal_title) + 18;
    char sub[96];
    snprintf(sub, sizeof(sub), T("%d %s  •  %.1f MB em /videos/SwitchStudio/",
                                 "%d %s  •  %.1f MB in /videos/SwitchStudio/"),
             g_video_count,
             g_video_count == 1 ? T("vídeo", "video") : T("vídeos", "videos"),
             (double)total_bytes / (1024.0 * 1024.0));
    ui_text(&g_ui, FONT_SM, gx, 95, COL_MUTED, sub);

    if (g_video_count == 0) {
        ui_draw_card(&g_ui, 260, 210, 760, 270, 20, false);
        ui_fill_circle(&g_ui, 640, 290, 34, COL_CYAN_DARK);
        ui_draw_play_triangle(&g_ui, 643, 290, 24, COL_CYAN);
        ui_text_center(&g_ui, FONT_XL, 640, 340, COL_TEXT,
                       T("Nenhuma gravação encontrada ainda", "No recordings found yet"));
        char tip[128];
        snprintf(tip, sizeof(tip),
                 T("Abra qualquer jogo e aperte %s (ou Capture 2x) para começar a gravar!",
                   "Launch any game and press %s (or double-tap Capture) to record!"),
                 studio_combo_name(g_cfg.combo_preset));
        ui_text_center(&g_ui, FONT_MD, 640, 384, COL_MUTED, tip);
        ui_text_center(&g_ui, FONT_SM, 640, 420, COL_DIM,
                       T("Os vídeos aparecerão aqui com miniatura e player integrado.",
                         "Recordings will appear here with thumbnails and built-in player."));
        return;
    }

    // 3 columns x 2 visible rows (cards 396x248, gap 22x18)
    const int cols = 3;
    const int card_w = 396;
    const int card_h = 248;
    const int gap_x  = 22;
    const int gap_y  = 18;
    const int base_x = 24;
    const int base_y = 134;

    int first_idx = scroll_row * cols;
    int last_idx  = first_idx + cols * 2;
    if (last_idx > g_video_count) last_idx = g_video_count;

    for (int i = first_idx; i < last_idx; i++) {
        int rel = i - first_idx;
        int col = rel % cols;
        int row = rel / cols;
        int cx  = base_x + col * (card_w + gap_x);
        int cy  = base_y + row * (card_h + gap_y);
        bool foc = (i == vid_sel);

        ui_draw_card(&g_ui, cx, cy, card_w, card_h, 14, foc);

        // 16:9 Thumbnail area (376 x 176)
        int tx = cx + 10, ty = cy + 10, tw = card_w - 20, th = 174;
        ui_fill_rrect(&g_ui, tx, ty, tw, th, 8, COL_SURFACE);
        if (g_videos[i].thumb) {
            SDL_Rect dst = { tx, ty, tw, th };
            SDL_RenderCopy(g_ui.renderer, g_videos[i].thumb, NULL, &dst);
        } else {
            ui_text_center_xy(&g_ui, FONT_XS, tx + tw / 2, ty + th / 2, COL_DIM,
                              g_videos[i].probed ? T("Sem miniatura", "No thumbnail")
                                                 : T("Carregando miniatura...", "Loading thumbnail..."));
        }

        // Bottom gradient scrim on thumbnail for readable badges
        ui_fill_vfade(&g_ui, tx, ty + th - 60, tw, 60, (UiColor){ 8, 12, 20, 225 }, true);

        // Centered Play badge on focused video
        if (foc) {
            ui_fill_circle(&g_ui, tx + tw / 2, ty + th / 2 - 4, 28, (UiColor){ 10, 14, 24, 190 });
            ui_stroke_rrect(&g_ui, tx + tw / 2 - 28, ty + th / 2 - 32, 56, 56, 28, COL_CYAN);
            ui_draw_play_triangle(&g_ui, tx + tw / 2 + 3, ty + th / 2 - 4, 20, COL_WHITE);
        }

        // Audio Track pill + Highlights pill bottom-left inside thumbnail
        int bx = tx + 8;
        if (g_videos[i].audio_tracks >= 2) {
            bx += ui_draw_pill(&g_ui, bx, ty + th - 28, FONT_XS, T("2 Trilhas", "2 Tracks"),
                               (UiColor){ 14, 66, 84, 225 }, COL_CYAN) + 6;
        }
        if (g_videos[i].highlights > 0) {
            char hbuf[24];
            snprintf(hbuf, sizeof(hbuf), "* %d HL", g_videos[i].highlights);
            ui_draw_pill(&g_ui, bx, ty + th - 28, FONT_XS, hbuf, (UiColor){ 84, 54, 14, 230 }, COL_AMBER);
        }

        // Duration pill bottom-right inside thumbnail
        char dur_s[20];
        format_dur_short(g_videos[i].duration_ms, dur_s, sizeof(dur_s));
        int dw = ui_text_width(&g_ui, FONT_XS, dur_s) + 16;
        ui_fill_rrect(&g_ui, tx + tw - dw - 8, ty + th - 28, dw, 22, 6, (UiColor){ 8, 12, 20, 220 });
        ui_text_center_xy(&g_ui, FONT_XS, tx + tw - dw / 2 - 8, ty + th - 17, COL_WHITE, dur_s);

        // Card footer text
        ui_text_clipped(&g_ui, FONT_MD, cx + 14, cy + 193, card_w - 28, foc ? COL_WHITE : COL_TEXT, g_videos[i].pretty_title);

        char mline[64];
        snprintf(mline, sizeof(mline), "%.1f MB  •  720p%s  •  %s",
                 (double)g_videos[i].size_bytes / (1024.0 * 1024.0),
                 g_videos[i].fps == 60 ? "60" : (g_videos[i].fps == 30 ? "30" : ""),
                 g_videos[i].name);
        ui_text_clipped(&g_ui, FONT_XS, cx + 14, cy + 219, card_w - 28, COL_MUTED, mline);
    }

    // Scroll indicator if more than 6 videos
    int total_rows = (g_video_count + cols - 1) / cols;
    if (total_rows > 2) {
        int bar_h = 514;
        int thumb_h = (bar_h * 2) / total_rows;
        if (thumb_h < 40) thumb_h = 40;
        int max_scroll = total_rows - 2;
        int thumb_y = 134 + (scroll_row * (bar_h - thumb_h)) / max_scroll;
        ui_fill_rrect(&g_ui, 1266, 134, 6, bar_h, 3, COL_SURFACE);
        ui_fill_rrect(&g_ui, 1266, thumb_y, 6, thumb_h, 3, COL_CYAN);
    }
}

static void render_tab_system(void) {
    // Left card: Game Shortcuts + sys-studio live status
    ui_draw_card(&g_ui, 24, 88, 596, 570, 16, false);
    ui_text(&g_ui, FONT_LG, 44, 104, COL_TEXT, T("Guia Rápido Durante o Jogo", "In-Game Quick Guide"));

    const int lx = 44;
    int y = 148;

    ui_fill_rrect(&g_ui, lx, y, 556, 54, 10, COL_SURFACE);
    ui_text(&g_ui, FONT_SM, lx + 14, y + 8, COL_MUTED, T("Iniciar / Parar Gravação Local", "Start / Stop Local Recording"));
    char rec_sh[64];
    snprintf(rec_sh, sizeof(rec_sh), "%s   %s", studio_combo_name(g_cfg.combo_preset),
             T("ou   Capture 2x rápido", "or   Double-tap Capture"));
    ui_text(&g_ui, FONT_MD, lx + 14, y + 27, COL_CYAN, rec_sh);
    y += 64;

    ui_fill_rrect(&g_ui, lx, y, 556, 54, 10, COL_SURFACE);
    ui_text(&g_ui, FONT_SM, lx + 14, y + 8, COL_MUTED, T("Live Stream (YouTube / Twitch / Kick / RTMP)", "Live Stream (YouTube / Twitch / Kick / RTMP)"));
    ui_text(&g_ui, FONT_MD, lx + 14, y + 27, COL_CORAL, T("L + R + ↓ (segurar 1,5s após preparar na aba Live)", "L + R + Down (hold 1.5s after arming in Live tab)"));
    y += 64;

    ui_fill_rrect(&g_ui, lx, y, 556, 54, 10, COL_SURFACE);
    ui_text(&g_ui, FONT_SM, lx + 14, y + 8, COL_MUTED, T("Marcar Highlight & LED Azul HOME", "Mark Highlight & HOME Blue LED"));
    ui_text(&g_ui, FONT_SM, lx + 14, y + 29, COL_AMBER, T("L+R+Dir ou Capture 1x  •  LED respirando: Ativo", "L+R+Right or Capture 1x  •  Breathing LED: Active"));
    y += 74;

    ui_text(&g_ui, FONT_LG, lx, y, COL_TEXT, T("Motor em Segundo Plano (sys-studio)", "Background Engine (sys-studio)"));
    y += 38;

    ui_fill_rrect(&g_ui, lx, y, 556, 200, 12, COL_SURFACE);
    ui_stroke_rrect(&g_ui, lx, y, 556, 200, 12, (UiColor){ 32, 44, 66, 255 });

    char sline[160];
    snprintf(sline, sizeof(sline), T("Estado: %s   (uptime: %ss)", "State: %s   (uptime: %ss)"), g_sys_state, g_sys_uptime);
    ui_text_clipped(&g_ui, FONT_MD, lx + 16, y + 14, 524, g_sys_found ? COL_GREEN : COL_AMBER, sline);

    snprintf(sline, sizeof(sline), T("Última parada: %s", "Last stop: %s"), g_sys_stop[0] ? stop_reason_text(g_sys_stop, g_lang_pt) : "-");
    ui_text_clipped(&g_ui, FONT_SM, lx + 16, y + 43, 524, COL_TEXT, sline);

    if (g_cap_frames) {
        snprintf(sline, sizeof(sline), T("Última gravação ou live: %u,%02u fps  •  quadros perdidos: %u de %u",
                                         "Last recording or live: %u.%02u fps  •  pictures lost: %u of %u"),
                 g_cap_fps100 / 100, g_cap_fps100 % 100, g_cap_lost, g_cap_frames + g_cap_lost);
        ui_text_clipped(&g_ui, FONT_SM, lx + 16, y + 65, 524, g_cap_lost * 100 > g_cap_frames ? COL_AMBER : COL_GREEN, sline);
    }

    ui_text(&g_ui, FONT_XS, lx + 16, y + 92, COL_CYAN, T("USB:HS MITM (Headsets USB Universais):", "USB:HS MITM (Universal USB Headsets):"));
    ui_text_clipped(&g_ui, FONT_XS, lx + 16, y + 108, 524, COL_MUTED, g_sys_mitm[0] ? g_sys_mitm : T("(aguardando status.log)", "(waiting for status.log)"));

    ui_text(&g_ui, FONT_XS, lx + 16, y + 134, COL_CYAN, T("Telemetria de Microfone:", "Microphone Telemetry:"));
    ui_text_clipped(&g_ui, FONT_XS, lx + 16, y + 150, 524, COL_MUTED, g_sys_mic[0] ? g_sys_mic : T("(aguardando captura)", "(waiting for capture)"));

    ui_text(&g_ui, FONT_XS, lx + 16, y + 176, COL_DIM, "Logs: /config/switchstudio/status.log  •  capture_report.log");

    // Right card: Mic & USB X-Ray Log
    ui_draw_card(&g_ui, 640, 88, 616, 570, 16, false);
    ui_text(&g_ui, FONT_LG, 660, 104, COL_TEXT, T("Raio-X do Microfone & USB", "Microphone & USB X-Ray"));
    const char *rx_lbl = T("[X] Atualizar", "[X] Refresh");
    int rx_w = ui_text_width(&g_ui, FONT_XS, rx_lbl) + 22;
    ui_draw_pill_h(&g_ui, 1236 - rx_w, 102, 26, FONT_XS, rx_lbl, COL_CYAN_DARK, ui_alpha(COL_CYAN, 150), COL_CYAN);

    ui_fill_rrect(&g_ui, 660, 148, 576, 490, 12, COL_SURFACE);
    ui_stroke_rrect(&g_ui, 660, 148, 576, 490, 12, (UiColor){ 32, 44, 66, 255 });

    if (g_xray_count == 0) {
        ui_text_center_xy(&g_ui, FONT_SM, 660 + 288, 390, COL_DIM,
                          T("Aperte [X] para gerar o diagnóstico de áudio.",
                            "Press [X] to generate audio diagnostics."));
    } else {
        for (int i = 0; i < g_xray_count && i < 18; i++) {
            UiColor lc = (i == 0) ? COL_CYAN : ((i <= 4) ? COL_TEXT : COL_MUTED);
            ui_text_clipped(&g_ui, FONT_SM, 676, 164 + i * 26, 544, lc, g_xray_lines[i]);
        }
    }
}

static void render_voice_test_modal(void) {
    if (g_vtest_phase == VTEST_IDLE) return;

    ui_fill_rect(&g_ui, 0, 0, UI_SCREEN_W, UI_SCREEN_H, (UiColor){ 4, 7, 12, 200 });
    const int mx = 360, my = 200, mw = 560, mh = 310;
    ui_draw_card(&g_ui, mx, my, mw, mh, 20, true);

    if (g_vtest_phase == VTEST_RECORDING) {
        float frac = (float)g_vtest_collected / (float)TEST_PLAY_FRAMES;
        if (frac > 1.0f) frac = 1.0f;

        const char *rt = T("GRAVANDO...", "RECORDING...");
        int rtw = ui_text_width(&g_ui, FONT_LG, rt);
        int rsx = mx + (mw - (rtw + 26)) / 2;
        ui_fill_circle(&g_ui, rsx + 8, my + 44, 8, COL_CORAL);
        ui_text_mid(&g_ui, FONT_LG, rsx + 26, my + 44, COL_WHITE, rt);
        ui_text_center(&g_ui, FONT_MD, mx + mw / 2, my + 74, COL_MUTED,
                       T("Fale agora no seu headset!", "Speak into your headset now!"));

        // Mini live waveform inside modal
        ui_fill_rrect(&g_ui, mx + 40, my + 112, mw - 80, 74, 12, COL_SURFACE);
        int bars = 36;
        int step = (mw - 104) / bars;
        for (int i = 0; i < bars; i++) {
            float v = g_wave_hist[WAVE_BARS - bars + i];
            int hh = (int)(v * 28.0f);
            if (hh < 2) hh = 2;
            ui_fill_rrect(&g_ui, mx + 52 + i * step, my + 149 - hh, step - 3, hh * 2, 2, COL_CORAL);
        }

        // Progress bar
        ui_fill_rrect(&g_ui, mx + 40, my + 206, mw - 80, 12, 6, COL_SURFACE);
        int fw = (int)(frac * (float)(mw - 80));
        if (fw >= 8) ui_fill_hgrad(&g_ui, mx + 40, my + 206, fw, 12, COL_CORAL, COL_AMBER);

        char cfg_s[96];
        snprintf(cfg_s, sizeof(cfg_s), T("Ganho %d%%  •  Gate %d%%  •  Voz Pro DSP: %s",
                                         "Gain %d%%  •  Gate %d%%  •  Voice Pro DSP: %s"),
                 g_cfg.mic_gain_pct, g_cfg.noise_gate_pct, g_cfg.voice_pro_dsp ? "ON" : "OFF");
        ui_text_center(&g_ui, FONT_XS, mx + mw / 2, my + 234, COL_DIM, cfg_s);
    } else {
        float frac = (g_vtest_collected > 0) ? ((float)g_vtest_played / (float)g_vtest_collected) : 0.0f;
        if (frac > 1.0f) frac = 1.0f;

        const char *pt = T("REPRODUZINDO", "PLAYBACK");
        int ptw = ui_text_width(&g_ui, FONT_LG, pt);
        int psx = mx + (mw - (ptw + 26)) / 2;
        ui_fill_circle(&g_ui, psx + 8, my + 44, 8, COL_GREEN);
        ui_text_mid(&g_ui, FONT_LG, psx + 26, my + 44, COL_WHITE, pt);

        char pk_s[64];
        snprintf(pk_s, sizeof(pk_s), T("Ouvindo no headset/TV  •  Pico: %d%%",
                                       "Playing on headset/TV  •  Peak: %d%%"), g_vtest_peak_pct);
        ui_text_center(&g_ui, FONT_MD, mx + mw / 2, my + 84, COL_CYAN, pk_s);

        ui_fill_rrect(&g_ui, mx + 40, my + 150, mw - 80, 14, 7, COL_SURFACE);
        int fw = (int)(frac * (float)(mw - 80));
        if (fw >= 8) ui_fill_hgrad(&g_ui, mx + 40, my + 150, fw, 14, COL_CYAN, COL_GREEN);

        ui_text_center(&g_ui, FONT_SM, mx + mw / 2, my + 192, COL_MUTED,
                       g_vtest_peak_pct < 15 ? T("Dica: tente aumentar o Ganho do Microfone",
                                                 "Tip: try raising Microphone Gain")
                       : (g_vtest_peak_pct > 95 ? T("Dica: voz forte, pode baixar um pouco o Ganho",
                                                    "Tip: loud voice, you can lower Gain slightly")
                                                : T("Nível excelente para gravação!",
                                                    "Great vocal level for recording & live!")));
    }

    ui_text_center(&g_ui, FONT_SM, mx + mw / 2, my + 266, COL_MUTED, T("Aperte [B] para cancelar", "Press [B] to cancel"));
}

static void render_delete_modal(int vid_sel) {
    if (!g_confirm_delete || vid_sel < 0 || vid_sel >= g_video_count) return;

    ui_fill_rect(&g_ui, 0, 0, UI_SCREEN_W, UI_SCREEN_H, (UiColor){ 4, 7, 12, 200 });
    const int mx = 390, my = 230, mw = 500, mh = 240;
    ui_fill_rrect(&g_ui, mx, my, mw, mh, 18, COL_CARD_HI);
    ui_stroke_rrect(&g_ui, mx, my, mw, mh, 18, COL_CORAL);

    ui_text_center(&g_ui, FONT_LG, mx + mw / 2, my + 26, COL_CORAL, T("Apagar esta gravação?", "Delete this recording?"));
    ui_text_center(&g_ui, FONT_MD, mx + mw / 2, my + 74, COL_TEXT, g_videos[vid_sel].pretty_title);

    char info[96];
    snprintf(info, sizeof(info), "%s  (%.1f MB)",
             g_videos[vid_sel].name, (double)g_videos[vid_sel].size_bytes / (1024.0 * 1024.0));
    ui_text_center(&g_ui, FONT_SM, mx + mw / 2, my + 106, COL_MUTED, info);

    // Buttons (also touchable, exact centered key-caps!)
    ui_draw_action_btn(&g_ui, mx + 42, my + 162, 196, 46, 12, FONT_MD, "A", T("Sim, Apagar", "Yes, Delete"),
                       COL_CORAL, ui_alpha(COL_WHITE, 80), COL_WHITE);

    ui_draw_action_btn(&g_ui, mx + 262, my + 162, 196, 46, 12, FONT_MD, "B", T("Cancelar", "Cancel"),
                       COL_SURFACE, COL_BORDER, COL_TEXT);
}

static void render_toast(void) {
    if (g_toast_timer <= 0 || !g_toast_msg[0]) return;
    int tw = ui_text_width(&g_ui, FONT_SM, g_toast_msg) + 34;
    int tx = UI_SCREEN_W - 24 - tw;
    int ty = 86;
    uint8_t a = (g_toast_timer < 20) ? (uint8_t)((g_toast_timer * 235) / 20) : 235;
    ui_fill_rrect(&g_ui, tx, ty, tw, 36, 18, (UiColor){ 16, 26, 42, a });
    ui_stroke_rrect(&g_ui, tx, ty, tw, 36, 18, ui_alpha(COL_CYAN, a));
    ui_text_center_xy(&g_ui, FONT_SM, tx + tw / 2, ty + 18, ui_alpha(COL_TEXT, a), g_toast_msg);
}

// ---------------------------------------------------------------------------
// Main Application Loop
// ---------------------------------------------------------------------------
int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    if (!ui_gfx_init(&g_ui)) {
        return 1;
    }

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    hidInitializeTouchScreen();

    i18n_detect_system();
    if (!studio_config_load(&g_cfg)) {
        studio_config_save(&g_cfg);
    }
    i18n_apply(g_cfg.lang_mode);
    fps_setting_recover();
    read_fps_setting();

    u64 my_aruid = appletGetAppletResourceUserId();
    bool mic_ok = mic_open(&g_mic, g_mic_pool, my_aruid) && mic_start(&g_mic);
    write_mic_xray_log(my_aruid);

    AppTab tab     = TAB_STUDIO;
    int sel        = 0;
    int vid_sel    = 0;
    int scroll_row = 0;

    int32_t vu_peak_hold = 0;
    int     vu_hold_timer = 0;

    read_sysmodule_summary();
    scan_videos();
    char seen_state[sizeof(g_sys_state)];
    copy_str(seen_state, sizeof(seen_state), g_sys_state);
    uint64_t free_mb  = get_free_mb();
    uint64_t total_mb = get_total_mb();
    uint64_t tick     = 0;

    // Smooth button repeat counters (Up/Down/Left/Right)
    int rep_up = 0, rep_dn = 0, rep_lt = 0, rep_rt = 0;
    bool prev_touch = false;
    int  last_tap_vid = -1;
    uint64_t last_tap_ms = 0;

    while (appletMainLoop()) {
        tick++;
        padUpdate(&pad);
        u64 kDown = padGetButtonsDown(&pad);
        u64 kHeld = padGetButtons(&pad);

        // Combine D-Pad + Left Stick cleanly with auto-repeat
        bool h_up = (kHeld & (HidNpadButton_Up    | HidNpadButton_StickLUp))    != 0;
        bool h_dn = (kHeld & (HidNpadButton_Down  | HidNpadButton_StickLDown))  != 0;
        bool h_lt = (kHeld & (HidNpadButton_Left  | HidNpadButton_StickLLeft))  != 0;
        bool h_rt = (kHeld & (HidNpadButton_Right | HidNpadButton_StickLRight)) != 0;

        bool nav_up = ((kDown & (HidNpadButton_Up    | HidNpadButton_StickLUp))    != 0) || (h_up && rep_up > 18 && (rep_up % 4) == 0);
        bool nav_dn = ((kDown & (HidNpadButton_Down  | HidNpadButton_StickLDown))  != 0) || (h_dn && rep_dn > 18 && (rep_dn % 4) == 0);
        bool nav_lt = ((kDown & (HidNpadButton_Left  | HidNpadButton_StickLLeft))  != 0) || (h_lt && rep_lt > 16 && (rep_lt % 3) == 0);
        bool nav_rt = ((kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) != 0) || (h_rt && rep_rt > 16 && (rep_rt % 3) == 0);

        rep_up = h_up ? (rep_up + 1) : 0;
        rep_dn = h_dn ? (rep_dn + 1) : 0;
        rep_lt = h_lt ? (rep_lt + 1) : 0;
        rep_rt = h_rt ? (rep_rt + 1) : 0;

        // Poll touchscreen (1280x720 coordinates match logical UI 1:1!)
        HidTouchScreenState tstate;
        memset(&tstate, 0, sizeof(tstate));
        hidGetTouchScreenStates(&tstate, 1);
        bool touching  = (tstate.count > 0);
        bool touch_new = touching && !prev_touch;
        int  tx = touching ? (int)tstate.touches[0].x : -1;
        int  ty = touching ? (int)tstate.touches[0].y : -1;
        prev_touch = touching;

        // -------------------------------------------------------------------
        // MODE 1: Fullscreen Video Player active
        // -------------------------------------------------------------------
        if (g_player) {
            bool close_player = (kDown & HidNpadButton_B) != 0;
            if (!close_player && (kDown & HidNpadButton_Plus)) break;
            if (!close_player) {
                if (kDown & HidNpadButton_A)  video_player_toggle_pause(g_player);
                if (kDown & HidNpadButton_X)  video_player_toggle_audio_track(g_player);
                if (kDown & HidNpadButton_L)  video_player_seek_rel(g_player, -30000);
                if (kDown & HidNpadButton_R)  video_player_seek_rel(g_player, +30000);
                if (kDown & HidNpadButton_ZL) video_player_jump_highlight(g_player, -1);
                if (kDown & HidNpadButton_ZR) video_player_jump_highlight(g_player, +1);
                if (nav_lt)                   video_player_seek_rel(g_player, -10000);
                if (nav_rt)                   video_player_seek_rel(g_player, +10000);
                if (kDown & (HidNpadButton_Y | HidNpadButton_Up | HidNpadButton_Down)) {
                    video_player_poke_osd(g_player);
                }
                if (touching && video_player_handle_touch(g_player, tx, ty, touch_new)) {
                    close_player = true;
                }
            }
            if (close_player) {
                video_player_close(g_player);
                g_player = NULL;
                // Cleanly restore live mic monitoring for Studio tab
                mic_ok = mic_open(&g_mic, g_mic_pool, appletGetAppletResourceUserId()) && mic_start(&g_mic);
                vu_peak_hold = 0;
                continue;
            }

            video_player_update(g_player);
            ui_begin_frame(&g_ui, COL_BLACK);
            video_player_render(g_player, &g_ui);
            ui_end_frame(&g_ui);
            continue;
        }

        // -------------------------------------------------------------------
        // MODE 2: Main Studio Application
        // -------------------------------------------------------------------
        if (kDown & HidNpadButton_Plus) break;

        if (g_toast_timer > 0) g_toast_timer--;

        // Handle active modals first
        if (g_vtest_phase != VTEST_IDLE) {
            if (kDown & HidNpadButton_B) {
                voice_test_cancel();
                show_toast(T("Teste de voz cancelado", "Voice test canceled"));
            } else {
                voice_test_update();
            }
        } else if (g_confirm_delete) {
            bool do_del = (kDown & HidNpadButton_A) != 0;
            bool do_can = (kDown & HidNpadButton_B) != 0;
            if (touch_new) {
                if (ui_pt_in_rect(tx, ty, 390 + 42, 230 + 162, 196, 46))  do_del = true;
                if (ui_pt_in_rect(tx, ty, 390 + 262, 230 + 162, 196, 46)) do_can = true;
            }
            if (do_del) {
                g_confirm_delete = false;
                delete_video_entry(vid_sel);
                if (vid_sel >= g_video_count && g_video_count > 0) vid_sel = g_video_count - 1;
                if (vid_sel < 0) vid_sel = 0;
                free_mb = get_free_mb();
            } else if (do_can) {
                g_confirm_delete = false;
            }
        } else {
            // Tab switching via L / R or Header Touch (preserve cached thumbnails!)
            AppTab before_tab = tab;
            if (kDown & HidNpadButton_L) {
                tab = (AppTab)(((int)tab - 1 + TAB_COUNT) % TAB_COUNT);
                if (tab == TAB_VIDEOS && g_video_count == 0) scan_videos();
                if (tab == TAB_SYSTEM) { read_sysmodule_summary(); load_xray_preview(); }
            }
            if (kDown & HidNpadButton_R) {
                tab = (AppTab)(((int)tab + 1) % TAB_COUNT);
                if (tab == TAB_VIDEOS && g_video_count == 0) scan_videos();
                if (tab == TAB_SYSTEM) { read_sysmodule_summary(); load_xray_preview(); }
            }
            if (touch_new && ty < 72) {
                if (ui_pt_in_rect(tx, ty, 334, 10, 116, 52)) { tab = TAB_STUDIO; }
                else if (ui_pt_in_rect(tx, ty, 456, 10, 104, 52)) { tab = TAB_LIVE; }
                else if (ui_pt_in_rect(tx, ty, 566, 10, 178, 52)) { tab = TAB_VIDEOS; if (g_video_count == 0) scan_videos(); }
                else if (ui_pt_in_rect(tx, ty, 750, 10, 124, 52)) { tab = TAB_SYSTEM; read_sysmodule_summary(); load_xray_preview(); }
            }

            if (tab == TAB_LIVE) {
                bool live_cfg_changed = false;
                const char *msg = live_tab_input(kDown, touch_new, tx, ty,
                                                 before_tab != tab || tick % 90 == 0,
                                                 mic_ok, &g_cfg, &live_cfg_changed);
                if (live_cfg_changed) {
                    studio_config_save(&g_cfg);
                    notify_sysmodule_reload();
                }
                if (msg) show_toast(msg);
            } else if (tab == TAB_STUDIO) {
                if (nav_up) sel = (sel - 1 + OPT_COUNT) % OPT_COUNT;
                if (nav_dn) sel = (sel + 1) % OPT_COUNT;
                bool once = sel == OPT_FPS; // Rewrites a file: one press, one change
                if (once ? (kDown & (HidNpadButton_Left | HidNpadButton_StickLLeft)) != 0 : nav_lt) adjust_option(sel, -1);
                if ((once ? (kDown & (HidNpadButton_Right | HidNpadButton_StickLRight)) != 0 : nav_rt) || (kDown & HidNpadButton_A)) adjust_option(sel, +1);

                if (kDown & HidNpadButton_X) {
                    mic_close(&g_mic);
                    mic_ok = mic_open(&g_mic, g_mic_pool, appletGetAppletResourceUserId()) && mic_start(&g_mic);
                    write_mic_xray_log(appletGetAppletResourceUserId());
                    vu_peak_hold = 0;
                    show_toast(mic_ok ? T("Microfone conectado!", "Microphone connected!")
                                      : T("Microfone não detectado", "Microphone not detected"));
                }
                if (kDown & HidNpadButton_Y)  voice_test_start();
                if (kDown & HidNpadButton_ZR) blink_home_led_test();

                // Touchscreen support on Studio tab
                if (touch_new) {
                    if (ui_pt_in_rect(tx, ty, 42, 362, 420, 40)) {
                        voice_test_start();
                    } else if (ui_pt_in_rect(tx, ty, 42, 412, 204, 36)) {
                        mic_close(&g_mic);
                        mic_ok = mic_open(&g_mic, g_mic_pool, appletGetAppletResourceUserId()) && mic_start(&g_mic);
                        write_mic_xray_log(appletGetAppletResourceUserId());
                        vu_peak_hold = 0;
                        show_toast(mic_ok ? T("Microfone conectado!", "Microphone connected!")
                                          : T("Microfone não detectado", "Microphone not detected"));
                    } else if (ui_pt_in_rect(tx, ty, 258, 412, 204, 36)) {
                        blink_home_led_test();
                    }
                }
                // Setting rows touch + live slider drag (one row every OPT_ROW_STEP)
                if (touching && tx >= 514 && tx < 1240 && ty >= OPT_ROW_Y && ty < OPT_ROW_Y + OPT_COUNT * OPT_ROW_STEP) {
                    int row = (ty - OPT_ROW_Y) / OPT_ROW_STEP;
                    if (row >= 0 && row < OPT_COUNT && (ty - OPT_ROW_Y) % OPT_ROW_STEP < OPT_ROW_H) {
                        sel = row;
                        bool is_slider = (row == OPT_MIC_GAIN || row == OPT_GAME_VOL ||
                                          row == OPT_NOISE_GATE || row == OPT_AUTO_DUCK);
                        if (is_slider && tx >= 960 && tx <= 1164) {
                            float frac = (float)(tx - 970) / 178.0f;
                            set_slider_by_fraction(row, frac);
                        } else if (touch_new) {
                            adjust_option(row, +1);
                        }
                    }
                }
            } else if (tab == TAB_VIDEOS) {
                const int cols = 3;
                if (g_video_count > 0) {
                    if (nav_lt) vid_sel = (vid_sel - 1 + g_video_count) % g_video_count;
                    if (nav_rt) vid_sel = (vid_sel + 1) % g_video_count;
                    if (nav_up) {
                        if (vid_sel >= cols) vid_sel -= cols;
                        else vid_sel = g_video_count - 1;
                    }
                    if (nav_dn) {
                        if (vid_sel + cols < g_video_count) vid_sel += cols;
                        else vid_sel = 0;
                    }

                    // Keep selected row visible in 2-row viewport
                    int sel_row = vid_sel / cols;
                    if (sel_row < scroll_row) scroll_row = sel_row;
                    if (sel_row >= scroll_row + 2) scroll_row = sel_row - 1;

                    // Open Fullscreen Player on [A]
                    bool launch_player = (kDown & HidNpadButton_A) != 0;

                    // Touch on Gallery cards (1st tap selects, 2nd tap opens player!)
                    if (touch_new && ty >= 134 && ty < 650) {
                        for (int rel = 0; rel < 6; rel++) {
                            int idx = scroll_row * cols + rel;
                            if (idx >= g_video_count) break;
                            int cx = 24 + (rel % cols) * (396 + 22);
                            int cy = 134 + (rel / cols) * (248 + 18);
                            if (ui_pt_in_rect(tx, ty, cx, cy, 396, 248)) {
                                uint64_t now = SDL_GetTicks64();
                                if (vid_sel == idx && last_tap_vid == idx && (now - last_tap_ms) < 2500) {
                                    launch_player = true;
                                } else {
                                    vid_sel = idx;
                                    last_tap_vid = idx;
                                    last_tap_ms  = now;
                                }
                                break;
                            }
                        }
                    }

                    if (launch_player) {
                        // Pause live USB mic during playback for 100% CPU & USB stability
                        mic_close(&g_mic);
                        mic_ok = false;

                        char full[240];
                        snprintf(full, sizeof(full), "%s/%s", STUDIO_DIR_OUTPUT, g_videos[vid_sel].name);
                        g_player = video_player_open(g_ui.renderer, full,
                                                     g_videos[vid_sel].pretty_title,
                                                     g_videos[vid_sel].size_bytes,
                                                     g_videos[vid_sel].fps);
                        if (!g_player) {
                            mic_ok = mic_open(&g_mic, g_mic_pool, appletGetAppletResourceUserId()) && mic_start(&g_mic);
                            show_toast(T("Não foi possível abrir este vídeo", "Failed to open this video"));
                        } else {
                            continue;
                        }
                    }

                    if (kDown & HidNpadButton_X) {
                        g_confirm_delete = true;
                    }
                }
                if ((kDown & HidNpadButton_Y) && !g_confirm_delete) {
                    rescan_videos(&vid_sel, &scroll_row);
                    free_mb = get_free_mb();
                    show_toast(T("Lista de vídeos atualizada", "Video list refreshed"));
                }
            } else {
                // TAB_SYSTEM
                if (kDown & HidNpadButton_X || (touch_new && ui_pt_in_rect(tx, ty, 1070, 96, 170, 40))) {
                    read_sysmodule_summary();
                    write_mic_xray_log(appletGetAppletResourceUserId());
                    show_toast(T("Diagnóstico atualizado", "Diagnostics refreshed"));
                }
            }
        }

        // Poll live mic for VU meter & scrolling waveform (when not playing voice test audio)
        if (mic_ok && g_vtest_phase != VTEST_PLAYING) {
            if (g_vtest_phase == VTEST_IDLE) {
                mic_poll_once(&g_mic, 4000000ULL);
                int16_t discard[1024];
                mic_ring_read(&g_mic, discard, 1024);
            }
            if (g_mic.peak_vu >= vu_peak_hold) {
                vu_peak_hold = g_mic.peak_vu;
                vu_hold_timer = 45;
            } else if (vu_hold_timer > 0) {
                vu_hold_timer--;
            } else if (vu_peak_hold > 0) {
                vu_peak_hold = (vu_peak_hold * 9) / 10;
            }

            // Advance waveform every 2 frames (~30 Hz smooth oscilloscope!)
            if ((++g_wave_tick % 2) == 0) {
                memmove(&g_wave_hist[0], &g_wave_hist[1], (WAVE_BARS - 1) * sizeof(float));
                float amp = (float)(g_mic.peak_vu * g_cfg.mic_gain_pct) / (100.0f * 32767.0f);
                if (amp > 1.0f) amp = 1.0f;
                // Gentle square-root boost so normal speech looks rich & expressive
                g_wave_hist[WAVE_BARS - 1] = sqrtf(amp);
            }
        }

        // Lazy-decode 1 video thumbnail per frame while viewing Gallery
        if (tab == TAB_VIDEOS && g_video_count > 0 && !g_confirm_delete) {
            lazy_probe_one_thumbnail(scroll_row * 3);
        }

        // Periodic background status refresh (~every 1.5s)
        if ((tick % 90) == 0) {
            read_sysmodule_summary();
            free_mb = get_free_mb();
            // A recording just started or ended: show it without asking the user to refresh
            // (never while the delete question is open, so it keeps pointing at the same video)
            if (!g_confirm_delete && strcmp(g_sys_state, seen_state) != 0) {
                copy_str(seen_state, sizeof(seen_state), g_sys_state);
                rescan_videos(&vid_sel, &scroll_row);
            }
        }

        // Render frame
        ui_begin_frame(&g_ui, COL_BG);
        render_header(tab, free_mb, tick);

        if (tab == TAB_STUDIO) {
            render_tab_studio(sel, mic_ok, vu_peak_hold, free_mb, total_mb);
        } else if (tab == TAB_LIVE) {
            live_tab_draw(&g_ui, mic_ok, &g_cfg, vu_peak_hold, g_fps_now);
        } else if (tab == TAB_VIDEOS) {
            render_tab_videos(vid_sel, scroll_row);
        } else {
            render_tab_system();
        }

        render_footer(tab);
        render_voice_test_modal();
        render_delete_modal(vid_sel);
        render_toast();
        ui_end_frame(&g_ui);
    }

    // Clean, leak-free shutdown back to Homebrew Menu
    if (g_player) {
        video_player_close(g_player);
        g_player = NULL;
    }
    voice_test_cancel();
    audio_out_close();
    free_video_thumbs();
    mic_close(&g_mic);
    ui_gfx_shutdown(&g_ui);
    return 0;
}
