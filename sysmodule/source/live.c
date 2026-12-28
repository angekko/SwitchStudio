#include "live.h"
#include "media.h"
#include "yt_net.h"
#include "mkv_muxer.h"
#include <stdatomic.h>
#include <string.h>

// Live and local MKV recording are mutually exclusive and share the ring buffer (1 MiB, or 2 MiB at 60 fps).
static Handle   port, session;
static Result   registration = 0xffffffffU;
static uint64_t accepted, armed_until;
static unsigned armed;
static unsigned target_platform = L_PLAT_YOUTUBE;
static char     target_url[104];
static char     key[104];
static Thread   worker;
static bool     spawned;
static Event    wake;
static atomic_bool busy, running, ready, failed, complete;
static bool     rehearsal;
static atomic_uint state, error, frames_sent, audio_sent, retries, lost, peak;
static uint8_t *ring;
static unsigned ring_bytes = LIVE_BYTES;
static unsigned video_fps = 30;
static atomic_uint rd, wr;
static bool     dropping;
static uint8_t  config[128];
static size_t   config_len;

typedef struct { uint32_t size, kind; uint64_t ms; } Item;

static uint64_t now(void)      { return yt_io.clock_ms(); }
static bool     active(void)   { return running && !failed && !complete; }
bool            yt_cancelled(void) { return !active(); }
bool            yt_busy(void)      { return busy; }
bool            yt_armed(void)     { return armed && now() < armed_until; }
bool            yt_finished(void)  { return failed || complete; }
unsigned        yt_state(void)     { return state; }
void            yt_fail(unsigned reason) { error = reason; failed = true; state = L_ERROR; }

void yt_set_default_target(unsigned platform, const char *custom_url) {
    if (busy || running) return;
    target_platform = (platform < L_PLAT_COUNT) ? platform : L_PLAT_YOUTUBE;
    memset(target_url, 0, sizeof target_url);
    if (custom_url && custom_url[0]) {
        size_t l = strlen(custom_url);
        if (l >= sizeof target_url) l = sizeof(target_url) - 1;
        memcpy(target_url, custom_url, l);
    }
}

void yt_stats(FILE *f) {
    fprintf(f, "live_ipc=0x%X live_state=%u mode=%s error=%u net_rc=0x%X video=%u aac=%u retries=%u drops=%u peak_kib=%u\n",
            registration, (unsigned)state,
            rehearsal ? "rehearsal" : live_platform_slug(target_platform),
            (unsigned)error, yt_result(),
            (unsigned)frames_sent, (unsigned)audio_sent,
            (unsigned)retries, (unsigned)lost, (unsigned)peak / 1024);
}

// IPC stays local: no read-key operation and no remote start-live command.
Result yt_setup(uint8_t *queue) {
    ring = queue;
    registration = eventCreate(&wake, true);
    if (R_SUCCEEDED(registration))
        registration = smRegisterService(&port, smEncodeName(LIVE_PORT), false, 2);
    return registration;
}

bool yt_set_queue(uint8_t *queue, unsigned bytes) {
    if (busy || running || !queue || !bytes || (bytes & (bytes - 1))) return false;
    ring = queue;
    ring_bytes = bytes;
    return true;
}

void yt_set_video_rate(unsigned fps, unsigned kbps) {
    if (busy || running) return;
    video_fps = fps >= 50 ? 60 : 30;
    rtmp_set_video_rate(video_fps, kbps);
}

