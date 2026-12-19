#include "mic_capture.h"

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__

#define AUDIN_DEV_NAME_LEN 0x100

static Result _mic_list_devices(Service *mgr, u32 cmd_id, char out_names[][AUDIN_DEV_NAME_LEN], s32 max_count, u32 *out_count) {
    bool new_cmd = hosversionAtLeast(3, 0, 0);
    *out_count = 0;
    return serviceDispatchOut(mgr, new_cmd ? cmd_id : 0, *out_count,
        .buffer_attrs = { (new_cmd ? SfBufferAttr_HipcAutoSelect : SfBufferAttr_HipcMapAlias) | SfBufferAttr_Out },
        .buffers = { { out_names, (size_t)max_count * AUDIN_DEV_NAME_LEN } },
    );
}

static Result _mic_try_open(Service *mgr,
                            const char *name_in,
                            u32 req_rate,
                            u32 req_ch,
                            u64 aruid,
                            char name_out[AUDIN_DEV_NAME_LEN],
                            u32 *out_rate,
                            u32 *out_ch,
                            u32 *out_fmt,
                            Service *out_iaudin) {
    bool new_cmd = hosversionAtLeast(3, 0, 0);

    char in_buf[AUDIN_DEV_NAME_LEN];
    memset(in_buf, 0, sizeof(in_buf));
    if (name_in && name_in[0]) {
        strncpy(in_buf, name_in, AUDIN_DEV_NAME_LEN - 1);
    }
    memset(name_out, 0, AUDIN_DEV_NAME_LEN);

    const struct {
        u32 sample_rate;
        u32 channel_count;
        u64 applet_resource_user_id;
    } in = { req_rate, req_ch, aruid };

    struct {
        u32 sample_rate;
        u32 channel_count;
        u32 pcm_format;
        u32 state;
    } out;
    memset(&out, 0, sizeof(out));

    u32 attr = new_cmd ? SfBufferAttr_HipcAutoSelect : SfBufferAttr_HipcMapAlias;
    Result rc = serviceDispatchInOut(mgr, new_cmd ? 3 : 1, in, out,
        .buffer_attrs = {
            attr | SfBufferAttr_In,
            attr | SfBufferAttr_Out,
        },
        .buffers = {
            { in_buf, AUDIN_DEV_NAME_LEN },
            { name_out, AUDIN_DEV_NAME_LEN },
        },
        .in_send_pid = true,
        .in_num_handles = 1,
        .in_handles = { CUR_PROCESS_HANDLE },
        .out_num_objects = 1,
        .out_objects = out_iaudin,
    );
    if (R_SUCCEEDED(rc)) {
        if (out_rate) *out_rate = out.sample_rate;
        if (out_ch)   *out_ch   = out.channel_count;
        if (out_fmt)  *out_fmt  = out.pcm_format;
    }
    return rc;
}

static Result _mic_register_event(Service *iaudin, Event *out_evt) {
    Handle h = INVALID_HANDLE;
    Result rc = serviceDispatch(iaudin, 4,
        .out_handle_attrs = { SfOutHandleAttr_HipcCopy },
        .out_handles = &h,
    );
    if (R_SUCCEEDED(rc)) {
        eventLoadRemote(out_evt, h, true);
    }
    return rc;
}

static Result _mic_get_gain(Service *iaudin, float *out_gain) {
    if (hosversionBefore(4, 0, 0)) return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    float tmp = -1.0f;
    Result rc = serviceDispatchOut(iaudin, 13, tmp);
    if (R_SUCCEEDED(rc) && out_gain) *out_gain = tmp;
    return rc;
}

static Result _mic_set_gain(Service *iaudin, float gain) {
    if (hosversionBefore(4, 0, 0)) return MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    return serviceDispatchIn(iaudin, 12, gain);
}

static Result _mic_append_buf(Service *iaudin, AudioInBuffer *buf) {
    bool new_cmd = hosversionAtLeast(3, 0, 0);
    // CRITICAL: Flush/clean data cache so ADSP DMA sees clean RAM and CPU doesn't hold stale zeros!
    if (buf && buf->buffer && buf->buffer_size > 0) {
        armDCacheFlush(buf->buffer, buf->buffer_size);
    }
    u64 tag = (u64)buf;
    return serviceDispatchIn(iaudin, new_cmd ? 8 : 3, tag,
        .buffer_attrs = { (new_cmd ? SfBufferAttr_HipcAutoSelect : SfBufferAttr_HipcMapAlias) | SfBufferAttr_In },
        .buffers = { { buf, sizeof(*buf) } },
    );
}

