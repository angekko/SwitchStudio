#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define LIVE_PORT   "ss:live"
#define LIVE_MAGIC  0x53534C32u
#define LIVE_ARM_MS 600000

enum {
    L_QUERY = 0,
    L_SET,
    L_CLEAR,
    L_ARM,
    L_CANCEL,
    L_TEST,
    L_SET_TARGET
};

enum {
    L_PLAT_YOUTUBE = 0,
    L_PLAT_TWITCH  = 1,
    L_PLAT_KICK    = 2,
    L_PLAT_CUSTOM  = 3,
    L_PLAT_COUNT
};

enum {
    L_OFF = 0,
    L_WAIT,
    L_TLS,
    L_AUTH,
    L_IDR,
    L_ON,
    L_RETRY,
    L_FINISH,
    L_ERROR,
    L_CHECK,
    L_PASSED
};

typedef struct {
    uint32_t magic;
    uint32_t action;
    uint32_t platform;
    char     key[104];
    char     url[104];
} LiveRequest;

typedef struct {
    uint32_t magic, result, has_key, armed, state, error, frames, audio, retries, dropped, peak_kb, platform;
} LiveReply;

_Static_assert(sizeof(LiveRequest) == 220, "LiveRequest must fit inline in HIPC TLS");
_Static_assert((sizeof(LiveRequest) % 4) == 0, "LiveRequest must be 4-byte aligned");
_Static_assert((sizeof(LiveReply) % 4) == 0, "LiveReply must be 4-byte aligned");

typedef struct {
    bool     use_tls;
    char     host[80];
    uint16_t port;
    char     app[48];
    char     tc_url[144];
} RtmpEndpoint;

static inline void live_wipe(void *buf, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)buf;
    while (n--) *p++ = 0;
}

static inline bool key_valid(const char *s) {
    if (!s) return false;
    for (size_t i = 0; i < 104; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!c) return i >= 4;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' ||
                  c == '.' || c == '?' || c == '=' || c == '&' || c == '/';
        if (!ok) return false;
    }
    return false;
}

static inline const char *live_platform_name(unsigned plat) {
    switch (plat) {
        case L_PLAT_YOUTUBE: return "YouTube";
        case L_PLAT_TWITCH:  return "Twitch";
        case L_PLAT_KICK:    return "Kick";
        case L_PLAT_CUSTOM:  return "Custom RTMP";
        default:             return "YouTube";
    }
}

static inline const char *live_platform_slug(unsigned plat) {
    switch (plat) {
        case L_PLAT_YOUTUBE: return "youtube";
        case L_PLAT_TWITCH:  return "twitch";
        case L_PLAT_KICK:    return "kick";
        case L_PLAT_CUSTOM:  return "custom";
        default:             return "youtube";
    }
}

static inline bool live_platform_needs_url(unsigned plat) {
    return plat == L_PLAT_KICK || plat == L_PLAT_CUSTOM;
}

// Parses "rtmps://host[:port]/app", "rtmp://host[:port]/app", or bare "host[:port]/app" (defaults to rtmps)
static inline bool rtmp_url_parse(const char *raw, RtmpEndpoint *out) {
    if (!raw || !out) return false;
    memset(out, 0, sizeof(*out));

    const char *p = raw;
    while (*p == ' ' || *p == '\t') p++;

    bool tls = true;
    uint16_t def_port = 443;
    if (strncmp(p, "rtmps://", 8) == 0) {
        tls = true;
        def_port = 443;
        p += 8;
    } else if (strncmp(p, "rtmp://", 7) == 0) {
        tls = false;
        def_port = 1935;
        p += 7;
    } else if (strstr(p, "://") != NULL) {
        return false; // Reject non-RTMP schemes
    }

    // Extract host[:port] up to '/'
    const char *slash = strchr(p, '/');
    size_t hp_len = slash ? (size_t)(slash - p) : strlen(p);
    if (hp_len < 3 || hp_len >= sizeof(out->host) + 8) return false;

    const char *colon = NULL;
    for (size_t i = 0; i < hp_len; i++) {
        if (p[i] == ':') { colon = p + i; break; }
    }

    size_t host_len = colon ? (size_t)(colon - p) : hp_len;
    if (host_len < 3 || host_len >= sizeof(out->host)) return false;
    for (size_t i = 0; i < host_len; i++) {
        unsigned char c = (unsigned char)p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-';
        if (!ok) return false;
    }
    memcpy(out->host, p, host_len);
    out->host[host_len] = '\0';

    uint32_t port = def_port;
    if (colon) {
        const char *pp = colon + 1;
        size_t plen = hp_len - host_len - 1;
        if (plen == 0 || plen > 5) return false;
        port = 0;
        for (size_t i = 0; i < plen; i++) {
            if (pp[i] < '0' || pp[i] > '9') return false;
            port = port * 10u + (uint32_t)(pp[i] - '0');
        }
        if (port < 1 || port > 65535) return false;
    }

    // Extract app path (default "app" if omitted, trim trailing slashes/spaces)
    const char *ap = slash ? (slash + 1) : "app";
    size_t alen = strlen(ap);
    while (alen > 0 && (ap[alen - 1] == '/' || ap[alen - 1] == ' ' || ap[alen - 1] == '\r' || ap[alen - 1] == '\n')) {
        alen--;
    }
    if (alen == 0) {
        ap = "app";
        alen = 3;
    }
    if (alen >= sizeof(out->app)) return false;
    for (size_t i = 0; i < alen; i++) {
        unsigned char c = (unsigned char)ap[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '/' || c == '.';
        if (!ok) return false;
    }
    memcpy(out->app, ap, alen);
    out->app[alen] = '\0';

    out->use_tls = tls;
    out->port    = (uint16_t)port;
    snprintf(out->tc_url, sizeof(out->tc_url), "%s://%s:%u/%s",
             tls ? "rtmps" : "rtmp", out->host, (unsigned)out->port, out->app);
    return true;
}

static inline bool live_resolve_endpoint(unsigned platform, const char *custom_url, RtmpEndpoint *out) {
    if (!out) return false;
    if (platform == L_PLAT_YOUTUBE) {
        return rtmp_url_parse("rtmps://a.rtmps.youtube.com:443/live2", out);
    }
    if (platform == L_PLAT_TWITCH) {
        return rtmp_url_parse("rtmps://ingest.global-contribute.live-video.net:443/app", out);
    }
    return rtmp_url_parse(custom_url, out);
}
