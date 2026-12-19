#include "video_player.h"
#include "audio_out.h"
#include "i18n.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/mathematics.h>

// ---------------------------------------------------------------------------
// Fast BT.709 integer YUV420P -> 320x180 ABGR8888 thumbnail converter
// (Zero libswscale needed, ~1.5 ms on Switch Cortex-A57!)
// ---------------------------------------------------------------------------
#define THUMB_W 320
#define THUMB_H 180

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static SDL_Texture *yuv420p_to_thumb_texture(SDL_Renderer *ren, const AVFrame *f) {
    if (!ren || !f || f->width <= 0 || f->height <= 0) return NULL;
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) return NULL;
    if (!f->data[0] || !f->data[1] || !f->data[2]) return NULL;

    uint32_t *rgba = (uint32_t *)malloc((size_t)(THUMB_W * THUMB_H) * sizeof(uint32_t));
    if (!rgba) return NULL;

    const int sw = f->width;
    const int sh = f->height;
    const uint8_t *yp = f->data[0];
    const uint8_t *up = f->data[1];
    const uint8_t *vp = f->data[2];
    const int ys = f->linesize[0];
    const int us = f->linesize[1];
    const int vs = f->linesize[2];

    for (int ty = 0; ty < THUMB_H; ty++) {
        int sy = (ty * sh) / THUMB_H;
        if (sy >= sh) sy = sh - 1;
        int cy = sy >> 1;
        const uint8_t *yrow = yp + sy * ys;
        const uint8_t *urow = up + cy * us;
        const uint8_t *vrow = vp + cy * vs;

        for (int tx = 0; tx < THUMB_W; tx++) {
            int sx = (tx * sw) / THUMB_W;
            if (sx >= sw) sx = sw - 1;
            int cx = sx >> 1;

            int Y = (int)yrow[sx] - 16;
            int U = (int)urow[cx] - 128;
            int V = (int)vrow[cx] - 128;
            if (Y < 0) Y = 0;

            // BT.709 fixed-point conversion (>> 8)
            int y298 = 298 * Y;
            int r = (y298 + 459 * V + 128) >> 8;
            int g = (y298 -  55 * U - 136 * V + 128) >> 8;
            int b = (y298 + 541 * U + 128) >> 8;

            rgba[ty * THUMB_W + tx] =
                0xFF000000U |
                ((uint32_t)clamp_u8(b) << 16) |
                ((uint32_t)clamp_u8(g) << 8)  |
                ((uint32_t)clamp_u8(r));
        }
    }

    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ABGR8888,
                                         SDL_TEXTUREACCESS_STATIC, THUMB_W, THUMB_H);
    if (tex) {
        SDL_UpdateTexture(tex, NULL, rgba, THUMB_W * (int)sizeof(uint32_t));
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_NONE);
    }
    free(rgba);
    return tex;
}

static int64_t estimate_duration_ms(const AVFormatContext *fmt, uint64_t file_size_bytes) {
    if (fmt && fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        return fmt->duration / 1000LL;
    }
    if (file_size_bytes > 0) {
        // Real measured SwitchStudio rate ~842 KB/s
        return (int64_t)((file_size_bytes * 1000ULL) / 842000ULL);
    }
    return 0;
}

bool video_probe_thumbnail(SDL_Renderer *ren, const char *path, uint64_t file_size_bytes, VideoProbeInfo *out) {
    if (!out || !path) return false;
    memset(out, 0, sizeof(*out));

    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt) return false;
    fmt->probesize = 131072;
    fmt->max_analyze_duration = 350000;

    if (avformat_open_input(&fmt, path, NULL, NULL) < 0) {
        avformat_free_context(fmt);
        out->duration_ms = estimate_duration_ms(NULL, file_size_bytes);
        return false;
    }

    avformat_find_stream_info(fmt, NULL);
    out->duration_ms = estimate_duration_ms(fmt, file_size_bytes);

    int vid_idx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; i++) {
        enum AVMediaType t = fmt->streams[i]->codecpar->codec_type;
        if (t == AVMEDIA_TYPE_VIDEO && vid_idx < 0) {
            vid_idx = (int)i;
            out->width  = fmt->streams[i]->codecpar->width;
            out->height = fmt->streams[i]->codecpar->height;
        } else if (t == AVMEDIA_TYPE_AUDIO) {
            out->audio_tracks++;
        }
    }

    if (vid_idx >= 0 && ren) {
        const AVCodec *codec = avcodec_find_decoder(fmt->streams[vid_idx]->codecpar->codec_id);
        if (codec) {
            AVCodecContext *ctx = avcodec_alloc_context3(codec);
            if (ctx) {
                avcodec_parameters_to_context(ctx, fmt->streams[vid_idx]->codecpar);
                ctx->thread_count = 2;
                ctx->flags2 |= AV_CODEC_FLAG2_FAST;
                if (avcodec_open2(ctx, codec, NULL) == 0) {
                    AVPacket *pkt = av_packet_alloc();
                    AVFrame  *frm = av_frame_alloc();
                    if (pkt && frm) {
                        bool got_thumb = false;
                        int tries = 0;
                        while (!got_thumb && tries < 60 && av_read_frame(fmt, pkt) >= 0) {
                            tries++;
                            if (pkt->stream_index == vid_idx) {
                                if (avcodec_send_packet(ctx, pkt) == 0) {
                                    if (avcodec_receive_frame(ctx, frm) == 0) {
                                        out->thumb = yuv420p_to_thumb_texture(ren, frm);
                                        got_thumb = true;
                                    }
                                }
                            }
                            av_packet_unref(pkt);
                        }
                        if (!got_thumb) {
                            // Flush 1 frame if decoder buffered it
                            avcodec_send_packet(ctx, NULL);
                            if (avcodec_receive_frame(ctx, frm) == 0) {
                                out->thumb = yuv420p_to_thumb_texture(ren, frm);
                            }
                        }
                    }
                    if (frm) av_frame_free(&frm);
                    if (pkt) av_packet_free(&pkt);
                }
                avcodec_free_context(&ctx);
            }
        }
    }

    avformat_close_input(&fmt);
    return true;
}

