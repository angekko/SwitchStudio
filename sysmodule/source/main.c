#include <dirent.h>
#include <errno.h>
#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

#include <switch.h>

#include "capture_stats.h"
#include "grcd.h"
#include "led.h"
#include "live.h"
#include "mic_capture.h"
#include "mkv_muxer.h"
#include "record_all.h"
#include "studio_config.h"
#include "system_fps.h"
#include "usbhs_mitm.h"

#define STUDIO_VERSION "1.6.0"
#define STUDIO_BOOT_GUARD_PATH "sdmc:/config/switchstudio/boot_pending.flag"
#define STUDIO_NO_MITM_PATH "sdmc:/config/switchstudio/no_usb_mitm.flag" // Create this empty file to rule out the USB MITM
#ifndef STUDIO_FAT32_SPLIT_BYTES
#define STUDIO_FAT32_SPLIT_BYTES (3900000000ULL) // ~3.63 GB safe auto-split below 4 GB FAT32 cap
#endif
#define DISK_RING_SIZE (1024 * 1024)             // 1 MB async write / live ring (about 1.4 s of video at 30 fps)
#define BIG_MEM_KEEP_FREE (12ULL * 1024 * 1024)  // Never take memory the rest of the console could miss
#define REPORT_MAX_BYTES (96 * 1024)             // capture_report.log restarts above this
#define DISK_STALL_LIMIT_MS 5000ULL              // Extra wait when the ring is full (cheap cards pause for seconds)
// The card is written in whole blocks that start on a block boundary of the file. With the system running from files
// on the same card, every write holds its core until the card is ready, so many small ones starve the screen capture.
// The console's driver simply repeats a write that waited more than 2 s for its turn, so a low priority is safe.
#define DISK_BLOCK_BIG   (256 * 1024)            // With the larger buffer (60 fps)
#define DISK_BLOCK_SMALL (128 * 1024)            // With the fixed 1 MB one
#define DISK_BLOCK_WAIT_MS 2000ULL               // A quiet picture fills a block slowly: never keep data longer than this
#define REC_FIRST_FRAME_TIMEOUT_MS 20000ULL      // Same limit the live path uses while waiting for the game

// ---------------------------------------------------------------------------
// libnx Sysmodule Bootstrap (Ultra-safe, zero abort/fatalThrow, ~2.8 MB total)
// ---------------------------------------------------------------------------
u32 __nx_applet_type = AppletType_None;
u32 __nx_fsdev_direntry_cache_size = 1; // Default (32) would take 25 KB of our small heap per opendir
u32 __nx_fs_num_sessions = 1; // fs.mitm sessions are shared by every module and homebrew: keep only what we need

#define INNER_HEAP_SIZE 0xD0000 // Includes 338 KiB BSD transfer memory (128 KiB TCP TX) + live worker + USB mic DMA
size_t nx_inner_heap_size = INNER_HEAP_SIZE;
char   nx_inner_heap[INNER_HEAP_SIZE];

void __libnx_initheap(void) {
    void *addr = nx_inner_heap;
    size_t size = nx_inner_heap_size;
    extern char *fake_heap_start;
    extern char *fake_heap_end;
    fake_heap_start = (char *)addr;
    fake_heap_end   = (char *)addr + size;
}

static bool g_fs_ok   = false;
static u32  g_sys_fps = 0, g_sys_bitrate = 0, g_sys_idr = 0; // What the console's recorder was told to use (0 = unknown)
static bool g_hid_ok  = false;
static bool g_hidsys_ok = false;

void __appInit(void) {
    Result rc = smInitialize();
    if (R_FAILED(rc)) return;

    rc = setsysInitialize();
    if (R_SUCCEEDED(rc)) {
        SetSysFirmwareVersion fw;
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        }
        u64 got = 0;
        if (R_FAILED(setsysGetSettingsItemValue(SYSFPS_SECTION, SYSFPS_KEY_FPS, &g_sys_fps, sizeof(g_sys_fps), &got))) g_sys_fps = 0;
        if (R_FAILED(setsysGetSettingsItemValue(SYSFPS_SECTION, SYSFPS_KEY_BITRATE, &g_sys_bitrate, sizeof(g_sys_bitrate), &got))) g_sys_bitrate = 0;
        if (R_FAILED(setsysGetSettingsItemValue(SYSFPS_SECTION, SYSFPS_KEY_IDR, &g_sys_idr, sizeof(g_sys_idr), &got))) g_sys_idr = 0;
        setsysExit();
    }

    if (R_SUCCEEDED(fsInitialize())) {
        if (R_SUCCEEDED(fsdevMountSdmc())) g_fs_ok = true;
    }

    // time:u is opened only while naming a file (see generate_output_path), not held for the whole boot.
}

void __appExit(void) {
    if (g_hidsys_ok) hidsysExit();
    if (g_hid_ok)    hidExit();
    if (g_fs_ok) {
        fsdevUnmountAll();
        fsExit();
    }
    smExit();
}

// ---------------------------------------------------------------------------
// Static aligned DMA/IPC & Async Disk Ring (~700 KB BSS, ZERO runtime malloc!)
// ---------------------------------------------------------------------------
static alignas(0x1000) uint8_t g_video_buf_small[GRCD_VIDEO_BUF_SIZE];      // 384 KB
static alignas(0x1000) uint8_t g_audio_buf[GRCD_AUDIO_BUF_SIZE];            // 16 KB
static alignas(0x1000) uint8_t g_mic_raw_pool[MIC_NUM_BUFS * MIC_BUF_BYTES];// 12 KB
static uint8_t                 g_mkv_io_buf[MKV_WRITE_BUF_SIZE];            // 32 KB
static alignas(0x1000) uint8_t g_disk_ring_small[DISK_RING_SIZE];
// In use now. At 60 fps both move to extra memory when the console has plenty (see grow_buffers).
static uint8_t                *g_video_buf = g_video_buf_small;
static size_t                  g_video_buf_size = GRCD_VIDEO_BUF_SIZE;
static uint8_t                *g_disk_ring = g_disk_ring_small;
static size_t                  g_disk_ring_size = DISK_RING_SIZE;
static uint32_t                g_big_mem = 0;   // Extra bytes in use (0 = none)
_Static_assert(DISK_RING_SIZE==LIVE_BYTES,"Shared buffer must match");
static _Atomic bool g_live;
static bool g_capture_ok;
static uint64_t g_live_start_ms;
static uint64_t g_video_ms;     // Timeline of the last picture received, stored or not (under g_mkv_mutex)
static int64_t  g_audio_shift_us; // Added to the sound's clock when it does not follow the picture's (under g_mkv_mutex)
static volatile uint32_t g_clock_resets;   // Times the recorder started again during a session (HOME <-> game)
static uint64_t g_picture_at_ms;  // When the last picture got here (console time, under g_mkv_mutex)
static uint32_t g_timeline;       // Changes whenever sound measured before no longer fits: new file, new clock (under g_mkv_mutex)
static uint64_t g_audio_end_ms; // Where the sound already stored or sent ends (under g_mkv_mutex)

static int16_t g_mic_tmp_mono[1024];
static int16_t g_mix_out_stereo[1024 * 2];
static int16_t g_mic_iso_mono[1024];
static int16_t g_zero_game_stereo[1024 * 2]; // Used by seamless gap-filler so voice NEVER drops!

// Async microSD writer state (decouples capture threads from microSD fwrite/fflush stalls!)
static Mutex            g_disk_mutex;
static Event            g_disk_wake;
static FILE            *g_disk_fp = NULL;
static size_t           g_disk_rd = 0;
static size_t           g_disk_wr = 0;
static bool             g_disk_writing = false;
static bool             g_disk_background = true; // The write in flight waits for its turn behind everything else
static volatile bool    g_disk_err = false;
static volatile bool    g_disk_too_slow = false;
static volatile size_t  g_disk_peak_fill = 0;
static volatile uint32_t g_disk_slow_max_ms = 0; // Longest single write to the card
static bool              g_disk_drain = false;   // Closing the file: write what is left, block or not
static u64               g_disk_busy_ticks = 0;  // Time spent inside writes...
static u64               g_disk_busy_since = 0;  // ...and when the one in flight began (0 = none)
static uint32_t          g_disk_writes = 0, g_disk_writes_20ms = 0, g_disk_writes_100ms = 0, g_disk_boosts = 0;
static uint64_t          g_disk_bytes = 0;
static uint32_t          g_holes_card = 0;       // Picture gaps with the card busy most of the time

// Dynamic SPS/PPS captured if game emits them (fallback to Switch defaults)
static uint8_t g_file_sps[64], g_file_pps[64]; // What the open file was given (length 0 = the built-in ones)
static size_t  g_file_sps_len, g_file_pps_len;
static uint8_t g_dyn_sps[64];
static size_t  g_dyn_sps_len = 0;
static uint8_t g_dyn_pps[32];
static size_t  g_dyn_pps_len = 0;

// ---------------------------------------------------------------------------
// Global State
// ---------------------------------------------------------------------------
typedef enum {
    REC_IDLE = 0,
    REC_WAITING_IDR = 1,
    REC_RECORDING = 2
} RecState;

static StudioConfig     g_cfg;
static StudioConfig     g_rec_cfg; // Immutable snapshot for the active recording session
static StudioGrcd       g_grcd;
static MkvMuxer         g_mkv;
static MicCapture       g_mic;
static StudioMixerState g_mixer;

static Mutex g_mkv_mutex;
static Event g_start_event;

static volatile bool     g_running = true;
static volatile bool     g_want_record = false;
static volatile bool     g_mic_active = false;
static volatile bool     g_mic_session_busy = false;
static volatile bool     g_request_auto_stop = false;
static char              g_auto_stop_why[64] = {0}; // Written under g_mkv_mutex before g_request_auto_stop is raised
static uint64_t          g_wait_start_ms = 0;
static volatile uint32_t g_wait_frames = 0;         // Video units seen while waiting for the first keyframe
static volatile int      g_rec_state = REC_IDLE;

static volatile uint64_t g_base_ts_us = 0;
static volatile uint64_t g_pts_offset_ms = 0;
static volatile uint64_t g_last_raw_vts_us = 0;
static volatile uint64_t g_last_activity_ms = 0;

static volatile uint32_t g_video_drops = 0;
static volatile uint32_t g_audio_errors = 0;
static volatile uint32_t g_audio_lost = 0;       // Audio packets the recorder dropped because we were busy
static CapStats          g_cap;                  // Written by the video thread under g_mkv_mutex
static volatile uint32_t g_audio_gaps = 0;
static volatile uint32_t g_audio_filled = 0;
static volatile uint32_t g_mic_underruns = 0;
static volatile uint64_t g_last_raw_ats_us = 0;
static volatile uint32_t g_cap_events_seen = 0;
static volatile uint32_t g_combo_events_seen = 0;
static volatile int32_t  g_mic_peak_session = 0;
static volatile uint32_t g_total_recordings = 0;
static volatile uint32_t g_session_highlights = 0;

static char     g_cur_file[160] = {0};
static char     g_last_file[160] = {0};
static char     g_last_stop_reason[64] = "boot";
static char     g_last_mic_info[160] = "not_probed_yet";
static uint64_t g_last_bytes = 0;
static uint32_t g_last_vframes = 0;
static uint32_t g_last_apkts = 0;
static double   g_last_duration_s = 0.0;
static Result   g_grcd_open_rc = 0;
static Result   g_npad_init_rc = 0;
static Result   g_hidsys_input_rc = 0;
static uint32_t g_boot_seq_counter = 1;
static bool     g_mitm_disabled = false;

static uint64_t get_foreground_aruid(void) {
    u64 app_pid = 0;
    if (R_SUCCEEDED(pmdmntInitialize())) {
        pmdmntGetApplicationProcessId(&app_pid);
        pmdmntExit();
    }
    return app_pid;
}

// Permits aruid=0 (sysmodule) to read Npad button combos globally without taking focus from games!
static Result safe_enable_sysmodule_input(void) {
    const struct {
        u8 permit_input;
        u8 pad[7];
        u64 aruid;
    } in = { 1, {0}, 0 };
    return serviceDispatchIn(hidsysGetServiceSession(), 503, in);
}

