#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GRCD_NOT_INITIALIZED 0x3E8D4
#define GRCD_VIDEO_BUF_SIZE  0x54000 // 336 KB (matches SysDVR VbufSz - never drops complex IDR keyframes!)
#define GRCD_AUDIO_BUF_SIZE  0x1000  // 4 KB (exact 1024 stereo frames @ 48 kHz = 21.33 ms, matches SysDVR AbufSz!)

typedef struct {
    Service video_svc;
    Service audio_svc;
    Mutex   begin_mutex;
    bool    begin_called;
    bool    sessions_open;
} StudioGrcd;

void   studio_grcd_init(StudioGrcd *g);
Result studio_grcd_open(StudioGrcd *g);
void   studio_grcd_close(StudioGrcd *g);

// Safe transfer wrapper: automatically handles lazy single-shot grcdServiceBegin on 0x3E8D4.
Result studio_grcd_transfer_video(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us);
Result studio_grcd_transfer_audio(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us);

#ifdef __cplusplus
}
#endif
