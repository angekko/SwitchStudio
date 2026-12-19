#include "mkv_muxer.h"

#include <string.h>

// Official Switch Tegra NVENC 720p30 High@L3.2 SPS & PPS (raw NAL without 00 00 00 01)
const uint8_t MKV_SWITCH_SPS[16] = {
    0x67, 0x64, 0x0C, 0x20, 0xAC, 0x2B, 0x40, 0x28,
    0x02, 0xDD, 0x35, 0x01, 0x0D, 0x01, 0xE0, 0x80
};

const uint8_t MKV_SWITCH_PPS[4] = {
    0x68, 0xEE, 0x3C, 0xB0
};

// EBML Unknown Size (8 bytes) for streamable/crash-safe Segment and Cluster
static const uint8_t EBML_UNKNOWN_SIZE[8] = {
    0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};

// ---------------------------------------------------------------------------
// Low-level buffered file writer (zero malloc, sequential I/O)
// ---------------------------------------------------------------------------
static bool raw_flush(MkvMuxer *m) {
    if (!m || !m->fp) return false;
    if (m->io_used == 0) return true;

    if (m->write_fn) {
        if (!m->write_fn(m->write_ctx, m->io_buf, m->io_used)) {
            m->write_errors++;
            m->io_used = 0;
            return false;
        }
        m->bytes_written += m->io_used;
        m->io_used = 0;
        return true;
    }

    size_t written = fwrite(m->io_buf, 1, m->io_used, m->fp);
    if (written != m->io_used) {
        m->write_errors++;
        m->io_used = 0;
        return false;
    }
    m->bytes_written += written;
    m->io_used = 0;
    return true;
}

static bool raw_write(MkvMuxer *m, const void *data, size_t len) {
    if (!m || !m->fp || len == 0) return (m && m->fp);

    const uint8_t *src = (const uint8_t *)data;
    if (m->io_buf && m->io_buf_size > 0) {
        while (len > 0) {
            size_t avail = m->io_buf_size - m->io_used;
            if (avail == 0) {
                if (!raw_flush(m)) return false;
                avail = m->io_buf_size;
            }
            size_t chunk = (len < avail) ? len : avail;
            memcpy(m->io_buf + m->io_used, src, chunk);
            m->io_used += chunk;
            src += chunk;
            len -= chunk;
        }
        return true;
    }

    if (m->write_fn) {
        if (!m->write_fn(m->write_ctx, src, len)) {
            m->write_errors++;
            return false;
        }
        m->bytes_written += len;
        return true;
    }

    size_t written = fwrite(src, 1, len, m->fp);
    if (written != len) {
        m->write_errors++;
        return false;
    }
    m->bytes_written += written;
    return true;
}

// ---------------------------------------------------------------------------
// In-memory EBML builder for headers (EBML, Info, Tracks)
// ---------------------------------------------------------------------------
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool overflow;
} MemBuf;

static void mb_put_bytes(MemBuf *b, const void *data, size_t n) {
    if (b->overflow || b->len + n > b->cap) {
        b->overflow = true;
        return;
    }
    memcpy(b->buf + b->len, data, n);
    b->len += n;
}

static void mb_put_u8(MemBuf *b, uint8_t v) {
    mb_put_bytes(b, &v, 1);
}