static Result _mic_get_released(Service *iaudin, AudioInBuffer **out_ptrs, size_t max_ptrs, u32 *out_count) {
    bool new_cmd = hosversionAtLeast(3, 0, 0);
    *out_count = 0;
    return serviceDispatchOut(iaudin, new_cmd ? 9 : 5, *out_count,
        .buffer_attrs = { (new_cmd ? SfBufferAttr_HipcAutoSelect : SfBufferAttr_HipcMapAlias) | SfBufferAttr_Out },
        .buffers = { { out_ptrs, max_ptrs * sizeof(AudioInBuffer *) } },
    );
}

bool mic_open(MicCapture *m, uint8_t *fallback_pool, uint64_t aruid) {
    if (!m) return false;
    memset(m, 0, sizeof(*m));
    m->device_gain_before = -1.0f;
    m->device_gain_after  = -1.0f;
    m->used_aruid         = aruid;

    // -----------------------------------------------------------------------
    // PATH 1 (Priority): Direct USB Audio Class 1.0 Isochronous IN driver
    // Handles 24-bit USB headsets (e.g. Razer BlackShark V3 X 1532:057D if#3)
    // reserved by sys-studio's usb:hs MITM.
    // -----------------------------------------------------------------------
    if (usb_mic_open(&m->usb)) {
        m->using_usb_mic = true;
        m->sample_rate   = m->usb.sample_rate;
        m->channel_count = m->usb.channels;
        m->pcm_format    = m->usb.bit_resolution;
        snprintf(m->device_name, sizeof(m->device_name), "USB %04X:%04X %ubit",
                 (unsigned)m->usb.vid, (unsigned)m->usb.pid, (unsigned)m->usb.bit_resolution);
        m->is_open = true;
        return true;
    }

    // -----------------------------------------------------------------------
    // PATH 2 (Automatic Fallback): Native Horizon OS audin:u
    // Handles all 16-bit USB headsets & 3.5mm headsets natively!
    // -----------------------------------------------------------------------
    // CRITICAL: Allocate AudioIn DMA pool on the HEAP (MemType_Heap, 0x1000-aligned)!
    // Horizon OS audio sysmodule / ADSP requires Heap memory (like libnx's memalign(0x1000, ...)).
    uint8_t *heap_pool = (uint8_t *)memalign(0x1000, MIC_NUM_BUFS * MIC_BUF_BYTES);
    if (heap_pool) {
        m->raw_pool = heap_pool;
        m->owns_heap_pool = true;
    } else if (fallback_pool) {
        m->raw_pool = fallback_pool;
        m->owns_heap_pool = false;
    } else {
        return false;
    }

    Result rc = smGetService(&m->srv_mgr, "audin:u");
    m->last_rc = rc;
    if (R_FAILED(rc)) {
        if (m->owns_heap_pool) { free(m->raw_pool); m->raw_pool = NULL; m->owns_heap_pool = false; }
        return false;
    }

    // List all available audio inputs (both ListAudioInsAuto cmd 2 and Filtered cmd 4)
    _mic_list_devices(&m->srv_mgr, 2, m->listed_devices, MIC_MAX_DEVICES, &m->listed_count);
    if (m->listed_count > MIC_MAX_DEVICES) m->listed_count = MIC_MAX_DEVICES;

    if (hosversionAtLeast(3, 0, 0)) {
        _mic_list_devices(&m->srv_mgr, 4, m->filtered_devices, MIC_MAX_DEVICES, &m->filtered_count);
        if (m->filtered_count > MIC_MAX_DEVICES) m->filtered_count = MIC_MAX_DEVICES;
    }

    // Parameter combos: (0,0)=auto, (48000, 0x00020000)=libnx default stereo, (48000, 0x00010000)=mono, etc.
    const u32 rate_tries[5] = { 0, 48000, 48000, 48000, 48000 };
    const u32 ch_tries[5]   = { 0, 0x00020000, 0x00010000, 2, 1 };

    // Try with foreground ARUID first; fallback to aruid=0 if OS rejects custom ARUID
    const u64 aruid_tries[2] = { aruid, 0 };
    int aruid_cnt = (aruid != 0) ? 2 : 1;

    bool opened = false;
    for (int ai = 0; ai < aruid_cnt && !opened; ai++) {
        u64 cur_aruid = aruid_tries[ai];

        // Pass 1: Prefer explicit non-"DeviceIn" USB/Headset device from filtered/listed list if present!
        for (u32 d = 0; d < m->filtered_count && !opened; d++) {
            if (!m->filtered_devices[d][0] || strcmp(m->filtered_devices[d], "DeviceIn") == 0) continue;
            for (int t = 0; t < 5 && !opened; t++) {
                rc = _mic_try_open(&m->srv_mgr, m->filtered_devices[d], rate_tries[t], ch_tries[t], cur_aruid,
                                   m->device_name, &m->sample_rate, &m->channel_count,
                                   &m->pcm_format, &m->srv_in);
                m->last_rc = rc;
                if (R_SUCCEEDED(rc)) { m->used_aruid = cur_aruid; opened = true; }
            }
        }
        for (u32 d = 0; d < m->listed_count && !opened; d++) {
            if (!m->listed_devices[d][0] || strcmp(m->listed_devices[d], "DeviceIn") == 0) continue;
            for (int t = 0; t < 5 && !opened; t++) {
                rc = _mic_try_open(&m->srv_mgr, m->listed_devices[d], rate_tries[t], ch_tries[t], cur_aruid,
                                   m->device_name, &m->sample_rate, &m->channel_count,
                                   &m->pcm_format, &m->srv_in);
                m->last_rc = rc;
                if (R_SUCCEEDED(rc)) { m->used_aruid = cur_aruid; opened = true; }
            }
        }

        // Pass 2: Empty name (active default auto-routed device, e.g. "DeviceIn" / USB Headset)
        for (int t = 0; t < 5 && !opened; t++) {
            rc = _mic_try_open(&m->srv_mgr, "", rate_tries[t], ch_tries[t], cur_aruid,
                               m->device_name, &m->sample_rate, &m->channel_count,
                               &m->pcm_format, &m->srv_in);
            m->last_rc = rc;
            if (R_SUCCEEDED(rc)) { m->used_aruid = cur_aruid; opened = true; }
        }

        // Pass 3: Explicitly try any remaining listed names
        for (u32 d = 0; d < m->listed_count && !opened; d++) {
            if (!m->listed_devices[d][0]) continue;
            for (int t = 0; t < 5 && !opened; t++) {
                rc = _mic_try_open(&m->srv_mgr, m->listed_devices[d], rate_tries[t], ch_tries[t], cur_aruid,
                                   m->device_name, &m->sample_rate, &m->channel_count,
                                   &m->pcm_format, &m->srv_in);
                m->last_rc = rc;
                if (R_SUCCEEDED(rc)) { m->used_aruid = cur_aruid; opened = true; }
            }
        }
    }

    if (!opened) {
        serviceClose(&m->srv_mgr);
        if (m->owns_heap_pool) { free(m->raw_pool); m->raw_pool = NULL; m->owns_heap_pool = false; }
        return false;
    }

    // Normalize channel count and sanity defaults
    if (m->channel_count > 0xFFFF) m->channel_count >>= 16;
    if (m->sample_rate == 0) m->sample_rate = 48000;
    if (m->channel_count == 0) m->channel_count = 1;
    if (m->channel_count > 2) m->channel_count = 2;

    // Query and ensure DeviceGain is unmuted (1.0f) on HOS 4.0+!
    _mic_get_gain(&m->srv_in, &m->device_gain_before);
    m->gain_rc = _mic_set_gain(&m->srv_in, 1.0f);
    _mic_get_gain(&m->srv_in, &m->device_gain_after);

    rc = _mic_register_event(&m->srv_in, &m->buf_event);
    m->last_rc = rc;
    if (R_FAILED(rc)) {
        serviceClose(&m->srv_in);
        serviceClose(&m->srv_mgr);
        if (m->owns_heap_pool) { free(m->raw_pool); m->raw_pool = NULL; m->owns_heap_pool = false; }
        return false;
    }

    // Prepare 3 x 0x1000-aligned capture buffers (~21.33 ms each at 48 kHz)
    u64 active_data_size = (m->channel_count == 1) ? 0x800 : 0x1000;
    for (int i = 0; i < MIC_NUM_BUFS; i++) {
        uint8_t *ptr = m->raw_pool + (size_t)i * MIC_BUF_BYTES;
        memset(ptr, 0, MIC_BUF_BYTES);
        armDCacheFlush(ptr, MIC_BUF_BYTES);
        m->bufs[i].next        = NULL;
        m->bufs[i].buffer      = ptr;
        m->bufs[i].buffer_size = MIC_BUF_BYTES;
        m->bufs[i].data_size   = active_data_size;
        m->bufs[i].data_offset = 0;
    }

    m->is_open = true;
    return true;
}