// Zero-abort Npad activation (replaces padConfigureInput which calls diagAbortWithResult!)
static Result safe_init_npad(void) {
    u32 rev = 0x0;
    if (hosversionAtLeast(5, 0, 0))  rev = 0x1;
    if (hosversionAtLeast(6, 0, 0))  rev = 0x2;
    if (hosversionAtLeast(8, 0, 0))  rev = 0x3;
    if (hosversionAtLeast(18, 0, 0)) rev = 0x5;

    Result rc;
    if (hosversionBefore(5, 0, 0)) {
        u64 aruid = 0;
        rc = serviceDispatchIn(hidGetServiceSession(), 103, aruid, .in_send_pid = true);
    } else {
        const struct {
            u32 revision;
            u32 pad;
            u64 aruid;
        } in = { rev, 0, 0 };
        rc = serviceDispatchIn(hidGetServiceSession(), 109, in, .in_send_pid = true);
    }
    if (R_FAILED(rc)) return rc;

    static const HidNpadIdType id_set[9] = {
        HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3, HidNpadIdType_No4,
        HidNpadIdType_No5, HidNpadIdType_No6, HidNpadIdType_No7, HidNpadIdType_No8,
        HidNpadIdType_Handheld
    };
    rc = hidSetSupportedNpadIdType(id_set, 9);
    if (R_FAILED(rc)) return rc;

    return hidSetSupportedNpadStyleSet(HidNpadStyleSet_NpadStandard | HidNpadStyleTag_NpadSystemExt);
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static inline uint64_t now_ms(void) {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

static uint64_t get_sd_free_mb(void) {
    struct statvfs st;
    if (statvfs("sdmc:/", &st) != 0) return 999999ULL; // Don't falsely block if statvfs unsupported
    uint64_t free_bytes = (uint64_t)st.f_bavail * (uint64_t)st.f_frsize;
    return free_bytes / (1024ULL * 1024ULL);
}

static void generate_output_path(char *out, size_t cap) {
    mkdir(STUDIO_DIR_VIDEOS, 0777);
    mkdir(STUDIO_DIR_OUTPUT, 0777);

    u64 posix_ts = 0;
    TimeCalendarTime cal;
    bool have_date = false;
    if (R_SUCCEEDED(timeInitialize())) {
        have_date = R_SUCCEEDED(timeGetCurrentTime(TimeType_LocalSystemClock, &posix_ts)) &&
                    posix_ts > 1600000000ULL &&
                    R_SUCCEEDED(timeToCalendarTimeWithMyRule(posix_ts, &cal, NULL));
        timeExit();
    }
    if (have_date) {
        snprintf(out, cap, "%s/rec_%04u%02u%02u_%02u%02u%02u.mkv",
                 STUDIO_DIR_OUTPUT,
                 (unsigned)cal.year, (unsigned)cal.month, (unsigned)cal.day,
                 (unsigned)cal.hour, (unsigned)cal.minute, (unsigned)cal.second);
        // Avoid clobbering if two recordings start in the same second
        struct stat st;
        if (stat(out, &st) != 0) return;
    }

    // Fallback sequential naming (always unique)
    for (; g_boot_seq_counter < 99999; g_boot_seq_counter++) {
        snprintf(out, cap, "%s/rec_%05u.mkv", STUDIO_DIR_OUTPUT, g_boot_seq_counter);
        struct stat st;
        if (stat(out, &st) != 0) {
            g_boot_seq_counter++;
            return;
        }
    }
    snprintf(out, cap, "%s/rec_latest.mkv", STUDIO_DIR_OUTPUT);
}

static const char *state_name(int s) {
    switch (s) {
        case REC_IDLE:        return "IDLE";
        case REC_WAITING_IDR: return "WAITING_GAME_KEYFRAME";
        case REC_RECORDING:   return "RECORDING";
        default:              return "UNKNOWN";
    }
}

// Console-wide facts that explain conflicts with other modules (read-only, no service kept open).
static uint32_t g_ams_version = 0; // 0xMMmmpp, read once
static char     g_boot_modules[640] = {0};
static char     g_all_line[128] = "now=unknown"; // Is the console recording HOME, homebrew and menus? (see record_all.h)

// The exact program running, by its build id. False when the system would not tell.
static bool known_program(const char *name, u64 program_id, char hex[41], bool *known) {
    u64 pid = 0;
    s32 n = 0;
    LoaderModuleInfo m[8];
    memset(m, 0, sizeof(m));
    if (R_FAILED(pmdmntGetProcessId(&pid, program_id)) || R_FAILED(ldrDmntGetProcessModuleInfo(pid, m, 8, &n))) return false;
    for (s32 i = 0; i < n && i < 8; i++) {
        *known = record_all_known(name, m[i].build_id);
        if (!*known && i != 0) continue; // The first one is the program itself: it goes to the log when we do not know it
        for (int k = 0; k < 20; k++) snprintf(hex + 2 * k, 3, "%02X", m[i].build_id[k]);
        if (*known) break;
    }
    return n > 0;
}

// Atmosphere read the files when the console started, long before this module: what is there the first time is what is
// in use. "grc" opens after this module, so ask again until the system tells (true).
static bool check_record_all(void) {
    static bool asked = false, files = false;
    char grc[41] = "?", am[41] = "?";
    bool grc_known = false, am_known = false, told = false;
    if (!asked) files = g_fs_ok && record_all_files() == RECALL_ALL;
    if (R_SUCCEEDED(pmdmntInitialize())) {
        if (R_SUCCEEDED(ldrDmntInitialize())) {
            told = known_program("grc", 0x0100000000000035ULL, grc, &grc_known) &
                   known_program("am",  0x0100000000000023ULL, am,  &am_known);
            ldrDmntExit();
        }
        pmdmntExit();
    }
    snprintf(g_all_line, sizeof(g_all_line), "now=%s grc=%s am=%s", !told ? "unknown" : !(grc_known && am_known) ? "unsupported" : files ? "on" : "off", grc, am);
    if (!asked && g_fs_ok && !g_cfg.record_all && record_all_files() != RECALL_NONE) record_all_write(false); // Unzipping a new version brings them back: the user's choice wins
    asked = true;
    return told;
}

static void collect_boot_diag(void) {
    if (R_SUCCEEDED(splInitialize())) {
        u64 v = 0;
        if (R_SUCCEEDED(splGetConfig((SplConfigItem)65000, &v))) g_ams_version = (uint32_t)(v >> 40);
        splExit();
    }
    if (!g_fs_ok) return;
    DIR *d = opendir("sdmc:/atmosphere/contents");
    if (!d) return;
    size_t used = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && used + 18 < sizeof(g_boot_modules)) {
        if (strlen(e->d_name) != 16) continue;
        char flag[80];
        struct stat st;
        snprintf(flag, sizeof(flag), "sdmc:/atmosphere/contents/%.16s/flags/boot2.flag", e->d_name);
        if (stat(flag, &st) == 0) {
            used += (size_t)snprintf(g_boot_modules + used, sizeof(g_boot_modules) - used, "%.16s ", e->d_name);
        }
    }
    closedir(d);
}

static void write_system_diag(FILE *f) {
    fprintf(f, "ams_ver=%u.%u.%u usb_mitm_flag_off=%d\n",
            (unsigned)(g_ams_version >> 16) & 0xFF, (unsigned)(g_ams_version >> 8) & 0xFF,
            (unsigned)g_ams_version & 0xFF, g_mitm_disabled ? 1 : 0);
    if (hosversionAtLeast(5, 0, 0)) {
        static const char *const pool[3] = { "app", "applet", "system" };
        fprintf(f, "mem_free_kb:");
        for (unsigned i = 0; i < 3; i++) {
            u64 total = 0, used = 0;
            if (R_SUCCEEDED(svcGetSystemInfo(&total, SystemInfoType_TotalPhysicalMemorySize, INVALID_HANDLE, i)) &&
                R_SUCCEEDED(svcGetSystemInfo(&used, SystemInfoType_UsedPhysicalMemorySize, INVALID_HANDLE, i))) {
                fprintf(f, " %s=%llu/%llu", pool[i], (unsigned long long)((total - used) / 1024),
                        (unsigned long long)(total / 1024));
            }
        }
        fprintf(f, "\n");
    }
    u64 lim_h = 0;
    if (R_SUCCEEDED(svcGetInfo(&lim_h, InfoType_ResourceLimit, INVALID_HANDLE, 0)) && lim_h != 0) {
        static const char *const what[5] = { "mem", "threads", "events", "tmem", "sessions" };
        fprintf(f, "system_limits:");
        for (unsigned i = 0; i < 5; i++) {
            s64 cur = 0, max = 0;
            if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&cur, (Handle)lim_h, (LimitableResource)i)) &&
                R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, (Handle)lim_h, (LimitableResource)i))) {
                fprintf(f, " %s=%lld/%lld", what[i], (long long)cur, (long long)max);
            }
        }
        fprintf(f, "\n");
        svcCloseHandle((Handle)lim_h);
    }
    if (g_boot_modules[0]) fprintf(f, "boot_modules=%s\n", g_boot_modules);
}

static CapStats g_last_cap; // Finished recording, kept for the app
static void write_capture_line(FILE *f, const CapStats *c) {
    uint32_t fps = cap_stats_fps100(c);
    uint64_t ms = c->active_us / 1000;
    uint32_t peak = c->sec_bytes > c->peak_bps8 ? c->sec_bytes : c->peak_bps8;
    fprintf(f, "last_capture: fps=%u.%02u frames=%u lost=%u too_big=%u skipped=%u holes=%u max_gap_ms=%u kbps=%u peak_kbps=%u max_frame=%u idr_every=%u\n",
            (unsigned)(fps / 100), (unsigned)(fps % 100), (unsigned)c->frames, (unsigned)c->lost, (unsigned)c->too_big,
            (unsigned)c->skipped, (unsigned)c->holes, (unsigned)c->max_gap_ms, ms ? (unsigned)(c->bytes * 8 / ms) : 0,
            (unsigned)((uint64_t)peak * 8 / 1000), (unsigned)c->max_frame, (unsigned)c->max_idr_gap);
}

// Who uses our CPU core (3, shared with the whole system) while recording.
static u64 g_session_tick0;
enum { CPU_AUDIO, CPU_MIC, CPU_VIDEO, CPU_DISK, CPU_MAIN, CPU_COUNT };
static Handle g_cpu_thread[CPU_COUNT];
static u64    g_cpu_ticks[CPU_COUNT];   // At the start of the session, then what each one used
static u64    g_cpu_session;            // Length of the session, 0 while it runs
static int    g_idle_before_pct = -1;   // Room left on the core before recording
static u64 thread_ticks(Handle h) {
    u64 t = 0;
    return h && R_SUCCEEDED(svcGetInfo(&t, InfoType_ThreadTickCount, h, (u64)-1)) ? t : 0;
}
static void cpu_mark(bool begin) {
    for (int i = 0; i < CPU_COUNT; i++) {
        u64 t = thread_ticks(g_cpu_thread[i]);
        g_cpu_ticks[i] = begin ? t : t - g_cpu_ticks[i];
    }
    g_cpu_session = begin ? 0 : armGetSystemTick() - g_session_tick0;
}
static void write_core_line(FILE *f) {
    unsigned p[CPU_COUNT];
    for (int i = 0; i < CPU_COUNT; i++) p[i] = g_cpu_session ? (unsigned)(g_cpu_ticks[i] * 1000 / g_cpu_session) : 0; // 0.1%
    fprintf(f, "core3: idle_before_pct=%d ours_permille: audio=%u mic=%u video=%u disk=%u main=%u\n", g_idle_before_pct,
            p[CPU_AUDIO], p[CPU_MIC], p[CPU_VIDEO], p[CPU_DISK], p[CPU_MAIN]);
}

// One block per recording or live, so a single visit to the console answers every question about 60 fps.
static void write_capture_report(bool was_live, int av_diff_ms, int idle_pct) {
    if (!g_fs_ok) return;
    struct stat st;
    bool restart = stat(STUDIO_REPORT_PATH, &st) == 0 && st.st_size > REPORT_MAX_BYTES;
    FILE *f = fopen(STUDIO_REPORT_PATH, restart ? "w" : "a");
    if (!f) return;
    const CapStats *c = &g_last_cap;
    fprintf(f, "=== %s v%s hos=%u.%u.%u uptime_s=%llu ===\n", was_live ? "live" : g_last_file, STUDIO_VERSION,
            HOSVER_MAJOR(hosversionGet()), HOSVER_MINOR(hosversionGet()), HOSVER_MICRO(hosversionGet()),
            (unsigned long long)(now_ms() / 1000ULL));
    fprintf(f, "console_setting: fps=%u bitrate=%u idr=%u\n", (unsigned)g_sys_fps, (unsigned)g_sys_bitrate, (unsigned)g_sys_idr);
    write_capture_line(f, c);
    fprintf(f, "intervals: d60=%u d30=%u holes=%u grouped=%u busy_max_us=%u busy_long=%u audio_lost=%u audio_gaps=%u audio_filled=%u av_end_diff_ms=%d\n",
            (unsigned)c->d60, (unsigned)c->d30, (unsigned)c->holes, (unsigned)c->grouped, (unsigned)c->busy_max_us,
            (unsigned)c->busy_long, (unsigned)g_audio_lost, (unsigned)g_audio_gaps, (unsigned)g_audio_filled, av_diff_ms);
    fprintf(f, "record_all: %s recorder_changes=%u sound_shift_ms=%d\n", g_all_line, (unsigned)g_clock_resets, (int)(g_audio_shift_us / 1000));
    fprintf(f, "card: ring_kb=%u peak_kb=%u slowest_write_ms=%u extra_mem_kb=%u core3_idle_pct=%d mic=%d stop=%s\n",
            (unsigned)(g_disk_ring_size / 1024), (unsigned)(g_disk_peak_fill / 1024), (unsigned)g_disk_slow_max_ms,
            (unsigned)(g_big_mem / 1024), idle_pct, g_rec_cfg.mic_enabled ? 1 : 0, g_last_stop_reason);
    if (!was_live) {
        uint64_t took = armTicksToNs(g_cpu_session) / 1000000ULL;
        fprintf(f, "writes: n=%u avg_kb=%u busy_pct=%u over_20ms=%u over_100ms=%u boosts=%u holes_with_card_busy=%u/%u\n",
                (unsigned)g_disk_writes, (unsigned)(g_disk_writes ? g_disk_bytes / g_disk_writes / 1024 : 0),
                (unsigned)(took ? armTicksToNs(g_disk_busy_ticks) / 10000ULL / took : 0), (unsigned)g_disk_writes_20ms,
                (unsigned)g_disk_writes_100ms, (unsigned)g_disk_boosts, (unsigned)g_holes_card, (unsigned)c->holes);
    }
    write_core_line(f);
    if (was_live) yt_stats(f);
    write_system_diag(f);
    fprintf(f, "\n");
    fclose(f);
}

