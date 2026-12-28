// Runs the REAL sysmodule/source/main.c on a PC with a simulated console (video, buttons, SD card).
// Usage: sim_rec <scenario>   (each scenario needs its own empty working directory)
#include "sim_usb.h"

// ---- Simulated microSD ------------------------------------------------------
static volatile uint64_t g_sd_free = 64ULL << 30;
static volatile bool     g_sd_write_err;
static volatile uint64_t g_sd_stall_until_ms;
static volatile bool     g_in_sd_write;
static volatile int      g_closed_while_writing;

static int sim_statvfs(const char *p, struct statvfs *st) {
    (void)p; memset(st, 0, sizeof *st);
    st->f_bsize = st->f_frsize = 1; st->f_bfree = st->f_bavail = g_sd_free;
    return 0;
}
static size_t sim_disk_write(const void *p, size_t s, size_t n, FILE *f) {
    g_in_sd_write = true;
    while (sim_ms() < g_sd_stall_until_ms) sim_sleep_ms(20);
    size_t w = g_sd_write_err ? 0 : fwrite(p, s, n, f);
    sim_sleep_ms(1 + (s * n) / 20000); // ~20 MB/s card
    g_in_sd_write = false;
    return w;
}

#define main studio_main
#define statvfs(p, s) sim_statvfs((p), (s))
#define fwrite(p, s, n, f) sim_disk_write((p), (s), (n), (f))
#include "../../sysmodule/source/main.c"
#undef fwrite
#undef statvfs
#undef main

static volatile uint64_t g_mkv_open_delay_ms;
FILE *__real_fopen(const char *p, const char *m);
FILE *__wrap_fopen(const char *p, const char *m) {
    if (g_mkv_open_delay_ms && strstr(p, ".mkv")) sim_sleep_ms(g_mkv_open_delay_ms);
    return __real_fopen(p, m);
}
int __real_fclose(FILE *f);
int __wrap_fclose(FILE *f) {
    if (f && f == g_mkv.fp && g_in_sd_write) { g_closed_while_writing++; return 0; } // real console: use-after-free
    return __real_fclose(f);
}

// ---- Simulated game video/audio (grc:d) --------------------------------------
static volatile bool g_game_has_video = true;
static volatile bool g_force_idr;
static volatile bool g_live_busy;
void   studio_grcd_init(StudioGrcd *g)  { memset(g, 0, sizeof *g); }
Result studio_grcd_open(StudioGrcd *g)  { g->sessions_open = true; return 0; }
void   studio_grcd_close(StudioGrcd *g) { g->sessions_open = false; }
Result studio_grcd_transfer_video(StudioGrcd *g, void *buf, size_t max, u32 *sz, u64 *ts) {
    static uint64_t frame; (void)g; (void)max;
    while (!g_game_has_video) sim_sleep_ms(20); // real grc:d never returns without a recordable game
    uint64_t cur = sim_ms() * 30 / 1000;
    if (cur <= frame) { sim_sleep_ms((frame + 1) * 1000 / 30 - sim_ms() + 1); cur = frame + 1; }
    frame = cur;
    bool idr = (frame % 30) == 0 || g_force_idr;
    g_force_idr = false;
    *sz = idr ? 60000 : 19000;
    memset(buf, 0x55, *sz);
    memcpy(buf, idr ? "\0\0\0\1\x65" : "\0\0\0\1\x41", 5);
    *ts = frame * 1000000ULL / 30;
    return 0;
}
Result studio_grcd_transfer_audio(StudioGrcd *g, void *buf, size_t max, u32 *sz, u64 *ts) {
    static uint64_t pkt; (void)g; (void)max;
    while (!g_game_has_video) sim_sleep_ms(20);
    uint64_t cur = sim_ms() * 48 / 1024;
    if (cur <= pkt) { sim_sleep_ms((pkt + 1) * 1024 / 48 - sim_ms() + 1); cur = pkt + 1; }
    pkt = cur; *sz = 4096; memset(buf, 0x11, 4096);
    *ts = pkt * 1024000ULL / 48;
    return 0;
}