bool mic_start(MicCapture *m) {
    if (!m || !m->is_open) return false;
    if (m->is_started) return true;

    m->ring_wr = 0;
    m->ring_rd = 0;
    m->resample_phase_fp = 0;
    m->prev_sample = 0;
    m->peak_vu = 0;
    m->append_rc = 0;
    m->start_rc  = 0;

    if (m->using_usb_mic) {
        if (!usb_mic_start(&m->usb)) {
            m->last_rc = m->usb.last_rc;
            return false;
        }
        m->is_started = true;
        return true;
    }

    // Queue all 3 buffers BEFORE starting (triple-buffering -> zero drops!)
    for (int i = 0; i < MIC_NUM_BUFS; i++) {
        Result rc = _mic_append_buf(&m->srv_in, &m->bufs[i]);
        m->append_rc = rc;
        m->last_rc = rc;
        if (R_FAILED(rc)) return false;
    }

    Result rc = serviceDispatch(&m->srv_in, 1); // StartAudioIn
    m->start_rc = rc;
    m->last_rc = rc;
    if (R_FAILED(rc)) return false;

    m->is_started = true;
    return true;
}

static inline void mic_ring_push_sample(MicCapture *m, int16_t s) {
    uint32_t wr = m->ring_wr;
    m->ring[wr & MIC_RING_MASK] = s;
    __atomic_store_n(&m->ring_wr, wr + 1, __ATOMIC_RELEASE);
}