static void write_status_log(void) {
    if (!g_fs_ok) return;
    mkdir("sdmc:/config", 0777);
    mkdir(STUDIO_DIR_CONFIG, 0777);

    FILE *f = fopen(STUDIO_LOG_PATH, "w");
    if (!f) return;

    u64 uptime_s = now_ms() / 1000ULL;
    u64 free_mb  = get_sd_free_mb();

    fprintf(f, "=== SwitchStudio sys-studio v%s ===\n", STUDIO_VERSION);
    fprintf(f, "hos_ver=%u.%u.%u\n",
            HOSVER_MAJOR(hosversionGet()),
            HOSVER_MINOR(hosversionGet()),
            HOSVER_MICRO(hosversionGet()));
    fprintf(f, "uptime_s=%llu\n", (unsigned long long)uptime_s);
    fprintf(f, "state=%s\n", g_live ? "LIVE_SESSION" : state_name(g_rec_state));
    yt_stats(f);
    write_system_diag(f);
    fprintf(f, "services: fs=%d hid=%d hidsys=%d npad_rc=0x%X hidsys_in_rc=0x%X grcd_rc=0x%X\n",
            g_fs_ok ? 1 : 0,
            g_hid_ok ? 1 : 0, g_hidsys_ok ? 1 : 0,
            (unsigned)g_npad_init_rc, (unsigned)g_hidsys_input_rc, (unsigned)g_grcd_open_rc);
    {
        UsbHsMitmStats ms;
        usbhs_mitm_get_stats(&ms);
        fprintf(f, "usbhs_mitm: ok=%d open=0x%X inst=0x%X clr=0x%X thr=0x%X q=%u audio=%u act=%u fwd=%u fail=%u denied=%u (%04X:%04X if#%u)\n",
                ms.installed ? 1 : 0, (unsigned)ms.sm_open_rc, (unsigned)ms.install_rc,
                (unsigned)ms.clear_future_rc, (unsigned)ms.thread_rc,
                (unsigned)ms.queries_seen, (unsigned)ms.audio_sessions, (unsigned)ms.active_sessions,
                (unsigned)ms.requests_fwd, (unsigned)ms.fwd_failures, (unsigned)ms.denied_mic_count,
                (unsigned)ms.last_denied_vid, (unsigned)ms.last_denied_pid, (unsigned)ms.last_denied_if);
    }
    fprintf(f, "sd_free_mb=%llu\n", (unsigned long long)free_mb);
    fprintf(f, "capture_setting: fps=%u bitrate=%u idr=%u extra_mem_kb=%u\n",
            (unsigned)g_sys_fps, (unsigned)g_sys_bitrate, (unsigned)g_sys_idr, (unsigned)(g_big_mem / 1024));
    fprintf(f, "record_all: %s recorder_changes=%u\n", g_all_line, (unsigned)g_clock_resets);
    if (g_last_cap.frames) write_capture_line(f, &g_last_cap);
    fprintf(f, "triggers: capture_2x=%d (seen=%u) combo=%s (seen=%u)\n",
            g_cfg.trigger_capture_doubletap ? 1 : 0, (unsigned)g_cap_events_seen,
            studio_combo_name(g_cfg.combo_preset), (unsigned)g_combo_events_seen);
    fprintf(f, "audio_cfg: mic=%d gain=%d%% game=%d%% gate=%d%% duck=%d%% pro_dsp=%d dual_track=%d\n",
            g_cfg.mic_enabled ? 1 : 0, g_cfg.mic_gain_pct, g_cfg.game_vol_pct,
            g_cfg.noise_gate_pct, g_cfg.auto_duck_pct,
            g_cfg.voice_pro_dsp ? 1 : 0, g_cfg.dual_audio_track ? 1 : 0);
    fprintf(f, "mic_status=%s\n", g_last_mic_info);
    fprintf(f, "mic_active=%d mic_peak_session=%d\n",
            g_mic_active ? 1 : 0, (int)g_mic_peak_session);
    fprintf(f, "total_recordings=%u session_highlights=%u\n",
            (unsigned)g_total_recordings, (unsigned)g_session_highlights);
    fprintf(f, "last_stop_reason=%s\n", g_last_stop_reason);
    if (g_live) {
        fprintf(f,"live_capture=1 mic=%d peak=%d underruns=%u gaps=%u vdrops=%u aerrs=%u\n",
                (int)g_mic_active,(int)g_mic_peak_session,(unsigned)g_mic_underruns,
                (unsigned)g_audio_gaps,(unsigned)g_video_drops,(unsigned)g_audio_errors);
    } else if (g_rec_state == REC_RECORDING) {
        fprintf(f, "current_file=%s\n", g_cur_file);
        fprintf(f, "current_bytes=%llu vframes=%u apkts=%u vdrops=%u aerrs=%u\n",
                (unsigned long long)g_mkv.bytes_written,
                (unsigned)g_mkv.video_frames,
                (unsigned)g_mkv.audio_packets,
                (unsigned)g_video_drops,
                (unsigned)g_audio_errors);
    }
    if (g_last_file[0]) {
        fprintf(f, "last_file=%s\n", g_last_file);
        fprintf(f, "last_duration_s=%.2f last_mb=%.2f vframes=%u apkts=%u agaps=%u afill=%u mic_und=%u disk_pk=%uKB\n",
                g_last_duration_s, (double)g_last_bytes / (1024.0 * 1024.0),
                (unsigned)g_last_vframes, (unsigned)g_last_apkts,
                (unsigned)g_audio_gaps, (unsigned)g_audio_filled, (unsigned)g_mic_underruns,
                (unsigned)(g_disk_peak_fill / 1024U));
    }

    fflush(f);
    fclose(f);
}

// ---------------------------------------------------------------------------
// Recording Lifecycle
// ---------------------------------------------------------------------------
// Asks the main loop to stop, keeping the FIRST real cause. Call with g_mkv_mutex held.
static void request_auto_stop(const char *why) {
    if (g_request_auto_stop) return;
    snprintf(g_auto_stop_why, sizeof(g_auto_stop_why), "%s", why);
    __atomic_store_n(&g_request_auto_stop, true, __ATOMIC_RELEASE);
}

static const char *disk_fail_reason(void) {
    return g_disk_err ? "sd_write_error" : g_disk_too_slow ? "sd_too_slow" : "mkv_write_error";
}

// 60 fps doubles the picture count and raises the bit rate, so the same ring would absorb a much shorter
// card or network pause. Takes 4 (or 2) MB once, only at 60 fps and only when the console has memory to
// spare; otherwise the fixed buffers above keep working. Main thread, nothing recording.
static void grow_buffers(void) {
    static bool tried;
    if (tried || g_sys_fps < 50) return;
    u64 total = 0, used = 0, lim_h = 0;
    if (R_FAILED(svcGetSystemInfo(&total, SystemInfoType_TotalPhysicalMemorySize, INVALID_HANDLE, 2)) ||
        R_FAILED(svcGetSystemInfo(&used, SystemInfoType_UsedPhysicalMemorySize, INVALID_HANDLE, 2)) || used > total) return;
    u64 room = total - used;
    if (R_SUCCEEDED(svcGetInfo(&lim_h, InfoType_ResourceLimit, INVALID_HANDLE, 0)) && lim_h != 0) {
        s64 cur = 0, max = 0;
        if (R_SUCCEEDED(svcGetResourceLimitCurrentValue(&cur, (Handle)lim_h, LimitableResource_Memory)) &&
            R_SUCCEEDED(svcGetResourceLimitLimitValue(&max, (Handle)lim_h, LimitableResource_Memory)) && max >= cur &&
            (u64)(max - cur) < room) room = (u64)(max - cur);
        svcCloseHandle((Handle)lim_h);
    }
    tried = true;
    for (u64 want = 4ULL << 20; want >= (2ULL << 20); want >>= 1) {
        void *mem = NULL;
        if (room < want + BIG_MEM_KEEP_FREE || R_FAILED(svcSetHeapSize(&mem, want)) || !mem) continue;
        mutexLock(&g_disk_mutex);
        g_video_buf      = (uint8_t *)mem;
        g_video_buf_size = GRCD_VIDEO_BUF_MAX;
        g_disk_ring      = g_video_buf + GRCD_VIDEO_BUF_MAX;
        g_disk_ring_size = (size_t)want - GRCD_VIDEO_BUF_MAX;
        g_disk_rd = g_disk_wr = 0;
        mutexUnlock(&g_disk_mutex);
        g_big_mem = (uint32_t)want;
        yt_set_queue(g_disk_ring, want >= (4ULL << 20) ? 2 * LIVE_BYTES : LIVE_BYTES);
        return;
    }
}

static void request_auto_stop_create_failed(int err) {
    char why[64];
    snprintf(why, sizeof(why), "file_create_fail_0x%X_errno%d", (unsigned)fsdevGetLastResult(), err);
    request_auto_stop(why);
}

// Idle time of our CPU core, to see how much room is left while recording a game.
static u64 g_idle_ticks0;
static u64 core_idle_ticks(void) {
    u64 t = 0;
    return R_SUCCEEDED(svcGetInfo(&t, InfoType_IdleTickCount, INVALID_HANDLE, (u64)-1)) ? t : 0;
}

// Room left on the core between recordings: compares with 30 to 60 s ago. Main thread.
static u64 g_calm_idle[2], g_calm_tick[2];
static void calm_mark(void) {
    g_calm_idle[0] = g_calm_idle[1]; g_calm_tick[0] = g_calm_tick[1];
    g_calm_idle[1] = core_idle_ticks(); g_calm_tick[1] = armGetSystemTick();
}
static int calm_idle_pct(void) {
    int from = g_calm_tick[0] ? 0 : 1;
    u64 all = armGetSystemTick() - g_calm_tick[from];
    if (!g_calm_tick[from] || !g_calm_idle[from] || armTicksToNs(all) < 1000000000ULL) return -1;
    u64 pct = (core_idle_ticks() - g_calm_idle[from]) * 100 / all;
    return pct > 100 ? 100 : (int)pct;
}

