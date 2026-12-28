#include "record_all.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RECALL_PATH // The host tests use a folder of their own
#define RECALL_PATH(p) (p)
#endif

// System 23.5.0
static const RecallFix k_grc_2350[] = {
    { 0x4FC90, 0x52800069, 0x52800009 }, // Layer to film: 3 (games) -> 0 (what the TV shows)
};
static const RecallFix k_am_2350[] = {
    { 0x3CB50, 0xF0001788, 0x52800020 }, // "May the HOME menu be recorded?" -> yes
    { 0x3CB54, 0x39694108, 0xD65F03C0 },
    { 0x3CBA0, 0xF0001788, 0x52800020 }, // The same question for the album, settings, homebrew menu... -> yes
    { 0x3CBA4, 0x39694108, 0xD65F03C0 },
    { 0x5A718, 0x360000E0, 0x14000007 }, // A game closed: keep the recorder for the HOME menu instead of freeing it
    // No memory for the recorder in the HOME menu: the original stops the console with an error screen.
    // Ours goes on without recording there, which is how the console works without these files.
    { 0x5B224, 0xB0000BE1, 0x2A1F03F4 }, { 0x5B228, 0xB0000BF3, 0x17FFFFF7 }, // when the console starts
    { 0x5B3E0, 0xD10013A0, 0x2A1F03F4 }, { 0x5B3E4, 0x97FE9C43, 0x17FFFFF8 }, // after a game closes
};
#define PART(name, id, list) { name, id, list, sizeof(list) / sizeof(list[0]) }
const RecallPart k_recall[] = { // The recorder first: on its own it only adds what is drawn over the game
    PART("grc", "0D405A028B287E4F70F98CE6E1D8D6E97AEB7559", k_grc_2350),
    PART("am",  "A8069068BE60FC5C27943C565A3C62F166ABF691", k_am_2350),
};
const unsigned k_recall_n = sizeof(k_recall) / sizeof(k_recall[0]);

size_t record_all_file(const RecallPart *p, uint8_t out[RECALL_FILE_MAX]) {
    size_t n = 5;
    memcpy(out, "PATCH", 5);
    for (unsigned i = 0; i < p->n; i++) {
        uint32_t at = p->fix[i].at + 0x100, v = p->fix[i].now; // Places count from the start of the file, header included
        const uint8_t rec[9] = { (uint8_t)(at >> 16), (uint8_t)(at >> 8), (uint8_t)at, 0, 4,
                                 (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
        if (n + sizeof rec + 3 > RECALL_FILE_MAX) return 0;
        memcpy(out + n, rec, sizeof rec);
        n += sizeof rec;
    }
    memcpy(out + n, "EOF", 3);
    return n + 3;
}

void record_all_path(const RecallPart *p, char *out, size_t cap) { snprintf(out, cap, "%s/%s.ips", RECALL_DIR, p->build); }

bool record_all_known(const char *program, const uint8_t build_id[32]) {
    char hex[41];
    for (int i = 0; i < 20; i++) snprintf(hex + 2 * i, 3, "%02X", build_id[i]);
    for (int i = 20; i < 32; i++) if (build_id[i]) return false;
    for (unsigned i = 0; i < k_recall_n; i++) {
        if (strcmp(k_recall[i].program, program) == 0 && strcmp(k_recall[i].build, hex) == 0) return true;
    }
    return false;
}

static bool there(const char *path) {
    struct stat st;
    return stat(RECALL_PATH(path), &st) == 0 || errno != ENOENT;
}

static bool holds(const char *path, const uint8_t *want, size_t n) {
    uint8_t b[RECALL_FILE_MAX + 1];
    FILE *f = fopen(RECALL_PATH(path), "rb");
    if (!f) return false;
    size_t got = fread(b, 1, sizeof b, f);
    fclose(f);
    return got == n && memcmp(b, want, n) == 0;
}

RecallFiles record_all_files(void) {
    unsigned any = 0, whole = 0;
    for (unsigned i = 0; i < k_recall_n; i++) {
        char path[128];
        uint8_t want[RECALL_FILE_MAX];
        record_all_path(&k_recall[i], path, sizeof path);
        any   += there(path);
        whole += holds(path, want, record_all_file(&k_recall[i], want));
    }
    return whole == k_recall_n ? RECALL_ALL : any ? RECALL_SOME : RECALL_NONE;
}

static bool remove_all(void) { // "am" first, and nothing else if it stays: on its own it would record a black HOME menu
    for (unsigned i = k_recall_n; i-- > 0;) {
        char path[128];
        record_all_path(&k_recall[i], path, sizeof path);
        if (there(path) && remove(RECALL_PATH(path)) != 0) return false;
    }
    if (there(RECALL_DIR "/new.tmp")) remove(RECALL_PATH(RECALL_DIR "/new.tmp"));
    rmdir(RECALL_PATH(RECALL_DIR)); // Only when nothing else is there
    return true;
}

// Atmosphere does not start the console with half a file here, so each one gets its final name only when it is
// complete and read back.
static bool put(const RecallPart *p) {
    const char *tmp = RECALL_DIR "/new.tmp";
    char path[128];
    uint8_t want[RECALL_FILE_MAX];
    size_t n = record_all_file(p, want);
    record_all_path(p, path, sizeof path);
    if (n && holds(path, want, n)) return true;
    FILE *f = n ? fopen(RECALL_PATH(tmp), "wb") : NULL;
    if (!f) return false;
    bool ok = fwrite(want, 1, n, f) == n && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (fclose(f) != 0) ok = false;
    ok = ok && holds(tmp, want, n) && (!there(path) || remove(RECALL_PATH(path)) == 0) &&
         rename(RECALL_PATH(tmp), RECALL_PATH(path)) == 0;
    if (!ok) remove(RECALL_PATH(tmp));
    return ok;
}

bool record_all_write(bool on) {
    if (!on) return remove_all();
    mkdir(RECALL_PATH("sdmc:/atmosphere"), 0777);
    mkdir(RECALL_PATH("sdmc:/atmosphere/exefs_patches"), 0777);
    mkdir(RECALL_PATH(RECALL_DIR), 0777);
    for (unsigned i = 0; i < k_recall_n; i++) {
        if (!put(&k_recall[i])) {
            remove_all();
            return false;
        }
    }
    return true;
}
