#include "usb_mic.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#ifdef __SWITCH__

#define RC_USB_FRAME_WINDOW  0xD28C  // 2140-0105: start frame outside USB scheduling window
#define USB_MIC_FRAME_LEAD   16
#define USB_MIC_MAX_FAIL_ROW 250     // ~2 seconds of consecutive failed batches => unplugged

#define UAC_SET_CUR          0x01
#define UAC_GET_CUR          0x81
#define UAC_GET_MIN          0x82
#define UAC_GET_MAX          0x83
#define UAC_GET_RES          0x84
#define UAC_FU_MUTE_CTL      0x01
#define UAC_FU_VOL_CTL       0x02
#define UAC_EP_SAMFREQ_CTL   0x01

static inline uint64_t usb_now_ms(void) {
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

static void usb_note_err(UsbMic *u, Result rc) {
    if (R_FAILED(rc)) {
        u->last_rc = rc;
        if (u->first_err == 0) u->first_err = rc;
    }
}

// Page-aligned, cache-flushed Control Transfer helper (matches Horizon OS & eo-ic100-switch)
static Result usb_ctrl_xfer(UsbHsClientIfSession *s,
                            u8 bmRequestType, u8 bRequest,
                            u16 wValue, u16 wIndex, u16 wLength,
                            void *data, u32 *transferred) {
    size_t alloc_sz = ((size_t)(wLength ? wLength : 1) + 0xFFF) & ~0xFFF;
    u8 *buf = (u8 *)memalign(0x1000, alloc_sz);
    if (!buf) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    memset(buf, 0, alloc_sz);

    bool is_in = (bmRequestType & USB_ENDPOINT_IN) != 0;
    if (!is_in && wLength > 0 && data) {
        memcpy(buf, data, wLength);
    }
    armDCacheFlush(buf, alloc_sz);

    u32 got = 0;
    Result rc = usbHsIfCtrlXfer(s, bmRequestType, bRequest, wValue, wIndex, wLength, buf, &got);
    if (is_in) {
        armDCacheFlush(buf, alloc_sz);
        if (R_SUCCEEDED(rc) && data && wLength > 0) {
            u32 copy_n = (got < wLength) ? got : wLength;
            memcpy(data, buf, copy_n);
        }
    }
    if (transferred) *transferred = got;
    free(buf);
    return rc;
}

// Reads the whole configuration descriptor (header first, to learn its real length). Caller frees it.
static u8 *read_config_desc(UsbHsClientIfSession *s, u32 *out_len, u16 *out_total) {
    u8 head[9] = {0};
    u32 got = 0;
    u16 want = 512; // If the device rejects the short read, fall back to one fixed-size request
    if (R_SUCCEEDED(usb_ctrl_xfer(s, 0x80, 0x06, 0x0200, 0x0000, sizeof(head), head, &got)) && got >= 9) {
        want = (u16)(head[2] | (head[3] << 8));
        if (want < 9) return NULL;
    }
    if (out_total) *out_total = want;
    if (want > USB_MIC_MAX_CFG) want = USB_MIC_MAX_CFG;

    u8 *cfg = (u8 *)calloc(1, want);
    if (!cfg) return NULL;
    got = 0;
    if (R_FAILED(usb_ctrl_xfer(s, 0x80, 0x06, 0x0200, 0x0000, want, cfg, &got)) || got < 9) {
        free(cfg);
        return NULL;
    }
    u32 total = (u32)(cfg[2] | (cfg[3] << 8));
    if (out_total) *out_total = (u16)total; // Real length, also when the header read above was rejected
    *out_len = (total < got) ? total : got;
    return cfg;
}

// Finds the AudioStreaming interface that really carries a microphone: an alternate setting with an
// isochronous IN endpoint and no isochronous OUT one (a speaker's sync/feedback endpoint is also IN!).
// Returns 0xFF if the device has none.
static u8 find_mic_interface(const u8 *cfg, u32 len) {
    u8 ifnum = 0xFF;
    bool is_as = false, has_in = false, has_out = false;
    for (u32 pos = 0; pos + 2 <= len; pos += cfg[pos]) {
        u8 blen = cfg[pos], btype = cfg[pos + 1];
        if (blen < 2 || pos + blen > len) break;
        if (btype == 0x04 && blen >= 9) {
            if (is_as && has_in && !has_out) return ifnum;
            ifnum  = cfg[pos + 2];
            is_as  = (cfg[pos + 5] == 0x01 && cfg[pos + 6] == 0x02);
            has_in = has_out = false;
        } else if (btype == 0x05 && blen >= 7 && (cfg[pos + 3] & 0x03) == 0x01) {
            if (!(cfg[pos + 2] & USB_ENDPOINT_IN))   has_out = true;
            else if ((cfg[pos + 3] & 0x30) != 0x10)  has_in  = true; // 0x10 = explicit feedback endpoint
        }
    }
    return (is_as && has_in && !has_out) ? ifnum : 0xFF;
}

// Parsed USB Audio descriptor info for a target AudioStreaming interface
typedef struct {
    bool     found_as_in;
    bool     is_uac2;
    uint8_t  alt_setting;
    uint8_t  ep_addr;
    uint16_t max_pkt;
    uint8_t  channels;
    uint8_t  subframe_size;
    uint8_t  bit_resolution;
    uint32_t sample_rate;

    bool     found_fu;
    uint8_t  ac_ifnum;
    uint8_t  fu_id;
} UacParsedInfo;

static void parse_audio_config_desc(const u8 *cfg, u32 total_len, u8 target_ifnum, UacParsedInfo *out) {
    memset(out, 0, sizeof(*out));

    // Pass 1: Scan AudioControl (01/01) for Microphone Input Terminal -> Feature Unit chain
    u8 mic_it_ids[8];
    int mic_it_cnt = 0;
    u8 cur_if = 0xFF, cur_alt = 0, cur_cls = 0, cur_sub = 0;

    u32 pos = 0;
    while (pos + 2 <= total_len) {
        u8 blen  = cfg[pos];
        u8 btype = cfg[pos + 1];
        if (blen < 2 || pos + blen > total_len) break;

        if (btype == 0x04 && blen >= 9) { // Interface descriptor
            cur_if  = cfg[pos + 2];
            cur_alt = cfg[pos + 3];
            cur_cls = cfg[pos + 5];
            cur_sub = cfg[pos + 6];
        } else if (btype == 0x24 && cur_cls == 0x01 && cur_sub == 0x01 && blen >= 4) {
            u8 sub = cfg[pos + 2];
            if (sub == 0x02 && blen >= 12) { // INPUT_TERMINAL
                u8  term_id = cfg[pos + 3];
                u16 ttype   = (u16)(cfg[pos + 4] | (cfg[pos + 5] << 8));
                // 0x0200..0x02FF = Microphone family, 0x0402 = Headset
                if (((ttype >= 0x0200 && ttype <= 0x02FF) || ttype == 0x0402) && mic_it_cnt < 8) {
                    mic_it_ids[mic_it_cnt++] = term_id;
                    out->ac_ifnum = cur_if;
                }
            } else if (sub == 0x06 && blen >= 7) { // FEATURE_UNIT
                u8 unit_id = cfg[pos + 3];
                u8 src_id  = cfg[pos + 4];
                for (int i = 0; i < mic_it_cnt; i++) {
                    if (src_id == mic_it_ids[i]) {
                        out->found_fu = true;
                        out->fu_id    = unit_id;
                        out->ac_ifnum = cur_if;
                        break;
                    }
                }
            }
        }
        pos += blen;
    }

    // Pass 2: Scan target_ifnum AudioStreaming (01/02) alternates for Isochronous IN + Format Type I
    bool     cand_valid = false;
    uint8_t  cand_alt = 0, cand_ch = 0, cand_subframe = 0, cand_bits = 0;
    uint32_t cand_rate = 0;
    uint8_t  cand_ep = 0;
    uint16_t cand_mps = 0;
    bool     uac2 = false;

    cur_if = 0xFF; cur_alt = 0; cur_cls = 0; cur_sub = 0;
    pos = 0;
    while (pos + 2 <= total_len) {
        u8 blen  = cfg[pos];
        u8 btype = cfg[pos + 1];
        if (blen < 2 || pos + blen > total_len) break;

        if (btype == 0x04 && blen >= 9) {
            // Commit previous candidate if it had an Isoch IN endpoint
            if (cand_valid && cand_ep != 0) {
                // Prefer 48 kHz; otherwise take first valid Isoch IN alt
                if (!out->found_as_in || (cand_rate == 48000 && out->sample_rate != 48000)) {
                    out->found_as_in    = true;
                    out->alt_setting    = cand_alt;
                    out->ep_addr        = cand_ep;
                    out->max_pkt        = cand_mps;
                    out->channels       = cand_ch ? cand_ch : 1;
                    out->subframe_size  = cand_subframe ? cand_subframe : 2;
                    out->bit_resolution = cand_bits ? cand_bits : (uint8_t)(out->subframe_size * 8);
                    out->sample_rate    = cand_rate ? cand_rate : 48000;
                }
            }
            cur_if  = cfg[pos + 2];
            cur_alt = cfg[pos + 3];
            cur_cls = cfg[pos + 5];
            cur_sub = cfg[pos + 6];
            uac2 = (cfg[pos + 7] == 0x20); // bInterfaceProtocol IP_VERSION_02_00
            if (cur_if == target_ifnum) out->is_uac2 = uac2;
            cand_valid = (cur_if == target_ifnum && cur_cls == 0x01 && cur_sub == 0x02 && cur_alt > 0);
            cand_alt = cur_alt;
            cand_ch = 0; cand_subframe = 0; cand_bits = 0; cand_rate = 0;
            cand_ep = 0; cand_mps = 0;
        } else if (cand_valid) {
            if (uac2 && btype == 0x24 && blen >= 16 && cfg[pos + 2] == 0x01) {
                cand_ch = cfg[pos + 10];       // UAC2 AS_GENERAL carries the channel count
            } else if (uac2 && btype == 0x24 && blen >= 6 && cfg[pos + 2] == 0x02 && cfg[pos + 3] == 0x01) {
                cand_subframe = cfg[pos + 4];  // UAC2 FORMAT_TYPE_I: subslot size + resolution only.
                cand_bits     = cfg[pos + 5];  // The rate lives in a clock entity; 48 kHz is assumed below.
            } else if (!uac2 && btype == 0x24 && blen >= 11 && cfg[pos + 2] == 0x02 && cfg[pos + 3] == 0x01) {
                // CS_INTERFACE FORMAT_TYPE (Type I PCM)
                cand_ch       = cfg[pos + 4];
                cand_subframe = cfg[pos + 5];
                cand_bits     = cfg[pos + 6];
                u8 freq_type  = cfg[pos + 7];
                if (freq_type == 0 && blen >= 14) {
                    // Continuous range [min, max] -> prefer 48000 if inside range
                    u32 fmin = (u32)cfg[pos + 8]  | ((u32)cfg[pos + 9]  << 8) | ((u32)cfg[pos + 10] << 16);
                    u32 fmax = (u32)cfg[pos + 11] | ((u32)cfg[pos + 12] << 8) | ((u32)cfg[pos + 13] << 16);
                    cand_rate = (48000 >= fmin && 48000 <= fmax) ? 48000 : fmax;
                } else {
                    // Discrete sampling frequencies
                    for (u8 fi = 0; fi < freq_type && (u32)(8 + fi * 3 + 3) <= blen; fi++) {
                        u32 f = (u32)cfg[pos + 8 + fi * 3] |
                                ((u32)cfg[pos + 9 + fi * 3] << 8) |
                                ((u32)cfg[pos + 10 + fi * 3] << 16);
                        if (cand_rate == 0 || f == 48000) cand_rate = f;
                    }
                }
            } else if (btype == 0x05 && blen >= 7) {
                // Endpoint descriptor: Isochronous IN (addr & 0x80, (attr & 3) == 1)
                u8  ep_addr = cfg[pos + 2];
                u8  ep_attr = cfg[pos + 3];
                u16 ep_mps  = (u16)(cfg[pos + 4] | (cfg[pos + 5] << 8));
                bool isoc = (ep_attr & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_ISOCHRONOUS;
                if (isoc && !(ep_addr & USB_ENDPOINT_IN)) {
                    cand_valid = false; // Speaker setting: its IN endpoint is only clock feedback, not a mic
                } else if (isoc && (ep_attr & 0x30) != 0x10) {
                    cand_ep  = ep_addr;
                    cand_mps = ep_mps;
                }
            }
        }
        pos += blen;
    }
    if (cand_valid && cand_ep != 0) {
        if (!out->found_as_in || (cand_rate == 48000 && out->sample_rate != 48000)) {
            out->found_as_in    = true;
            out->alt_setting    = cand_alt;
            out->ep_addr        = cand_ep;
            out->max_pkt        = cand_mps;
            out->channels       = cand_ch ? cand_ch : 1;
            out->subframe_size  = cand_subframe ? cand_subframe : 2;
            out->bit_resolution = cand_bits ? cand_bits : (uint8_t)(out->subframe_size * 8);
            out->sample_rate    = cand_rate ? cand_rate : 48000;
        }
    }
}

static void unmute_mic_feature_unit(UsbMic *u, UsbHsClientIfSession *ac_sess, u8 fu_id, u8 ac_ifnum) {
    u8 muted = 0;
    u32 got = 0;
    u16 wIdx = (u16)(((u16)fu_id << 8) | ac_ifnum);
    // 1. Ensure master channel (0) is unmuted
    Result rc = usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_CUR, (u16)(UAC_FU_MUTE_CTL << 8 | 0), wIdx, 1, &muted, &got);
    if (R_SUCCEEDED(rc)) {
        u->fu_muted_before = (muted != 0);
        if (muted != 0) {
            u8 zero = 0;
            u->unmute_rc = usb_ctrl_xfer(ac_sess, 0x21, UAC_SET_CUR, (u16)(UAC_FU_MUTE_CTL << 8 | 0), wIdx, 1, &zero, NULL);
        }
    }

    // 2. Query hardware preamp range (CUR/MIN/MAX/RES in 1/256 dB units) and boost cleanly!
    u8 vbuf[2] = {0}, vmin_b[2] = {0}, vmax_b[2] = {0}, vres_b[2] = {0};
    rc = usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_CUR, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, vbuf, &got);
    if (R_SUCCEEDED(rc) && got >= 2) {
        s16 vcur = (s16)(vbuf[0] | (vbuf[1] << 8));
        u->fu_vol_before = vcur;
        u->fu_vol_cur    = vcur;

        Result rmin = usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_MIN, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, vmin_b, &got);
        Result rmax = usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_MAX, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, vmax_b, &got);
        Result rres = usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_RES, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, vres_b, &got);
        if (R_SUCCEEDED(rmin) && R_SUCCEEDED(rmax)) {
            s16 vmin = (s16)(vmin_b[0] | (vmin_b[1] << 8));
            s16 vmax = (s16)(vmax_b[0] | (vmax_b[1] << 8));
            s16 vres = (R_SUCCEEDED(rres)) ? (s16)(vres_b[0] | (vres_b[1] << 8)) : 256;
            if (vres <= 0) vres = 1;
            u->fu_vol_min = vmin;
            u->fu_vol_max = vmax;
            u->fu_vol_res = vres;

            // Target optimal studio hardware preamp: up to vmax (capped at +24.0 dB = 6144 to prevent ADC overdrive)
            s16 target = vmax;
            if (target > 6144 && vmin < 6144) {
                int32_t steps = (6144 - (int32_t)vmin) / (int32_t)vres;
                target = (s16)((int32_t)vmin + steps * (int32_t)vres);
            }
            if (target > vcur) {
                u8 tbuf[2] = { (u8)(target & 0xFF), (u8)((u16)target >> 8) };
                u->fu_set_vol_rc = usb_ctrl_xfer(ac_sess, 0x21, UAC_SET_CUR, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, tbuf, NULL);
                // Read back to verify hardware accepted the new gain
                u8 rdbuf[2] = {0};
                if (R_SUCCEEDED(usb_ctrl_xfer(ac_sess, 0xA1, UAC_GET_CUR, (u16)(UAC_FU_VOL_CTL << 8 | 0), wIdx, 2, rdbuf, &got)) && got >= 2) {
                    u->fu_vol_cur = (s16)(rdbuf[0] | (rdbuf[1] << 8));
                }
            }
        }
    }
}

