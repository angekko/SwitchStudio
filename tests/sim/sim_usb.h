// Fake usb:hs host stack: devices are described by their raw USB configuration descriptor.
#pragma once
#include "sim_nx.h"

typedef struct {
    u16 vid, pid;
    const u8 *cfg; u32 cfg_len;
    u32 held_by_audio;      // bitmask of interface numbers owned by the console's audio service
} SimUsbDev;
static SimUsbDev g_usb_dev[4];
static int g_usb_ndev;
static bool g_usb_service_ok = true;
static u32 g_usb_set_rate, g_usb_set_rate_calls;   // UAC1 endpoint SET_CUR
static int g_usb_open_ifs;
static bool g_usb_reject_short_read;   // some dongles STALL a 9-byte configuration read

#define SIM_IF_ID(d, n) (0x100 * ((d) + 1) + (n))

static void sim_fill_if(UsbHsInterfaceInfo *o, int d, u8 ifnum, u8 alt) {
    const u8 *c = g_usb_dev[d].cfg; u32 n = g_usb_dev[d].cfg_len; bool in = false;
    memset(&o->interface_desc, 0, sizeof o->interface_desc);
    memset(o->input_endpoint_descs, 0, sizeof o->input_endpoint_descs);
    memset(o->output_endpoint_descs, 0, sizeof o->output_endpoint_descs);
    o->ID = SIM_IF_ID(d, ifnum);
    int ni = 0, no = 0;
    for (u32 p = 0; p + 2 <= n && c[p] >= 2; p += c[p]) {
        if (c[p + 1] == 4) { in = c[p + 2] == ifnum && c[p + 3] == alt; if (in) memcpy(&o->interface_desc, c + p, 9); }
        else if (in && c[p + 1] == 5) {
            struct usb_endpoint_descriptor *e = (c[p + 2] & 0x80) ? &o->input_endpoint_descs[ni++] : &o->output_endpoint_descs[no++];
            memcpy(e, c + p, 7);
        }
    }
}
Result usbHsInitialize(void) { return g_usb_service_ok ? 0 : KERNELRESULT(NotFound); }
void usbHsExit(void) {}
Event *usbHsGetInterfaceStateChangeEvent(void) { return NULL; }
static Result sim_query(const UsbHsInterfaceFilter *f, UsbHsInterface *out, size_t max, s32 *total, bool all) {
    s32 k = 0;
    for (int d = 0; d < g_usb_ndev; d++) {
        const u8 *c = g_usb_dev[d].cfg;
        for (u32 p = 0; p + 2 <= g_usb_dev[d].cfg_len && c[p] >= 2; p += c[p]) {
            if (c[p + 1] != 4 || c[p + 3] != 0) continue;
            if ((f->Flags & UsbHsInterfaceFilterFlags_bInterfaceClass) && c[p + 5] != f->bInterfaceClass) continue;
            if (!all && (g_usb_dev[d].held_by_audio & (1u << c[p + 2]))) continue;
            if ((size_t)(k + 1) * sizeof *out > max) break;
            memset(&out[k], 0, sizeof *out);
            sim_fill_if(&out[k].inf, d, c[p + 2], 0);
            out[k].device_desc.idVendor = g_usb_dev[d].vid; out[k].device_desc.idProduct = g_usb_dev[d].pid;
            memcpy(&out[k].config_desc, c, 9);
            out[k].busID = 1; out[k].deviceID = (u32)d + 1;
            k++;
        }
    }
    *total = k; return 0;
}
Result usbHsQueryAllInterfaces(const UsbHsInterfaceFilter *f, UsbHsInterface *o, size_t m, s32 *t) { return sim_query(f, o, m, t, true); }
Result usbHsQueryAvailableInterfaces(const UsbHsInterfaceFilter *f, UsbHsInterface *o, size_t m, s32 *t) { return sim_query(f, o, m, t, false); }
Result usbHsQueryAcquiredInterfaces(UsbHsInterface *o, size_t m, s32 *t) { (void)o; (void)m; *t = 0; return 0; }
Result usbHsAcquireUsbIf(UsbHsClientIfSession *s, UsbHsInterface *i) {
    memset(s, 0, sizeof *s); s->ID = i->inf.ID; s->inf = *i; s->s.session = 1; g_usb_open_ifs++; return 0;
}
void usbHsIfClose(UsbHsClientIfSession *s) { if (s->s.session) g_usb_open_ifs--; memset(s, 0, sizeof *s); }
Result usbHsIfSetInterface(UsbHsClientIfSession *s, UsbHsInterfaceInfo *inf, u8 alt) {
    int d = s->ID / 0x100 - 1; u8 n = (u8)(s->ID & 0xFF);
    UsbHsInterfaceInfo t = s->inf.inf;
    sim_fill_if(&t, d, n, alt);
    if (t.interface_desc.bLength == 0) return KERNELRESULT(NotFound); // no such alternate setting
    s->inf.inf = t; if (inf) *inf = t;
    return 0;
}
Result usbHsIfCtrlXfer(UsbHsClientIfSession *s, u8 rt, u8 req, u16 val, u16 idx, u16 len, void *buf, u32 *got) {
    int d = s->ID / 0x100 - 1; (void)idx;
    if (rt == 0x80 && req == 6 && val == 0x0200) {
        if (g_usb_reject_short_read && len < 64) { *got = 0; return KERNELRESULT(NotFound); }
        u32 n = g_usb_dev[d].cfg_len < len ? g_usb_dev[d].cfg_len : len;
        memcpy(buf, g_usb_dev[d].cfg, n); *got = n; return 0;
    }
    if (rt == 0x22 && req == 1 && val == 0x0100 && len == 3) {
        const u8 *b = buf; g_usb_set_rate = b[0] | (b[1] << 8) | ((u32)b[2] << 16); g_usb_set_rate_calls++;
        *got = 3; return 0;
    }
    *got = 0; return KERNELRESULT(NotFound); // STALL
}
Result usbHsIfOpenUsbEp(UsbHsClientIfSession *s, UsbHsClientEpSession *e, u16 u, u32 x, struct usb_endpoint_descriptor *d) {
    (void)s; (void)u; (void)x; memset(e, 0, sizeof *e); e->desc = *d; return 0;
}
void usbHsEpClose(UsbHsClientEpSession *e) { (void)e; }
Result usbHsIfGetCurrentFrame(UsbHsClientIfSession *s, u32 *o) { (void)s; *o = (u32)(sim_ms() & 0x7FF); return 0; }
Result usbHsEpBatchBufferAsync(UsbHsClientEpSession *s, void *b, u32 *u, u32 c, u64 id, u32 a1, u32 a2, u32 *x) { (void)s;(void)b;(void)u;(void)c;(void)id;(void)a1;(void)a2; *x = 1; return 0; }
Result usbHsEpGetXferReport(UsbHsClientEpSession *s, UsbHsXferReport *r, u32 m, u32 *c) { (void)s;(void)r;(void)m; *c = 0; return 0; }
void armDCacheFlush(void *a, size_t n) { (void)a; (void)n; }
void eventLoadRemote(Event *t, Handle h, bool a) { (void)h; eventCreate(t, a); }
Result svcCloseHandle(Handle h) { (void)h; return 0; }