static int ingest_pcm_buffer(MicCapture *m, const int16_t *pcm, size_t byte_len) {
    uint32_t ch = (m->channel_count >= 2) ? 2 : 1;
    size_t frames = byte_len / (sizeof(int16_t) * ch);
    if (frames == 0) return 0;

    // Save preview of first 4 raw samples for diagnostics
    for (int k = 0; k < 4 && (size_t)k < frames * ch; k++) {
        m->sample_preview[k] = pcm[k];
    }

    // Detect silent-channel stereo USB mics (common on wireless headsets that put mono voice on L only)
    int32_t max_l = 0, max_r = 0;
    if (ch == 2) {
        for (size_t i = 0; i < frames; i++) {
            int32_t al = abs((int)pcm[i * 2 + 0]);
            int32_t ar = abs((int)pcm[i * 2 + 1]);
            if (al > max_l) max_l = al;
            if (ar > max_r) max_r = ar;
        }
    }
    bool r_silent = (ch == 2 && max_l > 64 && max_r < 32);
    bool l_silent = (ch == 2 && max_r > 64 && max_l < 32);

    int pushed = 0;
    int32_t peak = 0;

    if (m->sample_rate == 48000) {
        for (size_t i = 0; i < frames; i++) {
            int16_t s;
            if (ch == 1) {
                s = pcm[i];
            } else if (r_silent) {
                s = pcm[i * 2 + 0];
            } else if (l_silent) {
                s = pcm[i * 2 + 1];
            } else {
                s = (int16_t)(((int32_t)pcm[i * 2 + 0] + (int32_t)pcm[i * 2 + 1]) >> 1);
            }
            int32_t a = abs((int)s);
            if (a > peak) peak = a;
            mic_ring_push_sample(m, s);
            pushed++;
        }
    } else {
        uint64_t step_fp = ((uint64_t)m->sample_rate << 16) / 48000ULL;
        if (step_fp == 0) step_fp = 1;

        for (size_t i = 0; i < frames; i++) {
            int16_t cur;
            if (ch == 1) cur = pcm[i];
            else if (r_silent) cur = pcm[i * 2 + 0];
            else if (l_silent) cur = pcm[i * 2 + 1];
            else cur = (int16_t)(((int32_t)pcm[i * 2 + 0] + (int32_t)pcm[i * 2 + 1]) >> 1);

            while (m->resample_phase_fp < (1ULL << 16)) {
                int32_t frac = (int32_t)m->resample_phase_fp;
                int32_t interp = (((int32_t)m->prev_sample * (65536 - frac)) + ((int32_t)cur * frac)) >> 16;
                int16_t out_s = (int16_t)interp;
                int32_t a = abs((int)out_s);
                if (a > peak) peak = a;
                mic_ring_push_sample(m, out_s);
                pushed++;
                m->resample_phase_fp += step_fp;
            }
            m->resample_phase_fp -= (1ULL << 16);
            m->prev_sample = cur;
        }
    }

    int32_t prev_vu = m->peak_vu;
    int32_t next_vu;
    if (peak > prev_vu) {
        next_vu = peak;
    } else if (frames < 128) {
        next_vu = (prev_vu * 15 + peak) / 16; // Smooth decay for 1 ms USB Isoch packets
    } else {
        next_vu = (prev_vu * 3 + peak) / 4;   // Smooth decay for ~21 ms audin:u buffers
    }
    m->peak_vu = next_vu;

    return pushed;
}

