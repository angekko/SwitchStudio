// Checks how the REAL common/usb_mic.c recognises different USB headset layouts.
#include "sim_usb.h"
#include "../../common/usb_mic.c"

static u8 g_cfg[2048]; static u32 g_len;
static void add(const u8 *p, u32 n) { memcpy(g_cfg + g_len, p, n); g_len += n; }
#define ADD(...) do { const u8 t_[] = { __VA_ARGS__ }; add(t_, sizeof t_); } while (0)
static void cfg_begin(void) { g_len = 0; memset(g_cfg, 0, sizeof g_cfg); ADD(9, 2, 0, 0, 4, 1, 0, 0x80, 50); }
static void cfg_end(void) { g_cfg[2] = (u8)g_len; g_cfg[3] = (u8)(g_len >> 8); }
static void add_ac(void) {
    ADD(9, 4, 0, 0, 0, 1, 1, 0, 0);
    ADD(10, 0x24, 1, 0, 1, 40, 0, 2, 1, 2);
    ADD(12, 0x24, 2, 1, 0x01, 0x02, 0, 1, 0, 0, 0, 0);   // microphone input terminal
    ADD(9, 0x24, 6, 2, 1, 1, 1, 0, 0);                   // feature unit fed by it
}
// One UAC1 AudioStreaming interface with a single PCM alternate setting
static void add_as(u8 ifn, u8 alt, u8 ep, u8 ch, u8 bytes, u32 rate, u16 mps) {
    ADD(9, 4, ifn, alt, 1, 1, 2, 0, 0);
    ADD(7, 0x24, 1, 1, 1, 1, 0);
    ADD(11, 0x24, 2, 1, ch, bytes, (u8)(bytes * 8), 1, (u8)rate, (u8)(rate >> 8), (u8)(rate >> 16));
    ADD(9, 5, ep, 0x05, (u8)mps, (u8)(mps >> 8), 1, 0, 0);
    ADD(7, 0x25, 1, 1, 0, 0, 0);
}
static void add_if0(u8 ifn) { ADD(9, 4, ifn, 0, 0, 1, 2, 0, 0); }
static void add_hid(u8 ifn) { ADD(9, 4, ifn, 0, 1, 3, 0, 0, 0); ADD(9, 0x21, 0x11, 1, 0, 1, 0x22, 60, 0); ADD(7, 5, (u8)(0x83 + ifn), 3, 64, 0, 1); }
static void plug(u32 held) {
    cfg_end();
    g_usb_dev[0] = (SimUsbDev){ 0x1234, 0x5678, g_cfg, g_len, held };
    g_usb_ndev = 1; g_usb_set_rate = g_usb_set_rate_calls = 0; g_usb_open_ifs = 0;
}
static UsbMic m;

