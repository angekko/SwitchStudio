#include "rtmp.h"
#include <string.h>

// RTMP v3, AMF0 (YouTube, Twitch, Kick & generic RTMP/RTMPS).
// All inbound data is untrusted and never echoed to logs.
enum { OUT_CHUNK = 8192, CHANNELS = 8, CMD_MAX = 3072 };

typedef struct {
    uint32_t id, len, got;
    uint8_t  type;
    bool     extended;
    uint8_t  data[CMD_MAX];
} Rx;

static struct {
    RtmpIo   io;
    uint32_t chunk, in_chunk, stream, received, acked, window;
    bool     connected, published, rejected;
    Rx       rx[CHANNELS];
    uint8_t  wire[OUT_CHUNK + 18];
} r;

static uint32_t be(const uint8_t *p, unsigned n) {
    uint32_t x = 0;
    while (n--) x = x * 256u + *p++;
    return x;
}

static void put(uint8_t *p, unsigned n, uint32_t x) {
    while (n) { p[--n] = (uint8_t)x; x >>= 8; }
}

static bool message(uint8_t cs, uint8_t type, uint32_t stream, uint32_t ts,
                    const Span *parts, size_t count) {
    size_t len = 0;
    for (size_t i = 0; i < count; i++) {
        if (parts[i].n > 0xffffff - len) return false;
        len += parts[i].n;
    }
    uint8_t *w = r.wire;
    bool ext = ts >= 0xffffff;
    w[0] = cs;
    put(w + 1, 3, ext ? 0xffffff : ts);
    put(w + 4, 3, len);
    w[7] = type;
    for (int i = 0; i < 4; i++) w[8 + i] = (uint8_t)(stream >> (8 * i));
    size_t pos = 12, seg = 0, off = 0;
    while (len) {
        if (ext) { put(w + pos, 4, ts); pos += 4; }
        size_t todo = len < r.chunk ? len : r.chunk;
        len -= todo;
        while (todo) {
            if (seg >= count) return false;
            size_t n = parts[seg].n - off;
            if (n > todo) n = todo;
            if (n) memcpy(w + pos, (const uint8_t *)parts[seg].p + off, n);
            pos += n; off += n; todo -= n;
            if (off == parts[seg].n) { seg++; off = 0; }
        }
        if (!r.io.write(w, pos)) return false;
        w[0] = 0xc0 | cs; pos = 1;
    }
    return true;
}

static bool control(uint8_t type, uint32_t value) {
    uint8_t b[4];
    put(b, 4, value);
    return message(2, type, 0, 0, &(Span){ b, 4 }, 1);
}

bool rtmp_send(uint8_t kind, uint32_t ms, const Span *parts, size_t count) {
    return r.published && message(kind == 8 ? 4 : 6, kind, r.stream, ms, parts, count);
}

typedef struct { uint8_t data[1024]; size_t len; bool bad; } Amf;

static void raw(Amf *a, const void *p, size_t n) {
    if (a->bad || n > sizeof(a->data) - a->len) { a->bad = true; return; }
    memcpy(a->data + a->len, p, n);
    a->len += n;
}
static void byte(Amf *a, uint8_t c) { raw(a, &c, 1); }
static void name(Amf *a, const char *s) {
    size_t n = strlen(s);
    byte(a, (uint8_t)(n >> 8)); byte(a, (uint8_t)n); raw(a, s, n);
}
static void str(Amf *a, const char *s) { byte(a, 2); name(a, s); }
static void num(Amf *a, double d) {
    uint64_t bits; memcpy(&bits, &d, 8);
    byte(a, 0);
    for (int k = 7; k >= 0; k--) byte(a, (uint8_t)(bits >> (8 * k)));
}
static void prop(Amf *a, const char *s, double n) { name(a, s); num(a, n); }
static void endobj(Amf *a) { byte(a, 0); byte(a, 0); byte(a, 9); }

static bool connect_cmd(const char *app, const char *tc_url) {
    Amf a = {0};
    str(&a, "connect"); num(&a, 1);
    byte(&a, 3);
    name(&a, "app");      str(&a, app);
    name(&a, "type");     str(&a, "nonprivate");
    name(&a, "tcUrl");    str(&a, tc_url);
    name(&a, "flashVer"); str(&a, "FMLE/3.0 (compatible; SwitchStudio/3.2)");
    prop(&a, "capabilities", 15);
    prop(&a, "audioCodecs", 1024);
    prop(&a, "videoCodecs", 128);
    prop(&a, "objectEncoding", 0);
    endobj(&a);
    return !a.bad && message(3, 20, 0, 0, &(Span){ a.data, a.len }, 1);
}