static void _usb_mic_pcm_cb(void *ctx, const int16_t *pcm, size_t frames, uint32_t channels) {
    MicCapture *m = (MicCapture *)ctx;
    if (!m || !pcm || frames == 0) return;
    ingest_pcm_buffer(m, pcm, frames * channels * sizeof(int16_t));
}

int mic_poll_once(MicCapture *m, uint64_t timeout_ns) {
    if (!m || !m->is_started) return 0;

    if (m->using_usb_mic) {
        int res = usb_mic_poll_once(&m->usb, timeout_ns, _usb_mic_pcm_cb, m);
        m->buffers_captured = m->usb.batches_ok;
        m->capture_errors   = m->usb.urbs_err + m->usb.submit_err;
        if (res < 0) {
            m->last_rc = m->usb.last_rc;
            return -1;
        }
        return res;
    }

    Result rc = eventWait(&m->buf_event, timeout_ns);
    if (R_FAILED(rc)) {
        return 0;
    }

    AudioInBuffer *released[MIC_NUM_BUFS];
    memset(released, 0, sizeof(released));
    u32 count = 0;

    rc = _mic_get_released(&m->srv_in, released, MIC_NUM_BUFS, &count);
    m->last_rc = rc;
    if (R_FAILED(rc)) {
        m->capture_errors++;
        return -1;
    }
    if (count > MIC_NUM_BUFS) count = MIC_NUM_BUFS;

    int total_pushed = 0;
    for (u32 i = 0; i < count; i++) {
        AudioInBuffer *b = released[i];
        if (!b || !b->buffer) continue;

        // CRITICAL: Invalidate/flush CPU D-Cache BEFORE reading DMA-written samples from ADSP!
        armDCacheFlush(b->buffer, b->buffer_size);

        total_pushed += ingest_pcm_buffer(m, (const int16_t *)b->buffer, (size_t)b->data_size);
        m->buffers_captured++;

        Result arc = _mic_append_buf(&m->srv_in, b);
        if (R_FAILED(arc)) {
            m->append_rc = arc;
            m->last_rc = arc;
            m->capture_errors++;
        }
    }
    return total_pushed;
}

void mic_close(MicCapture *m) {
    if (!m) return;
    if (m->using_usb_mic) {
        usb_mic_close(&m->usb);
        m->using_usb_mic = false;
        m->is_started    = false;
        m->is_open       = false;
        m->peak_vu       = 0;
        return;
    }
    if (m->is_started) {
        serviceDispatch(&m->srv_in, 2); // StopAudioIn
        m->is_started = false;
    }
    if (m->is_open) {
        eventClose(&m->buf_event);
        serviceClose(&m->srv_in);
        serviceClose(&m->srv_mgr);
        m->is_open = false;
    }
    if (m->owns_heap_pool && m->raw_pool) {
        free(m->raw_pool);
        m->raw_pool = NULL;
        m->owns_heap_pool = false;
    }
    m->peak_vu = 0;
}

