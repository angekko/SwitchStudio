#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Default Switch 720p H.264 (level 3.2, valid up to 60 fps) SPS/PPS payloads (without 4-byte Annex-B start code)
extern const uint8_t MKV_SWITCH_SPS[16];
extern const uint8_t MKV_SWITCH_PPS[4];

#define MKV_WRITE_BUF_SIZE (32 * 1024) // 32 KB muxer staging buffer (pushes to 384 KB async ring in <15 us!)

typedef bool (*MkvWriteFn)(void *ctx, const void *data, size_t len);
typedef void (*MkvFlushSyncFn)(void *ctx);

typedef struct {
    FILE *fp;
    uint8_t *io_buf;        // Caller-provided buffer (MKV_WRITE_BUF_SIZE) to avoid malloc
    size_t io_buf_size;
    size_t io_used;

    // Optional non-blocking async writer callbacks (NULL = direct synchronous fwrite)
    MkvWriteFn     write_fn;
    MkvFlushSyncFn flush_sync_fn;
    void          *write_ctx;

    bool is_open;
    bool dual_audio;        // Track 2 = Game+Mic stereo, Track 3 = Mic-only mono
    bool cluster_open;
    uint64_t cluster_ts_ms;
    uint64_t last_video_ts_ms;
    uint64_t last_audio_ts_ms;
    uint32_t frame_ms;      // Usual distance between pictures (33 at 30 fps, 17 at 60 fps); 0 = 33

    uint64_t bytes_written;
    uint32_t video_frames;
    uint32_t audio_packets;
    uint32_t clusters_written;
    uint32_t write_errors;
    long duration_file_offset; // Offset of float64 Duration value inside Info (for clean close)
} MkvMuxer;

// Opens an MKV file and writes EBML + Segment (unknown size) + Info + Tracks.
// If sps/pps are NULL, uses MKV_SWITCH_SPS / MKV_SWITCH_PPS.
// io_buf must be valid until mkv_close() (e.g., static 128 KB buffer).
bool mkv_open(MkvMuxer *m,
              const char *path,
              uint8_t *io_buf,
              size_t io_buf_size,
              bool dual_audio,
              const uint8_t *sps, size_t sps_len,
              const uint8_t *pps, size_t pps_len,
              uint32_t width, uint32_t height);

// Attaches an optional non-blocking writer (e.g. async RAM ring + disk thread) right after mkv_open().
void mkv_set_async_writer(MkvMuxer *m, MkvWriteFn write_fn, MkvFlushSyncFn flush_sync_fn, void *ctx);

// Writes a single H.264 NAL unit (with or without leading 00 00 00 01 Annex-B start code).
// Automatically converts to 4-byte big-endian AVCC length prefix without mutating caller buffer.
bool mkv_write_video_nal(MkvMuxer *m,
                         const uint8_t *nal_data,
                         size_t nal_size,
                         uint64_t pts_ms,
                         bool is_keyframe);

// Writes Track 2 (48 kHz stereo 16-bit LE PCM: mixed Game + Mic).
bool mkv_write_audio_mix(MkvMuxer *m,
                         const int16_t *pcm_stereo,
                         size_t byte_size,
                         uint64_t pts_ms);

// Writes Track 3 (48 kHz mono 16-bit LE PCM: isolated Mic voice). No-op if !dual_audio.
bool mkv_write_audio_mic(MkvMuxer *m,
                         const int16_t *pcm_mono,
                         size_t byte_size,
                         uint64_t pts_ms);

// Flushes buffered data to disk (called automatically on each new Cluster).
bool mkv_flush(MkvMuxer *m);

// Flushes and closes the MKV file cleanly.
void mkv_close(MkvMuxer *m);

#ifdef __cplusplus
}
#endif
