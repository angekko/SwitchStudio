#include "usbhs_mitm.h"

#include <stdalign.h>
#include <string.h>

// ---------------------------------------------------------------------------
// Pure-C Atmosphère usb:hs MITM for SwitchStudio
//
// Design principles (verified on real Switch OLED HOS 22.x-23.x hardware):
//   1. Intercepts ONLY the Horizon OS `audio` sysmodule (0100000000000014).
//      All other clients (hid, bsdsockets, SwitchStudio.nro, sys-studio itself)
//      connect directly to real usb:hs untouched.
//   2. NEVER shortens QueryAvailableInterfaces (modifying list length causes
//      audio Data Abort!). Instead, sniffs Query*Interfaces to map if_id ->
//      (vid, pid, ifnum), and on AcquireUsbIf (cmd 7) for a known 24-bit USB
//      mic interface (e.g. Razer BlackShark V3 X 1532:057D if#3), replaces the
//      4-byte if_id in TLS with 0x7FFFFFF0 so real usb:hs returns its own clean
//      error. Audio keeps if#2 (16-bit Speaker) 100% natively while if#3 (24-bit
//      Mic) stays free for SwitchStudio's custom 24-bit Isochronous IN driver!
//   3. ZERO filesystem I/O, ZERO malloc, ZERO fatalThrow/svcBreak in MITM loop.
//   4. ALWAYS calls ClearFutureMitm(65007) even on error or SAFE MODE so boot2's
//      mitm.lst can NEVER hang boot!
// ---------------------------------------------------------------------------

#define PROGRAM_AUDIO        0x0100000000000014ULL
#define MITM_PID_TAG         0xFFFE000000000000ULL

#define SM_INSTALL_MITM      65000
#define SM_UNINSTALL_MITM    65001
#define SM_ACKNOWLEDGE_MITM  65003
#define SM_CLEAR_FUTURE_MITM 65007
#define QUERY_SHOULD_MITM    65000

#define CTL_TO_DOMAIN        0
#define CTL_CLONE            2
#define CTL_QUERY_PTRBUF     3
#define CTL_CLONE_EX         4

#define MAX_MITM_SESSIONS    16
#define MAX_KNOWN_IFS        32
#define PTRBUF_SIZE          0x1000
#define DENY_INVALID_IF_ID   0x7FFFFFF0

#define ALIGN_UP_PTR(x, a)   (((uintptr_t)(x) + ((a) - 1)) & ~((uintptr_t)(a) - 1))

typedef struct {
    u64 process_id;
    u64 program_id;
    u64 keys_held;
    u64 flags;
} MitmProcessInfo;

_Static_assert(sizeof(MitmProcessInfo) == 0x20, "MitmProcessInfo must be 0x20 bytes");

typedef struct {
    Handle srv;
    Handle fwd;
    bool   domain;
    u32    root_obj_id; // Valid when domain == true; root IClientRootSession object ID
    u64    program_id;
    u64    process_id;
} MitmSession;

typedef struct {
    s32  id;
    u16  vid;
    u16  pid;
    u8   ifnum;
    u8   if_class;
    u8   if_subclass;
    bool has_isoc_in;
    bool has_isoc_out;
} KnownUsbIf;

typedef struct {
    u16 vid;
    u16 pid;
    u8  ifnum;
} DenyTarget;

// Known 24-bit-only USB headsets whose mic Horizon OS rejects anyway:
static const DenyTarget k_builtin_deny[] = {
    { 0x1532, 0x057D, 3 }, // Razer BlackShark V3 X HyperSpeed (if#3 = 24-bit 48kHz mono EP 0x81)
};

static struct {
    TipcService sm;
    bool        sm_ok;
    Handle      port_h;
    Handle      query_h;
    bool        installed;
    u64         self_pid;

    Thread      thread;
    bool        thread_ok;

    MitmSession sess[MAX_MITM_SESSIONS];
    int         nsess;

    KnownUsbIf  known[MAX_KNOWN_IFS];
    int         nknown;

