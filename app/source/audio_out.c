#include "audio_out.h"

#include <stdalign.h>
#include <string.h>
#include <switch.h>

#define AO_NUM_BUFS    8
#define AO_BUF_FRAMES  1024
#define AO_BUF_BYTES   (AO_BUF_FRAMES * 2 * sizeof(int16_t)) // 4096 bytes = exact 0x1000 page!

static alignas(0x1000) uint8_t g_ao_mem[AO_NUM_BUFS][AO_BUF_BYTES];
static AudioOutBuffer          g_ao_hdr[AO_NUM_BUFS];
static bool                    g_ao_in_flight[AO_NUM_BUFS];

// Accumulator so arbitrary PCM chunk sizes always pack cleanly into 1024-frame buffers
static int16_t  g_ao_stage[AO_BUF_FRAMES * 2];
static size_t   g_ao_stage_frames = 0;

static bool     g_ao_open = false;
static int      g_ao_queued_count = 0;
static uint64_t g_ao_played_frames = 0;

static int find_free_slot(void) {
    for (int i = 0; i < AO_NUM_BUFS; i++) {
        if (!g_ao_in_flight[i]) return i;
    }
    return -1;
}

static bool submit_slot(int slot, const int16_t *stereo, size_t frames) {
    if (slot < 0 || slot >= AO_NUM_BUFS || frames == 0) return false;
    if (frames > AO_BUF_FRAMES) frames = AO_BUF_FRAMES;

    size_t bytes = frames * 2 * sizeof(int16_t);
    memcpy(g_ao_mem[slot], stereo, bytes);

    memset(&g_ao_hdr[slot], 0, sizeof(g_ao_hdr[slot]));
    g_ao_hdr[slot].next        = NULL;
    g_ao_hdr[slot].buffer      = g_ao_mem[slot];
    g_ao_hdr[slot].buffer_size = AO_BUF_BYTES;
    g_ao_hdr[slot].data_size   = bytes;
    g_ao_hdr[slot].data_offset = 0;

    if (R_FAILED(audoutAppendAudioOutBuffer(&g_ao_hdr[slot]))) {
        return false;
    }
    g_ao_in_flight[slot] = true;
    g_ao_queued_count++;
    return true;
}

bool audio_out_open(void) {
    if (g_ao_open) return true;

    memset(g_ao_in_flight, 0, sizeof(g_ao_in_flight));
    g_ao_stage_frames  = 0;
    g_ao_queued_count  = 0;
    g_ao_played_frames = 0;

    if (R_FAILED(audoutInitialize())) return false;
    if (R_FAILED(audoutStartAudioOut())) {
        audoutExit();
        return false;
    }
    g_ao_open = true;
    return true;
}

void audio_out_close(void) {
    if (!g_ao_open) return;
    audoutStopAudioOut();
    audoutExit();
    memset(g_ao_in_flight, 0, sizeof(g_ao_in_flight));
    g_ao_stage_frames  = 0;
    g_ao_queued_count  = 0;
    g_ao_played_frames = 0;
    g_ao_open = false;
}

bool audio_out_is_open(void) {
    return g_ao_open;
}

void audio_out_flush(void) {
    if (!g_ao_open) return;
    audoutStopAudioOut();
    bool flushed = false;
    audoutFlushAudioOutBuffers(&flushed);
    for (int i = 0; i < AO_NUM_BUFS + 2; i++) {
        AudioOutBuffer *rel = NULL;
        u32 count = 0;
        if (R_FAILED(audoutGetReleasedAudioOutBuffer(&rel, &count)) || count == 0) break;
    }
    memset(g_ao_in_flight, 0, sizeof(g_ao_in_flight));
    g_ao_stage_frames  = 0;
    g_ao_queued_count  = 0;
    g_ao_played_frames = 0;
    audoutStartAudioOut();
}

void audio_out_poll(void) {
    if (!g_ao_open) return;
    while (true) {
        AudioOutBuffer *rel = NULL;
        u32 count = 0;
        Result rc = audoutGetReleasedAudioOutBuffer(&rel, &count);
        if (R_FAILED(rc) || count == 0 || !rel) break;

        for (int i = 0; i < AO_NUM_BUFS; i++) {
            if (&g_ao_hdr[i] == rel) {
                if (g_ao_in_flight[i]) {
                    g_ao_in_flight[i] = false;
                    if (g_ao_queued_count > 0) g_ao_queued_count--;
                    g_ao_played_frames += rel->data_size / (2 * sizeof(int16_t));
                }
                break;
            }
        }
    }
}

bool audio_out_can_accept(void) {
    if (!g_ao_open) return false;
    audio_out_poll();
    return find_free_slot() >= 0;
}

bool audio_out_push_stereo(const int16_t *pcm_stereo, size_t num_frames) {
    if (!g_ao_open || !pcm_stereo || num_frames == 0) return false;
    audio_out_poll();

    size_t offset = 0;
    while (offset < num_frames) {
        size_t space = AO_BUF_FRAMES - g_ao_stage_frames;
        size_t take  = num_frames - offset;
        if (take > space) take = space;

        memcpy(&g_ao_stage[g_ao_stage_frames * 2], &pcm_stereo[offset * 2],
               take * 2 * sizeof(int16_t));
        g_ao_stage_frames += take;
        offset += take;

        if (g_ao_stage_frames == AO_BUF_FRAMES) {
            int slot = find_free_slot();
            if (slot < 0) {
                audio_out_poll();
                slot = find_free_slot();
                if (slot < 0) return false;
            }
            if (!submit_slot(slot, g_ao_stage, AO_BUF_FRAMES)) return false;
            g_ao_stage_frames = 0;
        }
    }
    return true;
}

bool audio_out_push_mono(const int16_t *pcm_mono, size_t num_frames) {
    if (!g_ao_open || !pcm_mono || num_frames == 0) return false;
    int16_t tmp[512 * 2];
    size_t off = 0;
    while (off < num_frames) {
        size_t chunk = num_frames - off;
        if (chunk > 512) chunk = 512;
        for (size_t i = 0; i < chunk; i++) {
            int16_t s = pcm_mono[off + i];
            tmp[i * 2 + 0] = s;
            tmp[i * 2 + 1] = s;
        }
        if (!audio_out_push_stereo(tmp, chunk)) return false;
        off += chunk;
    }
    return true;
}

int64_t audio_out_queued_ms(void) {
    audio_out_poll();
    int64_t frames = (int64_t)g_ao_queued_count * AO_BUF_FRAMES + (int64_t)g_ao_stage_frames;
    return (frames * 1000LL) / 48000LL;
}

uint64_t audio_out_played_frames(void) {
    audio_out_poll();
    return g_ao_played_frames;
}
