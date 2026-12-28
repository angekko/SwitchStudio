#include <assert.h>
#include <stdio.h>
#include "gallery.h"
#include "stop_reason.h"

int main(void) {
    // Every reason sys-studio can write must become a sentence in both languages.
    static const char *codes[] = {
        "no_video_from_game", "no_keyframe_from_game", "file_create_fail_0x202_errno2", "sd_write_error",
        "mkv_write_error", "sd_too_slow", "sd_full_under_200mb", "auto_stop_sd_low", "auto_stop_idle_or_sleep",
        "live_still_closing", "grcd_open_fail_0x6D4", "thread_start_partial_v1_a1_m0_d1",
        "SAFE_MODE_BOOTLOOP_PREVENTED", "user_combo", "user_capture_2x", "started_by_combo", "boot",
    };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        assert(stop_reason_text(codes[i], true) != codes[i]);
        assert(stop_reason_text(codes[i], false) != codes[i]);
    }
    assert(strcmp(stop_reason_text("something_new", true), "something_new") == 0);

    // 100 recordings read in a scrambled order: the 64 newest must be the ones kept.
    char kept[64][32];
    int n = 0;
    for (int k = 0; k < 100; k++) {
        char name[32];
        snprintf(name, sizeof name, "rec_20261228_%06d.mkv", (k * 37) % 100);
        int s = newest_slot(kept[0], sizeof kept[0], n, 64, name);
        if (s < 0) continue;
        strcpy(kept[s], name);
        if (s == n) n++;
    }
    assert(n == 64);
    for (int i = 0; i < n; i++) assert(strcmp(kept[i], "rec_20261228_000036.mkv") >= 0);

    // The microSD path must reach FFmpeg as a file, never as a protocol called "sdmc".
    char url[64];
    assert(strcmp(media_url(url, sizeof url, "sdmc:/videos/a.mkv"), "file:sdmc:/videos/a.mkv") == 0);

    // Gallery: wherever the user stops, the visible cards get their thumbnail and then the work ends.
    // Card 7 is a broken video: it never gets one and must not be tried forever.
    for (int count = 1; count <= 64; count++) {
        bool has[64] = { false }, tried[64] = { false };
        for (int first = 0; first < count; first += 3) {
            int work = 0, old = -1, i;
            while ((i = thumb_next(has, tried, count, first, 6, 24, &old)) >= 0) {
                if (old >= 0) has[old] = tried[old] = false;
                tried[i] = true;
                has[i] = (i != 7);
                assert(++work <= 25); // 24 thumbnails and the broken one
            }
            int loaded = 0;
            for (int k = 0; k < count; k++) loaded += has[k];
            assert(loaded <= 24);
            for (int k = first; k < first + 6 && k < count; k++) assert(tried[k] && has[k] == (k != 7));
        }
    }

    // Cluster marks: found at any offset, look-alikes and cut ones are ignored.
    uint8_t raw[64] = { 0x1F, 0x43, 0xB6, 0x75, 0x00 };
    const uint8_t mark[] = { 0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xE7, 0x83, 0x0D, 0xBB, 0xA0,
                             0xA3, 0x22, 0xC4, 0xF2, 0x81, 0x00, 0x00, 0x80 };
    int64_t when = -1;
    memcpy(raw + 11, mark, sizeof mark);
    assert(find_cluster_mark(raw, sizeof raw, &when) == 11 && when == 900000);
    assert(find_cluster_mark(raw, 11 + 24, &when) == -1);
    assert(find_cluster_mark(raw + 12, 40, &when) == -1);
    raw[11 + 24] = 0x00; // Starts without a keyframe: useless for a jump
    assert(find_cluster_mark(raw, sizeof raw, &when) == -1);
    raw[11 + 24] = 0x80;
    raw[11 + 21] = 0x82; // Starts with sound
    assert(find_cluster_mark(raw, sizeof raw, &when) == -1);
    printf("All SwitchStudio stop_reason and gallery tests passed!\n");
    return 0;
}
