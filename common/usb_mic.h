#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __SWITCH__
#include <switch.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define USB_MIC_NB         8      // 8 batches in flight (64 ms at 8 ms/batch)
#define USB_MIC_MAX_UPB    8      // up to 8 x 1 ms URBs per batch
#define USB_MIC_SLOT_SIZE  0x1000 // 4 KB page-aligned DMA slot per batch (32 KB total)
#define USB_MIC_MAX_CFG    4096   // Largest USB configuration descriptor we read (wireless dongles exceed 512 bytes)
#define USB_MIC_HAS_HINT   1

typedef void (*UsbMicPcmCallback)(void *ctx, const int16_t *pcm, size_t frames, uint32_t channels);

typedef struct {
    bool     busy;
    uint64_t id;
    uint32_t reports;
    uint32_t requested;
    uint32_t got[USB_MIC_MAX_UPB];
} UsbMicBatch;

typedef struct {
    bool     is_open;
    bool     is_started;
    bool     usbhs_inited;
    bool     if_open;
    bool     ep_open;

    // Discovered UAC1 device properties
    uint16_t vid;
    uint16_t pid;
    uint8_t  ifnum;
    uint8_t  alt_setting;
    uint8_t  ep_addr;
    uint16_t max_pkt;
    uint32_t sample_rate;
    uint32_t channels;
    uint8_t  bit_resolution; // e.g., 24 or 16
    uint8_t  subframe_size;  // bytes per channel sample: 3 (24-bit), 2 (16-bit), 4 (32-bit)
    uint8_t  ac_ifnum;
    uint8_t  fu_id;
    bool     fu_found;
    bool     fu_muted_before;
    int16_t  fu_vol_before;
    int16_t  fu_vol_min;
    int16_t  fu_vol_max;
    int16_t  fu_vol_res;
    int16_t  fu_vol_cur;
    uint32_t fu_set_vol_rc;

    // Raw 24-bit diagnostics
    volatile int32_t peak_s24;
    uint8_t  raw_preview[12];
    bool     raw_preview_valid;

    // Diagnostics
    uint32_t init_rc;
    uint32_t query_rc;
    uint32_t acquire_rc;
    uint32_t set_alt_rc;
    uint32_t set_rate_rc;
    uint32_t unmute_rc;
    uint32_t open_ep_rc;
    uint32_t last_rc;
    uint32_t first_err;

    uint32_t batches_ok;
    uint32_t urbs_ok;
    uint32_t urbs_err;
    uint32_t urbs_short;
    uint32_t submit_err;
    uint32_t resyncs;
    uint32_t failed_in_row;
    uint32_t avail_as_count;
    uint16_t cfg_total;   // wTotalLength of the last device inspected
    bool     is_uac2;

    // The mic exists but another process (the console's audio service) owns its interface.
    bool     hint_valid;
    uint16_t hint_vid;
    uint16_t hint_pid;
    uint8_t  hint_ifnum;

    // Streaming schedule state
    uint16_t upb;
    uint32_t pkt_bytes;
    uint32_t batch_bytes;
    uint32_t urbs[USB_MIC_MAX_UPB];
    UsbMicBatch batches[USB_MIC_NB];
    uint32_t frame_next;
    uint32_t frame_mask;
    bool     need_resync;
    uint64_t seq;
    uint64_t last_ok_ms;

    // DMA memory (8 * 4 KB = 32 KB Heap, 0x1000-aligned)
    uint8_t *region;

#ifdef __SWITCH__
    UsbHsClientIfSession ifs;
    UsbHsClientEpSession ep;
    struct usb_endpoint_descriptor epd;
#endif
} UsbMic;

// Scans usb:hs for an unclaimed USB AudioStreaming IN microphone (e.g. 24-bit Razer BlackShark V3 X),
// parses its UAC1 descriptor, unmutes its Feature Unit if needed, activates the Isoch IN alt setting,
// and opens the Isochronous IN endpoint. Returns false if no free USB AudioStreaming IN mic exists.
bool usb_mic_open(UsbMic *u);

// Starts scheduling 8x8 ms Isochronous IN batches.
bool usb_mic_start(UsbMic *u);

// Waits up to timeout_ns for completed USB Isoch IN batches, converts 24-bit/16-bit LE PCM to int16_t,
// invokes cb(ctx, pcm, frames, channels), and immediately resubmits completed batches.
// Returns total frames delivered (>=0), or -1 if unplugged / fatal stream failure.
int usb_mic_poll_once(UsbMic *u, uint64_t timeout_ns, UsbMicPcmCallback cb, void *ctx);

// Cancels in-flight transfers, closes endpoint, restores alt=0, releases interface, exits usb:hs.
void usb_mic_close(UsbMic *u);

#ifdef __cplusplus
}
#endif