static void start_recording(const char *trigger_src) {
    if (g_want_record) return;
    if (yt_busy() || !g_capture_ok) {
        // Never refuse silently: without this the button looks dead.
        if (g_capture_ok) snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "live_still_closing");
        if (g_hidsys_ok) studio_led_set(STUDIO_LED_ERROR, g_cfg.led_indicator);
        write_status_log();
        return;
    }
    bool live = strcmp(trigger_src,"youtube")==0;

    // Wait briefly if previous mic session is still closing
    for (int w = 0; w < 20 && __atomic_load_n(&g_mic_session_busy, __ATOMIC_ACQUIRE); w++) {
        svcSleepThread(10000000ULL);
    }

    // Reload user settings from SD and freeze an immutable snapshot for this session
    studio_config_load(&g_cfg);
    g_rec_cfg = g_cfg;

    if (!live && get_sd_free_mb() < 200ULL) {
        snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "sd_full_under_200mb");
        if (g_hidsys_ok) studio_led_set(STUDIO_LED_ERROR, g_cfg.led_indicator);
        write_status_log();
        return;
    }

    Result rc = studio_grcd_open(&g_grcd);
    g_grcd_open_rc = rc;
    if (R_FAILED(rc)) {
        snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "grcd_open_fail_0x%X", (unsigned)rc);
        if (g_hidsys_ok) studio_led_set(STUDIO_LED_ERROR, g_cfg.led_indicator);
        write_status_log();
        return;
    }

    mutexLock(&g_disk_mutex);
    bool ring_idle = !g_disk_fp && !g_disk_writing;
    mutexUnlock(&g_disk_mutex);
    if (ring_idle) grow_buffers();

    if (live) {
        mutexLock(&g_disk_mutex);
        bool idle=!g_disk_fp && !g_disk_writing;
        mutexUnlock(&g_disk_mutex);
        bool has_any_audio = (g_rec_cfg.game_vol_pct > 0) || (g_rec_cfg.mic_enabled && g_rec_cfg.mic_gain_pct > 0);
        yt_set_video_rate(g_sys_fps, g_sys_fps >= 50 ? (g_sys_bitrate ? g_sys_bitrate / 1000 : SYSFPS_60_KBPS) : 4450);
        if (!idle || !has_any_audio || !yt_start()) {
            if (!yt_busy() && yt_state()!=L_ERROR) yt_fail(41);
            if (g_hidsys_ok) studio_led_set(STUDIO_LED_ERROR,true);
            write_status_log();
            return;
        }
        g_live_start_ms=now_ms();
    }
    g_live=live;
    studio_mixer_init(&g_mixer);
    g_video_drops        = 0;
    g_audio_errors       = 0;
    g_audio_gaps         = 0;
    g_audio_filled       = 0;
    g_mic_underruns      = 0;
    g_last_raw_ats_us    = 0;
    g_disk_peak_fill     = 0;
    g_disk_slow_max_ms   = 0;
    g_disk_busy_ticks    = 0;
    g_disk_writes = g_disk_writes_20ms = g_disk_writes_100ms = g_disk_boosts = 0;
    g_disk_bytes         = 0;
    g_holes_card         = 0;
    g_audio_lost         = 0;
    cap_stats_reset(&g_cap);
    g_idle_before_pct = calm_idle_pct();
    g_idle_ticks0 = core_idle_ticks();
    g_session_tick0 = armGetSystemTick();
    cpu_mark(true);
    g_mic_peak_session   = 0;
    g_session_highlights = 0;
    g_base_ts_us         = 0;
    g_pts_offset_ms      = 0;
    g_video_ms           = 0;
    g_audio_end_ms       = 0;
    g_audio_shift_us     = 0;
    g_clock_resets       = 0;
    g_last_raw_vts_us   = 0;
    g_request_auto_stop = false;
    g_auto_stop_why[0]  = '\0';
    g_wait_frames       = 0;
    g_wait_start_ms     = now_ms();
    g_cur_file[0]       = '\0';
    __atomic_store_n(&g_last_activity_ms, now_ms(), __ATOMIC_RELEASE);

    snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "started_by_%s", trigger_src);

    __atomic_store_n(&g_rec_state, REC_WAITING_IDR, __ATOMIC_RELEASE);
    __atomic_store_n(&g_want_record, true, __ATOMIC_RELEASE);

    if (g_hidsys_ok) studio_led_set(STUDIO_LED_WAITING, live || g_cfg.led_indicator);
    eventFire(&g_start_event);
    write_status_log();
}

static void stop_recording(const char *reason, bool is_error) {
    if (!g_want_record && g_rec_state == REC_IDLE) return;

    __atomic_store_n(&g_want_record, false, __ATOMIC_RELEASE);
    bool was_live=g_live;
    if (was_live) yt_stop();
    eventClear(&g_start_event);

    // Give mic & active transfer loops a brief moment to settle cleanly
    svcSleepThread(120000000ULL); // 120 ms

    bool saved_file = false;
    int av_diff_ms = 0;
    u64 idle_ticks = core_idle_ticks() - g_idle_ticks0, all_ticks = armGetSystemTick() - g_session_tick0;
    cpu_mark(false);
    mutexLock(&g_mkv_mutex);
    if (g_mkv.is_open) {
        g_last_vframes    = g_mkv.video_frames;
        g_last_apkts      = g_mkv.audio_packets;
        g_mkv.frame_ms    = cap_stats_step_ms(&g_cap);
        g_last_duration_s = (double)(g_mkv.last_video_ts_ms + g_mkv.frame_ms) / 1000.0;
        av_diff_ms        = (int)(g_mkv.last_audio_ts_ms + 21) - (int)(g_mkv.last_video_ts_ms + g_mkv.frame_ms);
        strncpy(g_last_file, g_cur_file, sizeof(g_last_file) - 1);
        g_last_file[sizeof(g_last_file) - 1] = '\0';

        mkv_close(&g_mkv);
        g_last_bytes      = g_mkv.bytes_written; // Read AFTER mkv_close flushes final bytes!
        if (!is_error && (g_disk_err || g_disk_too_slow)) { // The card failed on the last bytes: never call that "saved"
            reason   = disk_fail_reason();
            is_error = true;
        }
        g_total_recordings++;
        saved_file = true;
    }
    g_last_cap = g_cap;
    g_dyn_sps_len = 0;
    g_dyn_pps_len = 0;
    g_live=false;
    __atomic_store_n(&g_rec_state, REC_IDLE, __ATOMIC_RELEASE);
    mutexUnlock(&g_mkv_mutex);

    snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "%s", reason ? reason : "stopped");

    if (g_hidsys_ok) {
        if (is_error)        studio_led_set(STUDIO_LED_ERROR, was_live || g_cfg.led_indicator);
        else if (was_live)   studio_led_set(STUDIO_LED_SAVED,true);
        else if (saved_file) studio_led_set(STUDIO_LED_SAVED, g_cfg.led_indicator);
        else                 studio_led_set(STUDIO_LED_OFF,   true);
    }

    // Wait briefly for mic_thread to finalize stats & release USB interface cleanly
    for (int w = 0; w < 30 && __atomic_load_n(&g_mic_session_busy, __ATOMIC_ACQUIRE); w++) {
        svcSleepThread(10000000ULL);
    }

    int idle_pct = g_idle_ticks0 && all_ticks ? (int)(idle_ticks * 100 / all_ticks) : -1;
    if (g_last_cap.frames) write_capture_report(was_live, av_diff_ms, idle_pct > 100 ? 100 : idle_pct);
    write_status_log();
    memset(g_calm_tick, 0, sizeof(g_calm_tick)); // The recording itself is not "before the recording"
    calm_mark();
}

static uint64_t g_led_restore_at_ms = 0;

static void record_highlight_marker(const char *src) {
    if (__atomic_load_n(&g_rec_state, __ATOMIC_ACQUIRE) != REC_RECORDING) return;
    if (!g_cur_file[0]) return;

    uint64_t cur_ms = 0;
    char mk_path[192];
    mutexLock(&g_mkv_mutex);
    if (!g_mkv.is_open) {
        mutexUnlock(&g_mkv_mutex);
        return;
    }
    cur_ms = g_mkv.last_video_ts_ms;
    strncpy(mk_path, g_cur_file, sizeof(mk_path) - 20);
    mk_path[sizeof(mk_path) - 20] = '\0';
    mutexUnlock(&g_mkv_mutex);

    size_t len = strlen(mk_path);
    if (len > 4 && strcmp(mk_path + len - 4, ".mkv") == 0) {
        mk_path[len - 4] = '\0';
    }
    strcat(mk_path, "_highlights.txt");

    bool is_new = false;
    struct stat st;
    if (stat(mk_path, &st) != 0) is_new = true;

    FILE *f = fopen(mk_path, "a");
    if (f) {
        g_session_highlights++;
        if (is_new) {
            fprintf(f, "# SwitchStudio Live Highlights - %s\n", g_cur_file);
        }
        unsigned hh = (unsigned)(cur_ms / 3600000ULL);
        unsigned mm = (unsigned)((cur_ms / 60000ULL) % 60ULL);
        unsigned ss = (unsigned)((cur_ms / 1000ULL) % 60ULL);
        unsigned ms = (unsigned)(cur_ms % 1000ULL);
        fprintf(f, "%02u:%02u:%02u.%03u  |  Highlight #%u  (%s)\n",
                hh, mm, ss, ms, (unsigned)g_session_highlights, src ? src : "marker");
        fflush(f);
        fclose(f);

        if (g_hidsys_ok && g_cfg.led_indicator) {
            studio_led_set(STUDIO_LED_MARKER, true);
            g_led_restore_at_ms = now_ms() + 400ULL;
        }
    }
}

// ---------------------------------------------------------------------------
// Async Non-Blocking microSD Disk Queue & Writer Thread (Core 3, priority 50)
// Guarantees audio/mic/video capture NEVER stall waiting for microSD I/O!
// ---------------------------------------------------------------------------
static size_t disk_block_size(void) { return g_disk_ring_size > DISK_RING_SIZE ? DISK_BLOCK_BIG : DISK_BLOCK_SMALL; }

static void disk_queue_attach(FILE *fp) {
    long at = ftell(fp); // The header is already there: start at the same place of the block, so boundaries match
    mutexLock(&g_disk_mutex);
    g_disk_fp      = fp;
    g_disk_rd      = at > 0 ? (size_t)at % disk_block_size() : 0;
    g_disk_wr      = g_disk_rd;
    g_disk_drain   = false;
    g_disk_writing = false;
    g_disk_err     = false;
    g_disk_too_slow = false;
    mutexUnlock(&g_disk_mutex);
}

static bool disk_queue_write(void *ctx, const void *data, size_t len) {
    (void)ctx;
    if (!data || len == 0) return true;
    const uint8_t *src = (const uint8_t *)data;
    size_t rem = len;
    uint64_t full_since_ms = 0;

    while (rem > 0) {
        mutexLock(&g_disk_mutex);
        if (g_disk_err || g_disk_too_slow || !g_disk_fp) {
            mutexUnlock(&g_disk_mutex);
            return false;
        }
        size_t used = (g_disk_wr >= g_disk_rd)
                          ? (g_disk_wr - g_disk_rd)
                          : (g_disk_ring_size - g_disk_rd + g_disk_wr);
        size_t free_sp = (g_disk_ring_size - 1) - used;
        if (free_sp == 0) {
            mutexUnlock(&g_disk_mutex);
            eventFire(&g_disk_wake);
            uint64_t t = now_ms();
            if (full_since_ms == 0) full_since_ms = t;
            if (t - full_since_ms > DISK_STALL_LIMIT_MS) {
                g_disk_too_slow = true; // Stop accepting data, but let the disk thread save what is queued
                return false;
            }
            svcSleepThread(2000000ULL);
            continue;
        }
        full_since_ms = 0;

        size_t chunk = (rem < free_sp) ? rem : free_sp;
        size_t first = g_disk_ring_size - g_disk_wr;
        if (first > chunk) first = chunk;
        memcpy(g_disk_ring + g_disk_wr, src, first);
        if (chunk > first) {
            memcpy(g_disk_ring, src + first, chunk - first);
        }
        g_disk_wr = (g_disk_wr + chunk) % g_disk_ring_size;

        size_t new_used = used + chunk;
        if (new_used > g_disk_peak_fill) g_disk_peak_fill = new_used;
        mutexUnlock(&g_disk_mutex);

        src += chunk;
        rem -= chunk;
        eventFire(&g_disk_wake);
    }
    return true;
}

// Time spent writing to the card so far, the write in flight included.
static u64 disk_busy_ticks(void) {
    mutexLock(&g_disk_mutex);
    u64 t = g_disk_busy_ticks + (g_disk_busy_since ? armGetSystemTick() - g_disk_busy_since : 0);
    mutexUnlock(&g_disk_mutex);
    return t;
}

// Room a picture may use without touching the part reserved for audio.
static size_t disk_queue_video_room(void) {
    mutexLock(&g_disk_mutex);
    size_t used = (g_disk_wr >= g_disk_rd) ? (g_disk_wr - g_disk_rd) : (g_disk_ring_size - g_disk_rd + g_disk_wr);
    mutexUnlock(&g_disk_mutex);
    size_t cap = g_disk_ring_size - 1 - g_disk_ring_size / 8; // The last 1/8 belongs to the sound
    return used < cap ? cap - used : 0;
}

static void disk_queue_flush_sync(void *ctx) {
    (void)ctx;
    mutexLock(&g_disk_mutex);
    g_disk_drain = true;
    mutexUnlock(&g_disk_mutex);
    eventFire(&g_disk_wake);
    size_t last_rd = (size_t)-1;
    for (int i = 0; i < 2500; i++) { // Up to 5 seconds without any progress
        mutexLock(&g_disk_mutex);
        if (g_disk_rd != last_rd || (g_disk_writing && g_disk_background)) i = 0; // That one gets its turn: what follows is quick
        last_rd = g_disk_rd;
        bool done = (g_disk_rd == g_disk_wr && !g_disk_writing) || g_disk_err || !g_disk_fp;
        if (done) {
            g_disk_fp = NULL;
            mutexUnlock(&g_disk_mutex);
            return;
        }
        mutexUnlock(&g_disk_mutex);
        eventFire(&g_disk_wake);
        svcSleepThread(2000000ULL);
    }
    // Timed out: hand out no new chunks, then wait for the write already in flight.
    // Closing the FILE while the disk thread still uses it would corrupt memory.
    mutexLock(&g_disk_mutex);
    g_disk_fp = NULL;
    g_disk_too_slow = true;
    while (g_disk_writing) {
        mutexUnlock(&g_disk_mutex);
        svcSleepThread(2000000ULL);
        mutexLock(&g_disk_mutex);
    }
    mutexUnlock(&g_disk_mutex);
}

