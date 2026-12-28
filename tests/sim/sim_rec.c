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
// With the system running from files on the same card (emuMMC), whoever writes holds the core until the card is
// ready. At normal priority that stops the capture of the screen; at background priority it does not.
static _Thread_local int g_fs_prio;
static volatile bool     g_prio_ignored;                    // a console that does not obey the priority
static volatile uint64_t g_background_waits_until_ms;       // the core is full: background requests get no turn
static bool g_disk_drain;                                  // main.c
static volatile bool     g_fail_next_drain;                 // one write fails while a file is being closed
static volatile bool     g_core_held;
static volatile uint64_t g_pause_every, g_pause_ms;         // the card pauses this long every so many bytes
static volatile uint64_t g_card_bytes;
static volatile unsigned g_card_writes, g_card_crooked, g_card_normal;
static volatile uint64_t g_card_last_ms, g_card_longest_wait_ms;
static volatile uint64_t g_pc_slowest_ms;                  // this PC, not the console: a loaded machine explains odd numbers
void fsSetPriority(FsPriority p) { g_fs_prio = p; }
Handle threadGetCurHandle(void) { return 1; }
static size_t sim_disk_write(const void *p, size_t s, size_t n, FILE *f) {
    g_in_sd_write = true;
    uint64_t t0 = sim_ms(), before = g_card_bytes;
    if (g_card_last_ms && t0 - g_card_last_ms > g_card_longest_wait_ms) g_card_longest_wait_ms = t0 - g_card_last_ms;
    bool normal = g_fs_prio != FsPriority_Background;
    if (g_card_writes && ftell(f) % 4096) g_card_crooked++; // the first one completes the block the header began
    g_card_writes++; g_card_normal += normal;
    g_card_bytes += s * n;
    bool pause = g_pause_every && before / g_pause_every != g_card_bytes / g_pause_every;
    g_core_held = g_pause_every && (normal || g_prio_ignored);
    while (sim_ms() < g_sd_stall_until_ms) sim_sleep_ms(20);
    while (!normal && sim_ms() < g_background_waits_until_ms) sim_sleep_ms(20);
    bool fail = g_fail_next_drain && g_disk_drain;
    if (fail) g_fail_next_drain = false;
    uint64_t pc0 = sim_real_ns();
    size_t w = g_sd_write_err || fail ? 0 : fwrite(p, s, n, f);
    uint64_t pc_ms = (sim_real_ns() - pc0) / 1000000;
    if (pc_ms > g_pc_slowest_ms) g_pc_slowest_ms = pc_ms;
    sim_sleep_ms(1 + (s * n) / 20000 + (pause ? g_pause_ms : 0)); // ~20 MB/s card
    g_core_held = false;
    g_card_last_ms = sim_ms();
    g_in_sd_write = false;
    return w;
}

static uint64_t g_split_bytes = 3900000000ULL;
#define STUDIO_FAT32_SPLIT_BYTES g_split_bytes
#define main studio_main
#define statvfs(p, s) sim_statvfs((p), (s))
#define fwrite(p, s, n, f) sim_disk_write((p), (s), (n), (f))
#include "../../sysmodule/source/main.c"
#include <math.h>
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

// Same rule as the real recorder (grc, firmware 23.5.0): it hands over one unit per call and never queues.
// A picture produced while nobody waits is lost, and the next call tells how many were. A picture larger
// than the buffer is lost too, with error 0xCD4.
static volatile unsigned g_fps = 30, g_idr_every = 30, g_idr_size = 60000, g_p_size = 19000;
static volatile uint64_t g_real_lost, g_real_audio_lost;
static volatile uint64_t g_first_sent, g_last_sent;
static volatile int g_glue_headers, g_huge_every;
static volatile uint64_t g_video_off_until_ms;            // the game shows no new picture, but its sound goes on
static volatile bool g_need_key;                          // a picture was lost whole: what follows is useless until a keyframe
static volatile unsigned g_steps_back, g_orphans;         // blocks stored with an earlier time / without their keyframe
static uint64_t g_wrote_v, g_wrote_a;
bool __real_mkv_write_video_nal(MkvMuxer *m, const uint8_t *d, size_t n, uint64_t ms, bool key);
bool __wrap_mkv_write_video_nal(MkvMuxer *m, const uint8_t *d, size_t n, uint64_t ms, bool key) {
    if (!m->video_frames) g_wrote_v = g_wrote_a = 0;
    if (key) g_need_key = false; else if (g_need_key) g_orphans++;
    if (ms < g_wrote_v) g_steps_back++;
    g_wrote_v = ms;
    return __real_mkv_write_video_nal(m, d, n, ms, key);
}
bool __real_mkv_write_audio_mix(MkvMuxer *m, const int16_t *d, size_t n, uint64_t ms);
bool __wrap_mkv_write_audio_mix(MkvMuxer *m, const int16_t *d, size_t n, uint64_t ms) {
    if (ms < g_wrote_a) g_steps_back++;
    g_wrote_a = ms;
    return __real_mkv_write_audio_mix(m, d, n, ms);
}
static struct { uint8_t *data; size_t *at, *len; unsigned n; uint8_t head[200]; size_t head_len; } g_clip; // real H.264, optional