    // Mic location learned from the device's own descriptor (config.ini: usb_mic_learned)
    u64         learned_mic; // vid<<24 | pid<<8 | ifnum in one atomic word (0 = none), so readers never see a mix
    bool        universal_auto;

    alignas(16) u8 ptrbuf[PTRBUF_SIZE];

    // Atomic/diagnostic stats
    Result      sm_open_rc;
    Result      install_rc;
    Result      clear_future_rc;
    Result      thread_rc;
    volatile u32 queries_seen;
    volatile u32 audio_sessions;
    volatile u32 active_sessions;
    volatile u32 requests_fwd;
    volatile u32 fwd_failures;
    volatile u32 denied_mic_count;
    volatile u16 last_denied_vid;
    volatile u16 last_denied_pid;
    volatile u8  last_denied_if;
} g_m = {
    .port_h = INVALID_HANDLE,
    .query_h = INVALID_HANDLE,
    .learned_mic = 0,
    .universal_auto = true,
};

// ---------------------------------------------------------------------------
// SM TIPC Helpers (dedicated session, independent of libnx's sm session)
// ---------------------------------------------------------------------------
static Result sm_mitm_open(TipcService *out) {
    Handle h = INVALID_HANDLE;
    Result rc = svcConnectToNamedPort(&h, "sm:");
    for (int tries = 0; R_VALUE(rc) == KERNELRESULT(NotFound) && tries < 40; tries++) {
        svcSleepThread(50000000ULL);
        rc = svcConnectToNamedPort(&h, "sm:");
    }
    if (R_FAILED(rc)) return rc;

    tipcCreate(out, h);
    rc = tipcDispatch(out, 0, .in_send_pid = true); // RegisterClient
    if (R_FAILED(rc)) {
        tipcClose(out);
    }
    return rc;
}

static Result sm_mitm_install(TipcService *sm, SmServiceName name, Handle *port_out, Handle *query_out) {
    Handle tmp[2] = { INVALID_HANDLE, INVALID_HANDLE };
    Result rc = tipcDispatchIn(sm, SM_INSTALL_MITM, name,
        .out_handle_attrs = { SfOutHandleAttr_HipcMove, SfOutHandleAttr_HipcMove },
        .out_handles = tmp,
    );
    if (R_SUCCEEDED(rc)) {
        *port_out  = tmp[0];
        *query_out = tmp[1];
    }
    return rc;
}

static Result sm_mitm_clear_future(TipcService *sm, SmServiceName name) {
    return tipcDispatchIn(sm, SM_CLEAR_FUTURE_MITM, name);
}

static Result sm_mitm_uninstall(TipcService *sm, SmServiceName name) {
    return tipcDispatchIn(sm, SM_UNINSTALL_MITM, name);
}

static Result sm_mitm_acknowledge(TipcService *sm, SmServiceName name, MitmProcessInfo *info, Handle *fwd_out) {
    return tipcDispatchInOut(sm, SM_ACKNOWLEDGE_MITM, name, *info,
        .out_handle_attrs = { SfOutHandleAttr_HipcMove },
        .out_handles = fwd_out,
    );
}

// ---------------------------------------------------------------------------
// Interface Tracking & 24-bit Mic Match Rule
// ---------------------------------------------------------------------------
static void remember_interface(const UsbHsInterface *it) {
    if (!it) return;
    struct usb_device_descriptor dd;
    memcpy(&dd, &it->device_desc, sizeof(dd));
    s32 id = it->inf.ID;
    if (id == -1 && dd.idVendor == 0) return;

    int k = 0;
    while (k < g_m.nknown && g_m.known[k].id != id) k++;
    if (k == g_m.nknown) {
        if (g_m.nknown == MAX_KNOWN_IFS) k = (int)((uint32_t)id & 7U) + (MAX_KNOWN_IFS - 8);
        else g_m.nknown++;
    }
    g_m.known[k].id           = id;
    g_m.known[k].vid          = dd.idVendor;
    g_m.known[k].pid          = dd.idProduct;
    g_m.known[k].ifnum        = it->inf.interface_desc.bInterfaceNumber;
    g_m.known[k].if_class     = it->inf.interface_desc.bInterfaceClass;
    g_m.known[k].if_subclass  = it->inf.interface_desc.bInterfaceSubClass;
    g_m.known[k].has_isoc_in  = false;
    g_m.known[k].has_isoc_out = false;
    for (int e = 0; e < 15; e++) {
        if (it->inf.input_endpoint_descs[e].bLength > 0 &&
            (it->inf.input_endpoint_descs[e].bmAttributes & 0x03) == 0x01) {
            g_m.known[k].has_isoc_in = true;
        }
        if (it->inf.output_endpoint_descs[e].bLength > 0 &&
            (it->inf.output_endpoint_descs[e].bmAttributes & 0x03) == 0x01) {
            g_m.known[k].has_isoc_out = true;
        }
    }
}