// ---- Simulated LED, live, MITM, HID and system services -----------------------
static volatile int g_led = -1, g_led_errors;
void studio_led_set(StudioLedMode s, bool en) { if (en) { g_led = s; if (s == STUDIO_LED_ERROR) g_led_errors++; } }
Result yt_setup(uint8_t *q) { (void)q; return 0; }
void yt_set_default_target(unsigned p, const char *u) { (void)p; (void)u; }
void yt_control(bool b) { (void)b; }
bool yt_armed(void) { return false; }
bool yt_busy(void) { return g_live_busy; }
bool yt_start(void) { return false; }
bool yt_finished(void) { return false; }
void yt_stop(void) {}
unsigned yt_state(void) { return 0; }
void yt_stats(FILE *f) { (void)f; }
void yt_video(const uint8_t *n, size_t l, uint64_t ms, const uint8_t *s, size_t ns, const uint8_t *p, size_t np) { (void)n;(void)l;(void)ms;(void)s;(void)ns;(void)p;(void)np; }
void yt_audio(const int16_t *p, size_t f, uint64_t ms) { (void)p;(void)f;(void)ms; }
void yt_fail(unsigned e) { (void)e; }
static volatile int g_mitm_started, g_mitm_cleared_only, g_mitm_universal = -1, g_mitm_universal_at_start = -1;
bool usbhs_mitm_start(void) { g_mitm_universal_at_start = g_mitm_universal; g_mitm_started++; return true; }
Result usbhs_mitm_clear_future_only(void) { g_mitm_cleared_only++; return 0; }
void usbhs_mitm_set_universal(bool e) { g_mitm_universal = e; }
static volatile u32 g_deny_vid, g_deny_pid, g_deny_if;
void usbhs_mitm_set_extra_deny(uint16_t v, uint16_t p, uint8_t i) { g_deny_vid = v; g_deny_pid = p; g_deny_if = i; }
void usbhs_mitm_get_stats(UsbHsMitmStats *o) { memset(o, 0, sizeof *o); }

static volatile u64 g_buttons;
void padInitializeWithMask(PadState *p, u64 m) { (void)m; memset(p, 0, sizeof *p); }
void padUpdate(PadState *p) { p->buttons_old = p->buttons_cur; p->buttons_cur = g_buttons; }
void *hidGetSharedmemAddr(void) { static int shmem; return &shmem; }
size_t hidGetCaptureButtonStates(HidCaptureButtonState *s, size_t n) { (void)s; (void)n; return 0; }
static Service g_dummy_srv;
Result hidInitialize(void) { return 0; }
void hidExit(void) {}
Service *hidGetServiceSession(void) { return &g_dummy_srv; }
Result hidSetSupportedNpadIdType(const HidNpadIdType *ids, size_t n) { (void)ids; (void)n; return 0; }
Result hidSetSupportedNpadStyleSet(u32 s) { (void)s; return 0; }
Result hidsysInitialize(void) { return 0; }
void hidsysExit(void) {}
Service *hidsysGetServiceSession(void) { return &g_dummy_srv; }
Result svcSendSyncRequest(Handle h) { (void)h; memset(sim_tls(), 0, 0x100); return KERNELRESULT(NotFound); }
Result smInitialize(void) { return 0; }
void smExit(void) {}
Result smGetServiceWrapper(Service *s, SmServiceName n) { (void)s; (void)n; return KERNELRESULT(NotFound); }
Result setsysInitialize(void) { return KERNELRESULT(NotFound); }
Result setsysGetFirmwareVersion(SetSysFirmwareVersion *o) { (void)o; return KERNELRESULT(NotFound); }
void setsysExit(void) {}
static volatile int g_time_sessions;
Result timeInitialize(void) { g_time_sessions++; return 0; }
void timeExit(void) { g_time_sessions--; }
Result timeGetCurrentTime(TimeType t, u64 *o) { (void)t; if (g_time_sessions <= 0) return KERNELRESULT(NotFound); *o = (u64)time(NULL); return 0; }
Result timeToCalendarTimeWithMyRule(u64 ts, TimeCalendarTime *c, TimeCalendarAdditionalInfo *i) {
    (void)i; time_t t = (time_t)ts; struct tm tm; gmtime_r(&t, &tm);
    c->year = tm.tm_year + 1900; c->month = tm.tm_mon + 1; c->day = tm.tm_mday;
    c->hour = tm.tm_hour; c->minute = tm.tm_min; c->second = tm.tm_sec;
    return 0;
}
Result fsInitialize(void) { return 0; }
void fsExit(void) {}
Result fsdevMountSdmc(void) { return 0; }
Result fsdevUnmountAll(void) { return 0; }
Result fsdevGetLastResult(void) { return 0x202; }
Result pmdmntInitialize(void) { return KERNELRESULT(NotFound); }
Result pmdmntGetApplicationProcessId(u64 *p) { (void)p; return KERNELRESULT(NotFound); }
void pmdmntExit(void) {}
char *fake_heap_start, *fake_heap_end;
#include "sim_extra.h"

