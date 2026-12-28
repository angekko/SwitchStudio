#include "grcd.h"

#include <string.h>

void studio_grcd_init(StudioGrcd *g) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    mutexInit(&g->begin_mutex);
}

Result studio_grcd_open(StudioGrcd *g) {
    if (!g) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (g->sessions_open) return 0;

    Result rc = smGetService(&g->video_svc, "grc:d");
    if (R_FAILED(rc)) return rc;

    rc = smGetService(&g->audio_svc, "grc:d");
    if (R_FAILED(rc)) {
        serviceClose(&g->video_svc);
        return rc;
    }

    g->sessions_open = true;
    return 0;
}

void studio_grcd_close(StudioGrcd *g) {
    if (!g || !g->sessions_open) return;
    serviceClose(&g->video_svc);
    serviceClose(&g->audio_svc);
    g->sessions_open = false;
}

static Result _grcd_raw_transfer(Service *srv, GrcStream stream, void *buf, size_t size, u32 *data_size, u64 *start_ts, u32 *lost) {
    struct {
        u32 num_lost; // Named "num_frames" elsewhere; the recorder counts here what it dropped while we were away
        u32 data_size;
        u64 start_timestamp;
    } out;
    memset(&out, 0, sizeof(out));

    u32 s = (u32)stream;
    Result rc = serviceDispatchInOut(srv, 2, s, out,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { buf, size } },
    );
    if (R_SUCCEEDED(rc)) {
        if (data_size) *data_size = out.data_size;
        if (start_ts)  *start_ts  = out.start_timestamp;
        if (lost)      *lost      = out.num_lost;
    }
    return rc;
}

static bool _grcd_ensure_begin(StudioGrcd *g, Result *out_rc) {
    if (g->begin_called) return false;
    mutexLock(&g->begin_mutex);
    if (g->begin_called) {
        mutexUnlock(&g->begin_mutex);
        return false;
    }
    g->begin_called = true;
    // CRITICAL: grcdBegin (cmd 1) MUST ONLY EVER BE CALLED ONCE per boot!
    *out_rc = serviceDispatch(&g->video_svc, 1);
    mutexUnlock(&g->begin_mutex);
    return true;
}

Result studio_grcd_transfer_video(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us, u32 *out_lost) {
    if (!g || !g->sessions_open) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    Result rc = _grcd_raw_transfer(&g->video_svc, GrcStream_Video, buf, max_size, out_size, out_ts_us, out_lost);
    if (rc == GRCD_NOT_INITIALIZED) {
        Result brc = 0;
        if (_grcd_ensure_begin(g, &brc)) {
            if (R_FAILED(brc)) return brc;
            rc = _grcd_raw_transfer(&g->video_svc, GrcStream_Video, buf, max_size, out_size, out_ts_us, out_lost);
        }
    }
    return rc;
}

Result studio_grcd_transfer_audio(StudioGrcd *g, void *buf, size_t max_size, u32 *out_size, u64 *out_ts_us, u32 *out_lost) {
    if (!g || !g->sessions_open) return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
    Result rc = _grcd_raw_transfer(&g->audio_svc, GrcStream_Audio, buf, max_size, out_size, out_ts_us, out_lost);
    if (rc == GRCD_NOT_INITIALIZED) {
        Result brc = 0;
        if (_grcd_ensure_begin(g, &brc)) {
            if (R_FAILED(brc)) return brc;
            rc = _grcd_raw_transfer(&g->audio_svc, GrcStream_Audio, buf, max_size, out_size, out_ts_us, out_lost);
        }
    }
    return rc;
}
