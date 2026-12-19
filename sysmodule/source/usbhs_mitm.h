#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     installed;
    Result   sm_open_rc;
    Result   install_rc;
    Result   clear_future_rc;
    Result   thread_rc;
    uint32_t queries_seen;
    uint32_t audio_sessions;
    uint32_t active_sessions;
    uint32_t requests_fwd;
    uint32_t fwd_failures;
    uint32_t denied_mic_count;
    uint16_t last_denied_vid;
    uint16_t last_denied_pid;
    uint8_t  last_denied_if;
} UsbHsMitmStats;

// Optional user override from config.ini for any extra 24-bit USB mic (0 = disabled).
void usbhs_mitm_set_extra_deny(uint16_t vid, uint16_t pid, uint8_t ifnum);

// Enable/disable universal UAC1 USB headset mic auto-unlock (default: true).
void usbhs_mitm_set_universal(bool enabled);

// Clears boot2's mitm.lst future declaration without installing a MITM (used in SAFE MODE).
Result usbhs_mitm_clear_future_only(void);

// Installs the usb:hs MITM (intercepting ONLY audio 0100000000000014), spawns the
// high-priority MITM thread on Core 3, and ALWAYS clears the future-MITM declaration.
bool usbhs_mitm_start(void);

// Snapshot live diagnostic counters (lock-free, safe to call from main/logging thread).
void usbhs_mitm_get_stats(UsbHsMitmStats *out);

#ifdef __cplusplus
}
#endif