#else
bool mic_open(MicCapture *m, uint8_t *raw_pool, uint64_t aruid) { (void)m; (void)raw_pool; (void)aruid; return false; }
bool mic_start(MicCapture *m) { (void)m; return false; }
int mic_poll_once(MicCapture *m, uint64_t timeout_ns) { (void)m; (void)timeout_ns; return 0; }
void mic_close(MicCapture *m) { (void)m; }
#endif

size_t mic_ring_available(const MicCapture *m) {
    if (!m) return 0;
    uint32_t wr = __atomic_load_n(&m->ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&m->ring_rd, __ATOMIC_RELAXED);
    return (size_t)(wr - rd);
}

void mic_ring_trim(MicCapture *m, size_t keep_samples) {
    if (!m) return;
    uint32_t wr = __atomic_load_n(&m->ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&m->ring_rd, __ATOMIC_RELAXED);
    uint32_t avail = wr - rd;
    if (avail > (uint32_t)keep_samples) {
        __atomic_store_n(&m->ring_rd, wr - (uint32_t)keep_samples, __ATOMIC_RELEASE);
    }
}

size_t mic_ring_read(MicCapture *m, int16_t *dst, size_t count) {
    if (!m || !dst || count == 0) return 0;
    uint32_t wr = __atomic_load_n(&m->ring_wr, __ATOMIC_ACQUIRE);
    uint32_t rd = __atomic_load_n(&m->ring_rd, __ATOMIC_RELAXED);
    uint32_t avail = wr - rd;

    if (avail > 6144U) {
        rd = wr - 2048U;
        avail = 2048U;
    }

    size_t to_read = (avail < count) ? (size_t)avail : count;
    for (size_t i = 0; i < to_read; i++) {
        dst[i] = m->ring[(rd + (uint32_t)i) & MIC_RING_MASK];
    }
    __atomic_store_n(&m->ring_rd, rd + (uint32_t)to_read, __ATOMIC_RELEASE);
    return to_read;
}

// ---------------------------------------------------------------------------
// Studio Broadcast Voice DSP + Mixer
//   1. 80 Hz 1st-order High-Pass Filter (kills headset breath/plosives/fan hum)
//   2. Hysteresis Noise Gate (open threshold > close threshold, 256ms hold)
//   3. Smooth Vocal Compressor (levels quiet speech & tames loud laughs/shouts)
//   4. Smooth Game Auto-Ducking (dips game music when you speak)
//   5. Cubic Soft Limiter (zero harsh digital clipping)
// ---------------------------------------------------------------------------
void studio_mixer_init(StudioMixerState *st) {
    if (!st) return;
    st->gate_env    = 0.0f;
    st->duck_env    = 0.0f;
    st->comp_gain   = 1.0f;
    st->hpf_prev_x  = 0.0f;
    st->hpf_prev_y  = 0.0f;
    st->hold_frames = 0;
    st->gate_open   = false;
}

static inline int16_t soft_limit_i16(float x) {
    float v = x * (1.0f / 32768.0f);
    if (v > 1.5f) v = 1.0f;
    else if (v < -1.5f) v = -1.0f;
    else if (v > 0.80f || v < -0.80f) {
        float sign = (v < 0.0f) ? -1.0f : 1.0f;
        float av = (v < 0.0f) ? -v : v;
        float excess = (av - 0.80f) / 0.70f;
        float shaped = 0.80f + 0.19f * (2.0f * excess - excess * excess);
        v = sign * shaped;
    }
    int32_t out = (int32_t)(v * 32767.0f);
    if (out > 32767) out = 32767;
    if (out < -32768) out = -32768;
    return (int16_t)out;
}

