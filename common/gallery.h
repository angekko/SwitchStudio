#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// FFmpeg reads whatever comes before ':' as a network-style protocol, so "sdmc:/x.mkv" fails with
// "Protocol not found". An explicit "file:" makes it open the microSD path as a normal file.
static inline const char *media_url(char *out, size_t cap, const char *path) {
    snprintf(out, cap, "file:%s", path);
    return out;
}

// Keeps the newest names when a folder has more entries than the list can hold (names sort by date).
// Returns the slot to fill, or -1 if this name is older than everything already kept.
static inline int newest_slot(const char *first, size_t stride, int count, int max, const char *name) {
    if (count < max) return count;
    int oldest = 0;
    for (int i = 1; i < count; i++) {
        if (strcmp(first + (size_t)i * stride, first + (size_t)oldest * stride) < 0) oldest = i;
    }
    return strcmp(name, first + (size_t)oldest * stride) > 0 ? oldest : -1;
}

// Thumbnail cache: which loaded thumbnail to free so a visible card can load its own.
// Picks the one farthest from the visible cards [first, first + visible); -1 if only visible ones are loaded.
static inline int thumb_to_evict(const bool *loaded, int count, int first, int visible) {
    int best = -1, best_dist = 0;
    for (int i = 0; i < count; i++) {
        if (!loaded[i] || (i >= first && i < first + visible)) continue;
        int dist = (i < first) ? (first - i) : (i - (first + visible) + 1);
        if (dist > best_dist) { best = i; best_dist = dist; }
    }
    return best;
}

// Next card to get a thumbnail, or -1 when there is nothing to do: first the visible ones, then the rest while
// there is room. When the cache is full, *evict says which one to free (-1 = none).
static inline int thumb_next(const bool *loaded, const bool *tried, int count, int first, int visible, int max, int *evict) {
    int have = 0;
    *evict = -1;
    for (int i = 0; i < count; i++) have += loaded[i] ? 1 : 0;
    for (int i = first; i < first + visible && i < count; i++) {
        if (tried[i]) continue;
        if (have >= max) *evict = thumb_to_evict(loaded, count, first, visible);
        return (have < max || *evict >= 0) ? i : -1;
    }
    for (int step = visible; have < max && step < count; step++) {
        int i = (first + step) % count;
        if (!tried[i]) return i;
    }
    return -1;
}

// Finds the start of a SwitchStudio cluster (ID + unknown size + timestamp, see start_cluster in mkv_muxer.c)
// that opens with a video keyframe, the only kind a jump can start from.
// Returns its offset in buf and its time, or -1 if there is none that fits whole (CLUSTER_MARK_MAX bytes).
#define CLUSTER_MARK_MAX 40
static inline int find_cluster_mark(const uint8_t *buf, int len, int64_t *ts_ms) {
    static const uint8_t k_mark[13] = { 0x1F, 0x43, 0xB6, 0x75, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xE7 };
    for (int i = 0; i + 22 <= len; i++) {
        if (buf[i] != 0x1F || memcmp(buf + i, k_mark, sizeof(k_mark)) != 0) continue;
        int n = buf[i + 13] - 0x80; // One-byte EBML size of the timestamp
        if (n < 1 || n > 8) continue;
        int64_t t = 0;
        for (int k = 0; k < n; k++) t = (t << 8) | buf[i + 14 + k];
        // First block: ID 0xA3, size, track 1, 2 bytes of relative time, flags (0x80 = keyframe)
        int b = i + 14 + n;
        if (b + 2 > len || buf[b] != 0xA3) continue;
        int size_len = 1;
        while (size_len < 8 && !(buf[b + 1] & (0x80 >> (size_len - 1)))) size_len++;
        b += 1 + size_len;
        if (b + 4 > len || buf[b] != 0x81 || !(buf[b + 3] & 0x80)) continue;
        *ts_ms = t;
        return i;
    }
    return -1;
}