static uint64_t frame_time_us(uint64_t f) { return f * 1000000ULL / g_fps; }
static void sim_wait_us(uint64_t us) { while (sim_ns() / 1000 < us) svcSleepThread((s64)(us - sim_ns() / 1000) * 1000); }

Result studio_grcd_transfer_video(StudioGrcd *g, void *buf, size_t max, u32 *sz, u64 *ts, u32 *lost) {
    static uint64_t frame, dropped; static unsigned clip_at; (void)g;
    while (!g_game_has_video) sim_sleep_ms(20); // real grc:d never returns without a recordable game
    if (sim_ms() < g_video_off_until_ms) { while (sim_ms() < g_video_off_until_ms) sim_sleep_ms(5); frame = sim_ns() / 1000 * g_fps / 1000000; g_force_idr = true; }
    if (g_core_held) { // nobody captures the screen: a gap, and no picture counted as lost
        while (g_core_held) usleep(200);
        uint64_t f = sim_ns() / 1000 * g_fps / 1000000;
        if (f > frame) { clip_at += f - frame; frame = f; }
    }
    uint64_t now = sim_ns() / 1000 * g_fps / 1000000;
    if (now > frame) { dropped += now - frame; if (g_want_record && g_rec_state == REC_RECORDING) g_real_lost += now - frame; clip_at += now - frame; frame = now; }
    frame++;
    sim_wait_us(frame_time_us(frame));
    const uint8_t *src = NULL;
    bool idr = (frame % g_idr_every) == 0 || g_force_idr;
    size_t n = idr ? g_idr_size : g_p_size;
    if (g_clip.n) {
        unsigned i = clip_at++ % g_clip.n;
        src = g_clip.data + g_clip.at[i]; n = g_clip.len[i];
        idr = (src[4] & 31) == 5;
    } else if (idr && g_huge_every && (frame / g_idr_every) % g_huge_every == 0) n = 450000;
    g_force_idr = false;
    size_t head = 0;
    if (idr && g_glue_headers) { // headers glued to the picture
        head = g_clip.n ? g_clip.head_len : 12;
        if (g_clip.n) memcpy(buf, g_clip.head, head);
        else memcpy(buf, "\0\0\0\1\x67\x64\x0c\x20\0\0\0\1\x68\xee", head = 14);
    }
    if (head + n > max) { g_need_key = true; return GRCD_FRAME_TOO_BIG; }
    if (src) memcpy((uint8_t *)buf + head, src, n);
    else { memset((uint8_t *)buf + head, 0x55, n); memcpy((uint8_t *)buf + head, idr ? "\0\0\0\1\x65" : "\0\0\0\1\x41", 5); }
    *sz = (u32)(head + n);
    *ts = frame_time_us(frame);
    *lost = (u32)dropped; dropped = 0;
    return 0;
}
Result studio_grcd_transfer_audio(StudioGrcd *g, void *buf, size_t max, u32 *sz, u64 *ts, u32 *lost) {
    static uint64_t pkt, dropped; (void)g; (void)max;
    while (!g_game_has_video) sim_sleep_ms(20);
    uint64_t now = sim_ns() / 1000 * 48 / 1024000;
    if (now > pkt) { dropped += now - pkt; if (g_want_record && g_rec_state == REC_RECORDING) g_real_audio_lost += now - pkt; pkt = now; }
    pkt++;
    sim_wait_us(pkt * 1024000ULL / 48);
    int16_t *o = buf; // 440 Hz tone, so a decoded file can be checked by ear or by tool
    for (unsigned i = 0; i < 1024; i++) o[2 * i] = o[2 * i + 1] = (int16_t)(8000.0 * sin(2 * M_PI * 440.0 * (double)((pkt * 1024 + i) % 48000) / 48000.0));
    *sz = 4096;
    *ts = pkt * 1024000ULL / 48;
    *lost = (u32)dropped; dropped = 0;
    return 0;
}

