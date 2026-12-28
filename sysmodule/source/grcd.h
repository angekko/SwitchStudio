#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GRCD_NOT_INITIALIZED 0x3E8D4
#define GRCD_FRAME_TOO_BIG   0xCD4   // The picture did not fit in our buffer and was thrown away
#define GRCD_VIDEO_BUF_SIZE  0x60000 // 384 KB (biggest picture measured on a console: 343,876 bytes)
#define GRCD_VIDEO_BUF_MAX   0x80000 // 512 KB, used at 60 fps, where the bit rate is higher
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
// Each call hands over exactly one unit. The recorder never queues: anything it produces while nobody is
// waiting here is lost, and out_lost tells how many were lost since the previous successful call.
Result studio_grcd_transfer_video(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us, u32 *out_lost);
Result studio_grcd_transfer_audio(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us, u32 *out_lost);

#ifdef __cplusplus
}
#endif