static void schedule_from_now(UsbMic *u) {
    u32 cur = 0;
    if (R_SUCCEEDED(usbHsIfGetCurrentFrame(&u->ifs, &cur))) {
        u->frame_next = cur + USB_MIC_FRAME_LEAD;
    }
}

static void resync_frame(UsbMic *u) {
    u32 cur = 0;
    u->need_resync = false;
    if (R_FAILED(usbHsIfGetCurrentFrame(&u->ifs, &cur))) return;
    u32 ahead = (u->frame_next - cur) & u->frame_mask;
    u32 half  = (u->frame_mask >> 1) + 1;
    if (ahead >= half || ahead < 2) {
        u->frame_next = cur + USB_MIC_FRAME_LEAD;
        u->resyncs++;
    }
}

static void submit_batch(UsbMic *u, int bi) {
    if (u->need_resync) resync_frame(u);

    u8 *buf = u->region + (size_t)bi * USB_MIC_SLOT_SIZE;
    armDCacheFlush(buf, USB_MIC_SLOT_SIZE);

    for (int attempt = 0; attempt < 2; attempt++) {
        u64 id = (u->seq++ << 8) | (u64)bi;
        u32 xfer_id = 0;
        Result rc = usbHsEpBatchBufferAsync(&u->ep, buf, u->urbs, u->upb, id, 0,
                                            u->frame_next & u->frame_mask, &xfer_id);
        if (R_SUCCEEDED(rc)) {
            u->frame_next += u->upb;
            UsbMicBatch *b = &u->batches[bi];
            memset(b, 0, sizeof(*b));
            b->busy = true;
            b->id   = id;
            return;
        }
        u->submit_err++;
        usb_note_err(u, rc);
        if (rc != RC_USB_FRAME_WINDOW || attempt) break;
        schedule_from_now(u);
        u->resyncs++;
    }
    u->batches[bi].busy = false;
}