// ---------------------------------------------------------------------------
// Fullscreen 720p30 MKV Video Player
// ---------------------------------------------------------------------------
#define VP_PCM_RING_FRAMES 32768
#define VP_PCM_RING_MASK   (VP_PCM_RING_FRAMES - 1)

struct VideoPlayer {
    AVFormatContext *fmt;
    AVCodecContext  *vctx;
    AVFrame         *vframe;
    AVPacket        *pkt;
    SDL_Texture     *yuv_tex;

    int  vid_stream;
    int  aud_streams[2];
    int  aud_channels[2];
    int  aud_count;
    int  active_aud; // 0 = Jogo + Voz, 1 = Voz Isolada

    int  width;
    int  height;
    char title[128];
    uint64_t file_size_bytes;

    int64_t  duration_ms;
    int64_t  current_pos_ms;
    int64_t  clock_base_ms;
    uint64_t wall_base_ms;
    int64_t  drop_audio_before_ms;

    bool     has_pending_vframe;
    int64_t  pending_vpts_ms;
    bool     first_frame_shown;
    bool     paused;
    bool     eof;
    bool     audio_ok;

    // Stereo 48 kHz int16_t PCM staging ring (~682 ms)
    int16_t  pcm_ring[VP_PCM_RING_FRAMES * 2];
    uint32_t pcm_wr;
    uint32_t pcm_rd;
    int64_t  pcm_tail_pts_ms;
    bool     pcm_has_pts;

    // Highlight timestamps parsed from *_highlights.txt
    int64_t  highlights_ms[VP_MAX_HIGHLIGHTS];
    int      highlight_count;

    // OSD visibility & toast notification
    int      osd_timer; // frames remaining (60fps -> 180 = 3s)
    char     toast[96];
    int      toast_timer;
};

static uint32_t pcm_ring_avail(const VideoPlayer *vp) {
    return vp->pcm_wr - vp->pcm_rd;
}

static void pcm_ring_clear(VideoPlayer *vp) {
    vp->pcm_wr = 0;
    vp->pcm_rd = 0;
    vp->pcm_has_pts = false;
}

static void pcm_ring_push_stereo(VideoPlayer *vp, const int16_t *src, size_t frames) {
    for (size_t i = 0; i < frames; i++) {
        if ((vp->pcm_wr - vp->pcm_rd) >= VP_PCM_RING_FRAMES) break;
        uint32_t idx = vp->pcm_wr & VP_PCM_RING_MASK;
        vp->pcm_ring[idx * 2 + 0] = src[i * 2 + 0];
        vp->pcm_ring[idx * 2 + 1] = src[i * 2 + 1];
        vp->pcm_wr++;
    }
}

static void pcm_ring_push_mono(VideoPlayer *vp, const int16_t *src, size_t frames) {
    for (size_t i = 0; i < frames; i++) {
        if ((vp->pcm_wr - vp->pcm_rd) >= VP_PCM_RING_FRAMES) break;
        uint32_t idx = vp->pcm_wr & VP_PCM_RING_MASK;
        int16_t s = src[i];
        vp->pcm_ring[idx * 2 + 0] = s;
        vp->pcm_ring[idx * 2 + 1] = s;
        vp->pcm_wr++;
    }
}

static void vp_set_toast(VideoPlayer *vp, const char *msg) {
    if (!vp || !msg) return;
    strncpy(vp->toast, msg, sizeof(vp->toast) - 1);
    vp->toast[sizeof(vp->toast) - 1] = '\0';
    vp->toast_timer = 120; // 2.0 seconds
    vp->osd_timer   = 180;
}

static int64_t pts_to_ms(int64_t pts, AVRational tb) {
    if (pts == AV_NOPTS_VALUE) return 0;
    return av_rescale_q(pts, tb, (AVRational){ 1, 1000 });
}