static unsigned action(LiveRequest *in, bool occupied) {
    if (in->magic != LIVE_MAGIC) return 1;
    if (in->action == L_QUERY) return 0;
    if (in->action == L_CANCEL) {
        armed = 0;
        if (running) complete = true;
        return 0;
    }
    if (occupied || busy || running) return 2;

    switch (in->action) {
        case L_SET:
            if (!key_valid(in->key)) return 3;
            armed = 0;
            live_wipe(key, sizeof key);
            memcpy(key, in->key, strlen(in->key));
            break;
        case L_CLEAR:
            armed = 0;
            live_wipe(key, sizeof key);
            break;
        case L_SET_TARGET: {
            if (in->platform >= L_PLAT_COUNT) return 3;
            if (live_platform_needs_url(in->platform) && in->url[0]) {
                RtmpEndpoint ep;
                if (!rtmp_url_parse(in->url, &ep)) return 4;
            }
            armed = 0;
            target_platform = in->platform;
            memset(target_url, 0, sizeof target_url);
            if (in->url[0]) {
                size_t l = strlen(in->url);
                if (l >= sizeof target_url) l = sizeof(target_url) - 1;
                memcpy(target_url, in->url, l);
            }
            break;
        }
        case L_TEST:
        case L_ARM: {
            if (in->platform < L_PLAT_COUNT) {
                target_platform = in->platform;
                if (in->url[0]) {
                    memset(target_url, 0, sizeof target_url);
                    size_t l = strlen(in->url);
                    if (l >= sizeof target_url) l = sizeof(target_url) - 1;
                    memcpy(target_url, in->url, l);
                }
            }
            RtmpEndpoint ep;
            if (!live_resolve_endpoint(target_platform, target_url, &ep)) return 4;
            if (in->action == L_ARM && !key[0]) return 3;
            armed = in->action;
            armed_until = now() + LIVE_ARM_MS;
            break;
        }
        default:
            return 1;
    }
    state = L_OFF;
    error = 0;
    return 0;
}

void yt_control(bool occupied) {
    if (!port) return;
    if (armed && now() >= armed_until) armed = 0;
    if (!session) {
        if (R_FAILED(svcWaitSynchronizationSingle(port, 0))) return;
        if (R_FAILED(svcAcceptSession(&session, port))) { session = 0; return; }
        accepted = now();
    }
    s32 idx = -1;
    void *tls = armGetTls();
    memset(tls, 0, 0x100);
    Result rc = svcReplyAndReceive(&idx, &session, 1, INVALID_HANDLE, 0);
    if (rc == KERNELRESULT(TimedOut) && now() - accepted < 1500) return;
    if (R_SUCCEEDED(rc)) {
        HipcHeader *h = (HipcHeader *)tls;
        if (h->type == 4 && !h->num_send_statics && !h->num_send_buffers &&
            !h->num_recv_buffers && !h->num_exch_buffers && !h->has_special_header &&
            h->num_data_words == sizeof(LiveRequest) / 4) {
            LiveRequest in;
            memcpy(&in, h + 1, sizeof in);
            live_wipe(tls, 0x100);
            unsigned result = action(&in, occupied);
            live_wipe(&in, sizeof in);
            LiveReply rep = {
                LIVE_MAGIC, result, key[0] != 0, armed, state, error,
                frames_sent, audio_sent, retries, lost, peak / 1024, target_platform
            };
            HipcRequest reply = hipcMakeRequestInline(tls, .type = 0, .num_data_words = sizeof rep / 4);
            memcpy(reply.data_words, &rep, sizeof rep);
            svcReplyAndReceive(&idx, NULL, 0, session, 0);
        }
    }
    live_wipe(tls, 0x100);
    svcCloseHandle(session);
    session = 0;
}

// Lock-free SPSC ring (power-of-two wrap) with 64 KiB audio-priority reserve
static void push_at(unsigned offset, const void *src, unsigned n) {
    unsigned pos = offset % ring_bytes, head = ring_bytes - pos;
    if (head > n) head = n;
    memcpy(ring + pos, src, head);
    if (head < n) memcpy(ring, (const uint8_t *)src + head, n - head);
}

static void copy_at(void *dst, unsigned offset, unsigned n) {
    unsigned pos = offset % ring_bytes, head = ring_bytes - pos;
    if (head > n) head = n;
    memcpy(dst, ring + pos, head);
    if (head < n) memcpy((uint8_t *)dst + head, ring, n - head);
}