static bool command(const char *cmd, int tx, const char *key, bool publish) {
    Amf a = {0};
    str(&a, cmd); num(&a, tx);
    byte(&a, 5);
    if (key) str(&a, key);
    if (publish) str(&a, "live");
    bool ok = !a.bad && message(publish ? 8 : 3, 20, publish ? r.stream : 0, 0, &(Span){ a.data, a.len }, 1);
    if (key) {
        volatile uint8_t *b = a.data;
        for (size_t i = 0; i < a.len; i++) b[i] = 0;
        b = r.wire;
        for (size_t i = 0; i < sizeof r.wire; i++) b[i] = 0;
    }
    return ok;
}

static unsigned meta_fps = 30, meta_kbps = 4450;
void rtmp_set_video_rate(unsigned fps, unsigned kbps) { meta_fps = fps; meta_kbps = kbps; }

static bool metadata(void) {
    Amf a = {0};
    str(&a, "@setDataFrame"); str(&a, "onMetaData"); byte(&a, 3);
    prop(&a, "width", 1280); prop(&a, "height", 720); prop(&a, "framerate", meta_fps);
    prop(&a, "videocodecid", 7); prop(&a, "videodatarate", meta_kbps);
    prop(&a, "audiocodecid", 10); prop(&a, "audiodatarate", 128);
    prop(&a, "audiosamplerate", 48000); prop(&a, "audiosamplesize", 16);
    name(&a, "stereo"); byte(&a, 1); byte(&a, 1);
    name(&a, "encoder"); str(&a, "SwitchStudio Live");
    endobj(&a);
    return !a.bad && message(5, 18, r.stream, 0, &(Span){ a.data, a.len }, 1);
}

static bool take(void *p, size_t n) {
    if (!n) return true;
    if (!r.io.read(p, n)) return false;
    r.received += (uint32_t)n;
    return true;
}

static double number(const uint8_t *p) {
    uint64_t b = ((uint64_t)be(p, 4) << 32) | be(p + 4, 4);
    double d; memcpy(&d, &b, 8); return d;
}

static bool code(const uint8_t *p, size_t n, const char *s) {
    size_t m = strlen(s);
    for (size_t i = 0; i + 9 + m <= n; i++) {
        if (!memcmp(p + i, "\0\4code\2", 7) && be(p + i + 7, 2) == m && !memcmp(p + i + 9, s, m)) return true;
    }
    return false;
}

static bool status(const uint8_t *p, size_t n) {
    if (n < 3 || *p != 2) return true;
    size_t z = be(p + 1, 2);
    if (n < 3 + z) return false;
    if (n < 3 + z + 9 || p[3 + z] != 0) return true;
    const uint8_t *method = p + 3;
    double tx = number(method + z + 1);
    p += 3 + z + 9; n -= 3 + z + 9;
    if (z == 7 && !memcmp(method, "_result", 7)) {
        if (tx == 1) r.connected = true;
        if (tx == 4) {
            if (n < 10 || (p[0] != 5 && p[0] != 6) || p[1] != 0) return false;
            double id = number(p + 2);
            if (!(id >= 1 && id <= 4294967295.0)) return false;
            r.stream = (uint32_t)id;
        }
    } else if (z == 6 && !memcmp(method, "_error", 6)) {
        if (tx != 2 && tx != 3) r.rejected = true;
    } else if (z == 8 && !memcmp(method, "onStatus", 8)) {
        if (code(p, n, "NetStream.Publish.Start")) r.published = true;
        else if (code(p, n, "NetStream.Publish.BadName") || code(p, n, "NetStream.Publish.Denied") ||
                 code(p, n, "NetStream.Publish.Rejected") || code(p, n, "NetStream.Failed") ||
                 code(p, n, "NetConnection.Connect.Rejected") || code(p, n, "NetStream.Unpublish.Success")) {
            r.rejected = true;
        }
    }
    return !r.rejected;
}

