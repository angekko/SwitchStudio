// Host tests: the "record everything" files on a fake card, including a power cut and a card error at every single step.
// The one rule that matters: whatever happens, no .ips file may be there unless it is complete (Atmosphere would not start).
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
#define RECALL_PATH(p) map(p)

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
#include "../common/record_all.c"
#undef rename
#undef remove
#undef fopen
#undef fwrite

static int fails;
#define CHECK(c, ...) do { bool k_ = (c); printf("  %s ", k_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); fails += !k_; } while (0)
static void fresh(void) { char c[128]; snprintf(c, sizeof c, "rm -rf %s", g_root); if (system(c)) exit(2); mkdir(g_root, 0777); g_step = g_cut = g_fail = 0; }
static void put_file(const char *p, const char *t) { FILE *f = fopen(map(p), "wb"); fputs(t, f); fclose(f); }
// Every .ips there must be one of ours and complete
static bool safe(int *n) {
    DIR *d = opendir(map(RECALL_DIR)); struct dirent *e; bool ok = true; *n = 0;
    if (!d) return true;
    while ((e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 4 || strcmp(e->d_name + l - 4, ".ips")) continue;
        bool good = false; (*n)++;
        for (unsigned i = 0; i < k_recall_n; i++) {
            char path[128]; uint8_t want[RECALL_FILE_MAX]; record_all_path(&k_recall[i], path, sizeof path);
            if (!strcmp(strrchr(path, '/') + 1, e->d_name)) good = holds(path, want, record_all_file(&k_recall[i], want));
        }
        ok = ok && good;
    }
    closedir(d);
    return ok;
}

int main(void) {
    snprintf(g_root, sizeof g_root, "/tmp/recall_%d", (int)getpid());
    puts("[record everything: files]");
    int n; uint8_t b[RECALL_FILE_MAX]; char path[128];
    for (unsigned i = 0; i < k_recall_n; i++) {
        size_t len = record_all_file(&k_recall[i], b);
        record_all_path(&k_recall[i], path, sizeof path);
        bool order = true; for (unsigned k = 1; k < k_recall[i].n; k++) order &= k_recall[i].fix[k].at > k_recall[i].fix[k - 1].at;
        CHECK(len == 8 + 9 * k_recall[i].n && !memcmp(b, "PATCH", 5) && !memcmp(b + len - 3, "EOF", 3) && order && strlen(strrchr(path, '/') + 1) == 44,
              "%s: %u bytes, name is the 40 letters of the program", k_recall[i].program, (unsigned)len);
    }
    uint8_t id[32] = {0};
    for (int i = 0; i < 20; i++) sscanf(k_recall[1].build + 2 * i, "%2hhx", &id[i]);
    CHECK(record_all_known("am", id) && !record_all_known("grc", id), "the program is recognized, and only as itself");
    id[25] = 1; CHECK(!record_all_known("am", id), "a longer id is another program"); id[25] = 0;
    id[3] ^= 1; CHECK(!record_all_known("am", id), "one letter apart is another program");

    fresh();
    CHECK(record_all_files() == RECALL_NONE && record_all_write(false) && record_all_files() == RECALL_NONE, "empty card: off, and switching off does nothing");
    CHECK(record_all_write(true) && record_all_files() == RECALL_ALL && safe(&n) && n == 2, "on: both files, folders created");
    int s = g_step; CHECK(record_all_write(true) && g_step == s, "on again: nothing is written");
    CHECK(record_all_write(false) && record_all_files() == RECALL_NONE && access(map(RECALL_DIR), F_OK) != 0, "off: files and folder gone");
    CHECK(access(map("sdmc:/atmosphere/exefs_patches"), F_OK) == 0, "the folder of other patches stays");
    record_all_write(true); put_file(RECALL_DIR "/mine.ips", "x");
    CHECK(record_all_write(false) && access(map(RECALL_DIR "/mine.ips"), F_OK) == 0, "a file that is not ours is not touched");

    // Every kind of trouble at every step, starting from nothing, from both files and from a damaged one.
    for (int start = 0; start < 3; start++) for (int on = 0; on < 2; on++) for (int kind = 0; kind < 2; kind++) {
        int bad = 0, stuck = 0, lied = 0, steps = 0;
        for (int k = 1; k < 40; k++) {
            fresh();
            if (start) record_all_write(true);
            record_all_path(&k_recall[1], path, sizeof path);
            if (start == 2) put_file(path, "PATCH");
            g_step = 0; if (kind) g_fail = k; else g_cut = k;
            volatile bool r = false, cut = false;
            if (setjmp(g_off) == 0) r = record_all_write(on); else cut = true;
            if (!cut && g_step < k) break;
            steps++; g_cut = g_fail = 0;
            bool ok = safe(&n);
            // "am" without "grc" would record a black HOME menu
            char g[128]; record_all_path(&k_recall[0], g, sizeof g);
            if (start == 1) ok = ok && !(there(path) && !there(g));
            // A file that was damaged before we came may still be there when nothing could be done about it
            if (start == 2 && !ok) { FILE *f = fopen(map(path), "rb"); char t[8] = ""; if (f) { size_t g = fread(t, 1, 7, f); fclose(f); ok = g == 5; } }
            bad += !ok;
            lied += !cut && r != (record_all_files() == (on ? RECALL_ALL : RECALL_NONE));
            stuck += !(record_all_write(on) && record_all_files() == (on ? RECALL_ALL : RECALL_NONE) && safe(&n) && n == (on ? 2 : 0));
        }
        CHECK(!bad && !stuck && !lied && (steps || (!on && !start) || (on && start == 1)), "%s, from %s, %s at each of %d steps: never half a file, and the next try works",
              on ? "on" : "off", start == 0 ? "nothing" : start == 1 ? "both files" : "a damaged file", kind ? "card error" : "power cut", steps);
    }
    fresh(); rmdir(g_root);
    printf("%s\n", fails ? "FAILED" : "all good");
    return fails != 0;
}