// ---- Test driver ---------------------------------------------------------------
static void *run_module(void *a) { (void)a; __appInit(); studio_main(0, NULL); return NULL; }
static void press(u64 b) { g_buttons = b; sim_sleep_ms(200); g_buttons = 0; sim_sleep_ms(1400); }
#define PRESS_REC() press(HidNpadButton_L | HidNpadButton_R | HidNpadButton_Up)
static bool wait_state(int s, uint64_t ms) {
    for (uint64_t end = sim_ms() + ms; sim_ms() < end; sim_sleep_ms(20)) if (g_rec_state == s) return true;
    return g_rec_state == s;
}
static bool reason_has(const char *s) { return strstr(g_last_stop_reason, s) != NULL; }
static long fsize(const char *p) { struct stat st; return (p[0] && stat(p, &st) == 0) ? (long)st.st_size : -1; }
static bool log_has(const char *s) {
    static char buf[16384];
    FILE *f = fopen(STUDIO_LOG_PATH, "r");
    if (!f) return false;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    __real_fclose(f);
    buf[n] = 0;
    return strstr(buf, s) != NULL;
}

int main(int argc, char **argv) {
    const char *sc = argc > 1 ? argv[1] : "normal";
    g_sim_t0 = sim_real_ns();
    mkdir("sdmc:", 0777); mkdir("sdmc:/config", 0777); mkdir("sdmc:/config/switchstudio", 0777);
    FILE *c = fopen(STUDIO_CONFIG_PATH, "w");
    bool mic_first = !strcmp(sc, "mic_first");
    fprintf(c, "[studio]\nmic_enabled=%d\nled_indicator=1\ndual_audio_track=1\nauto_stop_idle_sec=30\nusb_mic_universal=%d\n", mic_first, mic_first);
    if (mic_first) { // headset that lists its mic (if#1) before its speaker (if#2); audio service holds the mic
        static const u8 cfg[] = {
            9,2,69,0,2,1,0,0x80,50,
            9,4,1,0,0,1,2,0,0,  9,4,1,1,1,1,2,0,0,  7,5,0x81,5,96,0,1,
            9,4,2,0,0,1,2,0,0,  9,4,2,1,1,1,2,0,0,  7,5,0x02,5,192,0,1, 2,0xFF, 2,0xFF, 2,0xFF, 4,0xFF,0,0 };
        g_usb_dev[0] = (SimUsbDev){ 0x1234, 0x5678, cfg, sizeof cfg, 1u << 1 };
        g_usb_ndev = 1;
    }
    __real_fclose(c);
    if (!strcmp(sc, "no_usb_mitm")) __real_fclose(fopen("sdmc:/config/switchstudio/no_usb_mitm.flag", "w"));
    printf("[%s]\n", sc);

    pthread_t t; pthread_create(&t, NULL, run_module, NULL);
    for (int i = 0; i < 1000 && !(g_capture_ok && access(STUDIO_BOOT_GUARD_PATH, F_OK) != 0 && sim_ms() > 7500); i++) sim_sleep_ms(20);
    CHECK(g_capture_ok, "module booted");
    CHECK(__nx_fs_num_sessions == 1 && g_time_sessions == 0, "idle module holds 1 fs session and no time session");

    if (!strcmp(sc, "normal")) {
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts");
        sim_sleep_ms(6000); PRESS_REC();
        CHECK(wait_state(REC_IDLE, 3000), "recording stops");
        sim_sleep_ms(500);
        CHECK(reason_has("user_combo"), "reason=%s", g_last_stop_reason);
        CHECK(fsize(g_last_file) > 3000000, "file saved, %ld bytes", fsize(g_last_file));
        CHECK(fsize(g_last_file) == (long)g_last_bytes, "every byte reached the card");
        CHECK(strstr(g_last_file, "/rec_20") != NULL, "file named by date: %s", g_last_file);
        CHECK(g_led_errors == 0, "no error LED");
    } else if (!strcmp(sc, "no_video")) {
        g_game_has_video = false;
        PRESS_REC(); CHECK(wait_state(REC_WAITING_IDR, 1000), "waits for the game");
        CHECK(wait_state(REC_IDLE, 25000), "gives up after ~20 s instead of waiting forever");
        sim_sleep_ms(500);
        CHECK(reason_has("no_video"), "reason=%s", g_last_stop_reason);
        CHECK(g_led_errors > 0, "error LED shown");
        CHECK(log_has("last_stop_reason=no_video"), "reason reaches status.log");
        g_game_has_video = true;
        PRESS_REC();
        CHECK(wait_state(REC_RECORDING, 4000), "next press in a normal game STARTS a recording");
    } else if (!strcmp(sc, "late_frame")) {
        g_game_has_video = false; g_mkv_open_delay_ms = 4000;
        PRESS_REC(); CHECK(wait_state(REC_WAITING_IDR, 4000), "waits for the game");
        while (now_ms() - g_wait_start_ms < 18000) sim_sleep_ms(50);
        g_force_idr = true; g_game_has_video = true; // first picture in time, but the card takes 4 s to create the file
        CHECK(wait_state(REC_RECORDING, 8000), "recording that began in time is kept");
        sim_sleep_ms(3000);
        CHECK(g_want_record && g_rec_state == REC_RECORDING, "still recording, reason=%s", g_last_stop_reason);
    } else if (!strcmp(sc, "open_fail")) {
        __real_fclose(fopen("sdmc:/videos", "w")); // a file where the folder should be: fopen() fails
        PRESS_REC(); CHECK(wait_state(REC_IDLE, 4000), "stops"); sim_sleep_ms(500);
        CHECK(reason_has("file_create_fail"), "reason=%s", g_last_stop_reason);
        CHECK(g_led_errors > 0, "error LED shown");
    } else if (!strcmp(sc, "write_error")) {
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts");
        sim_sleep_ms(1500); g_sd_write_err = true;
        CHECK(wait_state(REC_IDLE, 6000), "stops"); sim_sleep_ms(500);
        CHECK(reason_has("sd_write_error"), "reason=%s", g_last_stop_reason);
        CHECK(g_led_errors > 0, "error LED shown");
    } else if (!strcmp(sc, "slow_sd")) {
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts");
        sim_sleep_ms(1500); g_sd_stall_until_ms = sim_ms() + 3000;
        sim_sleep_ms(6000);
        CHECK(g_rec_state == REC_RECORDING, "a 3 s card pause does not kill the recording (reason=%s)", g_last_stop_reason);
        PRESS_REC(); wait_state(REC_IDLE, 6000); sim_sleep_ms(500);
        CHECK(reason_has("user_combo"), "reason=%s", g_last_stop_reason);
        CHECK(fsize(g_last_file) > 3000000, "file saved, %ld bytes", fsize(g_last_file));
        CHECK(fsize(g_last_file) == (long)g_last_bytes, "every byte reached the card");
    } else if (!strcmp(sc, "stuck_sd")) {
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts");
        sim_sleep_ms(1500); g_sd_stall_until_ms = sim_ms() + 20000;
        CHECK(wait_state(REC_IDLE, 30000), "stops"); sim_sleep_ms(1000);
        CHECK(reason_has("sd_too_slow"), "reason=%s", g_last_stop_reason);
        CHECK(g_closed_while_writing == 0, "file is never closed while the card is still writing it");
        g_sd_stall_until_ms = 0;
    } else if (!strcmp(sc, "sd_full")) {
        g_sd_free = 50ULL << 20;
        PRESS_REC(); sim_sleep_ms(500);
        CHECK(g_rec_state == REC_IDLE && reason_has("sd_full"), "reason=%s", g_last_stop_reason);
        CHECK(g_led_errors > 0, "error LED shown");
    } else if (!strcmp(sc, "live_closing")) {
        g_live_busy = true;
        PRESS_REC(); sim_sleep_ms(500);
        CHECK(reason_has("live_still_closing"), "refusal is explained, reason=%s", g_last_stop_reason);
        CHECK(g_led_errors > 0, "error LED shown");
    } else if (!strcmp(sc, "boot_config")) {
        CHECK(g_mitm_started == 1, "USB MITM installed");
        CHECK(g_mitm_universal_at_start == 0, "usb_mic_universal=0 is applied BEFORE the MITM answers audio");
    } else if (!strcmp(sc, "no_usb_mitm")) {
        CHECK(g_mitm_started == 0 && g_mitm_cleared_only == 1, "flag file keeps the USB MITM off and releases usb:hs");
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording still works without it");
    } else if (!strcmp(sc, "diag")) {
        mkdir("sdmc:/atmosphere", 0777); mkdir("sdmc:/atmosphere/contents", 0777);
        const char *ids[2] = { "420000000000000B", "690000000000000D" };
        for (int i = 0; i < 2; i++) {
            char p[128]; snprintf(p, sizeof p, "sdmc:/atmosphere/contents/%s", ids[i]); mkdir(p, 0777);
            strcat(p, "/flags"); mkdir(p, 0777);
            if (i == 0) { strcat(p, "/boot2.flag"); __real_fclose(fopen(p, "w")); }
        }
        collect_boot_diag(); write_status_log();
        CHECK(log_has("ams_ver=1.12.3"), "Atmosphere version");
        CHECK(log_has("mem_free_kb: app=204800/307200 applet=203776/307200 system=202752/307200"), "free memory per pool");
        CHECK(log_has("system_limits: mem=10/900 threads=11/901 events=12/902 tmem=13/903 sessions=14/904"), "shared limits");
        CHECK(log_has("boot_modules=420000000000000B \n"), "only modules that start at boot are listed");
    } else if (mic_first) {
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts even without the mic"); sim_sleep_ms(500);
        CHECK(g_deny_vid == 0x1234 && g_deny_pid == 0x5678 && g_deny_if == 1, "MITM told to reserve if#%u", g_deny_if);
        CHECK(strstr(g_last_mic_info, "REPLUG_HEADSET") != NULL, "status asks to replug: %s", g_last_mic_info);
        StudioConfig sv; studio_config_load(&sv);
        CHECK(sv.usb_mic_vid == 0x1234 && sv.usb_mic_pid == 0x5678 && sv.usb_mic_if == 1 && sv.dual_audio_track, "remembered in config.ini");
        const char *bad[] = { "1234:5678:", "1234::1", "1234", "", ":::", "1234:5678:99" };
        int accepted = 0;
        for (int i = 0; i < 6; i++) {
            FILE *b = fopen(STUDIO_CONFIG_PATH, "w"); fprintf(b, "usb_mic_learned=%s\n", bad[i]); __real_fclose(b);
            studio_config_load(&sv); accepted += sv.usb_mic_vid != 0;
        }
        CHECK(accepted == 0, "incomplete entries are ignored (%d accepted)", accepted);
    } else { printf("unknown scenario\n"); return 2; }

    printf("[%s] %s\n", sc, g_checks_failed ? "FAILED" : "passed");
    fflush(stdout);
    _exit(g_checks_failed ? 1 : 0);
}