static int decode_and_deliver_urb(UsbMic *u, const u8 *raw, u32 bytes, UsbMicPcmCallback cb, void *ctx) {
    u32 ch = (u->channels >= 2) ? 2 : 1;
    u32 sf = u->subframe_size;
    if (sf < 2 || sf > 4) sf = 2;
    u32 bpf = ch * sf;
    u32 frames = bytes / bpf;
    if (frames == 0) return 0;

    int16_t pcm[512 * 2];
    if (frames > 512) frames = 512;

    if (!u->raw_preview_valid && bytes >= 12) {
        memcpy(u->raw_preview, raw, 12);
        u->raw_preview_valid = true;
    }

    if (sf == 3) {
        // 24-bit signed little-endian PCM -> lossless +12 dB (4x) studio headroom recovery -> 16-bit PCM!
        // Preserves 2 extra bits of real 24-bit dynamic range before 16-bit conversion (zero quantization hiss),
        // with smooth saturation above 80% full scale so shouting never hard-clips.
        int32_t blk_peak24 = 0;
        for (u32 i = 0; i < frames * ch; i++) {
            const u8 *p = raw + (size_t)i * 3;
            uint32_t u24 = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
            if (p[2] & 0x80) u24 |= 0xFF000000U;
            int32_t s24 = (int32_t)u24;
            int32_t a24 = (s24 < 0) ? -s24 : s24;
            if (a24 > blk_peak24) blk_peak24 = a24;

            // +12 dB (>> 6 instead of >> 8) with soft knee above +/-26214
            int32_t s16 = (s24 + 32) >> 6;
            if (s16 > 26214) {
                int32_t over = s16 - 26214;
                s16 = 26214 + (over * 6553) / (over + 6553);
            } else if (s16 < -26214) {
                int32_t over = -s16 - 26214;
                s16 = -(26214 + (over * 6553) / (over + 6553));
            }
            if (s16 > 32767)  s16 = 32767;
            if (s16 < -32768) s16 = -32768;
            pcm[i] = (int16_t)s16;
        }
        if (blk_peak24 > u->peak_s24) u->peak_s24 = blk_peak24;
    } else if (sf == 4) {
        // 32-bit signed little-endian PCM -> 16-bit
        for (u32 i = 0; i < frames * ch; i++) {
            int32_t s32 = 0;
            memcpy(&s32, raw + (size_t)i * 4, 4);
            pcm[i] = (int16_t)(s32 >> 16);
        }
    } else {
        // 16-bit signed little-endian PCM
        memcpy(pcm, raw, (size_t)frames * ch * sizeof(int16_t));
    }

    if (cb) cb(ctx, pcm, frames, ch);
    return (int)frames;
}