void studio_mixer_process(StudioMixerState *st,
                          const int16_t *game_stereo,
                          const int16_t *mic_mono,
                          size_t num_frames,
                          int game_vol_pct,
                          int mic_gain_pct,
                          int noise_gate_pct,
                          int auto_duck_pct,
                          bool voice_pro_dsp,
                          int16_t *out_mix,
                          int16_t *out_mic_mono) {
    float g_gain = (float)game_vol_pct * 0.01f;
    float m_gain = (float)mic_gain_pct * 0.01f;
    float gate_open_th  = (float)noise_gate_pct * 164.0f; // 0.5% FS per step (~-46 dBFS at 1%)
    float gate_close_th = gate_open_th * 0.60f;
    float duck_depth    = (float)auto_duck_pct * 0.01f;

    const float hpf_alpha = 0.9896f;

    float mic_clean[1024];
    if (num_frames > 1024) num_frames = 1024;
    float block_peak = 0.0f;

    if (mic_mono && mic_gain_pct > 0) {
        float px = st->hpf_prev_x;
        float py = st->hpf_prev_y;
        for (size_t i = 0; i < num_frames; i++) {
            float x = (float)mic_mono[i];
            float y = x;
            if (voice_pro_dsp) {
                y = hpf_alpha * (py + x - px);
                px = x;
                py = y;
            }
            mic_clean[i] = y;
            float ay = (y < 0.0f) ? -y : y;
            if (ay > block_peak) block_peak = ay;
        }
        st->hpf_prev_x = px;
        st->hpf_prev_y = py;
    }

    bool speaking = false;
    if (mic_mono && mic_gain_pct > 0) {
        if (noise_gate_pct == 0) {
            speaking = (block_peak >= 240.0f);
            st->gate_open = true;
        } else if (st->gate_open) {
            speaking = (block_peak >= gate_close_th);
        } else {
            speaking = (block_peak >= gate_open_th);
        }
    }

    if (speaking) {
        st->gate_open = true;
        st->hold_frames = 18; // ~384 ms vocal hold (never chatters between words!)
    } else if (st->hold_frames > 0) {
        st->hold_frames--;
    } else {
        st->gate_open = false;
    }

    float target_gate = (noise_gate_pct == 0 || st->gate_open) ? 1.0f : 0.0f;
    float target_duck = (duck_depth > 0.0f && (speaking || st->hold_frames > 0)) ? 1.0f : 0.0f;

    float target_comp = 1.0f;
    if (voice_pro_dsp && mic_mono && mic_gain_pct > 0 && st->gate_open) {
        float post_peak = block_peak * m_gain;
        const float thresh = 16384.0f; // -6 dBFS broadcast target
        if (post_peak > thresh) {
            float desired = thresh + (post_peak - thresh) * 0.28f; // ~3.5:1 vocal compression
            target_comp = desired / post_peak;
            if (target_comp < 0.30f) target_comp = 0.30f;
        } else if (post_peak > 450.0f) {
            // Smooth automatic vocal make-up gain (up to +5.3 dB on softer speech)
            float want = thresh * 0.75f / post_peak;
            if (want > 1.85f) want = 1.85f;
            if (want < 1.00f) want = 1.00f;
            target_comp = want;
        }
    }
    float comp_rate = (target_comp < st->comp_gain) ? 0.55f : 0.14f;
    float next_comp = st->comp_gain + (target_comp - st->comp_gain) * comp_rate;

    float inv_n     = (num_frames > 0) ? (1.0f / (float)num_frames) : 1.0f;
    float duck_step = (target_duck - st->duck_env) * inv_n;
    float comp_step = (next_comp   - st->comp_gain) * inv_n;

    // Fast 2 ms attack (preserves crisp F/S/T/P consonants!) and smooth 42 ms release
    const float gate_attack_step  = 1.0f / 96.0f;
    const float gate_release_step = 1.0f / 2048.0f;

    for (size_t i = 0; i < num_frames; i++) {
        if (st->gate_env < target_gate) {
            st->gate_env += gate_attack_step;
            if (st->gate_env > target_gate) st->gate_env = target_gate;
        } else if (st->gate_env > target_gate) {
            st->gate_env -= gate_release_step;
            if (st->gate_env < target_gate) st->gate_env = target_gate;
        }
        st->duck_env  += duck_step;
        st->comp_gain += comp_step;

        float gl = (float)game_stereo[i * 2 + 0];
        float gr = (float)game_stereo[i * 2 + 1];

        float cur_game_gain = g_gain * (1.0f - duck_depth * st->duck_env);

        float mv = 0.0f;
        if (mic_mono && mic_gain_pct > 0) {
            mv = mic_clean[i] * m_gain * st->comp_gain * st->gate_env;
        }

        if (out_mic_mono) {
            out_mic_mono[i] = soft_limit_i16(mv);
        }

        out_mix[i * 2 + 0] = soft_limit_i16(gl * cur_game_gain + mv);
        out_mix[i * 2 + 1] = soft_limit_i16(gr * cur_game_gain + mv);
    }

    st->duck_env  = target_duck;
    st->comp_gain = next_comp;
}
