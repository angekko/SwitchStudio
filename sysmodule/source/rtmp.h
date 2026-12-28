#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Only the publishing thread owns the protocol state. I/O must be bounded.
typedef struct {
    bool (*read)(void *dst, size_t n);
    bool (*write)(const void *src, size_t n);
    int  (*pending)(void);
    uint64_t (*clock_ms)(void);
    void (*random)(void *buf, size_t n);
} RtmpIo;

typedef struct { const void *p; size_t n; } Span;
enum { RTMP_OK = 0, RTMP_HELLO, RTMP_CONNECT, RTMP_CREATE, RTMP_PUBLISH, RTMP_REJECTED };

int  rtmp_open(const RtmpIo *io, const char *app, const char *tc_url, const char *key);
bool rtmp_pump(void);
bool rtmp_send(uint8_t kind, uint32_t ms, const Span *parts, size_t count);
void rtmp_cleanup(void);
void rtmp_set_video_rate(unsigned fps, unsigned kbps); // Announced to the platform in the next rtmp_open()
