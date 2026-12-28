#include "system_fps.h"

#include <stdlib.h>
#include <string.h>

typedef struct { const char *p; size_t n; } Str;

static const char *const k_keys[3] = { SYSFPS_KEY_FPS, SYSFPS_KEY_BITRATE, SYSFPS_KEY_IDR };
// Exact format matters: Atmosphere refuses to start with a malformed value.
static const char *const k_vals[3] = { "u32!60", "u32!0x780000", "u32!30" };

static Str trim(const char *p, size_t n) {
    while (n && (*p == ' ' || *p == '\t')) { p++; n--; }
    while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) n--;
    return (Str){ p, n };
}

static bool same(Str s, const char *lit) { return s.n == strlen(lit) && memcmp(s.p, lit, s.n) == 0; }

static size_t line_len(const char *p, size_t n) {
    const char *nl = memchr(p, '\n', n);
    return nl ? (size_t)(nl - p) + 1 : n;
}

static bool is_section(Str s, Str *name) {
    if (!s.n || s.p[0] != '[') return false;
    const char *end = memchr(s.p, ']', s.n);
    if (!end) return false;
    *name = trim(s.p + 1, (size_t)(end - s.p) - 1);
    return true;
}

// Index of our key on this line, or -1. Comments never match.
static int our_key(Str s, Str *val) {
    const char *eq = s.n ? memchr(s.p, '=', s.n) : NULL;
    if (!eq) return -1;
    Str k = trim(s.p, (size_t)(eq - s.p));
    for (int i = 0; i < 3; i++) {
        if (same(k, k_keys[i])) {
            if (val) *val = trim(eq + 1, s.n - (size_t)(eq - s.p) - 1);
            return i;
        }
    }
    return -1;
}

static size_t skip_bom(const char *t, size_t n) {
    return (n >= 3 && memcmp(t, "\xEF\xBB\xBF", 3) == 0) ? 3 : 0;
}

void sysfps_parse(const char *text, size_t len, SysFps *out) {
    uint32_t v[3] = { 0, 0, 0 };
    bool in = false;
    for (size_t at = skip_bom(text, len); at < len;) {
        size_t n = line_len(text + at, len - at);
        Str s = trim(text + at, n), x;
        if (is_section(s, &x)) in = same(x, SYSFPS_SECTION);
        else if (in) {
            int k = our_key(s, &x);
            if (k >= 0 && x.n > 4 && (x.p[0] | 0x20) == 'u' && memcmp(x.p + 1, "32!", 3) == 0) {
                char num[24] = { 0 };
                memcpy(num, x.p + 4, x.n - 4 < sizeof num - 1 ? x.n - 4 : sizeof num - 1); // A comment may follow
                v[k] = (uint32_t)strtoul(num, NULL, 0);
            }
        }
        at += n;
    }
    out->fps = v[0]; out->bitrate = v[1]; out->idr = v[2];
}

typedef struct { char *p; size_t n, cap; bool bad; } Out;
static void put(Out *o, const char *p, size_t n) {
    if (o->bad || n > o->cap - o->n) { o->bad = true; return; }
    memcpy(o->p + o->n, p, n);
    o->n += n;
}
static void put_values(Out *o, const char *nl) {
    for (int i = 0; i < 3; i++) {
        put(o, k_keys[i], strlen(k_keys[i]));
        put(o, " = ", 3);
        put(o, k_vals[i], strlen(k_vals[i]));
        put(o, nl, strlen(nl));
    }
}

bool sysfps_edit(const char *text, size_t len, bool sixty, char *out, size_t cap, size_t *out_len) {
    Out o = { out, 0, cap, false };
    const char *first_nl = len ? memchr(text, '\n', len) : NULL;
    const char *nl = (first_nl && first_nl > text && first_nl[-1] == '\r') ? "\r\n" : "\n";
    bool in = false, done = false;
    size_t at = skip_bom(text, len);
    put(&o, text, at);

    while (at < len) {
        size_t n = line_len(text + at, len - at);
        Str s = trim(text + at, n), x;
        if (is_section(s, &x)) {
            in = same(x, SYSFPS_SECTION);
            if (in && !sixty) {
                // Drop the header too when nothing else lives in this section.
                bool other = false;
                size_t end = at + n;
                while (end < len) {
                    size_t m = line_len(text + end, len - end);
                    Str t = trim(text + end, m), y;
                    if (is_section(t, &y)) break;
                    if (t.n && our_key(t, NULL) < 0) other = true;
                    end += m;
                }
                if (!other) {
                    size_t nll = strlen(nl); // and the blank line that came with it
                    if (o.n >= 2 * nll && !memcmp(out + o.n - nll, nl, nll) && !memcmp(out + o.n - 2 * nll, nl, nll)) o.n -= nll;
                    if (end < len && o.n) put(&o, nl, nll);
                    at = end;
                    in = false;
                    continue;
                }
            }
            put(&o, text + at, n);
            if (in && sixty && !done) {
                if (text[at + n - 1] != '\n') put(&o, nl, strlen(nl));
                put_values(&o, nl);
                done = true;
            }
        } else if (!(in && our_key(s, NULL) >= 0)) {
            put(&o, text + at, n);
        }
        at += n;
    }
    if (sixty && !done) {
        if (o.n && out[o.n - 1] != '\n') put(&o, nl, strlen(nl));
        if (o.n) put(&o, nl, strlen(nl));
        put(&o, "[" SYSFPS_SECTION "]", strlen("[" SYSFPS_SECTION "]"));
        put(&o, nl, strlen(nl));
        put_values(&o, nl);
    }
    *out_len = o.n;
    return !o.bad;
}