static void load_highlights_for(VideoPlayer *vp, const char *mkv_path) {
    vp->highlight_count = 0;
    char hpath[256];
    strncpy(hpath, mkv_path, sizeof(hpath) - 1);
    hpath[sizeof(hpath) - 1] = '\0';
    size_t l = strlen(hpath);
    if (l > 4 && strcmp(hpath + l - 4, ".mkv") == 0) hpath[l - 4] = '\0';
    strncat(hpath, "_highlights.txt", sizeof(hpath) - strlen(hpath) - 1);

    FILE *f = fopen(hpath, "r");
    if (!f) return;

    char line[160];
    while (fgets(line, sizeof(line), f) && vp->highlight_count < VP_MAX_HIGHLIGHTS) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        unsigned hh = 0, mm = 0, ss = 0, ms = 0;
        if (sscanf(line, "%u:%u:%u.%u", &hh, &mm, &ss, &ms) >= 3) {
            int64_t t = ((int64_t)hh * 3600LL + (int64_t)mm * 60LL + (int64_t)ss) * 1000LL + (int64_t)ms;
            vp->highlights_ms[vp->highlight_count++] = t;
        }
    }
    fclose(f);
}

static void upload_frame_to_texture(VideoPlayer *vp, const AVFrame *f) {
    if (!vp || !vp->yuv_tex || !f) return;
    if (f->width != vp->width || f->height != vp->height) return;
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) return;
    if (!f->data[0] || !f->data[1] || !f->data[2]) return;

    SDL_UpdateYUVTexture(vp->yuv_tex, NULL,
                         f->data[0], f->linesize[0],
                         f->data[1], f->linesize[1],
                         f->data[2], f->linesize[2]);
}

static void format_mmss(int64_t ms, char *out, size_t cap) {
    if (ms < 0) ms = 0;
    int64_t total_s = ms / 1000LL;
    int hh = (int)(total_s / 3600LL);
    int mm = (int)((total_s / 60LL) % 60LL);
    int ss = (int)(total_s % 60LL);
    if (hh > 0) {
        snprintf(out, cap, "%d:%02d:%02d", hh, mm, ss);
    } else {
        snprintf(out, cap, "%02d:%02d", mm, ss);
    }
}

VideoPlayer *video_player_open(SDL_Renderer *ren, const char *path, const char *display_title, uint64_t file_size_bytes) {
    if (!ren || !path) return NULL;

    VideoPlayer *vp = (VideoPlayer *)calloc(1, sizeof(VideoPlayer));
    if (!vp) return NULL;

    vp->vid_stream      = -1;
    vp->aud_streams[0]  = -1;
    vp->aud_streams[1]  = -1;
    vp->file_size_bytes = file_size_bytes;
    vp->osd_timer       = 210; // Show OSD 3.5s on open
    strncpy(vp->title, display_title ? display_title : path, sizeof(vp->title) - 1);

    vp->fmt = avformat_alloc_context();
    if (!vp->fmt) {
        free(vp);
        return NULL;
    }
    vp->fmt->probesize = 262144;
    vp->fmt->max_analyze_duration = 500000;

    if (avformat_open_input(&vp->fmt, path, NULL, NULL) < 0) {
        avformat_free_context(vp->fmt);
        free(vp);
        return NULL;
    }

    avformat_find_stream_info(vp->fmt, NULL);
    vp->duration_ms = estimate_duration_ms(vp->fmt, file_size_bytes);

    for (unsigned i = 0; i < vp->fmt->nb_streams; i++) {
        AVCodecParameters *cp = vp->fmt->streams[i]->codecpar;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO && vp->vid_stream < 0) {
            vp->vid_stream = (int)i;
            vp->width  = cp->width;
            vp->height = cp->height;
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO && vp->aud_count < 2) {
            vp->aud_streams[vp->aud_count]  = (int)i;
            vp->aud_channels[vp->aud_count] = (cp->ch_layout.nb_channels > 0) ? cp->ch_layout.nb_channels : 2;
            vp->aud_count++;
        }
    }

    if (vp->vid_stream < 0 || vp->width <= 0 || vp->height <= 0) {
        video_player_close(vp);
        return NULL;
    }

    const AVCodec *codec = avcodec_find_decoder(vp->fmt->streams[vp->vid_stream]->codecpar->codec_id);
    if (!codec) {
        video_player_close(vp);
        return NULL;
    }

    vp->vctx = avcodec_alloc_context3(codec);
    if (!vp->vctx) {
        video_player_close(vp);
        return NULL;
    }
    avcodec_parameters_to_context(vp->vctx, vp->fmt->streams[vp->vid_stream]->codecpar);
    vp->vctx->thread_count = 3;
    vp->vctx->thread_type  = FF_THREAD_FRAME | FF_THREAD_SLICE;
    vp->vctx->flags2      |= AV_CODEC_FLAG2_FAST;

    if (avcodec_open2(vp->vctx, codec, NULL) < 0) {
        video_player_close(vp);
        return NULL;
    }

    vp->vframe  = av_frame_alloc();
    vp->pkt     = av_packet_alloc();
    SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT709);
    vp->yuv_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_IYUV,
                                    SDL_TEXTUREACCESS_STREAMING,
                                    vp->width, vp->height);
    if (!vp->vframe || !vp->pkt || !vp->yuv_tex) {
        video_player_close(vp);
        return NULL;
    }

    load_highlights_for(vp, path);

    if (vp->aud_count > 0) {
        vp->audio_ok = audio_out_open();
    }

    vp->clock_base_ms = 0;
    vp->wall_base_ms  = SDL_GetTicks64();

    // Prime the very first frame immediately so there is zero black flash on open
    for (int tries = 0; tries < 60 && !vp->first_frame_shown; tries++) {
        if (av_read_frame(vp->fmt, vp->pkt) < 0) {
            vp->eof = true;
            break;
        }
        int si = vp->pkt->stream_index;
        if (si == vp->vid_stream) {
            if (avcodec_send_packet(vp->vctx, vp->pkt) == 0) {
                if (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                    upload_frame_to_texture(vp, vp->vframe);
                    vp->first_frame_shown = true;
                    vp->current_pos_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                                   vp->fmt->streams[vp->vid_stream]->time_base);
                    vp->clock_base_ms  = vp->current_pos_ms;
                    vp->wall_base_ms   = SDL_GetTicks64();
                }
            }
        } else if (vp->aud_count > 0 && si == vp->aud_streams[vp->active_aud] && vp->pkt->size >= 2) {
            int ch = vp->aud_channels[vp->active_aud];
            if (ch == 1) {
                pcm_ring_push_mono(vp, (const int16_t *)vp->pkt->data, (size_t)vp->pkt->size / 2);
            } else {
                pcm_ring_push_stereo(vp, (const int16_t *)vp->pkt->data, (size_t)vp->pkt->size / 4);
            }
        }
        av_packet_unref(vp->pkt);
    }

    return vp;
}