static void enqueue(unsigned kind, const void *payload, unsigned n, uint64_t ms) {
    unsigned w = wr, used = w - rd;
    Item item = { n, kind, ms };
    unsigned reserve = (kind == 8) ? 0u : (64u * 1024u);
    if (used > ring_bytes || n + sizeof item + reserve > ring_bytes - used) {
        lost++;
        if (kind != 8) dropping = true;
        return;
    }
    push_at(w, &item, sizeof item);
    push_at(w + sizeof item, payload, n);
    wr = w + sizeof item + n;
    unsigned fill = used + n + sizeof item;
    if (fill > peak) peak = fill;
    eventFire(&wake);
}

void yt_video(const uint8_t *nal, size_t n, uint64_t ms,
              const uint8_t *sps, size_t ns, const uint8_t *pps, size_t np) {
    if (!active() || n <= 4 || n > LIVE_FRAME_MAX) return;
    unsigned kind = nal[4] & 31;
    if (kind == 5 && !ready) {
        if (ns < 4) { sps = MKV_SWITCH_SPS; ns = sizeof MKV_SWITCH_SPS; }
        if (np < 2) { pps = MKV_SWITCH_PPS; np = sizeof MKV_SWITCH_PPS; }
        config_len = live_video_header(sps, ns, pps, np, config);
        if (!config_len) { yt_fail(31); return; }
        ready = true;
    }
    if (!ready) return;
    if (kind == 5) dropping = false;
    if (!dropping) enqueue(kind, nal + 4, (unsigned)(n - 4), ms);
    else lost++;
}

void yt_audio(const int16_t *pcm, size_t frames, uint64_t ms) {
    if (active() && ready && frames && frames <= 1024)
        enqueue(8, pcm, (unsigned)(frames * 4), ms);
}

static bool send_parts(uint8_t type, uint32_t ts, Span *v, size_t count) {
    if (!active()) return false;
    return rehearsal || rtmp_send(type, ts, v, count);
}

static bool send_headers(void) {
    uint8_t asc[4];
    size_t n = live_audio_header(asc);
    return send_parts(9, 0, &(Span){ config, config_len }, 1) &&
           send_parts(8, 0, &(Span){ asc, n }, 1);
}

static int stream(void) {
    static int16_t pcm[2048];
    static uint8_t aac[2050];
    unsigned pending_bytes = 0;
    uint64_t audio_ms = 0, origin = 0, last_v = 0, last_a = 0;
    bool started = false;
    uint64_t check = now(), begin = check;
    unsigned vf = frames_sent, af = audio_sent;

    rd = wr;
    state = L_IDR;
    while (active()) {
        uint64_t t = now();
        if (!started && t - begin > 12000) return 32;
        if (t - check >= 125) {
            if (!rtmp_pump()) return 33;
            check = t;
        }
        unsigned at = rd;
        if (wr == at) { eventWait(&wake, 10000000ULL); continue; }
        Item item;
        copy_at(&item, at, sizeof item);
        if (!item.size || item.size > LIVE_FRAME_MAX || item.size + sizeof item > wr - at) return 34;
        unsigned from = at + sizeof item;
        if (!started && item.kind == 5) {
            origin = item.ms;
            if (!send_headers()) return 35;
            started = true;
            begin = t;
        }
        if (started && item.ms >= origin) {
            uint64_t ts = item.ms - origin;
            if (item.kind == 8) {
                if (item.size > 4096 || item.size % 4) return 34;
                unsigned done = 0;
                while (done < item.size) {
                    if (!pending_bytes) audio_ms = ts + (uint64_t)done * 1000ULL / 192000ULL;
                    unsigned n = 4096 - pending_bytes;
                    if (n > item.size - done) n = item.size - done;
                    copy_at((uint8_t *)pcm + pending_bytes, from + done, n);
                    pending_bytes += n;
                    done += n;
                    if (pending_bytes == 4096) {
                        size_t bytes = live_audio(pcm, aac);
                        if (!bytes) return 36;
                        if (audio_ms < last_a) audio_ms = last_a;
                        if (!send_parts(8, (uint32_t)audio_ms, &(Span){ aac, bytes }, 1)) return 37;
                        last_a = audio_ms;
                        pending_bytes = 0;
                        audio_sent++;
                    }
                }
            } else {
                uint8_t prefix[9];
                size_t size = live_video_prefix((uint8_t)item.kind, item.size, prefix);
                if (!size) return 34;
                unsigned pos = from % ring_bytes, head = ring_bytes - pos;
                if (head > item.size) head = item.size;
                Span parts[] = { { prefix, size }, { ring + pos, head }, { ring, item.size - head } };
                ts += 33; // Delay of our AAC encoder (1600 samples), not the time between pictures
                if (ts < last_v) ts = last_v;
                if (!send_parts(9, (uint32_t)ts, parts, 3)) return 38;
                last_v = ts;
                frames_sent++;
            }
            if (frames_sent > vf && audio_sent > af) {
                state = rehearsal ? L_CHECK : L_ON;
                error = 0;
                if (rehearsal && t - begin >= 15000) {
                    if (frames_sent - vf < video_fps * 4 || audio_sent - af < 300) return 39;
                    state = L_PASSED;
                    complete = true;
                }
            } else if (t - begin >= 10000) return 39;
        }
        rd = from + item.size;
    }
    return 0;
}

