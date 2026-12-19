#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "usb_mic.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MIC_NUM_BUFS     3
#define MIC_BUF_BYTES    0x1000
#define MIC_RING_SIZE    8192   // Power of 2: ~170 ms at 48 kHz mono (16 KB)
#define MIC_RING_MASK    (MIC_RING_SIZE - 1)
#define MIC_MAX_DEVICES  4

typedef struct {
    bool is_open;
    bool is_started;
    bool using_usb_mic;

    char device_name[0x100];
    char listed_devices[MIC_MAX_DEVICES][0x100];
    uint32_t listed_count;
    char filtered_devices[MIC_MAX_DEVICES][0x100];
    uint32_t filtered_count;

    uint32_t sample_rate;
    uint32_t channel_count;
    uint32_t pcm_format;
    uint64_t used_aruid;
    uint32_t last_rc;
    uint32_t append_rc;
    uint32_t start_rc;
    uint32_t gain_rc;
    float    device_gain_before;
    float    device_gain_after;
    uint32_t buffers_captured;
    uint32_t capture_errors;
    int16_t  sample_preview[4];

    // Resampling state (if USB dongle isn't 48000 Hz)
    uint64_t resample_phase_fp; // 16.16 fixed-point phase
    int16_t  prev_sample;

    // Live peak VU meter (0..32767)
    volatile int32_t peak_vu;

    // Lock-free SPSC ring buffer (48 kHz mono int16_t)
    int16_t ring[MIC_RING_SIZE];
    volatile uint32_t ring_wr;
    volatile uint32_t ring_rd;

    // Direct 24-bit/16-bit USB Audio Class 1.0 Isoch IN backend (takes priority when available)
    UsbMic usb;

#ifdef __SWITCH__
    Service srv_mgr;
    Service srv_in;
    Event   buf_event;
    AudioInBuffer bufs[MIC_NUM_BUFS];
    uint8_t *raw_pool;       // Active 0x1000-aligned capture pool
    bool     owns_heap_pool; // True if allocated via memalign(0x1000, ...) on Heap
#endif
} MicCapture;

// Opens audin:u and auto-negotiates the connected USB/headset microphone.
// aruid MUST be the foreground AppletResourceUserId (appletGetAppletResourceUserId() in NRO,
// or pmdmntGetApplicationProcessId() in sysmodule) so Horizon OS doesn't silence mic buffers!
// fallback_pool should be 0x1000-aligned (at least MIC_NUM_BUFS * MIC_BUF_BYTES).
bool mic_open(MicCapture *m, uint8_t *fallback_pool, uint64_t aruid);

// Starts streaming and queues all 3 capture buffers.
bool mic_start(MicCapture *m);

// Waits up to timeout_ns for released mic buffers, converts to 48 kHz mono, pushes into ring, re-queues.
// Returns number of mono samples pushed (>=0), or -1 on fatal error.
int mic_poll_once(MicCapture *m, uint64_t timeout_ns);

// Reads up to count mono 48 kHz samples from the ring buffer (non-blocking).
// Drops stale excess (>3072 samples) automatically to prevent clock-drift latency buildup.
// Returns actual samples read (0..count).
size_t mic_ring_read(MicCapture *m, int16_t *dst, size_t count);

// Returns current buffered mono samples in ring.
size_t mic_ring_available(const MicCapture *m);

// Trims ring buffer down to at most keep_samples newest samples (locks A/V sync on IDR start).
void mic_ring_trim(MicCapture *m, size_t keep_samples);

// Stops capture and closes audin:u sessions cleanly.
void mic_close(MicCapture *m);

// Real-time studio broadcast mixer:
//   80 Hz High-Pass Filter -> Hysteresis Noise Gate -> Soft Vocal Compressor
//   -> Game Auto-Ducking -> Cubic Soft Limiter
typedef struct {
    float gate_env;   // 0.0 (closed) .. 1.0 (open)
    float duck_env;   // 0.0 (no duck) .. 1.0 (full duck)
    float comp_gain;  // Smooth dynamic compressor gain (0.4 .. 1.4)
    float hpf_prev_x; // 80 Hz high-pass previous input sample
    float hpf_prev_y; // 80 Hz high-pass previous output sample
    int   hold_frames;
    bool  gate_open;
} StudioMixerState;

void studio_mixer_init(StudioMixerState *st);

// Processes up to 1024 stereo frames of game audio + optional mono mic frames.
// Writes mixed stereo into out_mix and processed mono voice into out_mic_mono (optional).
void studio_mixer_process(StudioMixerState *st,
                          const int16_t *game_stereo,
                          const int16_t *mic_mono, // NULL if mic inactive/unavailable
                          size_t num_frames,
                          int game_vol_pct,
                          int mic_gain_pct,
                          int noise_gate_pct,
                          int auto_duck_pct,
                          bool voice_pro_dsp,
                          int16_t *out_mix,
                          int16_t *out_mic_mono);

#ifdef __cplusplus
}
#endif
