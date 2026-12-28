// Writes the "record everything" files into a release folder, with the same code the app uses on the console.
// Usage: record_all_files <folder that stands for the microSD>
#include <stdio.h>
static const char *g_root;
static const char *map(const char *p) { static char b[4][300]; static int k; k = (k + 1) & 3; snprintf(b[k], sizeof b[k], "%s/%s", g_root, p + 6); return b[k]; }
#define RECALL_PATH(p) map(p)
#include "../common/record_all.c"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    g_root = argv[1];
    return record_all_write(true) && record_all_files() == RECALL_ALL ? 0 : 1;
}
