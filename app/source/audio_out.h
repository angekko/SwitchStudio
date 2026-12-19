#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Clean, non-blocking 48 kHz 16-bit Stereo libnx audout streamer
// Used both for fullscreen MKV video playback and the 3-second voice test.
bool     audio_out_open(void);
void     audio_out_close(void);
bool     audio_out_is_open(void);

// Flushes queued buffers cleanly (for seek / pause / stop)
void     audio_out_flush(void);

// Reclaims any finished buffers (non-blocking). Call every frame!
void     audio_out_poll(void);

// Returns true if there is room for at least 1 more 1024-frame block
bool     audio_out_can_accept(void);

// Queues stereo 48 kHz int16_t frames (2 samples per frame)
bool     audio_out_push_stereo(const int16_t *pcm_stereo, size_t num_frames);

// Queues mono 48 kHz int16_t frames (duplicated to L+R stereo)
bool     audio_out_push_mono(const int16_t *pcm_mono, size_t num_frames);

// Estimated audio latency currently queued in audout (milliseconds)
int64_t  audio_out_queued_ms(void);

// Total frames actually consumed by hardware since open/flush
uint64_t audio_out_played_frames(void);

#ifdef __cplusplus
}
#endif