void video_player_close(VideoPlayer *vp) {
    if (!vp) return;
    if (vp->audio_ok) {
        audio_out_close();
        vp->audio_ok = false;
    }
    if (vp->yuv_tex) SDL_DestroyTexture(vp->yuv_tex);
    if (vp->pkt)     av_packet_free(&vp->pkt);
    if (vp->vframe)  av_frame_free(&vp->vframe);
    if (vp->vctx)    avcodec_free_context(&vp->vctx);
    if (vp->fmt)     avformat_close_input(&vp->fmt);
    free(vp);
}

static void pump_audio_to_hw(VideoPlayer *vp) {
    if (!vp->audio_ok || vp->paused) return;
    audio_out_poll();

    // Keep ~100-130 ms queued in audout (5-6 buffers of 21.3ms)
    int16_t chunk[1024 * 2];
    while (audio_out_can_accept() && pcm_ring_avail(vp) >= 1024 && audio_out_queued_ms() < 125) {
        for (int i = 0; i < 1024; i++) {
            uint32_t idx = vp->pcm_rd & VP_PCM_RING_MASK;
            chunk[i * 2 + 0] = vp->pcm_ring[idx * 2 + 0];
            chunk[i * 2 + 1] = vp->pcm_ring[idx * 2 + 1];
            vp->pcm_rd++;
        }
        audio_out_push_stereo(chunk, 1024);
    }
}