int main(void) {
    g_sim_t0 = sim_real_ns();

    printf("[ordinary USB headset]\n");
    cfg_begin(); add_ac(); add_if0(1); add_as(1, 1, 0x01, 2, 2, 48000, 192); add_if0(2); add_as(2, 1, 0x82, 1, 2, 48000, 96); plug(1u << 1);
    CHECK(usb_mic_open(&m), "opens");
    CHECK(m.ifnum == 2 && m.channels == 1 && m.subframe_size == 2 && m.sample_rate == 48000, "if=%u ch=%u bytes=%u rate=%u", m.ifnum, m.channels, m.subframe_size, m.sample_rate);
    usb_mic_close(&m); CHECK(g_usb_open_ifs == 0, "releases every interface");

    printf("[wireless dongle: long descriptor, mic described after byte 512]\n");
    cfg_begin(); add_ac();
    for (u8 i = 0; i < 16; i++) add_hid((u8)(3 + i));
    add_if0(1); add_as(1, 1, 0x01, 2, 2, 48000, 192); add_if0(2); add_as(2, 1, 0x82, 1, 2, 16000, 32); plug(1u << 1);
    CHECK(g_len > 512, "descriptor has %u bytes", g_len);
    CHECK(usb_mic_open(&m), "opens");
    CHECK(m.channels == 1 && m.subframe_size == 2 && m.sample_rate == 16000, "real format, not a guess: ch=%u bytes=%u rate=%u", m.channels, m.subframe_size, m.sample_rate);
    CHECK(g_usb_set_rate == 16000, "asks the device for its own rate: %u", g_usb_set_rate);
    usb_mic_close(&m); CHECK(g_usb_open_ifs == 0, "releases every interface");

    printf("[UAC2 dongle: stereo 24-bit mic]\n");
    cfg_begin(); ADD(9, 4, 0, 0, 0, 1, 1, 0x20, 0);
    ADD(9, 4, 2, 0, 0, 1, 2, 0x20, 0); ADD(9, 4, 2, 1, 1, 1, 2, 0x20, 0);
    ADD(16, 0x24, 1, 3, 0, 1, 1, 0, 0, 0, 2, 0, 0, 0, 0, 0);
    ADD(6, 0x24, 2, 1, 3, 24); ADD(7, 5, 0x82, 0x05, 0x26, 0x01, 1); ADD(8, 0x25, 1, 0, 0, 0, 0, 0); plug(0);
    CHECK(usb_mic_open(&m), "opens");
    CHECK(m.channels == 2 && m.subframe_size == 3 && m.bit_resolution == 24, "ch=%u bytes=%u bits=%u", m.channels, m.subframe_size, m.bit_resolution);
    CHECK(g_usb_set_rate_calls == 0, "does not send the UAC1-only rate command");
    usb_mic_close(&m);

    printf("[format list: usable format is not alternate 1]\n");
    cfg_begin(); add_ac(); add_if0(2); add_as(2, 1, 0x82, 1, 2, 16000, 32); add_as(2, 2, 0x82, 1, 2, 48000, 96); plug(0);
    CHECK(usb_mic_open(&m) && m.alt_setting == 2 && m.sample_rate == 48000, "prefers 48 kHz: alt=%u rate=%u", m.alt_setting, m.sample_rate);
    usb_mic_close(&m);

    printf("[dongle whose free speaker has a sync endpoint, listed before the mic]\n");
    cfg_begin(); add_ac(); add_if0(1);
    ADD(9, 4, 1, 1, 2, 1, 2, 0, 0); ADD(7, 0x24, 1, 1, 1, 1, 0); ADD(11, 0x24, 2, 1, 2, 2, 16, 1, 0x80, 0xBB, 0);
    ADD(9, 5, 0x01, 0x05, 192, 0, 1, 0, 0x81); ADD(9, 5, 0x81, 0x01, 3, 0, 1, 4, 0);
    add_if0(2); add_as(2, 1, 0x82, 1, 2, 48000, 96); plug(0);
    CHECK(usb_mic_open(&m) && m.ifnum == 2 && m.ep_addr == 0x82, "opens the mic, not the speaker sync: if=%u ep=0x%02X", m.ifnum, m.ep_addr);
    usb_mic_close(&m); CHECK(g_usb_open_ifs == 0, "releases every interface");

    printf("[long descriptor on a dongle that rejects the short header read]\n");
    cfg_begin(); add_ac(); add_if0(1); add_as(1, 1, 0x81, 1, 2, 48000, 96);
    while (g_len < 540) ADD(9, 4, 5, 0, 0, 3, 0, 0, 0);
    plug(0); g_usb_reject_short_read = true;
    CHECK(usb_mic_open(&m), "mic described in the first 512 bytes still opens");
    usb_mic_close(&m);
    cfg_begin(); add_ac(); while (g_len < 530) ADD(9, 4, 5, 0, 0, 3, 0, 0, 0);
    add_if0(1); add_as(1, 1, 0x81, 1, 2, 48000, 96); plug(0);
    CHECK(usb_mic_open(&m), "mic described after byte 512 is still tried, as before");
    usb_mic_close(&m); g_usb_reject_short_read = false;

#ifdef USB_MIC_HAS_HINT
    printf("[mic listed BEFORE the speaker: audio service took the mic, speaker left over]\n");
    cfg_begin(); add_ac(); add_if0(1); add_as(1, 1, 0x81, 1, 2, 48000, 96); add_if0(2); add_as(2, 1, 0x02, 2, 2, 48000, 192); plug(1u << 1);
    CHECK(!usb_mic_open(&m), "cannot open yet (mic is taken)");
    CHECK(m.hint_valid && m.hint_vid == 0x1234 && m.hint_pid == 0x5678 && m.hint_ifnum == 1, "learns where the mic really is: if=%u", m.hint_ifnum);
    CHECK(g_usb_open_ifs == 0, "releases every interface");

    printf("[speaker-only USB adapter]\n");
    cfg_begin(); add_ac(); add_if0(1); add_as(1, 1, 0x01, 2, 2, 48000, 192); plug(0);
    CHECK(!usb_mic_open(&m) && !m.hint_valid, "no mic, no wrong hint");
#else
    CHECK(false, "[mic listed BEFORE the speaker] no way to learn where the mic is");
#endif
    printf("[usb mic] %s\n", g_checks_failed ? "FAILED" : "passed");
    return g_checks_failed ? 1 : 0;
}