static void disk_thread_func(void *arg) {
    (void)arg;
    uint64_t waiting_since_ms = 0; // Data in the ring, but not a whole block yet
    bool behind = false;
    fsSetPriority(FsPriority_Background);

    while (g_running) {
        mutexLock(&g_disk_mutex);
        size_t used = (g_disk_wr >= g_disk_rd)
                          ? (g_disk_wr - g_disk_rd)
                          : (g_disk_ring_size - g_disk_rd + g_disk_wr);
        FILE *fp = g_disk_fp;
        if (used == 0 || !fp || g_disk_err) {
            waiting_since_ms = 0;
            if (behind) { // The next file starts without a hurry
                behind = false;
                fsSetPriority(FsPriority_Background);
            }
            mutexUnlock(&g_disk_mutex);
            eventWait(&g_disk_wake, 100000000ULL);
            continue;
        }

        size_t cur_rd = g_disk_rd, block = disk_block_size();
        size_t contig = block - cur_rd % block; // The ring holds whole blocks, so this never crosses its end
        if (used < contig) {
            uint64_t t = now_ms();
            if (!waiting_since_ms) waiting_since_ms = t;
            contig = used;
            if (!g_disk_drain) {
                contig -= (cur_rd + used) % 4096 < used ? (cur_rd + used) % 4096 : used; // Whole sectors only
                if (contig == 0 || t - waiting_since_ms < DISK_BLOCK_WAIT_MS) {
                    mutexUnlock(&g_disk_mutex);
                    eventWait(&g_disk_wake, 100000000ULL);
                    continue;
                }
            }
        }
        waiting_since_ms = 0;

        // The system serves these writes after everything else, so a pause of the card does not stop the capture.
        // If that leaves us too far behind, or the file is closing, take the normal turn until it is solved.
        if (!behind && (g_disk_drain || used > g_disk_ring_size / 3)) {
            behind = true;
            if (!g_disk_drain) g_disk_boosts++;
            fsSetPriority(FsPriority_Normal);
        } else if (behind && !g_disk_drain && used < g_disk_ring_size / 6 + block) {
            behind = false;
            fsSetPriority(FsPriority_Background);
        }
        g_disk_writing = true;
        g_disk_background = !behind;
        u64 w0 = armGetSystemTick();
        g_disk_busy_since = w0;
        mutexUnlock(&g_disk_mutex);

        // Perform blocking SD card write with ZERO mutexes held!
        size_t written = fwrite(g_disk_ring + cur_rd, 1, contig, fp);

        mutexLock(&g_disk_mutex);
        u64 spent = armGetSystemTick() - w0;
        uint32_t took = (uint32_t)(armTicksToNs(spent) / 1000000ULL);
        g_disk_busy_ticks += spent;
        g_disk_busy_since = 0;
        g_disk_bytes += written;
        g_disk_writes++;
        if (took >= 20) g_disk_writes_20ms++;
        if (took >= 100) g_disk_writes_100ms++;
        if (took > g_disk_slow_max_ms) g_disk_slow_max_ms = took;
        if (written != contig) {
            g_disk_err = true;
        }
        g_disk_rd = (cur_rd + contig) % g_disk_ring_size;
        g_disk_writing = false;
        mutexUnlock(&g_disk_mutex);
    }
}

// Tells the usb:hs MITM which headset mic to keep away from the console's audio service.
static void apply_usb_mic_rules(void) {
    usbhs_mitm_set_universal(g_cfg.usb_mic_universal);
    usbhs_mitm_set_extra_deny(g_cfg.usb_mic_universal ? g_cfg.usb_mic_vid : 0, g_cfg.usb_mic_pid, g_cfg.usb_mic_if);
}

// Main thread: stores where the mic thread found the headset mic. Takes effect at the next replug.
static u64 g_mic_hint = 0; // vid<<24 | pid<<8 | ifnum, 0 = nothing new
static void learn_usb_mic(void) {
    u64 hint = __atomic_exchange_n(&g_mic_hint, 0, __ATOMIC_ACQ_REL);
    if (!hint || !g_cfg.usb_mic_universal) return;
    u16 vid = (u16)(hint >> 24), pid = (u16)(hint >> 8);
    u8  ifn = (u8)hint;
    if (g_cfg.usb_mic_vid == vid && g_cfg.usb_mic_pid == pid && g_cfg.usb_mic_if == ifn) return;
    g_cfg.usb_mic_vid = vid;
    g_cfg.usb_mic_pid = pid;
    g_cfg.usb_mic_if  = ifn;
    apply_usb_mic_rules();
    studio_config_save(&g_cfg);
}