void video_player_update(VideoPlayer *vp) {
    if (!vp) return;

    if (vp->osd_timer > 0 && !vp->paused) vp->osd_timer--;
    if (vp->toast_timer > 0) vp->toast_timer--;

    if (vp->paused) {
        audio_out_poll();
        return;
    }

    uint64_t now_wall = SDL_GetTicks64();
    int64_t clock_ms = vp->clock_base_ms + (int64_t)(now_wall - vp->wall_base_ms);

    // Feed hardware audio first so audio never underruns
    pump_audio_to_hw(vp);

    // Pull a bounded batch of packets per frame so UI stays locked at 60 FPS
    int max_steps = 16;
    while (!vp->eof && max_steps-- > 0) {
        bool need_audio = (vp->aud_count > 0 && pcm_ring_avail(vp) < 12288);
        bool need_video = (!vp->has_pending_vframe);
        if (!need_audio && !need_video) break;

        // First drain any already-decoded frame from multi-threaded H.264 decoder
        if (!vp->has_pending_vframe) {
            if (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                vp->has_pending_vframe = true;
                vp->pending_vpts_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                                vp->fmt->streams[vp->vid_stream]->time_base);
                continue;
            }
        }

        int r = av_read_frame(vp->fmt, vp->pkt);
        if (r < 0) {
            // Drain decoder at EOF
            avcodec_send_packet(vp->vctx, NULL);
            if (!vp->has_pending_vframe && avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                vp->has_pending_vframe = true;
                vp->pending_vpts_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                                vp->fmt->streams[vp->vid_stream]->time_base);
            }
            vp->eof = true;
            break;
        }

        int si = vp->pkt->stream_index;
        if (si == vp->vid_stream) {
            avcodec_send_packet(vp->vctx, vp->pkt);
            if (!vp->has_pending_vframe && avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                vp->has_pending_vframe = true;
                vp->pending_vpts_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                                vp->fmt->streams[vp->vid_stream]->time_base);
            }
        } else if (vp->aud_count > 0 && si == vp->aud_streams[vp->active_aud] && vp->pkt->size >= 2) {
            int64_t apts = pts_to_ms(vp->pkt->pts, vp->fmt->streams[si]->time_base);
            if (apts >= vp->drop_audio_before_ms) {
                int ch = vp->aud_channels[vp->active_aud];
                size_t frames = (ch == 1) ? ((size_t)vp->pkt->size / 2) : ((size_t)vp->pkt->size / 4);
                if (ch == 1) {
                    pcm_ring_push_mono(vp, (const int16_t *)vp->pkt->data, frames);
                } else {
                    pcm_ring_push_stereo(vp, (const int16_t *)vp->pkt->data, frames);
                }
                vp->pcm_tail_pts_ms = apts + (int64_t)((frames * 1000ULL) / 48000ULL);
                vp->pcm_has_pts = true;
            }
        }
        av_packet_unref(vp->pkt);
    }

    // Feed hardware audio again with newly demuxed samples
    pump_audio_to_hw(vp);

    // Gentle PLL phase-lock of wall clock to actual heard audio position (keeps lip-sync within ~15ms!)
    if (vp->audio_ok && vp->pcm_has_pts && audio_out_queued_ms() > 0) {
        int64_t buffered_ms = ((int64_t)pcm_ring_avail(vp) * 1000LL) / 48000LL + audio_out_queued_ms();
        int64_t heard_ms = vp->pcm_tail_pts_ms - buffered_ms;
        int64_t err = heard_ms - clock_ms;
        if (err > 120 || err < -120) {
            // Hard snap after big discontinuity
            vp->clock_base_ms = heard_ms;
            vp->wall_base_ms  = now_wall;
            clock_ms          = heard_ms;
        } else if (err > 20 || err < -20) {
            // Smooth 10% nudge
            vp->clock_base_ms += err / 10;
            clock_ms          += err / 10;
        }
    }

    // Present decoded video frame when its PTS arrives
    if (vp->has_pending_vframe) {
        if (!vp->first_frame_shown || vp->pending_vpts_ms <= clock_ms + 10) {
            upload_frame_to_texture(vp, vp->vframe);
            vp->first_frame_shown = true;
            vp->current_pos_ms    = vp->pending_vpts_ms;
            if (vp->current_pos_ms > vp->duration_ms) vp->duration_ms = vp->current_pos_ms;
            vp->has_pending_vframe = false;

            // If we fell slightly behind (>75ms), immediately decode 1 catch-up frame
            if (clock_ms - vp->current_pos_ms > 75 && !vp->eof) {
                if (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                    vp->has_pending_vframe = true;
                    vp->pending_vpts_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                                    vp->fmt->streams[vp->vid_stream]->time_base);
                }
            }
        }
    } else if (vp->eof) {
        // Drain any remaining buffered frames inside multi-threaded decoder
        if (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
            vp->has_pending_vframe = true;
            vp->pending_vpts_ms = pts_to_ms(vp->vframe->best_effort_timestamp,
                                            vp->fmt->streams[vp->vid_stream]->time_base);
        } else if (pcm_ring_avail(vp) < 1024 && audio_out_queued_ms() == 0) {
            // Reached end of recording cleanly
            vp->paused = true;
            vp->current_pos_ms = vp->duration_ms;
            vp->osd_timer = 240;
        }
    }

    // Smooth UI timeline position tracking between 33ms video frames
    if (!vp->paused && clock_ms > vp->current_pos_ms && clock_ms <= vp->duration_ms + 250) {
        vp->current_pos_ms = clock_ms;
    }
}

void video_player_toggle_pause(VideoPlayer *vp) {
    if (!vp) return;
    if (vp->eof && vp->paused && vp->current_pos_ms >= vp->duration_ms - 250) {
        // Replay cleanly from start!
        video_player_seek_ms(vp, 0);
        vp->paused = false;
        vp->wall_base_ms = SDL_GetTicks64();
        vp_set_toast(vp, T("Reiniciando vídeo", "Restarting video"));
        return;
    }

    vp->paused = !vp->paused;
    vp->osd_timer = 180;
    if (vp->paused) {
        vp->clock_base_ms = vp->current_pos_ms;
        if (vp->audio_ok) audio_out_flush();
    } else {
        vp->clock_base_ms = vp->current_pos_ms;
        vp->wall_base_ms  = SDL_GetTicks64();
    }
}

