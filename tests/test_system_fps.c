// Host tests: editing system_settings.ini must never damage the user's file.
#include "../common/system_fps.c"
#include "../common/capture_stats.h"
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { bool k = (c); printf("  %s ", k ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); fails += !k; } while (0)
static char a[300000], b[300000], d[300000];

static size_t lines_without_ours(const char *t, size_t n, char *out) { // everything but our section/keys/blank lines
    size_t o = 0;
    for (size_t at = 0; at < n;) {
        size_t l = line_len(t + at, n - at);
        Str s = trim(t + at, l), x;
        bool mine = !s.n || our_key(s, NULL) >= 0 || (is_section(s, &x) && same(x, SYSFPS_SECTION));
        if (!mine) { memcpy(out + o, s.p, s.n); o += s.n; out[o++] = '\n'; }
        at += l;
    }
    return o;
}

static void round_trip(const char *name, const char *t, size_t n) {
    static char k1[300000], k2[300000];
    size_t n60, n30, n60b;
    SysFps v;
    bool ok = sysfps_edit(t, n, true, a, sizeof a, &n60);
    sysfps_parse(a, n60, &v);
    ok = ok && v.fps == 60 && v.bitrate == 0x780000 && v.idr == 30;
    size_t x = lines_without_ours(t, n, k1), y = lines_without_ours(a, n60, k2);
    ok = ok && x == y && !memcmp(k1, k2, x);
    ok = ok && sysfps_edit(a, n60, true, b, sizeof b, &n60b) && n60b == n60 && !memcmp(a, b, n60); // twice = once
    ok = ok && sysfps_edit(a, n60, false, d, sizeof d, &n30);
    sysfps_parse(d, n30, &v);
    ok = ok && !v.fps && !v.bitrate && !v.idr;
    y = lines_without_ours(d, n30, k2);
    ok = ok && x == y && !memcmp(k1, k2, x);
    size_t n0;
    SysFps had; sysfps_parse(t, n, &had);
    if (!had.fps && !had.bitrate && !had.idr && !strstr(t, "[am.debug]")) { // back to 30 = the original, at most one extra line break
        ok = ok && n30 >= n && !memcmp(d, t, n) && n30 - n <= 2;
    }
    n0 = n30;
    CHECK(ok, "%s (%zu -> %zu -> %zu bytes)", name, n, n60, n0);
}

int main(int argc, char **argv) {
    puts("[system_settings.ini]");
#define T(name, s) round_trip(name, s, sizeof(s) - 1)
    T("empty file", "");
    T("no final line break", "[atmosphere]\nx = u8!0x1\n\n[usb]\nusb30 = u8!0x1");
    T("Windows line breaks", "[atmosphere]\r\nx = u8!0x1\r\n\r\n[usb]\r\ny=u8!0\r\n");
    T("BOM", "\xEF\xBB\xBF[a]\nb=u8!1\n");
    T("section already there with other keys", "[a]\nb=u8!1\n[am.debug]\nother = u8!0x1\ncontinuous_recording_fps = u32!30\n[z]\nk=u8!2\n");
    T("our keys spread over two sections", "[am.debug]\ncontinuous_recording_fps=u32!30\n[q]\nw=u8!1\n[ am.debug ]\ncontinuous_recording_fps = u32!60\ncontinuous_recording_key_frame_count=u32!9\n");
    T("commented template", "; [am.debug]\n;continuous_recording_fps = u32!60\n[a]\nb=u8!1\n");
    T("same key name in another section", "[other]\nconti=u8!1\n[a]\nb = str!\"[x], [y]\"\n");
    T("our section in the middle, empty", "[a]\nb=u8!1\n\n[am.debug]\n\n[c]\nd=u8!1\n");
    SysFps v;
    sysfps_parse("[x]\ncontinuous_recording_fps = u32!60\n", 37, &v);
    CHECK(v.fps == 0, "a key outside [am.debug] is not ours");
    size_t n;
    CHECK(!sysfps_edit("[a]\n", 4, true, a, 20, &n), "refuses instead of cutting when it does not fit");
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        static char t[300000];
        size_t l = f ? fread(t, 1, sizeof t - 1, f) : 0;
        t[l] = 0;
        if (f) fclose(f);
        CHECK(l > 0, "opened %s", argv[i]);
        round_trip("real console file", t, l);
    }

    puts("[capture stats]");
    CapStats s;
    cap_stats_reset(&s);
    for (int i = 0; i < 7201; i++) cap_stats_frame(&s, 5000000 + (uint64_t)i * 1000000 / 60, i % 30 ? 14000 : 90000, i % 30 == 0);
    CHECK(cap_stats_fps100(&s) == 6000 && s.holes == 0 && s.d30 == 0 && s.max_idr_gap == 30 && cap_stats_step_ms(&s) == 17,
          "steady 60: fps=%u holes=%u idr=%u step=%u", cap_stats_fps100(&s), s.holes, s.max_idr_gap, cap_stats_step_ms(&s));
    CHECK(s.max_gap_ms == 17 && s.peak_bps8 > 900000 && s.peak_bps8 < 1100000, "gap=%u ms, busiest second=%u bytes", s.max_gap_ms, s.peak_bps8);
    cap_stats_reset(&s);
    for (int i = 0; i < 300; i++) cap_stats_frame(&s, (uint64_t)i * 1000000 / 30 + (i > 150 ? 400000 : 0), 20000, i % 15 == 0);
    CHECK(s.holes == 1 && s.max_gap_ms == 433 && cap_stats_step_ms(&s) == 33, "30 fps with one loading screen: holes=%u gap=%u", s.holes, s.max_gap_ms);
    cap_stats_frame(&s, 1000, 20000, true); // clock restarted
    CHECK(s.frames == 301 && s.last_us == 1000, "clock going back is survived");
    cap_stats_reset(&s);
    for (int i = 0; i < 1200; i++) cap_stats_frame(&s, 9000000 + (uint64_t)i * 1000000 / 60 + (i > 600 ? 20000000 : 0), 14000, i % 30 == 0);
    cap_stats_frame(&s, 500, 14000, true); cap_stats_frame(&s, 17167, 14000, false);
    CHECK(cap_stats_fps100(&s) == 6000 && s.holes == 1 && s.max_gap_ms == 20017, "20 s in the HOME menu and a clock restart do not change the rate: fps=%u", cap_stats_fps100(&s));
    puts(fails ? "FAILED" : "SYSTEM FPS TESTS PASSED");
    return fails != 0;
}
