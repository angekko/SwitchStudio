#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

// What the console's recorder really delivered during one recording or live.
// Pure arithmetic (no libnx), so the same code is tested on a PC.
typedef struct {
    uint32_t frames, idr;       // pictures received / keyframes among them
    uint32_t lost;              // pictures the recorder threw away because we were not waiting (its own counter)
    uint32_t too_big;           // pictures larger than our buffer
    uint32_t skipped;           // pictures we chose not to store because the card was behind
    uint32_t grouped;           // deliveries holding more than one unit
    uint32_t d60, d30, holes;   // intervals: up to 24 ms, up to 42 ms, longer
    uint32_t max_gap_ms, max_frame, max_idr_gap;
    uint32_t busy_max_us;       // longest time away from the recorder between two pictures
    uint32_t busy_long;         // times that was longer than 12 ms
    uint64_t last_us, bytes;
    uint64_t active_us;         // time with video: pauses longer than 1 s and clock resets stay out
    uint32_t active_n;          // intervals inside active_us
    uint32_t sec_bytes, peak_bps8, since_idr; // current second / busiest second (bytes)
    uint64_t sec_start_us;
} CapStats;

static inline void cap_stats_reset(CapStats *s) { memset(s, 0, sizeof *s); }

static inline void cap_stats_frame(CapStats *s, uint64_t ts_us, uint32_t size, bool idr) {
    if (!s->frames) {
        s->sec_start_us = ts_us;
    } else if (ts_us > s->last_us) {
        uint64_t gap = ts_us - s->last_us;
        if (gap <= 1000000) { s->active_us += gap; s->active_n++; }
        if (gap <= 24000) s->d60++;
        else if (gap <= 42000) s->d30++;
        else s->holes++;
        uint32_t ms = (uint32_t)((gap + 500) / 1000);
        if (ms > s->max_gap_ms) s->max_gap_ms = ms;
    }
    if (ts_us < s->last_us || ts_us - s->sec_start_us >= 1000000) {
        if (s->sec_bytes > s->peak_bps8) s->peak_bps8 = s->sec_bytes;
        s->sec_bytes = 0;
        s->sec_start_us = ts_us;
    }
    s->sec_bytes += size;
    s->last_us = ts_us;
    s->frames++;
    s->bytes += size;
    if (size > s->max_frame) s->max_frame = size;
    if (idr) {
        if (s->idr && s->since_idr > s->max_idr_gap) s->max_idr_gap = s->since_idr;
        s->idr++;
        s->since_idr = 0;
    }
    s->since_idr++;
}

// Usual distance between two pictures. Joins the timeline after a pause without assuming 30 fps.
static inline uint32_t cap_stats_step_ms(const CapStats *s) { return s->d60 > s->d30 ? 17 : 33; }

// Frames per second x100 while there was video. Pauses show up in holes and max_gap_ms.
static inline uint32_t cap_stats_fps100(const CapStats *s) {
    return s->active_us ? (uint32_t)(((uint64_t)s->active_n * 100000000ULL + s->active_us / 2) / s->active_us) : 0;
}