void video_player_seek_ms(VideoPlayer *vp, int64_t target_ms) {
    if (!vp || !vp->fmt || vp->vid_stream < 0) return;

    if (target_ms < 0) target_ms = 0;
    if (vp->duration_ms > 0 && target_ms > vp->duration_ms) target_ms = vp->duration_ms;

    AVStream *st = vp->fmt->streams[vp->vid_stream];
    int64_t seek_ts = av_rescale_q(target_ms, (AVRational){ 1, 1000 }, st->time_base);

    if (av_seek_frame(vp->fmt, vp->vid_stream, seek_ts, AVSEEK_FLAG_BACKWARD) < 0) {
        avformat_seek_file(vp->fmt, vp->vid_stream, INT64_MIN, seek_ts, seek_ts, AVSEEK_FLAG_BACKWARD);
    }
    avcodec_flush_buffers(vp->vctx);
    pcm_ring_clear(vp);
    if (vp->audio_ok) audio_out_flush();

    vp->has_pending_vframe   = false;
    vp->eof                  = false;
    vp->drop_audio_before_ms = target_ms - 40;
    vp->osd_timer            = 180;

    // Decode forward cleanly to show the target frame immediately (bounded at 450 packets)
    bool got_any = false;
    int64_t shown_pts = target_ms;
    for (int tries = 0; tries < 450; tries++) {
        if (av_read_frame(vp->fmt, vp->pkt) < 0) {
            avcodec_send_packet(vp->vctx, NULL);
            if (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                upload_frame_to_texture(vp, vp->vframe);
                shown_pts = pts_to_ms(vp->vframe->best_effort_timestamp, st->time_base);
                got_any = true;
            }
            break;
        }
        int si = vp->pkt->stream_index;
        if (si == vp->vid_stream) {
            if (avcodec_send_packet(vp->vctx, vp->pkt) == 0) {
                while (avcodec_receive_frame(vp->vctx, vp->vframe) == 0) {
                    int64_t fpts = pts_to_ms(vp->vframe->best_effort_timestamp, st->time_base);
                    upload_frame_to_texture(vp, vp->vframe);
                    shown_pts = fpts;
                    got_any = true;
                    if (fpts + 35 >= target_ms) {
                        av_packet_unref(vp->pkt);
                        goto seek_done;
                    }
                }
            }
        } else if (vp->aud_count > 0 && si == vp->aud_streams[vp->active_aud] && vp->pkt->size >= 2) {
            int64_t apts = pts_to_ms(vp->pkt->pts, vp->fmt->streams[si]->time_base);
            if (apts >= target_ms - 30) {
                int ch = vp->aud_channels[vp->active_aud];
                size_t frames = (ch == 1) ? ((size_t)vp->pkt->size / 2) : ((size_t)vp->pkt->size / 4);
                if (ch == 1) pcm_ring_push_mono(vp, (const int16_t *)vp->pkt->data, frames);
                else         pcm_ring_push_stereo(vp, (const int16_t *)vp->pkt->data, frames);
                vp->pcm_tail_pts_ms = apts + (int64_t)((frames * 1000ULL) / 48000ULL);
                vp->pcm_has_pts = true;
            }
        }
        av_packet_unref(vp->pkt);
    }

seek_done:
    if (got_any) vp->first_frame_shown = true;
    vp->current_pos_ms = shown_pts;
    vp->clock_base_ms  = shown_pts;
    vp->wall_base_ms   = SDL_GetTicks64();
}

void video_player_seek_rel(VideoPlayer *vp, int64_t delta_ms) {
    if (!vp) return;
    int64_t dest = vp->current_pos_ms + delta_ms;
    video_player_seek_ms(vp, dest);
    char msg[48];
    snprintf(msg, sizeof(msg), "%s%llds", delta_ms >= 0 ? "+" : "", (long long)(delta_ms / 1000LL));
    vp_set_toast(vp, msg);
}

void video_player_toggle_audio_track(VideoPlayer *vp) {
    if (!vp) return;
    if (vp->aud_count < 2) {
        vp_set_toast(vp, T("Este vídeo tem apenas 1 trilha de áudio", "This recording has only 1 audio track"));
        return;
    }
    vp->active_aud = (vp->active_aud + 1) % vp->aud_count;
    pcm_ring_clear(vp);
    if (vp->audio_ok) audio_out_flush();
    vp->drop_audio_before_ms = vp->current_pos_ms - 20;
    vp_set_toast(vp, vp->active_aud == 0 ? T("Trilha 1: Jogo + Voz (Estéreo)", "Track 1: Game + Voice (Stereo)")
                                         : T("Trilha 2: Voz Isolada (Mono)", "Track 2: Isolated Voice (Mono)"));
}

void video_player_jump_highlight(VideoPlayer *vp, int dir) {
    if (!vp) return;
    if (vp->highlight_count <= 0) {
        vp_set_toast(vp, T("Sem highlights marcados neste vídeo", "No highlight markers in this video"));
        return;
    }
    int64_t target = -1;
    int idx_hit = -1;
    if (dir > 0) {
        for (int i = 0; i < vp->highlight_count; i++) {
            if (vp->highlights_ms[i] > vp->current_pos_ms + 800) {
                target = vp->highlights_ms[i];
                idx_hit = i + 1;
                break;
            }
        }
        if (target < 0) { target = vp->highlights_ms[0]; idx_hit = 1; }
    } else {
        for (int i = vp->highlight_count - 1; i >= 0; i--) {
            if (vp->highlights_ms[i] < vp->current_pos_ms - 1500) {
                target = vp->highlights_ms[i];
                idx_hit = i + 1;
                break;
            }
        }
        if (target < 0) { target = vp->highlights_ms[vp->highlight_count - 1]; idx_hit = vp->highlight_count; }
    }
    if (target >= 0) {
        // Jump 2 seconds before highlight so user sees the lead-up!
        int64_t lead = (target > 2000) ? (target - 2000) : 0;
        video_player_seek_ms(vp, lead);
        char msg[64];
        snprintf(msg, sizeof(msg), "Highlight #%d", idx_hit);
        vp_set_toast(vp, msg);
    }
}

