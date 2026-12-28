// Real live.c on a PC, plus a way to arm the live without the app. The network is in sim_net.c.
#include "../../sysmodule/source/live.c"

bool sim_live_arm(int port_, bool test) {
    LiveRequest q = { .magic = LIVE_MAGIC, .action = L_SET };
    strcpy(q.key, "local-test");
    if (action(&q, false)) return false;
    q.action = test ? L_TEST : L_ARM; q.platform = L_PLAT_CUSTOM;
    snprintf(q.url, sizeof q.url, "rtmp://127.0.0.1:%d/live", port_);
    return action(&q, false) == 0;
}
void sim_live_numbers(unsigned *v, unsigned *a, unsigned *d, unsigned *pk, unsigned *rt, unsigned *sz) {
    *v = frames_sent; *a = audio_sent; *d = lost; *pk = peak; *rt = retries; *sz = ring_bytes;
}

// The app's private channel is not simulated: no port, so yt_control() returns at once.
Result smRegisterService(Handle *h, SmServiceName n, bool l, s32 m) { (void)n; (void)l; (void)m; *h = 0; return KERNELRESULT(NotFound); }
Result svcAcceptSession(Handle *s, Handle p) { (void)s; (void)p; return KERNELRESULT(NotFound); }
Result svcReplyAndReceive(s32 *i, const Handle *h, s32 n, Handle r, u64 t) { (void)i; (void)h; (void)n; (void)r; (void)t; return KERNELRESULT(NotFound); }
Result svcWaitSynchronization(s32 *i, const Handle *h, s32 n, u64 t) { (void)i; (void)h; (void)n; (void)t; return KERNELRESULT(TimedOut); }
