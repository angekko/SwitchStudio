#pragma once
#include "live_control.h"
#include <stdio.h>
#include <switch.h>

#define LIVE_BYTES (1024 * 1024)

Result   yt_setup(uint8_t *queue);
void     yt_set_default_target(unsigned platform, const char *custom_url);
void     yt_control(bool busy);
bool     yt_armed(void);
bool     yt_busy(void);
bool     yt_start(void);
bool     yt_finished(void);
void     yt_stop(void);
unsigned yt_state(void);
void     yt_stats(FILE *file);
void     yt_video(const uint8_t *nal, size_t len, uint64_t ms,
                  const uint8_t *sps, size_t ns, const uint8_t *pps, size_t np);
void     yt_audio(const int16_t *pcm, size_t frames, uint64_t ms);
void     yt_fail(unsigned error);