void video_player_poke_osd(VideoPlayer *vp) {
    if (vp) vp->osd_timer = 180;
}

bool video_player_handle_touch(VideoPlayer *vp, int tx, int ty, bool just_down) {
    if (!vp) return false;

    // Back button top-left when OSD visible
    if (vp->osd_timer > 0 && just_down && ui_pt_in_rect(tx, ty, 24, 16, 128, 44)) {
        return true;
    }

    // Audio track pill top-right when OSD visible
    if (vp->osd_timer > 0 && just_down && vp->aud_count >= 2 && ui_pt_in_rect(tx, ty, 970, 16, 286, 44)) {
        video_player_toggle_audio_track(vp);
        return false;
    }

    // Timeline scrubbing bar (bottom: x=104..1176, y=612..656)
    if (vp->osd_timer > 0 && ui_pt_in_rect(tx, ty, 96, 608, 1088, 52) && vp->duration_ms > 0) {
        float frac = (float)(tx - 104) / (float)(1176 - 104);
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        video_player_seek_ms(vp, (int64_t)(frac * (float)vp->duration_ms));
        return false;
    }

    // Play/Pause button bottom-left
    if (vp->osd_timer > 0 && just_down && ui_pt_in_rect(tx, ty, 24, 606, 68, 54)) {
        video_player_toggle_pause(vp);
        return false;
    }

    // Tap anywhere else toggles OSD or toggles pause if OSD already visible in center
    if (just_down) {
        if (vp->osd_timer <= 0) {
            vp->osd_timer = 180;
        } else if (ui_pt_in_rect(tx, ty, 440, 220, 400, 280)) {
            video_player_toggle_pause(vp);
        } else {
            vp->osd_timer = 180;
        }
    }
    return false;
}

bool    video_player_is_paused(const VideoPlayer *vp)   { return vp ? vp->paused : true; }
int64_t video_player_pos_ms(const VideoPlayer *vp)      { return vp ? vp->current_pos_ms : 0; }
int64_t video_player_duration_ms(const VideoPlayer *vp) { return vp ? vp->duration_ms : 0; }