// ---------------------------------------------------------------------------
// Worker Thread 1: Mic Capture (24-bit USB Isoch IN or audin:u fallback)
// Opens dynamically ONLY while recording (never blocks games or boot!)
// ---------------------------------------------------------------------------
static void mic_thread_func(void *arg) {
    (void)arg;
    while (g_running) {
        if (!__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
            svcSleepThread(25000000ULL); // 25 ms idle
            continue;
        }

        if (!g_rec_cfg.mic_enabled) {
            snprintf(g_last_mic_info, sizeof(g_last_mic_info), "disabled_in_config");
            while (g_running && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
                svcSleepThread(50000000ULL);
            }
            continue;
        }

        __atomic_store_n(&g_mic_session_busy, true, __ATOMIC_RELEASE);
        uint64_t fg_aruid = get_foreground_aruid();
        bool mic_ready = mic_open(&g_mic, g_mic_raw_pool, fg_aruid) && mic_start(&g_mic);
        if (g_mic.usb.hint_valid) { // g_cfg belongs to the main thread: hand it over (see learn_usb_mic)
            u64 hint = (u64)g_mic.usb.hint_vid << 24 | (u64)g_mic.usb.hint_pid << 8 | g_mic.usb.hint_ifnum;
            __atomic_store_n(&g_mic_hint, hint, __ATOMIC_RELEASE);
        }
        if (mic_ready) {
            bool mic_failed = false;
            if (g_mic.using_usb_mic) {
                snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                         "OK USB %04X:%04X if#%u EP=0x%02X %uHz %uch %ubit fu=%u(mute=%d)",
                         (unsigned)g_mic.usb.vid, (unsigned)g_mic.usb.pid,
                         (unsigned)g_mic.usb.ifnum, (unsigned)g_mic.usb.ep_addr,
                         (unsigned)g_mic.sample_rate, (unsigned)g_mic.channel_count,
                         (unsigned)g_mic.usb.bit_resolution,
                         (unsigned)g_mic.usb.fu_id, g_mic.usb.fu_muted_before ? 1 : 0);
            } else {
                snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                         "OK AUDIN dev='%.32s' %uHz %uch aruid=0x%llX (list=%u filt=%u)",
                         g_mic.device_name[0] ? g_mic.device_name : "default",
                         (unsigned)g_mic.sample_rate,
                         (unsigned)g_mic.channel_count,
                         (unsigned long long)g_mic.used_aruid,
                         (unsigned)g_mic.listed_count,
                         (unsigned)g_mic.filtered_count);
            }
            __atomic_store_n(&g_mic_active, true, __ATOMIC_RELEASE);

            while (g_running && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
                int res = mic_poll_once(&g_mic, 20000000ULL); // 20 ms wait
                if (res < 0) {
                    // Headset unplugged mid-recording -> stop mic gracefully, keep game recording!
                    snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                             "UNPLUGGED_OR_ERR (%s) rc=0x%X bufs=%u err=%u",
                             g_mic.using_usb_mic ? "USB" : "AUDIN",
                             (unsigned)g_mic.last_rc, (unsigned)g_mic.buffers_captured,
                             (unsigned)g_mic.capture_errors);
                    mic_failed = true;
                    break;
                }
                int32_t v = g_mic.peak_vu;
                if (v > g_mic_peak_session) g_mic_peak_session = v;
            }

            __atomic_store_n(&g_mic_active, false, __ATOMIC_RELEASE);
            if (mic_failed) {
                // Keep the real error above instead of replacing it with "OK"
            } else if (g_mic.using_usb_mic) {
                snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                         "OK USB %04X:%04X %ubit %uHz batches=%u urbs=%u err=%u peak=%d s24=%d hw=%d->%d",
                         (unsigned)g_mic.usb.vid, (unsigned)g_mic.usb.pid,
                         (unsigned)g_mic.usb.bit_resolution, (unsigned)g_mic.sample_rate,
                         (unsigned)g_mic.usb.batches_ok, (unsigned)g_mic.usb.urbs_ok,
                         (unsigned)g_mic.usb.urbs_err, (int)g_mic_peak_session,
                         (int)g_mic.usb.peak_s24,
                         (int)g_mic.usb.fu_vol_before, (int)g_mic.usb.fu_vol_cur);
            } else {
                snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                         "OK AUDIN dev='%.32s' %uHz %uch bufs=%u gain=%.1f->%.1f peak=%d",
                         g_mic.device_name[0] ? g_mic.device_name : "default",
                         (unsigned)g_mic.sample_rate, (unsigned)g_mic.channel_count,
                         (unsigned)g_mic.buffers_captured,
                         g_mic.device_gain_before, g_mic.device_gain_after,
                         (int)g_mic_peak_session);
            }
            mic_close(&g_mic);
            __atomic_store_n(&g_mic_session_busy, false, __ATOMIC_RELEASE);
        } else {
            snprintf(g_last_mic_info, sizeof(g_last_mic_info),
                     "%s audin=0x%X usb_q=0x%X usb_as=%u usb_ep=0x%X listed=%u acq=0x%X alt=0x%X cfg=%u",
                     g_mic.usb.hint_valid ? "REPLUG_HEADSET" : "NO_MIC",
                     (unsigned)g_mic.last_rc, (unsigned)g_mic.usb.query_rc,
                     (unsigned)g_mic.usb.avail_as_count, (unsigned)g_mic.usb.open_ep_rc,
                     (unsigned)g_mic.listed_count, (unsigned)g_mic.usb.acquire_rc,
                     (unsigned)g_mic.usb.set_alt_rc, (unsigned)g_mic.usb.cfg_total);
            mic_close(&g_mic);
            __atomic_store_n(&g_mic_session_busy, false, __ATOMIC_RELEASE);
            // Wait until this recording finishes before trying again on next recording
            while (g_running && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
                svcSleepThread(100000000ULL);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Worker Thread 2: Video Capture (grc:d GrcStream_Video -> H.264 NAL -> MKV)
// ---------------------------------------------------------------------------
// A start code can never appear inside a unit, so finding one means two units came together.
static bool holds_second_unit(const uint8_t *p, size_t n) {
    for (size_t i = 2; i < n; i++) if (p[i] == 1 && p[i - 1] == 0 && p[i - 2] == 0) return true;
    return false;
}

// Under g_mkv_mutex. The recorder paused for long or reset its clock: go on right after what is already there,
// picture or sound, so neither ever steps back.
static bool rejoin_timeline(u64 ts_us) {
    bool restarted = ts_us < g_last_raw_vts_us;
    if (!restarted && ts_us <= g_last_raw_vts_us + 5000000ULL) return false;
    g_pts_offset_ms = g_video_ms + cap_stats_step_ms(&g_cap);
    if (g_audio_end_ms > g_pts_offset_ms) g_pts_offset_ms = g_audio_end_ms;
    g_base_ts_us = ts_us;
    g_timeline++;
    if (restarted) {
        g_audio_shift_us = 0;
        g_clock_resets++;
    }
    return restarted;
}

// The file describes its picture once, at the beginning. Another recorder with other headers needs another file.
static bool headers_changed(void) {
    const uint8_t *sps = g_file_sps_len ? g_file_sps : MKV_SWITCH_SPS, *pps = g_file_pps_len ? g_file_pps : MKV_SWITCH_PPS;
    size_t ns = g_file_sps_len ? g_file_sps_len : sizeof(MKV_SWITCH_SPS), np = g_file_pps_len ? g_file_pps_len : sizeof(MKV_SWITCH_PPS);
    return (g_dyn_sps_len >= 4 && (g_dyn_sps_len != ns || memcmp(g_dyn_sps, sps, ns) != 0)) ||
           (g_dyn_pps_len >= 2 && (g_dyn_pps_len != np || memcmp(g_dyn_pps, pps, np) != 0));
}
static void keep_headers(void) {
    g_file_sps_len = g_dyn_sps_len >= 4 ? g_dyn_sps_len : 0;
    g_file_pps_len = g_dyn_pps_len >= 2 ? g_dyn_pps_len : 0;
    memcpy(g_file_sps, g_dyn_sps, g_file_sps_len);
    memcpy(g_file_pps, g_dyn_pps, g_file_pps_len);
}

// Under g_mkv_mutex. `lost` is the recorder's own count since the previous picture.
static void count_picture(u64 ts_us, u32 size, bool idr, u32 lost, u64 busy_us) {
    static u64 last_tick, last_card; // Was the card busy while no picture came?
    u64 tick = armGetSystemTick(), card = disk_busy_ticks();
    uint32_t holes = g_cap.holes;
    bool had_one = g_cap.frames > 0;
    cap_stats_frame(&g_cap, ts_us, size, idr);
    if (had_one && g_cap.holes != holes && (card - last_card) * 2 >= tick - last_tick) g_holes_card++;
    last_tick = tick;
    last_card = card;
    g_cap.lost += lost;
    g_picture_at_ms = now_ms();
    if (busy_us > g_cap.busy_max_us) g_cap.busy_max_us = busy_us > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)busy_us;
    if (busy_us > 12000) g_cap.busy_long++;
}

static void video_thread_func(void *arg) {
    (void)arg;
    bool first = true, skipping = false; // skipping = wait for a keyframe: the pictures until then need one we do not have
    u32 lost = 0;    // Reported by the recorder and not counted yet
    u64 back_at = 0; // When the previous picture was handed to us
    while (g_running) {
        if (!__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
            first = true;
            skipping = false;
            lost = 0;
            eventWait(&g_start_event, 100000000ULL);
            continue;
        }

        u32 sz = 0, missed = 0;
        u64 ts_us = 0;
        u64 busy_us = first ? 0 : armTicksToNs(armGetSystemTick() - back_at) / 1000ULL;
        Result rc = studio_grcd_transfer_video(&g_grcd, g_video_buf, g_video_buf_size, &sz, &ts_us, &missed);
        back_at = armGetSystemTick();
        if (R_SUCCEEDED(rc)) lost += missed;

        // If recording was stopped while blocked in grcdTransfer, discard cleanly!
        if (!__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
            continue;
        }

        if (rc == GRCD_FRAME_TOO_BIG) { // Ask for the next one at once: waiting here would lose it too
            g_video_drops++;
            g_cap.too_big++;
            skipping = true;
            continue;
        }
        if (R_FAILED(rc) || sz <= 4) {
            g_video_drops++;
            svcSleepThread(5000000ULL);
            continue;
        }

        // Verify Annex-B 00 00 00 01 start code
        if (!(g_video_buf[0] == 0 && g_video_buf[1] == 0 && g_video_buf[2] == 0 && g_video_buf[3] == 1)) {
            g_video_drops++;
            continue;
        }

        // One unit per call is what the console does today. If headers ever come glued to the picture,
        // take them apart instead of storing a broken one.
        uint8_t *unit = g_video_buf;
        while ((unit[4] & 0x1F) >= 6) {
            size_t left = sz < 256 ? sz : 256, k = 5;
            while (k + 4 < left && !(unit[k] == 0 && unit[k + 1] == 0 && unit[k + 2] == 0 && unit[k + 3] == 1)) k++;
            if (k + 4 >= left) break;
            uint8_t kind = unit[4] & 0x1F;
            if (kind == 7 && k - 4 <= sizeof(g_dyn_sps)) { memcpy(g_dyn_sps, unit + 4, k - 4); g_dyn_sps_len = k - 4; }
            if (kind == 8 && k - 4 <= sizeof(g_dyn_pps)) { memcpy(g_dyn_pps, unit + 4, k - 4); g_dyn_pps_len = k - 4; }
            unit += k;
            sz -= (u32)k;
            g_cap.grouped++;
        }

        uint8_t nal_type = unit[4] & 0x1F;
        if (g_cap.frames < 120 && holds_second_unit(unit + 5, sz - 5)) g_cap.grouped++;
        __atomic_store_n(&g_last_activity_ms, now_ms(), __ATOMIC_RELEASE);

        // Capture SPS/PPS if the game happens to emit them
        if (nal_type == 7 && (sz - 4) <= sizeof(g_dyn_sps)) {
            memcpy(g_dyn_sps, unit + 4, sz - 4);
            g_dyn_sps_len = sz - 4;
            continue;
        }
        if (nal_type == 8 && (sz - 4) <= sizeof(g_dyn_pps)) {
            memcpy(g_dyn_pps, unit + 4, sz - 4);
            g_dyn_pps_len = sz - 4;
            continue;
        }

        if (nal_type != 5 && nal_type != 1) {
            continue; // Skip SEI/AUD
        }

        bool is_idr = (nal_type == 5);
        int st = __atomic_load_n(&g_rec_state, __ATOMIC_ACQUIRE);
        if (st == REC_WAITING_IDR) __atomic_add_fetch(&g_wait_frames, 1, __ATOMIC_RELAXED);

        if (g_live) {
            // A live session never opens an MKV or depends on free SD space.
            // If mic is enabled, give it up to 1.5s to come online; otherwise stream Game Audio cleanly!
            bool wait_mic = g_rec_cfg.mic_enabled &&
                            !__atomic_load_n(&g_mic_active,__ATOMIC_ACQUIRE) &&
                            (now_ms() - g_live_start_ms < 1500ULL);
            if (st==REC_WAITING_IDR && (!is_idr || wait_mic)) continue;
            mutexLock(&g_mkv_mutex);
            if (g_live && __atomic_load_n(&g_want_record,__ATOMIC_ACQUIRE)) {
                if (st==REC_WAITING_IDR) {
                    mic_ring_trim(&g_mic,2048);
                    g_base_ts_us=ts_us;
                    g_pts_offset_ms=0;
                    g_timeline++;
                } else if (rejoin_timeline(ts_us) && !is_idr) {
                    skipping=true; // Its keyframe went by before we got here
                }
                g_last_raw_vts_us=ts_us;
                g_video_ms=g_pts_offset_ms+(ts_us-g_base_ts_us)/1000;
                count_picture(ts_us,sz,is_idr,st==REC_WAITING_IDR?0:lost,busy_us);
                lost=0;
                first=false;
                if (is_idr) skipping=false;
                if (skipping) g_cap.skipped++;
                else yt_video(unit,sz,g_video_ms,g_dyn_sps,g_dyn_sps_len,g_dyn_pps,g_dyn_pps_len);
                __atomic_store_n(&g_rec_state,REC_RECORDING,__ATOMIC_RELEASE);
            }
            mutexUnlock(&g_mkv_mutex);
            continue;
        }
        if (st == REC_WAITING_IDR) {
            if (!is_idr) continue; // Wait for clean IDR keyframe to start MKV at t=0ms!

            bool opened_now = false;
            mutexLock(&g_mkv_mutex);
            if (__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&g_rec_state, __ATOMIC_RELAXED) == REC_WAITING_IDR) {

                generate_output_path(g_cur_file, sizeof(g_cur_file));
                const uint8_t *sps = (g_dyn_sps_len >= 4) ? g_dyn_sps : NULL;
                const uint8_t *pps = (g_dyn_pps_len >= 2) ? g_dyn_pps : NULL;

                errno = 0;
                if (mkv_open(&g_mkv, g_cur_file, g_mkv_io_buf, sizeof(g_mkv_io_buf),
                             g_rec_cfg.dual_audio_track,
                             sps, g_dyn_sps_len, pps, g_dyn_pps_len, 1280, 720)) {
                    keep_headers();
                    disk_queue_attach(g_mkv.fp);
                    mkv_set_async_writer(&g_mkv, disk_queue_write, disk_queue_flush_sync, NULL);
                    if (__atomic_load_n(&g_mic_active, __ATOMIC_ACQUIRE)) {
                        mic_ring_trim(&g_mic, 2048); // Rock-solid 42 ms voice cushion -> 0 underruns!
                    }
                    g_base_ts_us           = ts_us;
                    g_pts_offset_ms        = 0;
                    g_last_raw_vts_us      = ts_us;
                    g_timeline++;
                    count_picture(ts_us, sz, true, 0, 0);
                    lost = 0;
                    first = false;
                    skipping = false;
                    if (!mkv_write_video_nal(&g_mkv, unit, sz, 0, true)) {
                        request_auto_stop(disk_fail_reason());
                    }
                    __atomic_store_n(&g_rec_state, REC_RECORDING, __ATOMIC_RELEASE);
                    opened_now = true;
                } else {
                    request_auto_stop_create_failed(errno);
                }
            }
            mutexUnlock(&g_mkv_mutex);
            // Call hidsys LED IPC OUTSIDE g_mkv_mutex!
            if (opened_now && g_hidsys_ok) {
                studio_led_set(STUDIO_LED_RECORDING, g_rec_cfg.led_indicator);
            }
            continue;
        }

        if (st == REC_RECORDING) {
            mutexLock(&g_mkv_mutex);
            if (g_mkv.is_open && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
                // Seamless loading-screen / applet / clock-reset continuity:
                // Never kill a recording if grc:d pauses >5s or resets ts_us across a scene load!
                bool restarted = rejoin_timeline(ts_us);
                if ((restarted || headers_changed()) && !is_idr) skipping = true; // Its keyframe went by before we got here
                g_last_raw_vts_us = ts_us;
                count_picture(ts_us, sz, is_idr, lost, busy_us);
                lost = 0;

                // FAT32 4 GB safety: seamlessly split to a fresh .mkv on the next IDR keyframe at ~3.63 GB!
                if (is_idr && (g_mkv.bytes_written >= STUDIO_FAT32_SPLIT_BYTES || headers_changed())) {
                    g_mkv.frame_ms = cap_stats_step_ms(&g_cap);
                    mkv_close(&g_mkv);
                    if (g_disk_err || g_disk_too_slow) request_auto_stop(disk_fail_reason()); // The next file clears these
                    g_total_recordings++;
                    generate_output_path(g_cur_file, sizeof(g_cur_file));
                    const uint8_t *sps = (g_dyn_sps_len >= 4) ? g_dyn_sps : NULL;
                    const uint8_t *pps = (g_dyn_pps_len >= 2) ? g_dyn_pps : NULL;
                    errno = 0;
                    if (mkv_open(&g_mkv, g_cur_file, g_mkv_io_buf, sizeof(g_mkv_io_buf),
                                 g_rec_cfg.dual_audio_track,
                                 sps, g_dyn_sps_len, pps, g_dyn_pps_len, 1280, 720)) {
                        keep_headers();
                        disk_queue_attach(g_mkv.fp);
                        mkv_set_async_writer(&g_mkv, disk_queue_write, disk_queue_flush_sync, NULL);
                        g_base_ts_us           = ts_us;
                        g_pts_offset_ms        = 0;
                        g_audio_end_ms         = 0;
                        g_timeline++;
                        g_session_highlights   = 0;
                    } else {
                        request_auto_stop_create_failed(errno);
                    }
                }
                // Card behind: freeze the picture until the next keyframe that fits. Waiting here instead would
                // hold the lock, and then the sound is lost too.
                g_video_ms = g_pts_offset_ms + (ts_us - g_base_ts_us) / 1000ULL;
                if (is_idr || !skipping) skipping = disk_queue_video_room() < g_mkv.io_used + (size_t)sz + 64;
                if (skipping) {
                    g_cap.skipped++;
                } else if (g_mkv.is_open) {
                    if (!mkv_write_video_nal(&g_mkv, unit, sz, g_video_ms, is_idr)) {
                        request_auto_stop(disk_fail_reason());
                    }
                }
            }
            mutexUnlock(&g_mkv_mutex);
        }
    }
}

