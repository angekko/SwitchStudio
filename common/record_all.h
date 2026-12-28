#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// "Record everything": the console's own recorder films only the layer where games draw, and only while a game is
// on screen. A few instructions decide both things. Atmosphere changes them in memory when the console starts, from
// small files on the card (exefs_patches); nothing of the system is modified on disk, and without the files (or on
// a system version we do not know) everything is as Nintendo made it.
#define RECALL_DIR "sdmc:/atmosphere/exefs_patches/SwitchStudio"

typedef struct { uint32_t at, was, now; } RecallFix; // one instruction: where, the original, ours
typedef struct {
    const char      *program; // "grc" = recorder, "am" = decides when it runs
    const char      *build;   // the exact program these places belong to; any other is left alone
    const RecallFix *fix;
    unsigned         n;
} RecallPart;

extern const RecallPart k_recall[];
extern const unsigned   k_recall_n;

#define RECALL_FILE_MAX 128u
size_t record_all_file(const RecallPart *p, uint8_t out[RECALL_FILE_MAX]);     // The file Atmosphere reads (IPS)
void   record_all_path(const RecallPart *p, char *out, size_t cap);
bool   record_all_known(const char *program, const uint8_t build_id[32]);      // Do we know this exact program?
typedef enum { RECALL_NONE, RECALL_SOME, RECALL_ALL } RecallFiles;
RecallFiles record_all_files(void);                                            // What is on the card: ALL = every file, complete
bool   record_all_write(bool on);                                              // All of them or none. False = could not; try again