// Loads a raw H.264 file (one unit per picture) to feed real video through the module.
static bool load_clip(const char *path) {
    FILE *f = __real_fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END); size_t n = (size_t)ftell(f); rewind(f);
    g_clip.data = malloc(n + 8); g_clip.at = calloc(100000, sizeof(size_t)); g_clip.len = calloc(100000, sizeof(size_t));
    if (fread(g_clip.data, 1, n, f) != n) n = 0;
    fclose(f);
    size_t prev = (size_t)-1;
    for (size_t i = 0; i + 4 <= n + 4; i++) {
        bool end = i >= n;
        if (!end && !(i + 4 < n && !g_clip.data[i] && !g_clip.data[i + 1] && !g_clip.data[i + 2] && g_clip.data[i + 3] == 1)) continue;
        if (end) i = n;
        if (prev != (size_t)-1) {
            uint8_t k = g_clip.data[prev + 4] & 31; size_t l = i - prev;
            if ((k == 7 || k == 8) && !g_clip.n && g_clip.head_len + l <= sizeof g_clip.head) { memcpy(g_clip.head + g_clip.head_len, g_clip.data + prev, l); g_clip.head_len += l; }
            if (k == 5 || k == 1) { g_clip.at[g_clip.n] = prev; g_clip.len[g_clip.n++] = l; }
        }
        if (end) break;
        prev = i;
    }
    return g_clip.n > 0;
}