// Helper: pulls `chunk` samples from live mic, mixes with `game_pcm`, and writes seamlessly to MKV.
// False: the timeline it was measured on is gone (new file or new clock), and the sound with it.
static bool emit_audio_chunk(const int16_t *game_pcm, size_t chunk, uint64_t pts_ms, uint32_t timeline) {
    const int16_t *mic_ptr = NULL;
    if (__atomic_load_n(&g_mic_active, __ATOMIC_ACQUIRE)) {
        size_t got = mic_ring_read(&g_mic, g_mic_tmp_mono, chunk);
        if (got < chunk) {
            g_mic_underruns++;
            int16_t tail = (got > 0) ? g_mic_tmp_mono[got - 1] : 0;
            size_t miss = chunk - got;
            for (size_t k = 0; k < miss; k++) {
                g_mic_tmp_mono[got + k] = (k < 16) ? (int16_t)(((int32_t)tail * (int32_t)(16 - k)) / 16) : 0;
            }
        }
        mic_ptr = g_mic_tmp_mono;
    }

    studio_mixer_process(&g_mixer,
                         game_pcm,
                         mic_ptr,
                         chunk,
                         g_rec_cfg.game_vol_pct,
                         g_rec_cfg.mic_gain_pct,
                         g_rec_cfg.noise_gate_pct,
                         g_rec_cfg.auto_duck_pct,
                         g_rec_cfg.voice_pro_dsp,
                         g_mix_out_stereo,
                         g_rec_cfg.dual_audio_track ? g_mic_iso_mono : NULL);

    mutexLock(&g_mkv_mutex);
    if (timeline != g_timeline) {
        mutexUnlock(&g_mkv_mutex);
        return false;
    }
    g_audio_end_ms = pts_ms + (chunk * 1000ULL + 47999ULL) / 48000ULL;
    if (g_live && __atomic_load_n(&g_want_record,__ATOMIC_ACQUIRE)) {
        yt_audio(g_mix_out_stereo,chunk,pts_ms);
    } else if (g_mkv.is_open && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
        if (!mkv_write_audio_mix(&g_mkv, g_mix_out_stereo, chunk * 2 * sizeof(int16_t), pts_ms)) {
            request_auto_stop(disk_fail_reason());
        } else if (g_rec_cfg.dual_audio_track) {
            if (!mkv_write_audio_mic(&g_mkv, g_mic_iso_mono, chunk * sizeof(int16_t), pts_ms)) {
                request_auto_stop(disk_fail_reason());
            }
        }
    }
    mutexUnlock(&g_mkv_mutex);
    return true;
}

// ---------------------------------------------------------------------------
// Worker Thread 3: Audio Capture + Real-time Studio Mix (grc:d + Mic -> MKV)
// Guarantees 100% continuous gapless audio & monotonic 21.33ms MKV timestamps!
// ---------------------------------------------------------------------------
static void audio_thread_func(void *arg) {
    (void)arg;
    bool first = true; // The first count covers the idle time before the recording
    uint32_t timeline = 0;     // The one the next two were measured on; another one = start from its picture
    uint64_t anchor_ms = 0, written_frames = 0;
    unsigned astray = 0;       // Packets in a row whose clock makes no sense next to the picture's...
    uint32_t astray_on = 0;    // ...on this timeline
    while (g_running) {
        if (!__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
            first = true;
            astray = 0;
            eventWait(&g_start_event, 100000000ULL);
            continue;
        }

        u32 sz = 0, lost = 0;
        u64 ts_us = 0;
        Result rc = studio_grcd_transfer_audio(&g_grcd, g_audio_buf, GRCD_AUDIO_BUF_SIZE, &sz, &ts_us, &lost);

        if (!__atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE)) {
            continue;
        }

        if (R_FAILED(rc) || sz < 4) {
            g_audio_errors++;
            svcSleepThread(5000000ULL);
            continue;
        }

        // Discard game audio until the first IDR keyframe has opened the MKV
        if (__atomic_load_n(&g_rec_state, __ATOMIC_ACQUIRE) != REC_RECORDING) {
            continue;
        }
        if (first) first = false;
        else g_audio_lost += lost;

        __atomic_store_n(&g_last_activity_ms, now_ms(), __ATOMIC_RELEASE);

        // Read timeline anchor cleanly under g_mkv_mutex
        mutexLock(&g_mkv_mutex);
        uint64_t base_us = g_base_ts_us;
        uint64_t off_ms  = g_pts_offset_ms;
        uint64_t end_ms  = g_audio_end_ms;
        uint32_t current = g_timeline;
        uint64_t pic_ms  = g_video_ms;
        int64_t  shift   = g_audio_shift_us;
        bool     flowing = now_ms() - g_picture_at_ms < 300;
        bool     open_ok = g_live || g_mkv.is_open;
        mutexUnlock(&g_mkv_mutex);

        if (!open_ok) continue;

        // The recorder starts again when the console goes from the HOME menu to a game or back, and its clock with it.
        // Picture and sound get here through different threads, so for a moment one may still follow the old clock:
        // that sound has no place in the file. If they never agree again, tie the sound to where the file is now.
        {
            int64_t pts = (int64_t)off_ms + ((int64_t)ts_us + shift - (int64_t)base_us) / 1000;
            int64_t pic = (int64_t)pic_ms, end = (int64_t)end_ms;
            // The first sound of a timeline must be where the picture is. After that only a long pause is a leap: the
            // picture joins those (see rejoin_timeline), so the sound waits for it.
            bool leap = timeline != current ? pts > pic + 150 : pts > end + 5000 && pts > pic + 500;
            if ((int64_t)ts_us + shift < (int64_t)base_us || pts + 250 < end || // Before this part of the file, or a step back
                leap || (flowing && pts + 1000 < pic)) {                        // Ahead of the picture, or left behind by it
                if (astray_on != current) astray = 0;
                astray_on = current;
                if (flowing) astray++;
                if (!flowing || astray < 47) continue; // 1 s of sound next to a moving picture
                uint64_t here = pic_ms > end_ms ? pic_ms : end_ms;
                shift = (int64_t)base_us + ((int64_t)here - (int64_t)off_ms) * 1000 - (int64_t)ts_us;
                mutexLock(&g_mkv_mutex);
                bool moved = g_timeline != current; // The picture found its new place meanwhile: look again
                if (!moved) g_audio_shift_us = shift;
                mutexUnlock(&g_mkv_mutex);
                if (moved) continue;
            }
            astray = 0;
        }
        const u64 raw_us = ts_us;
        ts_us = (u64)((int64_t)ts_us + shift);

        // Track raw grc:d drops (for diagnostics)
        if (g_last_raw_ats_us > 0 && raw_us > g_last_raw_ats_us + 12000ULL) {
            g_audio_gaps++;
        }

        uint64_t actual_pts_ms = off_ms + (ts_us - base_us) / 1000ULL;

        if (timeline != current) {
            timeline       = current;
            anchor_ms      = actual_pts_ms;
            written_frames = 0;
        } else {
            uint64_t expected_ms = anchor_ms + (written_frames * 1000ULL) / 48000ULL;
            if (actual_pts_ms > expected_ms + 15ULL) {
                uint64_t gap_ms = actual_pts_ms - expected_ms;
                if (gap_ms <= 500ULL) {
                    // Fill any grc:d gap (1+ dropped packets) with silent game + 100% LIVE CONTINUOUS MIC VOICE!
                    // Eliminates every silent hole in VLC/Windows/Premiere!
                    uint64_t miss_pkts = (gap_ms + 10ULL) / 21ULL;
                    if (miss_pkts > 20ULL) miss_pkts = 20ULL;
                    bool gone = false;
                    for (uint64_t f = 0; f < miss_pkts && __atomic_load_n(&g_want_record, __ATOMIC_ACQUIRE); f++) {
                        uint64_t fill_pts = anchor_ms + (written_frames * 1000ULL) / 48000ULL;
                        if (!emit_audio_chunk(g_zero_game_stereo, 1024, fill_pts, timeline)) { gone = true; break; }
                        written_frames += 1024ULL;
                        g_audio_filled++;
                    }
                    if (gone) continue;
                } else {
                    // Long loading-screen pause (>500 ms) -> cleanly re-anchor audio clock to video!
                    anchor_ms      = actual_pts_ms;
                    written_frames = 0;
                }
            }
        }

        size_t total_frames = sz / (2 * sizeof(int16_t));
        const int16_t *game_src = (const int16_t *)g_audio_buf;
        size_t off = 0;

        while (off < total_frames) {
            size_t chunk = total_frames - off;
            if (chunk > 1024) chunk = 1024;
            uint64_t pkt_pts = anchor_ms + (written_frames * 1000ULL) / 48000ULL;
            if (!emit_audio_chunk(game_src + off * 2, chunk, pkt_pts, timeline)) break;
            written_frames += (uint64_t)chunk;
            off += chunk;
        }
        g_last_raw_ats_us = raw_us + ((uint64_t)total_frames * 1000000ULL) / 48000ULL;
    }
}

// ---------------------------------------------------------------------------
// Remote command file check (for companion app Reload / Start / Stop)
// ---------------------------------------------------------------------------
static void check_command_file(void) {
    FILE *f = fopen("sdmc:/config/switchstudio/cmd.txt", "r");
    if (!f) return;
    char cmd[32] = {0};
    if (fgets(cmd, sizeof(cmd), f)) {
        fclose(f);
        remove("sdmc:/config/switchstudio/cmd.txt");
        if (strncmp(cmd, "START", 5) == 0) {
            if (!g_want_record) start_recording("cmd");
        } else if (strncmp(cmd, "STOP", 4) == 0) {
            if (g_want_record) stop_recording("cmd_stop", false);
        } else if (strncmp(cmd, "TOGGLE", 6) == 0) {
            if (g_want_record) stop_recording("cmd_toggle", false);
            else start_recording("cmd_toggle");
        } else if (strncmp(cmd, "RELOAD", 6) == 0) {
            studio_config_load(&g_cfg);
            apply_usb_mic_rules();
            yt_set_default_target((unsigned)g_cfg.live_platform, g_cfg.live_custom_url);
            write_status_log();
        }
    } else {
        fclose(f);
        remove("sdmc:/config/switchstudio/cmd.txt");
    }
}

