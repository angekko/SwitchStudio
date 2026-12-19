#pragma once
#include <stddef.h>
#include <stdint.h>

// Cargas de mídia AVC/AAC de RTMP clássico, sem o cabeçalho do transporte.
int live_init(void);
void live_close(void);
size_t live_used(void);
size_t live_audio(const int16_t *pcm, uint8_t *out);
size_t live_video_header(const uint8_t *sps, size_t ns, const uint8_t *pps,
                         size_t np, uint8_t *out);
size_t live_audio_header(uint8_t *out);
size_t live_video_prefix(uint8_t nal_type, size_t nal_bytes, uint8_t *out);
