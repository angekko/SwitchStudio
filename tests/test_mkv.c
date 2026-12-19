#include "../common/mkv_muxer.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t g_io_buf[MKV_WRITE_BUF_SIZE];

static size_t find_start_code(const uint8_t *buf, size_t len, size_t from, size_t *sc_len) {
    for (size_t i = from; i + 3 < len; i++) {
        if (buf[i] == 0 && buf[i + 1] == 0) {
            if (buf[i + 2] == 1) {
                *sc_len = 3;
                return i;
            }
            if (i + 3 < len && buf[i + 2] == 0 && buf[i + 3] == 1) {
                *sc_len = 4;
                return i;
            }
        }
    }
    return len;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <input.h264> <output.mkv>\n", argv[0]);
        return 1;
    }

    FILE *fin = fopen(argv[1], "rb");
    if (!fin) {
        perror("fopen input");
        return 1;
    }
    fseek(fin, 0, SEEK_END);
    long fsz = ftell(fin);
    fseek(fin, 0, SEEK_SET);
    uint8_t *raw = (uint8_t *)malloc((size_t)fsz);
    if (!raw || fread(raw, 1, (size_t)fsz, fin) != (size_t)fsz) {
        fprintf(stderr, "read failed\n");
        return 1;
    }
    fclose(fin);

    // Pass 1: find SPS (type 7) and PPS (type 8)
    uint8_t sps[64], pps[64];
    size_t sps_len = 0, pps_len = 0;

    size_t sc_len = 0;
    size_t pos = find_start_code(raw, (size_t)fsz, 0, &sc_len);
    while (pos < (size_t)fsz) {
        size_t nal_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = find_start_code(raw, (size_t)fsz, nal_start, &next_sc_len);
        size_t nal_len = next_pos - nal_start;
        if (nal_len > 0) {
            uint8_t nal_type = raw[nal_start] & 0x1F;
            if (nal_type == 7 && sps_len == 0 && nal_len <= sizeof(sps)) {
                memcpy(sps, raw + nal_start, nal_len);
                sps_len = nal_len;
            } else if (nal_type == 8 && pps_len == 0 && nal_len <= sizeof(pps)) {
                memcpy(pps, raw + nal_start, nal_len);
                pps_len = nal_len;
            }
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    printf("Extracted SPS=%zu bytes, PPS=%zu bytes\n", sps_len, pps_len);

    MkvMuxer m;
    if (!mkv_open(&m, argv[2], g_io_buf, sizeof(g_io_buf), true, sps, sps_len, pps, pps_len, 1280, 720)) {
        fprintf(stderr, "mkv_open failed\n");
        return 1;
    }

    // Pass 2: interleave video NALs (30 fps = 33.333ms) and audio packets (1024 samples = 21.333ms)
    uint64_t video_idx = 0;
    uint64_t audio_idx = 0;
    uint64_t sample_cursor = 0;

    pos = find_start_code(raw, (size_t)fsz, 0, &sc_len);
    while (pos < (size_t)fsz) {
        size_t nal_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = find_start_code(raw, (size_t)fsz, nal_start, &next_sc_len);
        size_t nal_len = next_pos - nal_start;

        if (nal_len > 0) {
            uint8_t nal_type = raw[nal_start] & 0x1F;
            if (nal_type == 5 || nal_type == 1) {
                uint64_t v_pts_ms = (video_idx * 1000ULL) / 30ULL;

                // Write any audio packets whose timestamp <= v_pts_ms
                while (1) {
                    uint64_t a_pts_ms = (audio_idx * 1024ULL * 1000ULL) / 48000ULL;
                    if (a_pts_ms > v_pts_ms) break;

                    int16_t mix[1024 * 2];
                    int16_t mic[1024];
                    for (int i = 0; i < 1024; i++) {
                        double t = (double)(sample_cursor + (uint64_t)i) / 48000.0;
                        int32_t gl = (int32_t)(8000.0 * sin(2.0 * 3.1415926535 * 440.0 * t));
                        int32_t gr = (int32_t)(8000.0 * sin(2.0 * 3.1415926535 * 660.0 * t));
                        int32_t mv = (int32_t)(6000.0 * sin(2.0 * 3.1415926535 * 880.0 * t));
                        mic[i] = (int16_t)mv;
                        int32_t ml = gl + mv;
                        int32_t mr = gr + mv;
                        if (ml > 32767) ml = 32767;
                        if (ml < -32768) ml = -32768;
                        if (mr > 32767) mr = 32767;
                        if (mr < -32768) mr = -32768;
                        mix[i * 2 + 0] = (int16_t)ml;
                        mix[i * 2 + 1] = (int16_t)mr;
                    }
                    sample_cursor += 1024;

                    mkv_write_audio_mix(&m, mix, sizeof(mix), a_pts_ms);
                    mkv_write_audio_mic(&m, mic, sizeof(mic), a_pts_ms);
                    audio_idx++;
                }

                // Pass with original Annex-B start code to test auto-strip!
                if (!mkv_write_video_nal(&m, raw + pos, sc_len + nal_len, v_pts_ms, nal_type == 5)) {
                    fprintf(stderr, "mkv_write_video_nal failed\n");
                    return 1;
                }
                video_idx++;
            }
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    printf("Muxed: video_frames=%u, audio_pkts=%u, clusters=%u, bytes=%llu, errors=%u\n",
           m.video_frames, m.audio_packets, m.clusters_written,
           (unsigned long long)m.bytes_written, m.write_errors);

    mkv_close(&m);
    free(raw);
    return 0;
}
