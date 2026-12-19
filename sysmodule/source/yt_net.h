#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "rtmp.h"

extern const RtmpIo yt_io;
int      yt_connect(const char *host, uint16_t port, bool use_tls);
void     yt_disconnect(void);
uint32_t yt_result(void);
bool     yt_cancelled(void);