// ---------------------------------------------------------------------------
// Main Daemon Loop (Core 3, 50 Hz input + watchdog + LED refresh)
// ---------------------------------------------------------------------------
int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    // -----------------------------------------------------------------------
    // 1. ANTI-BOOTLOOP DEAD-MAN'S SWITCH (IMMEDIATELY AT BOOT, BEFORE SLEEP!)
    //    Because mitm.lst declares a future MITM for "usb:hs", audio/hid wait
    //    until we either install the MITM or call ClearFutureMitm.
    //    If boot_pending.flag already exists on SD -> clear future MITM right
    //    away and enter passive SAFE MODE so the console ALWAYS boots stock!
    // -----------------------------------------------------------------------
    if (g_fs_ok) {
        mkdir("sdmc:/config", 0777);
        mkdir(STUDIO_DIR_CONFIG, 0777);
        struct stat guard_st;
        if (stat(STUDIO_BOOT_GUARD_PATH, &guard_st) == 0) {
            usbhs_mitm_clear_future_only();
            remove(STUDIO_BOOT_GUARD_PATH);
            snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "SAFE_MODE_BOOTLOOP_PREVENTED");
            if (record_all_files() != RECALL_NONE) { // It changes how the console starts: leave it out until the user asks again
                studio_config_load(&g_cfg);
                g_cfg.record_all = false;
                studio_config_save(&g_cfg);
                record_all_write(false);
            }
            studio_config_defaults(&g_cfg);
            write_status_log();
            while (g_running) {
                svcSleepThread(1000000000ULL); // Passive 1s sleep, zero hardware/service touch
            }
            return 0;
        }
        FILE *gf = fopen(STUDIO_BOOT_GUARD_PATH, "w");
        if (gf) {
            fprintf(gf, "booting\n");
            fflush(gf);
            fclose(gf);
        }
    }

    // -----------------------------------------------------------------------
    // 2. INSTALL usb:hs MITM IMMEDIATELY (< 5 ms!) & CLEAR FUTURE DECLARATION
    //    Intercepts ONLY audio (0100000000000014) to reserve 24-bit USB mics
    //    (e.g. Razer BlackShark V3 X if#3) while keeping Speaker (if#2) native!
    // -----------------------------------------------------------------------
    bool cfg_loaded = studio_config_load(&g_cfg); // Before the MITM answers audio, so the user's choice counts at boot
    apply_usb_mic_rules();
    struct stat no_mitm_st;
    g_mitm_disabled = g_fs_ok && stat(STUDIO_NO_MITM_PATH, &no_mitm_st) == 0;
    if (g_mitm_disabled) usbhs_mitm_clear_future_only();
    else                 usbhs_mitm_start();

    // 3. Wait 3 seconds after MITM is live so AM / HID / Audio finish booting
    svcSleepThread(3000000000ULL);

    mutexInit(&g_mkv_mutex);
    mutexInit(&g_disk_mutex);
    eventCreate(&g_start_event, false);
    eventCreate(&g_disk_wake, true);
    studio_grcd_init(&g_grcd);

    // Load or create default config.ini
    if (!cfg_loaded) studio_config_save(&g_cfg);
    yt_set_default_target((unsigned)g_cfg.live_platform, g_cfg.live_custom_url);

    // Retry HID and HIDSYS init cleanly (up to 10 seconds)
    for (int i = 0; i < 20 && (!g_hid_ok || !g_hidsys_ok); i++) {
        if (!g_hid_ok && R_SUCCEEDED(hidInitialize())) g_hid_ok = true;
        if (!g_hidsys_ok && R_SUCCEEDED(hidsysInitialize())) g_hidsys_ok = true;
        if (g_hid_ok && g_hidsys_ok) break;
        svcSleepThread(500000000ULL);
    }

    PadState pad;
    memset(&pad, 0, sizeof(pad));
    if (g_hidsys_ok) {
        g_hidsys_input_rc = safe_enable_sysmodule_input();
    }
    if (g_hid_ok) {
        g_npad_init_rc = safe_init_npad();
        padInitializeAny(&pad);
    }

    write_status_log();

    // Launch worker threads on Core 3 (strict real-time priority hierarchy: MITM 36 > Audio 40 > Mic 41 > Video 43 > Main 48 > Disk 50!)
    Thread t_video = {0}, t_audio = {0}, t_mic = {0}, t_disk = {0};
    bool audio_started = R_SUCCEEDED(threadCreate(&t_audio, audio_thread_func, NULL, NULL, 0x6000, 40, 3)) &&
                         R_SUCCEEDED(threadStart(&t_audio));
    bool mic_started   = R_SUCCEEDED(threadCreate(&t_mic,   mic_thread_func,   NULL, NULL, 0x4000, 41, 3)) &&
                         R_SUCCEEDED(threadStart(&t_mic));
    bool video_started = R_SUCCEEDED(threadCreate(&t_video, video_thread_func, NULL, NULL, 0x4000, 43, 3)) &&
                         R_SUCCEEDED(threadStart(&t_video));
    bool disk_started  = R_SUCCEEDED(threadCreate(&t_disk,  disk_thread_func,  NULL, NULL, 0x4000, 50, 3)) &&
                         R_SUCCEEDED(threadStart(&t_disk));

    if (audio_started) g_cpu_thread[CPU_AUDIO] = t_audio.handle;
    if (mic_started)   g_cpu_thread[CPU_MIC]   = t_mic.handle;
    if (video_started) g_cpu_thread[CPU_VIDEO] = t_video.handle;
    if (disk_started)  g_cpu_thread[CPU_DISK]  = t_disk.handle;
    g_cpu_thread[CPU_MAIN] = threadGetCurHandle();
    calm_mark();

    g_capture_ok=video_started && audio_started && mic_started && disk_started;
    if (!g_capture_ok) {
        snprintf(g_last_stop_reason, sizeof(g_last_stop_reason), "thread_start_partial_v%d_a%d_m%d_d%d",
                 video_started, audio_started, mic_started, disk_started);
        write_status_log();
    }

    // Boot stabilized cleanly -> disarm anti-bootloop guard after 3s of live loop
    bool boot_guard_cleared = false;
    uint64_t boot_stable_deadline_ms = now_ms() + 3000ULL;

    // Capture button double-tap + single-tap highlight tracker (read-only from HID shared memory)
    bool cap_primed = false;
    u64  last_cap_sampling = 0;
    bool cap_was_down = false;
    uint64_t last_cap_tap_ms = 0;
    bool cap_single_pending = false;

    // Combo edge trackers
    bool combo_was_held = false;
    bool marker_combo_was_held = false;
    uint64_t last_toggle_ms = 0;
    uint64_t last_marker_ms = 0;
    uint64_t last_log_ms = 0;
    uint64_t last_led_refresh_ms = 0;
    uint64_t last_disk_check_ms = 0;
    uint64_t last_cmd_check_ms = 0;
    uint64_t all_asked_ms = 0;
    bool all_told = false;
    uint64_t live_hold=0, live_log=0;
    bool live_fired=false;
    unsigned prev_live_state=0;

    while (g_running) {
        uint64_t t_now = now_ms();

        // Disarm boot_pending.flag once 3s of live loop stability has passed
        if (!boot_guard_cleared && t_now >= boot_stable_deadline_ms) {
            boot_guard_cleared = true;
            if (g_fs_ok) remove(STUDIO_BOOT_GUARD_PATH);
            yt_setup(g_disk_ring);
            collect_boot_diag();
            all_told = check_record_all();
            all_asked_ms = t_now;
            write_status_log();
        }
        if (boot_guard_cleared && !all_told && !g_want_record && t_now - all_asked_ms >= 1000ULL) {
            all_asked_ms = t_now;
            if ((all_told = check_record_all())) write_status_log();
        }
        if (boot_guard_cleared) yt_control(g_want_record);
        learn_usb_mic();

        // 1. Poll button triggers (50 Hz) — guarded against NULL shmem (zero abort!)
        if (g_hid_ok && hidGetSharedmemAddr() != NULL) {
            // 1a. Silent combo via Npad (e.g. L + R + DPad-Up)
            padUpdate(&pad);
            u64 held = padGetButtons(&pad);
            const u64 live_mask=HidNpadButton_L|HidNpadButton_R|HidNpadButton_Down;
            if ((held & live_mask)!=live_mask) {
                live_hold=0; live_fired=false;
            } else if (!live_fired && (g_live || (!g_want_record && yt_armed()))) {
                if (!live_hold) live_hold=t_now;
                if (t_now-live_hold>=1500) {
                    live_fired=true;
                    if (g_live) stop_recording("live_user_stop",false);
                    else start_recording("youtube");
                    cap_single_pending=false;
                    last_toggle_ms=t_now;
                }
            }
            u64 mask = studio_combo_mask(g_cfg.combo_preset);
            if (mask != 0 && !g_live) {
                bool combo_now = ((held & mask) == mask);
                if (combo_now && !combo_was_held && (t_now - last_toggle_ms) > 1200ULL) {
                    g_combo_events_seen++;
                    last_toggle_ms = t_now;
                    cap_single_pending = false;
                    if (g_want_record) stop_recording("user_combo", false);
                    else               start_recording("combo");
                }
                combo_was_held = combo_now;
            }

            // 1b. Live Highlight Marker combo (L + R + DPad-Right while recording!)
            {
                const u64 mk_mask = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Right;
                bool mk_now = ((held & mk_mask) == mk_mask);
                if (mk_now && !marker_combo_was_held &&
                    g_rec_state == REC_RECORDING && (t_now - last_marker_ms) > 1000ULL) {
                    last_marker_ms = t_now;
                    record_highlight_marker("L+R+Right");
                }
                marker_combo_was_held = mk_now;
            }

            // 1c. Native Capture Button Double-Tap (< 650 ms => toggle rec; single tap while recording => highlight!)
            if (g_cfg.trigger_capture_doubletap && !g_live) {
                HidCaptureButtonState cap_states[16];
                size_t n = hidGetCaptureButtonStates(cap_states, 16);
                if (n > 0) {
                    if (!cap_primed) {
                        last_cap_sampling = cap_states[0].sampling_number;
                        cap_was_down = (cap_states[0].buttons != 0);
                        cap_primed = true;
                    } else {
                        for (int i = (int)n - 1; i >= 0; i--) {
                            if (cap_states[i].sampling_number <= last_cap_sampling) continue;
                            last_cap_sampling = cap_states[i].sampling_number;
                            bool down = (cap_states[i].buttons != 0);
                            if (down && !cap_was_down) {
                                g_cap_events_seen++;
                                if (last_cap_tap_ms > 0 && (t_now - last_cap_tap_ms) <= 650ULL &&
                                    (t_now - last_toggle_ms) > 1200ULL) {
                                    last_cap_tap_ms = 0;
                                    cap_single_pending = false;
                                    last_toggle_ms = t_now;
                                    if (g_want_record) stop_recording("user_capture_2x", false);
                                    else               start_recording("capture_2x");
                                } else {
                                    last_cap_tap_ms = t_now;
                                    if (g_rec_state == REC_RECORDING) {
                                        cap_single_pending = true;
                                    }
                                }
                            }
                            cap_was_down = down;
                        }
                    }
                }
            }

            // Commit single-tap Capture as Highlight Marker once 680 ms window passes without 2nd tap
            if (cap_single_pending && (t_now - last_cap_tap_ms) > 680ULL) {
                cap_single_pending = false;
                if (g_rec_state == REC_RECORDING && (t_now - last_marker_ms) > 1000ULL) {
                    last_marker_ms = t_now;
                    record_highlight_marker("capture_btn");
                }
            }
        }

        // Restore breathing LED smoothly after a highlight marker confirmation flash
        if (g_led_restore_at_ms > 0 && t_now >= g_led_restore_at_ms) {
            g_led_restore_at_ms = 0;
            if (g_hidsys_ok && g_cfg.led_indicator && g_rec_state == REC_RECORDING) {
                studio_led_set(STUDIO_LED_RECORDING, true);
            }
        }

        // 2. Check remote command file every 250 ms ONLY when idle (ZERO SD contention while recording!)
        if (!g_want_record && (t_now - last_cmd_check_ms >= 250ULL)) {
            last_cmd_check_ms = t_now;
            check_command_file();
        }

        // 3. Active recording watchdogs (sleep/idle, game switch, disk space, LED keepalive)
        if (g_want_record && g_live) {
            uint64_t last=__atomic_load_n(&g_last_activity_ms,__ATOMIC_ACQUIRE);
            uint64_t t=now_ms();
            if (!yt_finished()) {
                if (g_rec_state==REC_WAITING_IDR && t-g_live_start_ms>20000)
                    yt_fail(43);
                else if (t>last && t-last>45000) yt_fail(44);
            }
            unsigned s=yt_state();
            if (yt_finished()) {
                stop_recording(s==L_PASSED ? "rehearsal_ok" : s==L_ERROR ? "live_error" : "live_cancel",s==L_ERROR);
                prev_live_state=0;
            } else if (s!=prev_live_state || t-live_log>15000) {
                if (g_hidsys_ok && (s!=prev_live_state || t-last_led_refresh_ms>25000)) {
                    studio_led_set(s==L_ON || s==L_CHECK ? STUDIO_LED_RECORDING : STUDIO_LED_WAITING,true);
                    last_led_refresh_ms=t;
                }
                prev_live_state=s;
                live_log=t;
                fsSetPriority(FsPriority_Background); // Like the recording: never hold the capture for a log
                write_status_log();
                fsSetPriority(FsPriority_Normal);
            }
        } else if (g_want_record) {
            uint64_t last_act = __atomic_load_n(&g_last_activity_ms, __ATOMIC_ACQUIRE);
            uint64_t now_chk  = now_ms();
            if (__atomic_load_n(&g_request_auto_stop, __ATOMIC_ACQUIRE)) {
                char why[sizeof(g_auto_stop_why)];
                snprintf(why, sizeof(why), "%s", g_auto_stop_why);
                stop_recording(why, true);
            } else if (g_rec_state == REC_WAITING_IDR &&
                       now_chk - g_wait_start_ms > REC_FIRST_FRAME_TIMEOUT_MS) {
                // Homebrew, ports and some games never hand video to grc:d: give up instead of waiting forever,
                // otherwise the next button press would only cancel this wait.
                // The file may be opening right now on a slow card: decide under the lock so it is never cut short.
                mutexLock(&g_mkv_mutex);
                bool still_waiting = g_rec_state == REC_WAITING_IDR;
                if (still_waiting) __atomic_store_n(&g_want_record, false, __ATOMIC_RELEASE);
                mutexUnlock(&g_mkv_mutex);
                if (still_waiting) {
                    stop_recording(__atomic_load_n(&g_wait_frames, __ATOMIC_RELAXED) ? "no_keyframe_from_game"
                                                                                     : "no_video_from_game", true);
                }
            } else if (g_rec_state == REC_RECORDING &&
                       now_chk > last_act &&
                       (now_chk - last_act) >= (uint64_t)g_rec_cfg.auto_stop_idle_sec * 1000ULL) {
                stop_recording("auto_stop_idle_or_sleep", false);
            } else if (now_chk > last_disk_check_ms && (now_chk - last_disk_check_ms) >= 30000ULL) {
                last_disk_check_ms = now_chk;
                fsSetPriority(FsPriority_Background);
                uint64_t free_mb = get_sd_free_mb();
                fsSetPriority(FsPriority_Normal);
                if (free_mb < 200ULL) {
                    stop_recording("auto_stop_sd_low", true);
                }
            }

            // Refresh HOME LED every 25s in case controller reconnected mid-recording
            if (g_hidsys_ok && g_cfg.led_indicator && (now_chk > last_led_refresh_ms) &&
                (now_chk - last_led_refresh_ms >= 25000ULL)) {
                last_led_refresh_ms = now_chk;
                studio_led_set(g_rec_state == REC_RECORDING ? STUDIO_LED_RECORDING : STUDIO_LED_WAITING, true);
            }
        } else {
            // Idle status heartbeat every 30s (only if events happened or startup)
            if (t_now - last_log_ms >= 30000ULL) {
                last_log_ms = t_now;
                write_status_log();
                calm_mark();
            }
        }

        svcSleepThread(20000000ULL); // 20 ms (50 Hz)
    }

    stop_recording("shutdown", false);
    studio_grcd_close(&g_grcd);
    eventClose(&g_start_event);
    return 0;
}