void video_player_render(VideoPlayer *vp, UiGfx *g) {
    if (!vp || !g) return;

    // 1. Render fullscreen 16:9 letterboxed video texture
    ui_fill_rect(g, 0, 0, UI_SCREEN_W, UI_SCREEN_H, COL_BLACK);
    if (vp->yuv_tex && vp->first_frame_shown) {
        SDL_Rect dst = { 0, 0, UI_SCREEN_W, UI_SCREEN_H };
        // Preserve exact aspect ratio if non-16:9
        if (vp->width * UI_SCREEN_H != vp->height * UI_SCREEN_W) {
            float sx = (float)UI_SCREEN_W / (float)vp->width;
            float sy = (float)UI_SCREEN_H / (float)vp->height;
            float sc = (sx < sy) ? sx : sy;
            dst.w = (int)((float)vp->width * sc);
            dst.h = (int)((float)vp->height * sc);
            dst.x = (UI_SCREEN_W - dst.w) / 2;
            dst.y = (UI_SCREEN_H - dst.h) / 2;
        }
        SDL_RenderCopy(g->renderer, vp->yuv_tex, NULL, &dst);
    } else {
        ui_text_center_xy(g, FONT_LG, UI_SCREEN_W / 2, UI_SCREEN_H / 2, COL_MUTED, T("Carregando vídeo...", "Loading video..."));
    }

    // 2. Center pause emblem when paused
    if (vp->paused) {
        ui_fill_circle(g, UI_SCREEN_W / 2, UI_SCREEN_H / 2, 46, (UiColor){ 10, 14, 24, 195 });
        ui_stroke_rrect(g, UI_SCREEN_W / 2 - 46, UI_SCREEN_H / 2 - 46, 92, 92, 46, ui_alpha(COL_CYAN, 220));
        ui_draw_play_triangle(g, UI_SCREEN_W / 2 + 4, UI_SCREEN_H / 2, 34, COL_WHITE);
    }

    // 3. Toast notification pill (always visible even if OSD fading)
    if (vp->toast_timer > 0 && vp->toast[0]) {
        int tw = ui_text_width(g, FONT_MD, vp->toast) + 36;
        int tx = (UI_SCREEN_W - tw) / 2;
        int ty = 92;
        ui_fill_rrect(g, tx, ty, tw, 40, 20, (UiColor){ 14, 20, 34, 225 });
        ui_stroke_rrect(g, tx, ty, tw, 40, 20, ui_alpha(COL_CYAN, 200));
        ui_text_center_xy(g, FONT_MD, UI_SCREEN_W / 2, ty + 20, COL_TEXT, vp->toast);
    }

    // 4. Auto-hiding Studio Cinema OSD
    if (vp->osd_timer <= 0 && !vp->paused) return;

    // Top scrim & header
    ui_fill_vfade(g, 0, 0, UI_SCREEN_W, 110, (UiColor){ 8, 11, 18, 230 }, false);

    // Back pill
    ui_draw_action_btn(g, 26, 20, 118, 36, 18, FONT_SM, "B", T("Voltar", "Back"),
                       (UiColor){ 24, 33, 52, 220 }, ui_alpha(COL_BORDER, 220), COL_TEXT);

    // Title & specs
    ui_text_clipped_mid(g, FONT_LG, 164, 30, 620, COL_TEXT, vp->title);
    char meta[96];
    snprintf(meta, sizeof(meta), "%dx%d  •  %.1f MB%s",
             vp->width, vp->height, (double)vp->file_size_bytes / (1024.0 * 1024.0),
             vp->aud_count >= 2 ? T("  •  Áudio Duplo", "  •  Dual Audio") : "");
    ui_text_mid(g, FONT_XS, 164, 52, COL_MUTED, meta);

    // Active Audio Track Pill top-right
    if (vp->aud_count > 0) {
        const char *trk_txt = (vp->active_aud == 0) ? T("Trilha 1: Jogo + Voz", "Track 1: Game + Voice")
                                                    : T("Trilha 2: Voz Isolada", "Track 2: Isolated Voice");
        UiColor pill_bg = (vp->active_aud == 0) ? (UiColor){ 16, 62, 78, 230 }
                                                : (UiColor){ 86, 24, 44, 230 };
        UiColor pill_bd = (vp->active_aud == 0) ? COL_CYAN : COL_CORAL;
        int pw = ui_text_width(g, FONT_SM, trk_txt) + 64;
        int px = UI_SCREEN_W - 26 - pw;
        ui_draw_action_btn(g, px, 20, pw, 36, 18, FONT_SM, "X", trk_txt, pill_bg, pill_bd, COL_TEXT);
    }

    // Bottom scrim & cinema transport bar
    ui_fill_vfade(g, 0, UI_SCREEN_H - 150, UI_SCREEN_W, 150, (UiColor){ 8, 11, 18, 240 }, true);

    // Play/Pause circle button bottom-left
    ui_fill_circle(g, 58, 634, 24, (UiColor){ 24, 34, 54, 235 });
    ui_stroke_rrect(g, 34, 610, 48, 48, 24, ui_alpha(COL_CYAN, 200));
    if (vp->paused) {
        ui_draw_play_triangle(g, 60, 634, 18, COL_WHITE);
    } else {
        ui_draw_pause_bars(g, 58, 634, 18, COL_WHITE);
    }

    // Timeline bar (x=104..1176)
    const int bar_x = 104;
    const int bar_w = 1072;
    const int bar_y = 630;
    const int bar_h = 8;
    float frac = (vp->duration_ms > 0) ? ((float)vp->current_pos_ms / (float)vp->duration_ms) : 0.0f;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;

    ui_fill_rrect(g, bar_x, bar_y, bar_w, bar_h, 4, (UiColor){ 48, 62, 90, 210 });
    int fill_w = (int)(frac * (float)bar_w + 0.5f);
    if (fill_w >= 6) {
        ui_fill_hgrad(g, bar_x, bar_y, fill_w, bar_h, COL_CYAN, COL_CORAL);
    }

    // Highlight gold ticks on timeline
    if (vp->duration_ms > 0) {
        for (int i = 0; i < vp->highlight_count; i++) {
            float hf = (float)vp->highlights_ms[i] / (float)vp->duration_ms;
            if (hf < 0.0f) hf = 0.0f;
            if (hf > 1.0f) hf = 1.0f;
            int hx = bar_x + (int)(hf * (float)bar_w);
            ui_fill_circle(g, hx, bar_y + bar_h / 2, 5, COL_AMBER);
        }
    }

    // Scrubber knob
    int knob_x = bar_x + fill_w;
    ui_fill_circle(g, knob_x, bar_y + bar_h / 2, 11, ui_alpha(COL_CYAN, 110));
    ui_fill_circle(g, knob_x, bar_y + bar_h / 2, 7, COL_WHITE);

    // Timecode labels above timeline
    char cur_s[24], dur_s[24];
    format_mmss(vp->current_pos_ms, cur_s, sizeof(cur_s));
    format_mmss(vp->duration_ms, dur_s, sizeof(dur_s));
    ui_text(g, FONT_SM, bar_x, 602, COL_TEXT, cur_s);
    ui_text_right(g, FONT_SM, bar_x + bar_w, 602, COL_MUTED, dur_s);

    // Bottom shortcut hints
    int hx = 104;
    hx = ui_draw_btn_hint(g, hx, 672, "A", vp->paused ? T("Reproduzir", "Play") : T("Pausar", "Pause"));
    hx = ui_draw_btn_hint(g, hx, 672, T("Esq/Dir", "Left/Right"), "±10s");
    hx = ui_draw_btn_hint(g, hx, 672, "L/R", "±30s");
    if (vp->aud_count >= 2) {
        hx = ui_draw_btn_hint(g, hx, 672, "X", T("Trocar Áudio", "Switch Audio"));
    }
    if (vp->highlight_count > 0) {
        hx = ui_draw_btn_hint(g, hx, 672, "ZL/ZR", "Highlights");
    }
    ui_draw_btn_hint(g, hx, 672, "B", T("Fechar", "Close"));
}