// ---- Simulated LED, live, MITM, HID and system services -----------------------
static volatile int g_led = -1, g_led_errors;
void studio_led_set(StudioLedMode s, bool en) { if (en) { g_led = s; if (s == STUDIO_LED_ERROR) g_led_errors++; } }
#ifdef SIM_REAL_LIVE
bool sim_live_arm(int port, bool test);
void sim_live_numbers(unsigned *v, unsigned *a, unsigned *d, unsigned *pk, unsigned *rt, unsigned *sz);
#else
static volatile unsigned g_live_queue;
bool yt_set_queue(uint8_t *q, unsigned n) { g_live_queue = n; return q != NULL; }
void yt_set_video_rate(unsigned f, unsigned k) { (void)f; (void)k; }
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
#endif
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
Result setsysInitialize(void) { return 0; }
static u32 g_set_fps = 30, g_set_rate = 0x4C4B40, g_set_idr = 15;
Result setsysGetSettingsItemValue(const char *n, const char *k, void *o, size_t cap, u64 *sz) {
    if (strcmp(n, "am.debug") || cap != 4) return KERNELRESULT(NotFound);
    u32 v = !strcmp(k, "continuous_recording_fps") ? g_set_fps : !strcmp(k, "continuous_recording_video_bit_rate") ? g_set_rate :
            !strcmp(k, "continuous_recording_key_frame_count") ? g_set_idr : 0;
    memcpy(o, &v, 4); *sz = 4; return v ? 0 : KERNELRESULT(NotFound);
}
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
    bool sixty = !strncmp(sc, "fps60", 5);
    if (!strcmp(sc, "live30")) g_sim_speed = 2;
    else if (sixty || !strncmp(sc, "live", 4)) {
        g_sim_speed = sixty ? 3 : 2; g_fps = 60; g_set_fps = 60; g_set_rate = 0x780000; g_set_idr = 30;
        g_idr_size = 110000; g_p_size = 13100; // 7.86 Mb/s
        if (strstr(sc, "lowmem")) g_sim_free_mb = 13;
        if (strstr(sc, "ignored")) g_fps = 30;      // console kept 30 fps despite the setting
        if (strstr(sc, "split")) { g_split_bytes = 9000000; g_mkv_open_delay_ms = 40; } // new file while the card is busy
        if (strstr(sc, "glued")) g_glue_headers = 1;
        if (strstr(sc, "huge")) g_huge_every = 3;
        if (strstr(sc, "pauses")) { g_pause_every = 3 << 20; g_pause_ms = 400; } // measured on a console: 200-800 ms every ~24 MB
        if (strstr(sc, "noprio")) g_prio_ignored = true;
        if (strstr(sc, "quiet")) { g_idr_size = 4000; g_p_size = 300; } // a still picture
        if (argc > 2) g_glue_headers = 1; // a real clip brings its own headers
    }
    if (argc > 2 && !load_clip(argv[2])) { printf("clip not found\n"); return 2; }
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
#ifdef SIM_REAL_LIVE
    } else if (!strncmp(sc, "live", 4)) {
        // Real live.c + rtmp.c + AAC encoder talking to tests/sim/rtmp_sink.py on this machine.
        int port = 0; FILE *pf = __real_fopen("port", "r");
        if (pf) { if (fscanf(pf, "%d", &port) != 1) port = 0; __real_fclose(pf); }
        bool test = strstr(sc, "test") != NULL;
        CHECK(sim_live_arm(port, test), "live armed");
        g_buttons = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Down; sim_sleep_ms(1800); g_buttons = 0;
        CHECK(wait_state(REC_RECORDING, 4000), "live starts");
        unsigned v, a, d, pk, rt, sz;
        if (test) {
            CHECK(wait_state(REC_IDLE, 30000), "rehearsal ends by itself"); sim_sleep_ms(500);
            CHECK(reason_has("rehearsal_ok"), "reason=%s", g_last_stop_reason);
        } else {
            sim_sleep_ms(20000);
            g_buttons = HidNpadButton_L | HidNpadButton_R | HidNpadButton_Down; sim_sleep_ms(1800); g_buttons = 0;
            CHECK(wait_state(REC_IDLE, 4000), "live stops"); sim_sleep_ms(500);
            CHECK(reason_has("live_user_stop"), "reason=%s", g_last_stop_reason);
        }
        sim_live_numbers(&v, &a, &d, &pk, &rt, &sz);
        printf("    info live video=%u audio=%u dropped=%u peak=%u/%u KB retries=%u recorder_lost=%u fps=%u\n", v, a, d, pk / 1024, sz / 1024, rt, g_last_cap.lost, cap_stats_fps100(&g_last_cap));
        CHECK(rt == 0, "no reconnection");
        CHECK(d == 0, "nothing dropped on the way (%u)", d);
        if (!strstr(sc, "30")) CHECK(sz == 2u << 20, "larger buffer in use");
        CHECK(log_has("live_state="), "status written");
#endif
    } else if (sixty) {
        // One long recording, with a pause of the card in the middle in the "slow" variants.
        uint64_t stall = strstr(sc, "slow5") ? 5000 : strstr(sc, "slow") ? 2000 : 0;
        PRESS_REC(); CHECK(wait_state(REC_RECORDING, 4000), "recording starts");
        sim_sleep_ms(6000);
        if (stall) g_sd_stall_until_ms = sim_ms() + stall;
        if (strstr(sc, "rejoin")) { sim_sleep_ms(4500); g_video_off_until_ms = sim_ms() + 6500; } // the picture stops while the card is still behind
        if (strstr(sc, "split_error")) {
            g_fail_next_drain = true;
            CHECK(wait_state(REC_IDLE, 14000), "a card error while changing files stops the recording"); sim_sleep_ms(1500);
            CHECK(!g_fail_next_drain && reason_has("sd_"), "reason=%s", g_last_stop_reason);
            CHECK(g_led_errors > 0, "error LED shown");
            goto done;
        }
        sim_sleep_ms(strstr(sc, "long") ? 60000 : 14000);
        if (strstr(sc, "starved")) { g_background_waits_until_ms = sim_ms() + 8000; sim_sleep_ms(600); }
        PRESS_REC();
        CHECK(wait_state(REC_IDLE, strstr(sc, "starved") ? 12000 : 6000), "recording stops"); sim_sleep_ms(1500);
        const CapStats *c = &g_last_cap;
        unsigned fps = cap_stats_fps100(c);
        printf("    info card: writes=%u of %u KB, crooked=%u, normal turn=%u, boosts=%u, holes with card busy=%u/%u, longest wait=%llu ms, this PC took up to %llu ms\n", g_card_writes,
               (unsigned)(g_card_bytes / 1024 / (g_card_writes ? g_card_writes : 1)), g_card_crooked, g_card_normal, g_disk_boosts, g_holes_card, c->holes, (unsigned long long)g_card_longest_wait_ms, (unsigned long long)g_pc_slowest_ms);
        if (g_pause_every) {
            CHECK(g_card_bytes / g_pause_every >= 3, "the card paused %u times", (unsigned)(g_card_bytes / g_pause_every));
            CHECK(g_holes_card == c->holes, "gaps are blamed on the card (%u of %u)", g_holes_card, c->holes);
            if (g_prio_ignored) CHECK(c->holes >= 3, "a console that ignores the priority shows it in the report");
            else CHECK(c->holes == 0 && c->max_gap_ms < 40, "pauses of the card do not reach the picture (%u, %u ms)", c->holes, c->max_gap_ms);
        }
        if (!stall && !strstr(sc, "split")) CHECK(g_card_crooked <= 1, "writes start on a sector boundary (%u crooked)", g_card_crooked);
        if (strstr(sc, "quiet")) CHECK(g_card_longest_wait_ms > 400 && g_card_longest_wait_ms < 2600, "a quiet picture still reaches the card in time");
        printf("    info fps=%u.%02u frames=%u lost=%u(real %llu) too_big=%u skipped=%u holes=%u busy_max=%u us peak=%u/%u KB audio_lost=%u extra=%u KB mb=%.1f\n",
               fps / 100, fps % 100, c->frames, c->lost, (unsigned long long)g_real_lost, c->too_big, c->skipped, c->holes, c->busy_max_us,
               (unsigned)(g_disk_peak_fill / 1024), (unsigned)(g_disk_ring_size / 1024), g_audio_lost, g_big_mem / 1024, (double)g_last_bytes / 1048576.0);
        CHECK(reason_has("user_combo"), "reason=%s", g_last_stop_reason);
        CHECK(g_steps_back == 0, "time never steps back in the file (%u)", g_steps_back);
        CHECK(g_orphans == 0, "no picture stored without the keyframe it needs (%u)", g_orphans);
        CHECK(c->lost >= g_real_lost && c->lost <= g_real_lost + 1, "every lost picture is noticed");
        CHECK(log_has("capture_setting: fps=60"), "status shows the console setting");
        CHECK(access(STUDIO_REPORT_PATH, F_OK) == 0, "report written");
        char rep[4096] = ""; FILE *rf = __real_fopen(STUDIO_REPORT_PATH, "r");
        if (rf) { rep[fread(rep, 1, sizeof rep - 1, rf)] = 0; __real_fclose(rf); }
        const char *i1 = strstr(rep, "core3_idle_pct="), *i2 = strstr(rep, "idle_before_pct="), *mt = strstr(rep, " main=");
        int idle = i1 ? atoi(i1 + 15) : -2, before = i2 ? atoi(i2 + 16) : -2, own = mt ? atoi(mt + 6) : -2;
        CHECK(idle >= 29 && idle <= 30 && before >= 29 && before <= 30 && own >= 19 && own <= 20, "report shows who uses the core (%d%%, %d%%, %d)", idle, before, own);
        if (strstr(sc, "ignored")) {
            CHECK(fps > 2950 && fps < 3050, "report tells the console kept 30 fps");
        } else if (strstr(sc, "lowmem_huge")) {
            CHECK(c->too_big > 0 && c->skipped > 0 && c->frames > 800, "pictures that do not fit: %u, waits for the next keyframe", c->too_big);
        } else if (strstr(sc, "rejoin")) {
            CHECK(fps > 5900 && fps < 6050 && c->holes == 1 && c->max_gap_ms > 6000, "a long stop of the picture does not count as slow video");
        } else if (stall < 5000 && !strstr(sc, "lowmem_slow") && !strstr(sc, "noprio")) {
            CHECK(fps > 5950 && fps < 6050, "60 fps measured");
            CHECK(c->lost <= (strstr(sc, "split") ? 10u : 4u), "pictures lost by us: %u", c->lost);
        }
        if (strstr(sc, "lowmem")) CHECK(g_big_mem == 0 && g_disk_ring_size == DISK_RING_SIZE, "short of memory: keeps the fixed buffers");
        else CHECK(g_big_mem == 4u << 20, "uses the larger buffers");
        if (!strcmp(sc, "fps60_slow")) CHECK(c->skipped == 0 && g_audio_lost < 3, "a 2 s card pause goes unnoticed");
        if (stall && strcmp(sc, "fps60_slow")) {
            CHECK(c->skipped > 0 && c->skipped < c->frames / 2, "picture freezes and comes back at a keyframe");
            CHECK(g_audio_lost < (strstr(sc, "lowmem") ? 47u : 120u), "sound lost only after the buffer is full (%u packets)", g_audio_lost);
        }
        if (!strcmp(sc, "fps60_huge")) CHECK(c->too_big == 0 && c->max_frame > 400000, "a 450 KB picture fits");
        if (strstr(sc, "glued")) CHECK(c->grouped > 0 && c->frames > 1000, "glued headers are taken apart (%u)", c->grouped);
        CHECK(fsize(g_last_file) == (long)g_last_bytes, "every byte reached the card");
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

done:
    printf("[%s] %s\n", sc, g_checks_failed ? "FAILED" : "passed");
    fflush(stdout);
    _exit(g_checks_failed ? 1 : 0);
}
