// Host tests: the 30/60 switch of the app on a fake card, including a power cut at every single step.
#include <dirent.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_root[64];
static const char *map(const char *p) { static char b[4][300]; static int k; k = (k + 1) & 3; snprintf(b[k], sizeof b[k], "%s/%s", g_root, p + 6); return b[k]; }
#define FPS_PATH(p) map(p)

static int g_step, g_cut, g_fail; static jmp_buf g_off;       // cut = power goes at this step; fail = this step returns an error
static int step(void) { g_step++; if (g_step == g_cut) longjmp(g_off, 1); return g_step == g_fail; }
static int t_rename(const char *a, const char *b) { struct stat s; if (step()) return -1; if (stat(b, &s) == 0) { errno = EEXIST; return -1; } return rename(a, b); } // as on the console
static int t_remove(const char *a) { if (step()) return -1; return remove(a); }
static FILE *t_fopen(const char *p, const char *m) { if (m[0] == 'w' && step()) return NULL; return fopen(p, m); }
static size_t t_fwrite(const void *b, size_t s, size_t n, FILE *f) {
    fwrite(b, s, n / 2, f); fflush(f); if (step()) return n / 2; // half of it reaches the card before the cut
    return n / 2 + fwrite((const char *)b + s * (n / 2), s, n - n / 2, f);
}
#define rename t_rename
#define remove t_remove
#define fopen t_fopen
#define fwrite t_fwrite
#include "../app/source/fps_setting.c"
#undef rename
#undef remove
#undef fopen
#undef fwrite
#include "../common/system_fps.c"

static int fails;
#define CHECK(c, ...) do { bool k_ = (c); printf("  %s ", k_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); fails += !k_; } while (0)
static void put_file(const char *p, const char *t, size_t n) { FILE *f = fopen(map(p), "wb"); fwrite(t, 1, n, f); fclose(f); }
static bool is(const char *p, const char *t, size_t n) { return holds(p, t, n); }
static void wipe(void) { char c[128]; snprintf(c, sizeof c, "rm -rf %s", g_root); if (system(c)) exit(2); }
static void fresh(const char *main_t, const char *cfw_t) {
    wipe(); mkdir(g_root, 0777); mkdir(map("sdmc:/atmosphere"), 0777); mkdir(map("sdmc:/atmosphere/config"), 0777); mkdir(map("sdmc:/config"), 0777);
    if (main_t) put_file(SYSFPS_INI, main_t, strlen(main_t));
    if (cfw_t) put_file(SYSFPS_INI_CFW, cfw_t, strlen(cfw_t));
    g_step = g_cut = g_fail = 0;
}
static int count_files(void) { DIR *d = opendir(map("sdmc:/atmosphere/config")); int n = 0; struct dirent *e; while ((e = readdir(d))) n += e->d_name[0] != '.'; closedir(d); return n; }

