#include "fps_setting.h"
#include "studio_config.h"
#include "system_fps.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifndef FPS_PATH // The host tests use a folder of their own
#define FPS_PATH(p) (p)
#endif
#define INI_MAX (256u * 1024u)

static const char *const k_ini[2]  = { SYSFPS_INI, SYSFPS_INI_CFW };
static const char *const k_new[2]  = { SYSFPS_INI ".ssnew", SYSFPS_INI_CFW ".ssnew" };
static const char *const k_old[2]  = { SYSFPS_INI ".ssold", SYSFPS_INI_CFW ".ssold" };
static const char *const k_copy[2] = { STUDIO_DIR_CONFIG "/system_settings.original.ini",
                                       STUDIO_DIR_CONFIG "/cfw_system_settings.original.ini" };
static const char *const k_tmp     = STUDIO_DIR_CONFIG "/original.ini.tmp";

typedef enum { FILE_OK, FILE_MISSING, FILE_BAD } FileState;

static FileState file_state(const char *path) {
    struct stat st;
    if (stat(FPS_PATH(path), &st) == 0) return S_ISREG(st.st_mode) ? FILE_OK : FILE_BAD;
    return errno == ENOENT ? FILE_MISSING : FILE_BAD;
}

// Whole file or nothing. The caller frees *text.
static bool read_all(const char *path, char **text, size_t *len) {
    *text = NULL;
    *len  = 0;
    FILE *f = fopen(FPS_PATH(path), "rb");
    if (!f) return false;
    char *b = (char *)malloc(INI_MAX + 1);
    size_t n = b ? fread(b, 1, INI_MAX + 1, f) : 0;
    bool ok = b && !ferror(f) && n <= INI_MAX;
    fclose(f);
    if (!ok) {
        free(b);
        return false;
    }
    *text = b;
    *len  = n;
    return true;
}

static bool holds(const char *path, const char *text, size_t len) {
    char *b;
    size_t n;
    if (!read_all(path, &b, &n)) return false;
    bool same = n == len && memcmp(b, text, len) == 0;
    free(b);
    return same;
}

static bool write_checked(const char *path, const char *text, size_t len) {
    FILE *f = fopen(FPS_PATH(path), "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, len, f) == len;
    if (fclose(f) != 0) ok = false;
    return ok && holds(path, text, len);
}

// Puts a file where there is none, already complete: nobody ever sees half of it under its final name.
static bool copy_checked(const char *path, const char *tmp, const char *text, size_t len) {
    if (write_checked(tmp, text, len) && rename(FPS_PATH(tmp), FPS_PATH(path)) == 0) return true;
    remove(FPS_PATH(tmp));
    return false;
}

// Finishes or undoes a change cut in the middle. The old file only leaves its place after the new one is complete
// on the card, so with the place empty either of them is good. False = the place is still empty.
static bool recover_one(int i) {
    FileState now = file_state(k_ini[i]);
    if (now == FILE_BAD) return false;
    if (now == FILE_MISSING) {
        bool have_new = file_state(k_new[i]) != FILE_MISSING, have_old = file_state(k_old[i]) != FILE_MISSING;
        if (have_new && rename(FPS_PATH(k_new[i]), FPS_PATH(k_ini[i])) != 0) have_new = false;
        if (!have_new && have_old && rename(FPS_PATH(k_old[i]), FPS_PATH(k_ini[i])) != 0) return false;
        if (!have_new && !have_old && file_state(k_new[i]) != FILE_MISSING) return false;
    }
    if (file_state(k_ini[i]) == FILE_OK) {
        if (file_state(k_new[i]) == FILE_OK) remove(FPS_PATH(k_new[i]));
        if (file_state(k_old[i]) == FILE_OK) remove(FPS_PATH(k_old[i]));
    }
    return true;
}

// The console's file system does not rename over an existing file: the old one steps aside first and only goes
// away at the end. A power cut at any moment leaves a complete copy, which recover_one() puts back.
static bool replace_file(int i, const char *text, size_t len, bool had_old) {
    if (!write_checked(k_new[i], text, len)) {
        remove(FPS_PATH(k_new[i]));
        return false;
    }
    if (had_old && rename(FPS_PATH(k_ini[i]), FPS_PATH(k_old[i])) != 0) {
        remove(FPS_PATH(k_new[i]));
        return false;
    }
    if (rename(FPS_PATH(k_new[i]), FPS_PATH(k_ini[i])) == 0 && holds(k_ini[i], text, len)) {
        if (had_old) remove(FPS_PATH(k_old[i])); // If this fails, the next recover_one() does it
        return true;
    }
    if (had_old) {
        remove(FPS_PATH(k_ini[i]));
        if (rename(FPS_PATH(k_old[i]), FPS_PATH(k_ini[i])) == 0) remove(FPS_PATH(k_new[i]));
    } else {
        remove(FPS_PATH(k_new[i]));
    }
    return false;
}

// Atmosphere stops the start of the console when the file has more settings than it can hold (512 with its own).
static bool too_many_settings(const char *text, size_t len) {
    int n = 0;
    for (size_t i = 0; i < len; i++) n += text[i] == '=';
    return n > 400;
}

static bool set_one(int i, bool sixty) {
    FileState st = file_state(k_ini[i]);
    if (st == FILE_BAD) return false;
    if (st == FILE_MISSING && (i == 1 || !sixty)) return true; // Nothing to change

    char *old = NULL;
    size_t n = 0, m = 0;
    if (st == FILE_OK && !read_all(k_ini[i], &old, &n)) return false;

    size_t cap = n + 512;
    char *text = (char *)malloc(cap);
    SysFps v;
    bool ok = text && sysfps_edit(old ? old : "", n, sixty, text, cap, &m);
    if (ok) {
        sysfps_parse(text, m, &v);
        ok = sixty ? v.fps == 60 && !too_many_settings(text, m) : v.fps == 0;
    }
    if (ok && !(old && m == n && memcmp(text, old, n) == 0)) {
        FileState copy = file_state(k_copy[i]);
        if (old && copy != FILE_OK) ok = copy == FILE_MISSING && copy_checked(k_copy[i], k_tmp, old, n);
        ok = ok && replace_file(i, text, m, old != NULL);
    }
    free(text);
    free(old);
    return ok;
}

void fps_setting_recover(void) {
    recover_one(0);
    recover_one(1);
}

int fps_setting_saved(void) {
    int fps = 30;
    for (int i = 0; i < 2; i++) {
        char *t;
        size_t n;
        if (i == 1 && file_state(k_ini[1]) == FILE_MISSING) break;
        if (!read_all(k_ini[i], &t, &n)) return 30;
        SysFps v;
        sysfps_parse(t, n, &v);
        free(t);
        if (v.fps != 60) return 30;
        fps = 60;
    }
    return fps;
}

bool fps_setting_write(bool sixty) {
    mkdir(FPS_PATH("sdmc:/config"), 0777);
    mkdir(FPS_PATH(STUDIO_DIR_CONFIG), 0777);
    mkdir(FPS_PATH("sdmc:/atmosphere"), 0777);
    mkdir(FPS_PATH("sdmc:/atmosphere/config"), 0777);
    if (!recover_one(0) || !recover_one(1)) return false; // Never build on top of an unfinished change
    if (!set_one(1, sixty)) return false;
    if (set_one(0, sixty)) return true;
    set_one(1, !sixty); // Both files must agree, or the choice would depend on how the console is started
    return false;
}