static void mb_put_id(MemBuf *b, uint32_t id) {
    if (id > 0xFFFFFF) {
        uint8_t tmp[4] = { (uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id };
        mb_put_bytes(b, tmp, 4);
    } else if (id > 0xFFFF) {
        uint8_t tmp[3] = { (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id };
        mb_put_bytes(b, tmp, 3);
    } else if (id > 0xFF) {
        uint8_t tmp[2] = { (uint8_t)(id >> 8), (uint8_t)id };
        mb_put_bytes(b, tmp, 2);
    } else {
        mb_put_u8(b, (uint8_t)id);
    }
}

static size_t encode_vint_size(uint64_t val, uint8_t out[8]) {
    if (val < 0x7FULL) {
        out[0] = (uint8_t)(0x80U | val);
        return 1;
    } else if (val < 0x3FFFULL) {
        out[0] = (uint8_t)(0x40U | (val >> 8));
        out[1] = (uint8_t)(val & 0xFFU);
        return 2;
    } else if (val < 0x1FFFFFULL) {
        out[0] = (uint8_t)(0x20U | (val >> 16));
        out[1] = (uint8_t)((val >> 8) & 0xFFU);
        out[2] = (uint8_t)(val & 0xFFU);
        return 3;
    } else if (val < 0x0FFFFFFFULL) {
        out[0] = (uint8_t)(0x10U | (val >> 24));
        out[1] = (uint8_t)((val >> 16) & 0xFFU);
        out[2] = (uint8_t)((val >> 8) & 0xFFU);
        out[3] = (uint8_t)(val & 0xFFU);
        return 4;
    } else {
        out[0] = 0x01;
        for (int i = 1; i < 8; i++) {
            out[i] = (uint8_t)((val >> ((7 - i) * 8)) & 0xFFU);
        }
        return 8;
    }
}

static void mb_put_size(MemBuf *b, uint64_t sz) {
    uint8_t tmp[8];
    size_t n = encode_vint_size(sz, tmp);
    mb_put_bytes(b, tmp, n);
}

static size_t encode_uint_be(uint64_t val, uint8_t out[8]) {
    size_t n = 1;
    uint64_t t = val;
    while (t >= 0x100ULL && n < 8) {
        t >>= 8;
        n++;
    }
    for (size_t i = 0; i < n; i++) {
        out[n - 1 - i] = (uint8_t)((val >> (i * 8)) & 0xFFU);
    }
    return n;
}

static void mb_put_uint_elem(MemBuf *b, uint32_t id, uint64_t val) {
    uint8_t data[8];
    size_t n = encode_uint_be(val, data);
    mb_put_id(b, id);
    mb_put_size(b, n);
    mb_put_bytes(b, data, n);
}

static void mb_put_str_elem(MemBuf *b, uint32_t id, const char *s) {
    size_t n = strlen(s);
    mb_put_id(b, id);
    mb_put_size(b, n);
    mb_put_bytes(b, s, n);
}

static void mb_put_bin_elem(MemBuf *b, uint32_t id, const void *data, size_t n) {
    mb_put_id(b, id);
    mb_put_size(b, n);
    mb_put_bytes(b, data, n);
}

static void mb_put_float32_elem(MemBuf *b, uint32_t id, float val) {
    uint32_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    uint8_t be[4] = {
        (uint8_t)(bits >> 24), (uint8_t)(bits >> 16),
        (uint8_t)(bits >> 8),  (uint8_t)(bits)
    };
    mb_put_id(b, id);
    mb_put_size(b, 4);
    mb_put_bytes(b, be, 4);
}

static void mb_put_float64_elem(MemBuf *b, uint32_t id, double val) {
    uint64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    uint8_t be[8] = {
        (uint8_t)(bits >> 56), (uint8_t)(bits >> 48),
        (uint8_t)(bits >> 40), (uint8_t)(bits >> 32),
        (uint8_t)(bits >> 24), (uint8_t)(bits >> 16),
        (uint8_t)(bits >> 8),  (uint8_t)(bits)
    };
    mb_put_id(b, id);
    mb_put_size(b, 8);
    mb_put_bytes(b, be, 8);
}

static void mb_put_master(MemBuf *b, uint32_t id, const MemBuf *child) {
    if (child->overflow) {
        b->overflow = true;
        return;
    }
    mb_put_id(b, id);
    mb_put_size(b, child->len);
    mb_put_bytes(b, child->buf, child->len);
}

// ---------------------------------------------------------------------------
// Cluster & SimpleBlock streaming
// ---------------------------------------------------------------------------
static bool start_cluster(MkvMuxer *m, uint64_t ts_ms) {
    // Push previous cluster cleanly (when async writer is attached, NEVER blocks on SD fflush!)
    if (m->cluster_open) {
        raw_flush(m);
        if (!m->write_fn && m->fp) fflush(m->fp);
    }

    uint8_t hdr[32];
    size_t pos = 0;

    // Cluster ID: 0x1F43B675 + Unknown Size (8 bytes)
    hdr[pos++] = 0x1F;
    hdr[pos++] = 0x43;
    hdr[pos++] = 0xB6;
    hdr[pos++] = 0x75;
    memcpy(hdr + pos, EBML_UNKNOWN_SIZE, 8);
    pos += 8;

    // Timestamp element: ID 0xE7
    uint8_t ts_be[8];
    size_t ts_len = encode_uint_be(ts_ms, ts_be);
    hdr[pos++] = 0xE7;
    hdr[pos++] = (uint8_t)(0x80U | ts_len);
    memcpy(hdr + pos, ts_be, ts_len);
    pos += ts_len;

    if (!raw_write(m, hdr, pos)) return false;

    m->cluster_open = true;
    m->cluster_ts_ms = ts_ms;
    m->clusters_written++;
    return true;
}

static bool write_simple_block_header(MkvMuxer *m,
                                      uint8_t track_num,
                                      uint64_t pts_ms,
                                      uint8_t flags,
                                      size_t payload_len) {
    int64_t diff = m->cluster_open ? ((int64_t)pts_ms - (int64_t)m->cluster_ts_ms) : 0;
    if (!m->cluster_open || diff < -30000 || diff > 30000) {
        if (!start_cluster(m, pts_ms)) return false;
        diff = 0;
    }

    int16_t rel_ts = (int16_t)diff;
    uint8_t block_hdr[16];
    size_t pos = 0;

    // SimpleBlock ID: 0xA3
    block_hdr[pos++] = 0xA3;
    // VINT block size = 4 + payload_len
    pos += encode_vint_size(4ULL + (uint64_t)payload_len, block_hdr + pos);
    // TrackNumber VINT (1 byte for tracks 1..126)
    block_hdr[pos++] = (uint8_t)(0x80U | track_num);
    // Signed 16-bit big-endian relative timestamp (supports negative offset for A/V interleave!)
    block_hdr[pos++] = (uint8_t)(((uint16_t)rel_ts) >> 8);
    block_hdr[pos++] = (uint8_t)(((uint16_t)rel_ts) & 0xFFU);
    // Flags (0x80 = keyframe)
    block_hdr[pos++] = flags;

    return raw_write(m, block_hdr, pos);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
bool mkv_open(MkvMuxer *m,
              const char *path,
              uint8_t *io_buf,
              size_t io_buf_size,
              bool dual_audio,
              const uint8_t *sps, size_t sps_len,
              const uint8_t *pps, size_t pps_len,
              uint32_t width, uint32_t height) {
    if (!m || !path) return false;
    memset(m, 0, sizeof(*m));

    if (!sps || sps_len < 4) {
        sps = MKV_SWITCH_SPS;
        sps_len = sizeof(MKV_SWITCH_SPS);
    }
    if (!pps || pps_len < 2) {
        pps = MKV_SWITCH_PPS;
        pps_len = sizeof(MKV_SWITCH_PPS);
    }
    if (width == 0) width = 1280;
    if (height == 0) height = 720;

    m->fp = fopen(path, "wb");
    if (!m->fp) return false;
    setvbuf(m->fp, NULL, _IONBF, 0); // Direct unbuffered 64 KB sequential writes to fs-srv (zero double-buffering!)

    m->io_buf = io_buf;
    m->io_buf_size = io_buf_size;
    m->dual_audio = dual_audio;

    // 1. EBML Header
    uint8_t ebml_body_raw[128];
    MemBuf ebml_body = { ebml_body_raw, sizeof(ebml_body_raw), 0, false };
    mb_put_uint_elem(&ebml_body, 0x4286, 1);          // EBMLVersion
    mb_put_uint_elem(&ebml_body, 0x42F7, 1);          // EBMLReadVersion
    mb_put_uint_elem(&ebml_body, 0x42F2, 4);          // EBMLMaxIDLength
    mb_put_uint_elem(&ebml_body, 0x42F3, 8);          // EBMLMaxSizeLength
    mb_put_str_elem(&ebml_body,  0x4282, "matroska"); // DocType
    mb_put_uint_elem(&ebml_body, 0x4287, 4);          // DocTypeVersion
    mb_put_uint_elem(&ebml_body, 0x4285, 2);          // DocTypeReadVersion

    uint8_t out_raw[1024];
    MemBuf out = { out_raw, sizeof(out_raw), 0, false };
    mb_put_master(&out, 0x1A45DFA3, &ebml_body);

    // 2. Segment (Unknown Size for streaming & crash-safety)
    mb_put_id(&out, 0x18538067);
    mb_put_bytes(&out, EBML_UNKNOWN_SIZE, 8);

    // 3. Info (includes placeholder Duration float64 patched on clean close)
    uint8_t info_raw[160];
    MemBuf info = { info_raw, sizeof(info_raw), 0, false };
    mb_put_uint_elem(&info, 0x2AD7B1, 1000000);           // TimestampScale = 1 ms
    mb_put_str_elem(&info,  0x4D80, "SwitchStudio 1.0");  // MuxingApp
    mb_put_str_elem(&info,  0x5741, "SwitchStudio 1.0");  // WritingApp
    size_t dur_rel_in_info = info.len + 3; // 2-byte ID (0x4489) + 1-byte size (0x88)
    mb_put_float64_elem(&info, 0x4489, 0.0);              // Duration (patched at mkv_close)

    size_t info_start_in_out = out.len;
    mb_put_master(&out, 0x1549A966, &info);
    // Calculate exact file offset of the 8-byte float64 Duration payload
    uint8_t tmp_sz[8];
    size_t info_hdr_len = 4 + encode_vint_size(info.len, tmp_sz);
    m->duration_file_offset = (long)(info_start_in_out + info_hdr_len + dur_rel_in_info);

    // 4. Tracks
    uint8_t tracks_raw[512];
    MemBuf tracks = { tracks_raw, sizeof(tracks_raw), 0, false };

    // --- Track 1: H.264 Video (V_MPEG4/ISO/AVC) ---
    {
        uint8_t avcc[128];
        size_t avcc_len = 0;
        if (sps_len + pps_len + 16 > sizeof(avcc)) {
            fclose(m->fp);
            m->fp = NULL;
            return false;
        }
        avcc[avcc_len++] = 0x01;       // configurationVersion
        avcc[avcc_len++] = sps[1];     // AVCProfileIndication
        avcc[avcc_len++] = sps[2];     // profile_compatibility
        avcc[avcc_len++] = sps[3];     // AVCLevelIndication
        avcc[avcc_len++] = 0xFF;       // 6 bits '111111' + 2 bits lengthSizeMinusOne (3 => 4 bytes)
        avcc[avcc_len++] = 0xE1;       // 3 bits '111' + 5 bits numOfSPS (1)
        avcc[avcc_len++] = (uint8_t)(sps_len >> 8);
        avcc[avcc_len++] = (uint8_t)(sps_len & 0xFF);
        memcpy(avcc + avcc_len, sps, sps_len);
        avcc_len += sps_len;
        avcc[avcc_len++] = 0x01;       // numOfPPS (1)
        avcc[avcc_len++] = (uint8_t)(pps_len >> 8);
        avcc[avcc_len++] = (uint8_t)(pps_len & 0xFF);
        memcpy(avcc + avcc_len, pps, pps_len);
        avcc_len += pps_len;

        uint8_t vid_raw[64];
        MemBuf vid = { vid_raw, sizeof(vid_raw), 0, false };
        mb_put_uint_elem(&vid, 0xB0, width);   // PixelWidth
        mb_put_uint_elem(&vid, 0xBA, height);  // PixelHeight

        uint8_t t1_raw[256];
        MemBuf t1 = { t1_raw, sizeof(t1_raw), 0, false };
        mb_put_uint_elem(&t1, 0xD7, 1);                     // TrackNumber
        mb_put_uint_elem(&t1, 0x73C5, 1);                   // TrackUID
        mb_put_uint_elem(&t1, 0x83, 1);                     // TrackType = video
        mb_put_uint_elem(&t1, 0x88, 1);                     // FlagDefault
        mb_put_uint_elem(&t1, 0x9C, 0);                     // FlagLacing = 0
        // Omit fixed DefaultDuration so both 30fps and 60fps streams play at exact PTS timing!
        mb_put_str_elem(&t1,  0x86, "V_MPEG4/ISO/AVC");     // CodecID
        mb_put_bin_elem(&t1,  0x63A2, avcc, avcc_len);      // CodecPrivate (avcC)
        mb_put_master(&t1,    0xE0, &vid);                  // Video

        mb_put_master(&tracks, 0xAE, &t1);
    }

    // --- Track 2: Mixed Audio (Game + Mic, 48 kHz Stereo 16-bit PCM) ---
    {
        uint8_t aud_raw[64];
        MemBuf aud = { aud_raw, sizeof(aud_raw), 0, false };
        mb_put_float32_elem(&aud, 0xB5, 48000.0f); // SamplingFrequency
        mb_put_uint_elem(&aud,    0x9F, 2);        // Channels
        mb_put_uint_elem(&aud,    0x6264, 16);     // BitDepth

        uint8_t t2_raw[160];
        MemBuf t2 = { t2_raw, sizeof(t2_raw), 0, false };
        mb_put_uint_elem(&t2, 0xD7, 2);                  // TrackNumber
        mb_put_uint_elem(&t2, 0x73C5, 2);                // TrackUID
        mb_put_uint_elem(&t2, 0x83, 2);                  // TrackType = audio
        mb_put_uint_elem(&t2, 0x88, 1);                  // FlagDefault = 1
        mb_put_uint_elem(&t2, 0x9C, 0);                  // FlagLacing = 0
        mb_put_str_elem(&t2,  0x536E, "Game + Mic");     // Name
        mb_put_str_elem(&t2,  0x86, "A_PCM/INT/LIT");    // CodecID
        mb_put_master(&t2,    0xE1, &aud);               // Audio

        mb_put_master(&tracks, 0xAE, &t2);
    }

    // --- Track 3 (Optional): Isolated Mic Audio (48 kHz Mono 16-bit PCM) ---
    if (dual_audio) {
        uint8_t aud_raw[64];
        MemBuf aud = { aud_raw, sizeof(aud_raw), 0, false };
        mb_put_float32_elem(&aud, 0xB5, 48000.0f); // SamplingFrequency
        mb_put_uint_elem(&aud,    0x9F, 1);        // Channels (mono)
        mb_put_uint_elem(&aud,    0x6264, 16);     // BitDepth

        uint8_t t3_raw[160];
        MemBuf t3 = { t3_raw, sizeof(t3_raw), 0, false };
        mb_put_uint_elem(&t3, 0xD7, 3);                  // TrackNumber
        mb_put_uint_elem(&t3, 0x73C5, 3);                // TrackUID
        mb_put_uint_elem(&t3, 0x83, 2);                  // TrackType = audio
        mb_put_uint_elem(&t3, 0x88, 0);                  // FlagDefault = 0
        mb_put_uint_elem(&t3, 0x9C, 0);                  // FlagLacing = 0
        mb_put_str_elem(&t3,  0x536E, "Mic Only");       // Name
        mb_put_str_elem(&t3,  0x86, "A_PCM/INT/LIT");    // CodecID
        mb_put_master(&t3,    0xE1, &aud);               // Audio

        mb_put_master(&tracks, 0xAE, &t3);
    }

    mb_put_master(&out, 0x1654AE6B, &tracks);

    if (out.overflow || !raw_write(m, out.buf, out.len) || !raw_flush(m)) {
        fclose(m->fp);
        m->fp = NULL;
        return false;
    }
    fflush(m->fp);

    m->is_open = true;
    return true;
}

bool mkv_write_video_nal(MkvMuxer *m,
                         const uint8_t *nal_data,
                         size_t nal_size,
                         uint64_t pts_ms,
                         bool is_keyframe) {
    if (!m || !m->is_open || !nal_data || nal_size == 0) return false;

    // Strip optional Annex-B start code (00 00 00 01 or 00 00 01)
    if (nal_size >= 4 && nal_data[0] == 0 && nal_data[1] == 0 && nal_data[2] == 0 && nal_data[3] == 1) {
        nal_data += 4;
        nal_size -= 4;
    } else if (nal_size >= 3 && nal_data[0] == 0 && nal_data[1] == 0 && nal_data[2] == 1) {
        nal_data += 3;
        nal_size -= 3;
    }
    if (nal_size == 0) return false;

    // Ensure monotonic video timestamps
    if (m->video_frames > 0 && pts_ms < m->last_video_ts_ms) {
        pts_ms = m->last_video_ts_ms;
    }

    // Start a fresh Cluster on keyframes if current cluster is >= 1.5s old (or not yet open)
    if (!m->cluster_open ||
        (is_keyframe && pts_ms >= m->cluster_ts_ms + 1500ULL) ||
        pts_ms >= m->cluster_ts_ms + 4000ULL) {
        if (!start_cluster(m, pts_ms)) return false;
    }

    uint32_t nal_len = (uint32_t)nal_size;
    uint8_t len_be[4] = {
        (uint8_t)(nal_len >> 24),
        (uint8_t)(nal_len >> 16),
        (uint8_t)(nal_len >> 8),
        (uint8_t)(nal_len)
    };

    uint8_t flags = is_keyframe ? 0x80 : 0x00;
    if (!write_simple_block_header(m, 1, pts_ms, flags, 4 + nal_size)) return false;
    if (!raw_write(m, len_be, 4)) return false;
    if (!raw_write(m, nal_data, nal_size)) return false;

    m->last_video_ts_ms = pts_ms;
    m->video_frames++;
    return true;
}

bool mkv_write_audio_mix(MkvMuxer *m,
                         const int16_t *pcm_stereo,
                         size_t byte_size,
                         uint64_t pts_ms) {
    if (!m || !m->is_open || !pcm_stereo || byte_size == 0) return false;

    if (!write_simple_block_header(m, 2, pts_ms, 0x80, byte_size)) return false;
    if (!raw_write(m, pcm_stereo, byte_size)) return false;

    m->last_audio_ts_ms = pts_ms;
    m->audio_packets++;
    return true;
}

bool mkv_write_audio_mic(MkvMuxer *m,
                         const int16_t *pcm_mono,
                         size_t byte_size,
                         uint64_t pts_ms) {
    if (!m || !m->is_open || !m->dual_audio || !pcm_mono || byte_size == 0) return true;

    if (!write_simple_block_header(m, 3, pts_ms, 0x80, byte_size)) return false;
    if (!raw_write(m, pcm_mono, byte_size)) return false;
    return true;
}

void mkv_set_async_writer(MkvMuxer *m, MkvWriteFn write_fn, MkvFlushSyncFn flush_sync_fn, void *ctx) {
    if (!m) return;
    m->write_fn      = write_fn;
    m->flush_sync_fn = flush_sync_fn;
    m->write_ctx     = ctx;
}

bool mkv_flush(MkvMuxer *m) {
    if (!m || !m->is_open) return false;
    bool ok = raw_flush(m);
    if (m->flush_sync_fn) {
        m->flush_sync_fn(m->write_ctx);
    }
    if (m->fp) fflush(m->fp);
    return ok;
}

void mkv_close(MkvMuxer *m) {
    if (!m) return;
    if (m->fp) {
        raw_flush(m);
        if (m->flush_sync_fn) {
            m->flush_sync_fn(m->write_ctx);
        }
        fflush(m->fp);

        // Patch final Duration (in TimestampScale = 1 ms units) on clean close
        if (m->duration_file_offset > 0) {
            uint64_t end_ms = m->last_video_ts_ms + 33ULL;
            if (m->last_audio_ts_ms + 22ULL > end_ms) {
                end_ms = m->last_audio_ts_ms + 22ULL;
            }
            if (end_ms > 0 && fseek(m->fp, m->duration_file_offset, SEEK_SET) == 0) {
                double dur_ms = (double)end_ms;
                uint64_t bits = 0;
                memcpy(&bits, &dur_ms, sizeof(bits));
                uint8_t be[8] = {
                    (uint8_t)(bits >> 56), (uint8_t)(bits >> 48),
                    (uint8_t)(bits >> 40), (uint8_t)(bits >> 32),
                    (uint8_t)(bits >> 24), (uint8_t)(bits >> 16),
                    (uint8_t)(bits >> 8),  (uint8_t)(bits)
                };
                fwrite(be, 1, 8, m->fp);
                fflush(m->fp);
            }
        }

        fclose(m->fp);
        m->fp = NULL;
    }
    m->is_open = false;
    m->cluster_open = false;
}