static bool dispatch(Rx *c) {
    uint8_t *p = c->data;
    uint32_t n = c->len;
    switch (c->type) {
        case 1:
            if (n != 4) return false;
            r.in_chunk = be(p, 4);
            return r.in_chunk > 0 && r.in_chunk <= 0x7fffffff;
        case 2:
            if (n != 4) return false;
            for (int i = 0; i < CHANNELS; i++) if (r.rx[i].id == be(p, 4)) r.rx[i].got = 0;
            break;
        case 4:
            if (n >= 6 && be(p, 2) == 6) {
                p[1] = 7;
                return message(2, 4, 0, 0, &(Span){ p, 6 }, 1);
            }
            break;
        case 5: if (n == 4) r.window = be(p, 4); break;
        case 6: if (n >= 4) return control(5, be(p, 4)); break;
        case 17: if (n && !*p) return status(p + 1, n - 1); break;
        case 20: return status(p, n);
    }
    return true;
}

static bool receive_chunk(void) {
    uint8_t h[12] = {0};
    if (!take(h, 1)) return false;
    uint32_t fmt = h[0] >> 6, id = h[0] & 63;
    if (id < 2) {
        if (!take(h, id + 1)) return false;
        id = 64u + h[0] + (id ? h[1] * 256u : 0);
    }
    Rx *c = NULL;
    for (int i = 0; i < CHANNELS; i++) {
        if (r.rx[i].id == id || !r.rx[i].id) { c = &r.rx[i]; break; }
    }
    if (!c || (!c->id && fmt) || (fmt != 3 && c->got)) return false;
    c->id = id;
    const uint8_t widths[] = { 11, 7, 3, 0 };
    if (!take(h, widths[fmt])) return false;
    if (fmt < 3) c->extended = be(h, 3) == 0xffffff;
    if (fmt < 2) { c->len = be(h + 3, 3); c->type = h[6]; }
    if (c->extended && !take(h, 4)) return false;
    if (c->len > sizeof c->data || c->got > c->len) return false;
    uint32_t n = c->len - c->got;
    if (n > r.in_chunk) n = r.in_chunk;
    if (!take(c->data + c->got, n)) return false;
    c->got += n;
    if (c->got == c->len) { c->got = 0; if (!dispatch(c)) return false; }
    if (r.window && r.received - r.acked >= r.window / 2) {
        r.acked = r.received;
        return control(3, r.acked);
    }
    return true;
}

bool rtmp_pump(void) {
    for (int i = 0; i < 12; i++) {
        int ready = r.io.pending();
        if (ready <= 0) return ready == 0;
        if (!receive_chunk()) return false;
    }
    return true;
}

static bool wait_for(int stage) {
    uint64_t start = r.io.clock_ms();
    while (r.io.clock_ms() - start < 12000) {
        if (!receive_chunk()) return false;
        if (stage == 1 ? r.connected : stage == 2 ? r.stream != 0 : r.published) return true;
    }
    return false;
}

int rtmp_open(const RtmpIo *io, const char *app, const char *tc_url, const char *key) {
    if (!io || !app || !tc_url) return RTMP_CONNECT;
    memset(&r, 0, sizeof r);
    r.io = *io; r.chunk = 128; r.in_chunk = 128;
    uint8_t *c = r.wire, *s = c + 1537;
    c[0] = 3; io->random(c + 9, 1528);
    if (!io->write(c, 1537) || !take(s, 1537) || s[0] != 3) return RTMP_HELLO;
    put(s + 5, 4, 0);
    if (!io->write(s + 1, 1536) || !take(s, 1536) || memcmp(c + 9, s + 8, 1528)) return RTMP_HELLO;
    if (!control(1, OUT_CHUNK)) return RTMP_CONNECT;
    r.chunk = OUT_CHUNK;
    if (!connect_cmd(app, tc_url) || !wait_for(1)) return RTMP_CONNECT;
    if (key && (!command("releaseStream", 2, key, false) || !command("FCPublish", 3, key, false)))
        return RTMP_CREATE;
    if (!command("createStream", 4, NULL, false) || !wait_for(2)) return RTMP_CREATE;
    if (!key) return RTMP_OK; // Rehearsal stops here, no publish or media.
    if (!command("publish", 5, key, true) || !wait_for(3))
        return r.rejected ? RTMP_REJECTED : RTMP_PUBLISH;
    return metadata() ? RTMP_OK : RTMP_PUBLISH;
}

void rtmp_cleanup(void) {
    volatile uint8_t *p = (volatile uint8_t *)&r;
    for (size_t i = 0; i < sizeof r; i++) p[i] = 0;
}