static bool should_deny_if_id(s32 id, u16 *vid_out, u16 *pid_out, u8 *if_out) {
    for (int k = 0; k < g_m.nknown; k++) {
        if (g_m.known[k].id != id) continue;
        u16 vid   = g_m.known[k].vid;
        u16 pid   = g_m.known[k].pid;
        u8  ifnum = g_m.known[k].ifnum;
        if (g_m.known[k].if_class != 0x01 || g_m.known[k].if_subclass != 0x02) {
            return false; // Never deny AudioControl (01/01) or HID!
        }
        // Never deny a proven Speaker OUT-only interface!
        if (g_m.known[k].has_isoc_out && !g_m.known[k].has_isoc_in) {
            return false;
        }

        // Tier 1: Built-in known 24-bit headset list + explicit user override
        for (size_t i = 0; i < sizeof(k_builtin_deny) / sizeof(k_builtin_deny[0]); i++) {
            if (vid == k_builtin_deny[i].vid && pid == k_builtin_deny[i].pid && ifnum == k_builtin_deny[i].ifnum) {
                if (vid_out) *vid_out = vid;
                if (pid_out) *pid_out = pid;
                if (if_out)  *if_out  = ifnum;
                return true;
            }
        }
        u64 learned = __atomic_load_n(&g_m.learned_mic, __ATOMIC_ACQUIRE);
        if (learned != 0 && vid == (u16)(learned >> 24) && pid == (u16)(learned >> 8)) {
            // Known device: reserve exactly its mic and never its speaker (skips the ordering guess below).
            if (ifnum != (u8)learned) return false;
            if (vid_out) *vid_out = vid;
            if (pid_out) *pid_out = pid;
            if (if_out)  *if_out  = ifnum;
            return true;
        }

        // Tier 2: Universal UAC1 USB Headset Mic Auto-Unlock!
        // Safe for pure USB speakers/DACs (1 AudioStreaming interface = untouched).
        // For any headset with Speaker + Mic (2 AudioStreaming interfaces), keeps
        // the lower ifnum (Speaker) native in Horizon OS and unlocks the Mic interface!
        if (__atomic_load_n(&g_m.universal_auto, __ATOMIC_RELAXED)) {
            bool is_mic = (g_m.known[k].has_isoc_in && !g_m.known[k].has_isoc_out);
            if (!is_mic) {
                // Alt=0 often omits endpoints; detect 2nd AudioStreaming interface on same device
                for (int j = 0; j < g_m.nknown; j++) {
                    if (j == k) continue;
                    if (g_m.known[j].vid == vid && g_m.known[j].pid == pid &&
                        g_m.known[j].if_class == 0x01 && g_m.known[j].if_subclass == 0x02 &&
                        g_m.known[j].ifnum < ifnum) {
                        is_mic = true;
                        break;
                    }
                }
            }
            if (is_mic) {
                if (vid_out) *vid_out = vid;
                if (pid_out) *pid_out = pid;
                if (if_out)  *if_out  = ifnum;
                return true;
            }
        }
        return false;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Low-Level HIPC / CMIF Forwarding Helpers
// ---------------------------------------------------------------------------
static inline void *mitm_tls(void) {
    return armGetTls();
}

static inline u8 *cmif_raw_ptr(const HipcParsedRequest *p) {
    return (u8 *)ALIGN_UP_PTR(p->data.data_words, 16);
}

static void prepare_receive(void) {
    HipcRequest r = hipcMakeRequestInline(mitm_tls(), .num_recv_statics = HIPC_AUTO_RECV_STATIC);
    r.recv_list[0] = hipcMakeRecvStatic(g_m.ptrbuf, sizeof(g_m.ptrbuf));
}

static Result reply_now(Handle session) {
    s32 idx = -1;
    Result rc = svcReplyAndReceive(&idx, NULL, 0, session, 0);
    return (rc == KERNELRESULT(TimedOut)) ? 0 : rc;
}

static Result reply_cmif_data(Handle session, Result result, const void *out, u32 size) {
    HipcRequest r = hipcMakeRequestInline(mitm_tls(),
        .type = CmifCommandType_Invalid,
        .num_data_words = (16 + sizeof(CmifOutHeader) + size + 3) / 4,
    );
    CmifOutHeader *h = (CmifOutHeader *)ALIGN_UP_PTR(r.data_words, 16);
    *h = (CmifOutHeader){ CMIF_OUT_HEADER_MAGIC, 0, result, 0 };
    if (size && out) memcpy(h + 1, out, size);
    return reply_now(session);
}

static MitmSession *add_session(Handle srv, Handle fwd, u64 program_id, u64 process_id, bool is_domain, u32 root_obj_id) {
    if (g_m.nsess >= MAX_MITM_SESSIONS) {
        svcCloseHandle(srv);
        svcCloseHandle(fwd);
        return NULL;
    }
    MitmSession *s = &g_m.sess[g_m.nsess++];
    memset(s, 0, sizeof(*s));
    s->srv         = srv;
    s->fwd         = fwd;
    s->domain      = is_domain;
    s->root_obj_id = root_obj_id;
    s->program_id  = program_id;
    s->process_id  = process_id;
    __atomic_store_n(&g_m.active_sessions, (u32)g_m.nsess, __ATOMIC_RELEASE);
    return s;
}

static void close_session(int idx) {
    if (idx < 0 || idx >= g_m.nsess) return;
    MitmSession *s = &g_m.sess[idx];
    if (s->srv != INVALID_HANDLE) svcCloseHandle(s->srv);
    if (s->fwd != INVALID_HANDLE) svcCloseHandle(s->fwd);
    g_m.sess[idx] = g_m.sess[--g_m.nsess];
    __atomic_store_n(&g_m.active_sessions, (u32)g_m.nsess, __ATOMIC_RELEASE);
}

static Result forward_request(MitmSession *s) {
    void *base = mitm_tls();
    HipcParsedRequest p = hipcParseRequest(base);

    // Tag client's PID for kernel MITM forwarding
    if (p.meta.send_pid) {
        u8 *pidp = (u8 *)base + sizeof(HipcHeader) + sizeof(HipcSpecialHeader);
        u64 pid = 0;
        memcpy(&pid, pidp, sizeof(pid));
        pid = MITM_PID_TAG | (pid & 0x0000FFFFFFFFFFFFULL);
        memcpy(pidp, &pid, sizeof(pid));
    }

    // Redirect server recv statics into our local pointer buffer
    if (p.meta.num_recv_statics) {
        HipcHeader *h = (HipcHeader *)base;
        h->recv_static_mode = 2;
        p.data.recv_list[0] = hipcMakeRecvStatic(g_m.ptrbuf, sizeof(g_m.ptrbuf));
    }

    Handle copies[8];
    u32 nc = (p.meta.num_copy_handles < 8) ? p.meta.num_copy_handles : 8;
    for (u32 i = 0; i < nc; i++) copies[i] = p.data.copy_handles[i];

    Result rc = svcSendSyncRequest(s->fwd);

    // Close our copies of any copy handles the client sent
    for (u32 i = 0; i < nc; i++) {
        if (copies[i] != INVALID_HANDLE) svcCloseHandle(copies[i]);
    }
    return rc;
}

static Result reply_forwarded(Handle session) {
    HipcResponse r = hipcParseResponse(mitm_tls());
    Handle copies[8];
    u32 nc = (r.num_copy_handles < 8) ? r.num_copy_handles : 8;
    for (u32 i = 0; i < nc; i++) copies[i] = r.copy_handles[i];

    Result rc = reply_now(session);

    // Close our copies of any copy handles real usb:hs returned (events, etc.)
    for (u32 i = 0; i < nc; i++) {
        if (copies[i] != INVALID_HANDLE) svcCloseHandle(copies[i]);
    }
    return rc;
}

static bool swap_returned_session(Handle *real_out, Handle *our_server) {
    HipcResponse r = hipcParseResponse(mitm_tls());
    if (r.num_move_handles < 1) return false;
    Handle srv = INVALID_HANDLE, cli = INVALID_HANDLE;
    if (R_FAILED(svcCreateSession(&srv, &cli, 0, 0))) return false;
    *real_out   = r.move_handles[0];
    *our_server = srv;
    r.move_handles[0] = cli; // Moved to client when we reply
    return true;
}

// ---------------------------------------------------------------------------
// Request Handler
// ---------------------------------------------------------------------------
static void handle_session_request(int idx) {
    MitmSession *s = &g_m.sess[idx];
    void *base = mitm_tls();
    HipcParsedRequest p = hipcParseRequest(base);

    u32 type = p.meta.type;
    if (type == CmifCommandType_Close) {
        close_session(idx);
        return;
    }

    bool is_control = (type == CmifCommandType_Control || type == CmifCommandType_ControlWithContext);
    bool is_request = (type == CmifCommandType_Request || type == CmifCommandType_RequestWithContext);

    u8 *raw = cmif_raw_ptr(&p);
    u8 *end = (u8 *)p.data.data_words + (size_t)p.meta.num_data_words * 4;

    bool is_root_call = false;
    bool domain_close = false;
    u32  cmd = 0xFFFFFFFFU;
    u8  *in_tls = NULL;
    size_t in_len = 0;

    if (is_request && s->domain) {
        if (end >= raw + sizeof(CmifDomainInHeader)) {
            CmifDomainInHeader dh;
            memcpy(&dh, raw, sizeof(dh));
            if (dh.type == CmifDomainRequestType_Close) {
                domain_close = true;
            } else if (dh.type == CmifDomainRequestType_SendMessage &&
                       dh.data_size >= sizeof(CmifInHeader) &&
                       end >= raw + sizeof(CmifDomainInHeader) + sizeof(CmifInHeader)) {
                is_root_call = (dh.object_id == s->root_obj_id);
                memcpy(&cmd, raw + 16 + 8, 4);
                in_tls = raw + 32;
                in_len = dh.data_size - sizeof(CmifInHeader);
            }
        }
    } else if (is_request || is_control) {
        if (end >= raw + sizeof(CmifInHeader)) {
            is_root_call = is_request; // Non-domain root session
            memcpy(&cmd, raw + 8, 4);
            in_tls = raw + 16;
            in_len = (end > in_tls) ? (size_t)(end - in_tls) : 0;
        }
    }

    // Save Type-B recv buffer 0 address/size BEFORE forward overwrites TLS
    const void *recv_b0_addr = NULL;
    size_t      recv_b0_size = 0;
    if (p.meta.num_recv_buffers >= 1) {
        recv_b0_addr = hipcGetBufferAddress(&p.data.recv_buffers[0]);
        recv_b0_size = hipcGetBufferSize(&p.data.recv_buffers[0]);
    }

    const u32 cmd_query_all   = hosversionAtLeast(2, 0, 0) ? 1U : 0U;
    const u32 cmd_query_avail = hosversionAtLeast(2, 0, 0) ? 2U : 1U;
    const u32 cmd_acquire_if  = hosversionAtLeast(2, 0, 0) ? 7U : 6U;

    // SURGICAL INTERCEPT #1:
    // If audio tries to AcquireUsbIf on a reserved 24-bit mic interface (e.g. 1532:057D if#3),
    // swap only the 4-byte if_id in TLS to an invalid ID (0x7FFFFFF0).
    // Real usb:hs returns its own clean error -> audio skips if#3 with ZERO crash,
    // keeps if#2 (Speaker) 100% natively, and leaves if#3 free for SwitchStudio!
    if (is_root_call && !domain_close && cmd == cmd_acquire_if && in_tls && in_len >= 4) {
        s32 if_id = 0;
        memcpy(&if_id, in_tls, 4);
        u16 vid = 0, pid = 0;
        u8  ifnum = 0xFF;
        if (should_deny_if_id(if_id, &vid, &pid, &ifnum)) {
            s32 bad_id = DENY_INVALID_IF_ID;
            memcpy(in_tls, &bad_id, 4);
            __atomic_fetch_add(&g_m.denied_mic_count, 1, __ATOMIC_RELAXED);
            g_m.last_denied_vid = vid;
            g_m.last_denied_pid = pid;
            g_m.last_denied_if  = ifnum;
        }
    }

    __atomic_fetch_add(&g_m.requests_fwd, 1, __ATOMIC_RELAXED);

    // Forward unmodified (or ID-swapped) request to real usb:hs
    Result rc = forward_request(s);
    if (R_FAILED(rc)) {
        __atomic_fetch_add(&g_m.fwd_failures, 1, __ATOMIC_RELAXED);
        close_session(idx);
        return;
    }

    // Inspect real reply in TLS (ZERO IPC calls allowed here!)
    HipcParsedRequest r = hipcParseRequest(base);
    u8 *rraw = cmif_raw_ptr(&r);
    u8 *rend = (u8 *)r.data.data_words + (size_t)r.meta.num_data_words * 4;

    CmifOutHeader oh = {0};
    u8 *out_ptr = NULL;
    size_t out_len = 0;

    if (is_request && s->domain && !domain_close) {
        if (rend >= rraw + sizeof(CmifDomainOutHeader) + sizeof(CmifOutHeader)) {
            memcpy(&oh, rraw + sizeof(CmifDomainOutHeader), sizeof(oh));
            out_ptr = rraw + sizeof(CmifDomainOutHeader) + sizeof(CmifOutHeader);
            out_len = (rend > out_ptr) ? (size_t)(rend - out_ptr) : 0;
        }
    } else if (!domain_close && rend >= rraw + sizeof(CmifOutHeader)) {
        memcpy(&oh, rraw, sizeof(oh));
        out_ptr = rraw + sizeof(CmifOutHeader);
        out_len = (rend > out_ptr) ? (size_t)(rend - out_ptr) : 0;
    }

    bool ok = (oh.magic == CMIF_OUT_HEADER_MAGIC && R_SUCCEEDED(oh.result));

    // Read-only sniff of QueryAllInterfaces / QueryAvailableInterfaces to map id -> (vid, pid, ifnum)
    if (ok && is_root_call && !domain_close &&
        (cmd == cmd_query_all || cmd == cmd_query_avail) &&
        recv_b0_addr && recv_b0_size >= sizeof(UsbHsInterface) &&
        out_ptr && out_len >= 4) {
        s32 count = 0;
        memcpy(&count, out_ptr, 4);
        size_t max_entries = recv_b0_size / sizeof(UsbHsInterface);
        if (count > 0) {
            size_t n = ((size_t)count < max_entries) ? (size_t)count : max_entries;
            const UsbHsInterface *arr = (const UsbHsInterface *)recv_b0_addr;
            for (size_t k = 0; k < n; k++) {
                remember_interface(&arr[k]);
            }
        }
    }

    // Track control commands (domain conversion, pointer buffer size cap, session cloning)
    if (ok && is_control) {
        if (cmd == CTL_TO_DOMAIN && out_ptr && out_len >= 4) {
            s->domain = true;
            memcpy(&s->root_obj_id, out_ptr, 4);
        } else if (cmd == CTL_QUERY_PTRBUF && out_ptr && out_len >= 2) {
            u16 psz = 0;
            memcpy(&psz, out_ptr, 2);
            if (psz > PTRBUF_SIZE) {
                psz = PTRBUF_SIZE;
                memcpy(out_ptr, &psz, 2);
            }
        } else if (cmd == CTL_CLONE || cmd == CTL_CLONE_EX) {
            Handle real_h = INVALID_HANDLE, srv_h = INVALID_HANDLE;
            if (swap_returned_session(&real_h, &srv_h)) {
                add_session(srv_h, real_h, s->program_id, s->process_id, s->domain, s->root_obj_id);
                s = &g_m.sess[idx];
            }
        }
    }

    if (R_FAILED(reply_forwarded(s->srv))) {
        close_session(idx);
    }
}

// ---------------------------------------------------------------------------
// SM Query & Client Accept
// ---------------------------------------------------------------------------
static void handle_query(void) {
    HipcParsedRequest p = hipcParseRequest(mitm_tls());
    if (p.meta.type == CmifCommandType_Close) {
        svcCloseHandle(g_m.query_h);
        g_m.query_h = INVALID_HANDLE;
        return;
    }

    u32 *raw = (u32 *)cmif_raw_ptr(&p);
    u32 cmd = raw[2];
    MitmProcessInfo info = {0};
    memcpy(&info, raw + 4, sizeof(info));

    // Intercept ONLY Horizon OS audio (0100000000000014), NEVER self, hid, or homebrew!
    u8 should_mitm = (cmd == QUERY_SHOULD_MITM &&
                      info.process_id != g_m.self_pid &&
                      info.program_id == PROGRAM_AUDIO) ? 1 : 0;

    reply_cmif_data(g_m.query_h, 0, &should_mitm, sizeof(should_mitm));
    __atomic_fetch_add(&g_m.queries_seen, 1, __ATOMIC_RELAXED);
}

static void accept_client(void) {
    Handle srv = INVALID_HANDLE;
    if (R_FAILED(svcAcceptSession(&srv, g_m.port_h))) return;

    MitmProcessInfo info = {0};
    Handle fwd = INVALID_HANDLE;
    Result rc = sm_mitm_acknowledge(&g_m.sm, smEncodeName("usb:hs"), &info, &fwd);
    if (R_FAILED(rc)) {
        svcCloseHandle(srv);
        return;
    }

    if (info.program_id == PROGRAM_AUDIO) {
        __atomic_fetch_add(&g_m.audio_sessions, 1, __ATOMIC_RELAXED);
    }
    add_session(srv, fwd, info.program_id, info.process_id, false, 0);
}

// ---------------------------------------------------------------------------
// High-Priority MITM Event Loop (Core 3, priority 36)
// ---------------------------------------------------------------------------
static void mitm_thread_func(void *arg) {
    (void)arg;
    Handle handles[MAX_MITM_SESSIONS + 2];

    for (;;) {
        int n = 0;
        int port_idx  = -1;
        int query_idx = -1;

        if (g_m.port_h != INVALID_HANDLE) {
            port_idx = n;
            handles[n++] = g_m.port_h;
        }
        if (g_m.query_h != INVALID_HANDLE) {
            query_idx = n;
            handles[n++] = g_m.query_h;
        }

        int sess_base = n;
        for (int i = 0; i < g_m.nsess; i++) {
            handles[n++] = g_m.sess[i].srv;
        }

        if (n == 0) {
            svcSleepThread(1000000000ULL);
            continue;
        }

        prepare_receive();
        s32 idx = -1;
        Result rc = svcReplyAndReceive(&idx, handles, n, INVALID_HANDLE, UINT64_MAX);
        if (idx < 0 || idx >= n) {
            if (R_FAILED(rc)) svcSleepThread(1000000ULL);
            continue;
        }

        if (idx == query_idx) {
            if (R_FAILED(rc)) {
                svcCloseHandle(g_m.query_h);
                g_m.query_h = INVALID_HANDLE;
            } else {
                handle_query();
            }
        } else if (idx == port_idx) {
            if (R_FAILED(rc)) {
                svcCloseHandle(g_m.port_h);
                g_m.port_h = INVALID_HANDLE;
            } else {
                accept_client();
            }
        } else {
            int sidx = idx - sess_base;
            if (R_FAILED(rc)) {
                close_session(sidx);
            } else {
                handle_session_request(sidx);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void usbhs_mitm_set_extra_deny(uint16_t vid, uint16_t pid, uint8_t ifnum) {
    u64 v = vid ? ((u64)vid << 24 | (u64)pid << 8 | ifnum) : 0;
    __atomic_store_n(&g_m.learned_mic, v, __ATOMIC_RELEASE);
}

void usbhs_mitm_set_universal(bool enabled) {
    __atomic_store_n(&g_m.universal_auto, enabled, __ATOMIC_RELAXED);
}

Result usbhs_mitm_clear_future_only(void) {
    TipcService tmp;
    memset(&tmp, 0, sizeof(tmp));
    Result rc = sm_mitm_open(&tmp);
    if (R_FAILED(rc)) return rc;
    Result clr = sm_mitm_clear_future(&tmp, smEncodeName("usb:hs"));
    tipcDispatch(&tmp, 4, .in_send_pid = true); // DetachClient (best-effort)
    tipcClose(&tmp);
    return clr;
}

bool usbhs_mitm_start(void) {
    svcGetProcessId(&g_m.self_pid, CUR_PROCESS_HANDLE);

    Result rc = sm_mitm_open(&g_m.sm);
    g_m.sm_open_rc = rc;
    if (R_FAILED(rc)) {
        return false;
    }
    g_m.sm_ok = true;

    SmServiceName name = smEncodeName("usb:hs");
    rc = sm_mitm_install(&g_m.sm, name, &g_m.port_h, &g_m.query_h);
    g_m.install_rc = rc;
    if (R_SUCCEEDED(rc)) {
        g_m.installed = true;
        // Core 3, priority 36 (higher than video/audio/mic threads so speaker isoc never stalls!)
        rc = threadCreate(&g_m.thread, mitm_thread_func, NULL, NULL, 0x4000, 36, 3);
        if (R_SUCCEEDED(rc)) {
            rc = threadStart(&g_m.thread);
        }
        g_m.thread_rc = rc;
        if (R_SUCCEEDED(rc)) {
            g_m.thread_ok = true;
        } else {
            // Nobody would answer sm queries -> cleanly uninstall immediately!
            sm_mitm_uninstall(&g_m.sm, name);
            g_m.installed = false;
            if (g_m.port_h  != INVALID_HANDLE) { svcCloseHandle(g_m.port_h);  g_m.port_h  = INVALID_HANDLE; }
            if (g_m.query_h != INVALID_HANDLE) { svcCloseHandle(g_m.query_h); g_m.query_h = INVALID_HANDLE; }
        }
    }

    // CRITICAL: ALWAYS clear the future-MITM declaration (from InstallMitm and/or boot2 mitm.lst),
    // even if InstallMitm or threadStart failed, so usb:hs clients (audio/hid) can NEVER hang boot!
    g_m.clear_future_rc = sm_mitm_clear_future(&g_m.sm, name);

    return g_m.installed && g_m.thread_ok;
}

void usbhs_mitm_get_stats(UsbHsMitmStats *out) {
    if (!out) return;
    out->installed        = g_m.installed && g_m.thread_ok;
    out->sm_open_rc       = g_m.sm_open_rc;
    out->install_rc       = g_m.install_rc;
    out->clear_future_rc  = g_m.clear_future_rc;
    out->thread_rc        = g_m.thread_rc;
    out->queries_seen     = __atomic_load_n(&g_m.queries_seen, __ATOMIC_RELAXED);
    out->audio_sessions   = __atomic_load_n(&g_m.audio_sessions, __ATOMIC_RELAXED);
    out->active_sessions  = __atomic_load_n(&g_m.active_sessions, __ATOMIC_RELAXED);
    out->requests_fwd     = __atomic_load_n(&g_m.requests_fwd, __ATOMIC_RELAXED);
    out->fwd_failures     = __atomic_load_n(&g_m.fwd_failures, __ATOMIC_RELAXED);
    out->denied_mic_count = __atomic_load_n(&g_m.denied_mic_count, __ATOMIC_RELAXED);
    out->last_denied_vid  = g_m.last_denied_vid;
    out->last_denied_pid  = g_m.last_denied_pid;
    out->last_denied_if   = g_m.last_denied_if;
}