static int handle_report(UsbMic *u, const UsbHsXferReport *r, UsbMicPcmCallback cb, void *ctx) {
    bool failed = R_FAILED(r->res);
    if (failed) {
        u->urbs_err++;
        usb_note_err(u, r->res);
        u->need_resync = true;
    } else {
        u->urbs_ok++;
        if (r->transferredSize < u->pkt_bytes) u->urbs_short++;
    }

    int bi = (int)(r->id & 0xFF);
    if (bi < 0 || bi >= USB_MIC_NB || !u->batches[bi].busy || u->batches[bi].id != r->id) {
        return 0;
    }

    UsbMicBatch *b = &u->batches[bi];
    u32 got = failed ? 0 : r->transferredSize;
    if (b->reports < u->upb) {
        b->got[b->reports] = got;
    }
    b->reports++;
    b->requested += r->requestedSize;

    // Wait until all URBs in this batch have reported (supports both 1-report/URB and 1-report/batch)
    if (b->reports < u->upb && b->requested < u->batch_bytes) {
        return 0;
    }

    u8 *buf = u->region + (size_t)bi * USB_MIC_SLOT_SIZE;
    armDCacheFlush(buf, USB_MIC_SLOT_SIZE);

    int frames_delivered = 0;
    u32 total_bytes = 0;

    if (b->reports == 1 && u->upb > 1 && b->requested >= u->batch_bytes) {
        // Single combined report for the whole batch
        u32 n = (b->got[0] <= u->batch_bytes) ? b->got[0] : u->batch_bytes;
        total_bytes = n;
        if (n > 0) frames_delivered += decode_and_deliver_urb(u, buf, n, cb, ctx);
    } else {
        // Standard HOS 22+/23+: one report per URB; URB i always lands at buf + i * pkt_bytes!
        for (u16 i = 0; i < u->upb; i++) {
            u32 n = (b->got[i] <= u->pkt_bytes) ? b->got[i] : u->pkt_bytes;
            total_bytes += n;
            if (n > 0) {
                frames_delivered += decode_and_deliver_urb(u, buf + (size_t)i * u->pkt_bytes, n, cb, ctx);
            }
        }
    }

    if (total_bytes > 0) {
        u->batches_ok++;
        u->failed_in_row = 0;
        u->last_ok_ms = usb_now_ms();
    } else {
        u->failed_in_row++;
    }

    b->busy = false;
    if (u->is_started) {
        submit_batch(u, bi);
    }
    return frames_delivered;
}