static void publish(void *unused) {
    (void)unused;
    for (;;) {
        while (!busy) eventWait(&wake, UINT64_MAX);
        while (active() && !ready) eventWait(&wake, 50000000ULL);
        unsigned attempts = 0;
        RtmpEndpoint ep;
        bool ep_ok = live_resolve_endpoint(target_platform, target_url, &ep);
        while (active()) {
            if (!ep_ok) { yt_fail(11); break; }
            state = L_TLS;
            int rc = yt_connect(ep.host, ep.port, ep.use_tls);
            if (!rc && active()) {
                state = L_AUTH;
                rc = rtmp_open(&yt_io, ep.app, ep.tc_url, rehearsal ? NULL : key);
                if (rc) rc += 20;
            }
            if (!rc && active()) {
                if (live_init() != 0) rc = 30;
                else rc = stream();
                live_close();
            }
            rtmp_cleanup();
            yt_disconnect();
            if (!active()) break;
            if (rehearsal || rc == 25 || rc == 30 || rc == 34 || rc == 36 || rc == 39 || ++attempts > 4) {
                yt_fail((unsigned)rc);
                break;
            }
            error = (unsigned)rc;
            retries++;
            state = L_RETRY;
            for (unsigned i = 0; i < ((1u << attempts) * 10) && active(); i++) svcSleepThread(100000000ULL);
        }
        if (failed) state = L_ERROR;
        else if (state != L_PASSED) state = L_OFF;
        busy = false;
    }
}

bool yt_start(void) {
    if (!yt_armed() || busy || running || (armed == L_ARM && !key[0])) return false;
    RtmpEndpoint ep;
    if (!live_resolve_endpoint(target_platform, target_url, &ep)) return false;

    rehearsal = (armed == L_TEST);
    armed = 0;
    if (!spawned) {
        Result rc = threadCreate(&worker, publish, NULL, NULL, 0xc000, 46, 3);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&worker);
            if (R_FAILED(rc)) threadClose(&worker);
        }
        if (R_FAILED(rc)) { yt_fail(40); return false; }
        spawned = true;
    }
    rd = 0; wr = 0; dropping = false; ready = false; failed = false; complete = false;
    frames_sent = 0; audio_sent = 0; lost = 0; retries = 0; peak = 0; error = 0;
    state = L_WAIT;
    running = true;
    busy = true;
    eventFire(&wake);
    return true;
}

void yt_stop(void) {
    if (busy && !failed && !complete) state = L_FINISH;
    running = false;
    eventFire(&wake);
}