int main(void) {
    snprintf(g_root, sizeof g_root, "/tmp/fps_%d", (int)getpid());
    const char *ini = "[atmosphere]\r\nfatal_auto_reboot_interval = u64!0x0\r\n\r\n[usb]\r\nusb30_force_enabled = u8!0x1";
    size_t n = strlen(ini);
    puts("[30/60 switch]");

    fresh(ini, ini);
    CHECK(fps_setting_saved() == 30, "starts at 30");
    CHECK(fps_setting_write(true) && fps_setting_saved() == 60, "60 saved in both files");
    CHECK(is(SYSFPS_INI_CFW, ini, n) == false && is(k_copy[0], ini, n) && is(k_copy[1], ini, n), "originals kept as copies");
    CHECK(count_files() == 2, "no leftovers");
    int s = g_step;
    CHECK(fps_setting_write(true) && g_step == s, "choosing 60 again writes nothing");
    CHECK(fps_setting_write(false) && fps_setting_saved() == 30, "back to 30");
    char *t; size_t m; read_all(SYSFPS_INI, &t, &m);
    CHECK(m >= n && m <= n + 2 && !memcmp(t, ini, n), "and the file is the original again"); free(t);

    fresh(ini, NULL);
    CHECK(fps_setting_write(true) && fps_setting_saved() == 60 && file_state(SYSFPS_INI_CFW) == FILE_MISSING, "pack without the second file: it is not created");
    fresh(NULL, NULL);
    CHECK(fps_setting_write(false) && count_files() == 0, "no file and 30: nothing is created");
    CHECK(fps_setting_write(true) && fps_setting_saved() == 60, "no file and 60: a file only with our values");
    wipe(); g_step = 0;
    mkdir(g_root, 0777);
    CHECK(fps_setting_write(true) && fps_setting_saved() == 60, "empty card: folders are created");

    fresh(NULL, NULL);
    { FILE *f = fopen(map(SYSFPS_INI), "wb"); for (int i = 0; i < 40000; i++) fputs("; padding\n", f); fclose(f); }
    CHECK(!fps_setting_write(true) && file_state(k_new[0]) == FILE_MISSING, "a file larger than expected is left alone");

    fresh(NULL, NULL); // power cut, then the card refuses to finish the change: the only copy must survive a new try
    put_file(k_new[0], ini, n); g_fail = 1;
    CHECK(!fps_setting_write(true) && is(k_new[0], ini, n), "an unfinished change is never overwritten");
    g_fail = 0;
    CHECK(fps_setting_write(true) && fps_setting_saved() == 60 && is(k_copy[0], ini, n), "and works on the next try");

    fresh(NULL, NULL);
    { FILE *f = fopen(map(SYSFPS_INI), "wb"); fputs("[x]\n", f); for (int i = 0; i < 450; i++) fprintf(f, "k%d = u8!0x1\n", i); fclose(f); }
    CHECK(!fps_setting_write(true) && fps_setting_saved() == 30, "a file already full of settings is left alone");
    fresh("[am.debug]\ncontinuous_recording_fps = U32!0x3C ; a long comment after the value\n", NULL);
    CHECK(fps_setting_saved() == 60, "a value typed by hand is understood");

    // What the finished files look like, in both directions
    static char want[2][4096]; size_t wn[2];
    sysfps_edit(ini, n, true, want[1], sizeof want[1], &wn[1]);
    sysfps_edit(want[1], wn[1], false, want[0], sizeof want[0], &wn[0]);
    for (int way = 1; way >= 0; way--) {
        const char *from = way ? ini : want[1]; size_t fn = way ? n : wn[1];
        int cuts = 0, bad = 0, lost = 0, stuck = 0, errs = 0, ebad = 0;
        for (int mode = 0; mode < 2; mode++) for (int at = 1; at < 100; at++) {
            fresh(NULL, NULL); put_file(SYSFPS_INI, from, fn); put_file(SYSFPS_INI_CFW, from, fn);
            if (mode) g_fail = at; else g_cut = at;
            bool done = false, r = false;
            if (setjmp(g_off) == 0) { r = fps_setting_write(way); done = g_step < at; }
            if (done) break;
            g_cut = g_fail = 0;
            if (!mode) { // power cut: at least one complete copy must be on the card, and opening the app must put it back
                cuts++;
                for (int i = 0; i < 2; i++) {
                    bool whole = is(k_ini[i], from, fn) || is(k_ini[i], want[way], wn[way]);
                    if (!whole && !is(k_new[i], want[way], wn[way]) && !is(k_old[i], from, fn)) lost++;
                    if (file_state(k_ini[i]) == FILE_OK && !whole) bad++;
                }
                fps_setting_recover();
            } else errs++;
            for (int i = 0; i < 2; i++) if (!is(k_ini[i], from, fn) && !is(k_ini[i], want[0], wn[0]) && !is(k_ini[i], want[1], wn[1])) ebad++;
            for (int i = 0; i < 2; i++) if (file_state(k_copy[i]) == FILE_OK && !is(k_copy[i], from, fn)) ebad++; // the kept original is never half a file
            for (int i = 0; i < 2; i++) if (mode && !r && !is(k_ini[i], from, fn) && !is(k_ini[i], want[!way], wn[!way])) ebad++; // "not saved" leaves both with the old choice
            if (mode && r && !(is(k_ini[0], want[way], wn[way]) && is(k_ini[1], want[way], wn[way]))) ebad++; // never says "saved" when it is not
            if (!fps_setting_write(way) || fps_setting_saved() != (way ? 60 : 30) || count_files() != 2) stuck++;
        }
        CHECK(cuts > 10 && !bad && !lost && !stuck && !ebad, "to %d: %d power cuts and %d card errors, the file is always whole (half %d, lost %d, stuck %d, wrong %d)", way ? 60 : 30, cuts, errs, bad, lost, stuck, ebad);
    }
    wipe();
    puts(fails ? "30/60 SWITCH TESTS FAILED" : "30/60 SWITCH TESTS PASSED");
    return fails != 0;
}