bool usb_mic_open(UsbMic *u) {
    if (!u) return false;
    memset(u, 0, sizeof(*u));

    Result rc = usbHsInitialize();
    u->init_rc = rc;
    if (R_FAILED(rc)) {
        usb_note_err(u, rc);
        return false;
    }
    u->usbhs_inited = true;

    // Query all available USB Audio interfaces (Class 0x01: AudioControl 01/01 + AudioStreaming 01/02)
    static UsbHsInterface avail[16];
    UsbHsInterfaceFilter flt;
    memset(&flt, 0, sizeof(flt));
    flt.Flags           = UsbHsInterfaceFilterFlags_bInterfaceClass;
    flt.bInterfaceClass = 0x01; // USB Audio Class

    s32 total = 0;
    rc = usbHsQueryAvailableInterfaces(&flt, avail, sizeof(avail), &total);
    u->query_rc = rc;
    if (R_FAILED(rc) || total <= 0) {
        usb_note_err(u, rc);
        usb_mic_close(u);
        return false;
    }
    if (total > 16) total = 16;

    // Try every unclaimed AudioStreaming (01/02) interface until we find one with an Isochronous IN mic EP!
    UacParsedInfo parsed;
    memset(&parsed, 0, sizeof(parsed));
    struct usb_endpoint_descriptor *epd = NULL;
    int chosen_ac_idx = -1;

    for (s32 i = 0; i < total; i++) {
        if (avail[i].inf.interface_desc.bInterfaceClass != 0x01 ||
            avail[i].inf.interface_desc.bInterfaceSubClass != 0x02) {
            continue;
        }
        u->avail_as_count++;

        UsbHsInterface *as_it = &avail[i];
        struct usb_device_descriptor dd;
        memcpy(&dd, &as_it->device_desc, sizeof(dd));
        u8 cand_ifnum = as_it->inf.interface_desc.bInterfaceNumber;

        rc = usbHsAcquireUsbIf(&u->ifs, as_it);
        u->acquire_rc = rc;
        if (R_FAILED(rc)) {
            usb_note_err(u, rc);
            continue;
        }
        u->if_open = true;

        memset(&parsed, 0, sizeof(parsed));
        u8  mic_if  = 0xFF;
        u32 cfg_len = 0;
        u8 *cfg = read_config_desc(&u->ifs, &cfg_len, &u->cfg_total);
        bool cfg_complete = cfg && cfg_len >= u->cfg_total;
        if (cfg) {
            parse_audio_config_desc(cfg, cfg_len, cand_ifnum, &parsed);
            mic_if = find_mic_interface(cfg, cfg_len);
            free(cfg);
        }

        u8 chosen_alt = parsed.found_as_in ? parsed.alt_setting : 1;
        // With the full descriptor in hand there is no need to guess: no mic described here = not a mic.
        bool worth_trying = parsed.found_as_in || !cfg_complete;
        rc = worth_trying ? usbHsIfSetInterface(&u->ifs, NULL, chosen_alt) : 0;
        if (worth_trying) u->set_alt_rc = rc;
        if (worth_trying && R_SUCCEEDED(rc)) {
            for (int e = 0; e < 15; e++) {
                struct usb_endpoint_descriptor *cand = &u->ifs.inf.inf.input_endpoint_descs[e];
                if (cand->bLength > 0 &&
                    (!parsed.found_as_in || cand->bEndpointAddress == parsed.ep_addr) &&
                    (cand->bEndpointAddress & USB_ENDPOINT_IN) &&
                    (cand->bmAttributes & USB_TRANSFER_TYPE_MASK) == USB_TRANSFER_TYPE_ISOCHRONOUS) {
                    epd = cand;
                    break;
                }
            }
        }

        if (epd) {
            u->vid         = dd.idVendor;
            u->pid         = dd.idProduct;
            u->ifnum       = cand_ifnum;
            u->alt_setting = chosen_alt;
            u->is_uac2     = parsed.is_uac2;
            u->hint_valid  = false;
            // Find matching AudioControl (01/01) on same device (for Feature Unit unmute)
            for (s32 j = 0; j < total; j++) {
                if (avail[j].inf.interface_desc.bInterfaceClass == 0x01 &&
                    avail[j].inf.interface_desc.bInterfaceSubClass == 0x01 &&
                    avail[j].busID == as_it->busID &&
                    avail[j].deviceID == as_it->deviceID) {
                    chosen_ac_idx = (int)j;
                    break;
                }
            }
            break;
        }

        // This is the speaker, but its device does have a mic elsewhere: if that interface is not free,
        // the console's audio service took it. Remember it so the usb:hs MITM can reserve the right one.
        if (mic_if != 0xFF && mic_if != cand_ifnum) {
            bool mic_is_free = false;
            for (s32 j = 0; j < total; j++) {
                if (avail[j].busID == as_it->busID && avail[j].deviceID == as_it->deviceID &&
                    avail[j].inf.interface_desc.bInterfaceNumber == mic_if) {
                    mic_is_free = true;
                    break;
                }
            }
            if (!mic_is_free) {
                u->hint_valid = true;
                u->hint_vid   = dd.idVendor;
                u->hint_pid   = dd.idProduct;
                u->hint_ifnum = mic_if;
            }
        }

        // Not an Isoch IN mic (probably an OUT speaker interface) -> restore alt=0 and release cleanly!
        usbHsIfSetInterface(&u->ifs, NULL, 0);
        usbHsIfClose(&u->ifs);
        u->if_open = false;
    }

    if (!epd || !u->if_open) {
        u->last_rc = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        usb_mic_close(u);
        return false;
    }

    // If AudioControl (if#1) is also free and a mic Feature Unit exists, verify it's unmuted!
    if (parsed.found_fu) {
        u->fu_found = true;
        u->fu_id    = parsed.fu_id;
        u->ac_ifnum = parsed.ac_ifnum;
        if (chosen_ac_idx >= 0) {
            UsbHsClientIfSession ac_sess;
            memset(&ac_sess, 0, sizeof(ac_sess));
            if (R_SUCCEEDED(usbHsAcquireUsbIf(&ac_sess, &avail[chosen_ac_idx]))) {
                unmute_mic_feature_unit(u, &ac_sess, parsed.fu_id, parsed.ac_ifnum);
                usbHsIfClose(&ac_sess);
            }
        }
    }

    u->epd            = *epd;
    u->ep_addr        = epd->bEndpointAddress;
    u->max_pkt        = epd->wMaxPacketSize;
    u->channels       = parsed.found_as_in ? parsed.channels : 1;
    u->subframe_size  = parsed.found_as_in ? parsed.subframe_size : 3;
    u->bit_resolution = parsed.found_as_in ? parsed.bit_resolution : 24;
    u->sample_rate    = parsed.found_as_in ? parsed.sample_rate : 48000;

    if (u->channels == 0 || u->channels > 2) u->channels = 1;
    if (u->subframe_size < 2 || u->subframe_size > 4) u->subframe_size = 3;
    if (u->sample_rate == 0) u->sample_rate = 48000;

    // Best-effort UAC1 SET_CUR sampling frequency on the Isoch IN endpoint (single-rate mics may STALL cleanly)
    u8 rate3[3] = {
        (u8)(u->sample_rate & 0xFF),
        (u8)((u->sample_rate >> 8) & 0xFF),
        (u8)((u->sample_rate >> 16) & 0xFF)
    };
    if (!u->is_uac2) { // UAC2 has no endpoint rate control
        u->set_rate_rc = usb_ctrl_xfer(&u->ifs, 0x22, UAC_SET_CUR, (u16)(UAC_EP_SAMFREQ_CTL << 8),
                                       u->ep_addr, 3, rate3, NULL);
    }

    // Open Isochronous IN endpoint: maxUrbCount=16, maxXferSize=wMaxPacketSize (proven on HOS 22.1+)
    rc = usbHsIfOpenUsbEp(&u->ifs, &u->ep, 16, u->epd.wMaxPacketSize, &u->epd);
    u->open_ep_rc = rc;
    if (R_FAILED(rc)) {
        usb_note_err(u, rc);
        usb_mic_close(u);
        return false;
    }
    u->ep_open = true;

    // Allocate 8 x 4 KB page-aligned DMA slots (32 KB total on Heap)
    u->region = (uint8_t *)memalign(0x1000, (size_t)USB_MIC_NB * USB_MIC_SLOT_SIZE);
    if (!u->region) {
        u->last_rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        usb_mic_close(u);
        return false;
    }
    memset(u->region, 0, (size_t)USB_MIC_NB * USB_MIC_SLOT_SIZE);

    // Configure URBs per batch (each URB requests max_pkt bytes = 1 ms audio; e.g. 8 * 144 = 1152 <= 4096)
    u->pkt_bytes = u->epd.wMaxPacketSize;
    if (u->pkt_bytes == 0 || u->pkt_bytes > USB_MIC_SLOT_SIZE) {
        usb_mic_close(u);
        return false;
    }
    u16 max_upb = (u16)(USB_MIC_SLOT_SIZE / u->pkt_bytes);
    if (max_upb > USB_MIC_MAX_UPB) max_upb = USB_MIC_MAX_UPB;
    if (max_upb < 1) max_upb = 1;
    u->upb = max_upb;
    u->batch_bytes = (uint32_t)u->upb * u->pkt_bytes;
    for (u16 i = 0; i < u->upb; i++) {
        u->urbs[i] = u->pkt_bytes;
    }

    // Auto-detect 11-bit (0..2047) vs free-running USB frame counter
    u32 f0 = 0, f1 = 0;
    usbHsIfGetCurrentFrame(&u->ifs, &f0);
    svcSleepThread(2000000ULL);
    usbHsIfGetCurrentFrame(&u->ifs, &f1);
    u->frame_mask = (f0 < 2048 && f1 < 2048) ? 0x7FFU : 0xFFFFFFFFU;

    u->is_open = true;
    return true;
}

