// Checks which USB interface the REAL usb:hs MITM hides from the console's audio service.
#include "sim_nx.h"
Result svcReplyAndReceive(s32 *i, const Handle *h, s32 n, Handle r, u64 t) { (void)i;(void)h;(void)n;(void)r;(void)t; return 1; }
Result svcConnectToNamedPort(Handle *h, const char *n) { (void)h; (void)n; return 1; }
Result svcSendSyncRequest(Handle h) { (void)h; return 1; }
Result svcCreateSession(Handle *a, Handle *b, u32 l, u64 n) { (void)a;(void)b;(void)l;(void)n; return 1; }
Result svcAcceptSession(Handle *h, Handle p) { (void)h; (void)p; return 1; }
Result svcGetProcessId(u64 *o, Handle h) { (void)h; *o = 1; return 0; }
Result svcCloseHandle(Handle h) { (void)h; return 0; }
#include "../../sysmodule/source/usbhs_mitm.c"

static void dev(s32 id, u16 vid, u16 pid, u8 ifn, u8 sub) {
    UsbHsInterface it; memset(&it, 0, sizeof it);
    it.inf.ID = id; it.device_desc.idVendor = vid; it.device_desc.idProduct = pid;
    it.inf.interface_desc.bInterfaceNumber = ifn; it.inf.interface_desc.bInterfaceClass = 1; it.inf.interface_desc.bInterfaceSubClass = sub;
    remember_interface(&it);
}
static bool hidden(s32 id) { return should_deny_if_id(id, NULL, NULL, NULL); }

int main(void) {
    printf("[usb:hs MITM rule]\n");
    dev(10, 0x1532, 0x057D, 1, 1); dev(11, 0x1532, 0x057D, 2, 2); dev(12, 0x1532, 0x057D, 3, 2); // Razer
    dev(20, 0x1234, 0x5678, 1, 2); dev(21, 0x1234, 0x5678, 2, 2);                                // mic (1) before speaker (2)
    dev(30, 0x9999, 0x0001, 1, 2);                                                              // plain speaker
    CHECK(!hidden(10) && !hidden(11) && hidden(12), "Razer headset: only its mic is reserved");
    CHECK(!hidden(30), "plain USB speaker is untouched");
    usbhs_mitm_set_extra_deny(0x1234, 0x5678, 1);
    CHECK(hidden(20) && !hidden(21), "learned headset: mic reserved, speaker given back");
    CHECK(!hidden(10) && !hidden(11) && hidden(12) && !hidden(30), "other devices keep their rule");
    usbhs_mitm_set_universal(false); usbhs_mitm_set_extra_deny(0, 0, 0);
    CHECK(!hidden(20) && !hidden(21), "option off: generic headsets are untouched");
    printf("[mitm] %s\n", g_checks_failed ? "FAILED" : "passed");
    return g_checks_failed ? 1 : 0;
}