bool usb_mic_start(UsbMic *u) {
    if (!u || !u->is_open) return false;
    if (u->is_started) return true;

    memset(u->batches, 0, sizeof(u->batches));
    u->seq           = 0;
    u->need_resync   = false;
    u->failed_in_row = 0;
    u->last_ok_ms    = usb_now_ms();
    u->is_started    = true;

    // Read current USB bus frame immediately before queueing all 8 batches
    schedule_from_now(u);
    for (int bi = 0; bi < USB_MIC_NB; bi++) {
        submit_batch(u, bi);
    }
    return true;
}

int usb_mic_poll_once(UsbMic *u, uint64_t timeout_ns, UsbMicPcmCallback cb, void *ctx) {
    if (!u || !u->is_started) return 0;

    // Non-blocking check for USB unplug
    Event *chg = usbHsGetInterfaceStateChangeEvent();
    if (chg && R_SUCCEEDED(eventWait(chg, 0))) {
        eventClear(chg);
        static UsbHsInterface acq[4];
        s32 n_acq = 0;
        bool still_present = false;
        if (R_SUCCEEDED(usbHsQueryAcquiredInterfaces(acq, sizeof(acq), &n_acq))) {
            for (s32 i = 0; i < n_acq && i < 4; i++) {
                if (acq[i].inf.ID == usbHsIfGetID(&u->ifs)) {
                    still_present = true;
                    break;
                }
            }
        }
        if (!still_present) {
            u->last_rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
            return -1;
        }
    }

    int total_frames = 0;
    Result rc = eventWait(usbHsEpGetXferEvent(&u->ep), timeout_ns);
    if (R_SUCCEEDED(rc)) {
        eventClear(usbHsEpGetXferEvent(&u->ep));

        // Drain all completed reports (up to NB * UPB can accumulate; loop until short read)
        UsbHsXferReport reps[32];
        u32 count = 32;
        while (count == 32 && u->is_started) {
            count = 0;
            rc = usbHsEpGetXferReport(&u->ep, reps, 32, &count);
            if (R_FAILED(rc)) {
                usb_note_err(u, rc);
                return -1;
            }
            for (u32 k = 0; k < count && k < 32; k++) {
                total_frames += handle_report(u, &reps[k], cb, ctx);
            }
        }
    }

    // Retry any idle batches whose previous submit failed
    for (int bi = 0; bi < USB_MIC_NB && u->is_started; bi++) {
        if (!u->batches[bi].busy) {
            submit_batch(u, bi);
        }
    }

    if (u->failed_in_row > USB_MIC_MAX_FAIL_ROW) {
        return -1;
    }

    return total_frames;
}

void usb_mic_close(UsbMic *u) {
    if (!u) return;
    u->is_started = false;
    u->is_open    = false;

    // CRITICAL: Close endpoint FIRST so usb:hs cancels all in-flight DMA before freeing region!
    if (u->ep_open) {
        usbHsEpClose(&u->ep);
        u->ep_open = false;
    }
    if (u->region) {
        free(u->region);
        u->region = NULL;
    }
    if (u->if_open) {
        usbHsIfSetInterface(&u->ifs, NULL, 0);
        usbHsIfClose(&u->ifs);
        u->if_open = false;
    }
    if (u->usbhs_inited) {
        usbHsExit();
        u->usbhs_inited = false;
    }
}

#else
bool usb_mic_open(UsbMic *u) { (void)u; return false; }
bool usb_mic_start(UsbMic *u) { (void)u; return false; }
int usb_mic_poll_once(UsbMic *u, uint64_t timeout_ns, UsbMicPcmCallback cb, void *ctx) {
    (void)u; (void)timeout_ns; (void)cb; (void)ctx; return 0;
}
void usb_mic_close(UsbMic *u) { (void)u; }
#endif
