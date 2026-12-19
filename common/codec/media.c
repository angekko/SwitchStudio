// Compartilhado pelo sys-studio e pela bancada. Uma instância, uma thread.
#include "media.h"
#include <string.h>
#include <voAAC.h>
#include <voMem.h>

static _Alignas(32) uint8_t pool[64 * 1024];
static size_t used;
static VO_AUDIO_CODECAPI api;
static VO_HANDLE codec;

static VO_U32 take(VO_S32 id, VO_MEM_INFO *m) {
    (void)id;
    if (!m || m->Size <= 0 || (size_t)m->Size > sizeof pool - used)
        return VO_ERR_INVALID_ARG;
    m->VBuffer = pool + used;
    used = (used + m->Size + 31u) & ~(size_t)31u;
    return VO_ERR_NONE;
}
static VO_U32 release(VO_S32 id, VO_PTR ptr) {
    (void)id; (void)ptr; // a arena inteira é reciclada na próxima sessão
    return VO_ERR_NONE;
}
static VO_U32 fill(VO_S32 id, VO_PTR p, VO_U8 c, VO_U32 n) {
    (void)id; memset(p, c, n); return VO_ERR_NONE;
}
static VO_U32 copy(VO_S32 id, VO_PTR p, VO_PTR src, VO_U32 n) {
    (void)id; memmove(p, src, n); return VO_ERR_NONE;
}
static VO_U32 check(VO_S32 id, VO_PTR p, VO_U32 n) {
    (void)id; (void)n; return p ? VO_ERR_NONE : VO_ERR_INVALID_ARG;
}
static VO_MEM_OPERATOR ops = {
    .Alloc=take, .Free=release, .Set=fill, .Copy=copy, .Move=copy, .Check=check
};

void live_close(void) {
    if (codec) api.Uninit(codec);
    codec = NULL;
}

size_t live_used(void) { return used; }

int live_init(void) {
    live_close();
    used = 0;
    VO_CODEC_INIT_USERDATA user = {.memflag=VO_IMF_USERMEMOPERATOR, .memData=&ops};
    AACENC_PARAM param = {.sampleRate=48000, .bitRate=128000, .nChannels=2, .adtsUsed=0};
    if (voGetAACEncAPI(&api) != VO_ERR_NONE) return 1;
    if (api.Init(&codec, VO_AUDIO_CodingAAC, &user) != VO_ERR_NONE) {
        codec = NULL;
        return 2;
    }
    if (api.SetParam(codec, VO_PID_AAC_ENCPARAM, &param) != VO_ERR_NONE) {
        live_close();
        return 3;
    }
    return 0;
}

size_t live_audio_header(uint8_t *out) {
    // AAC-LC, frequência de índice 3 (48 kHz), estéreo.
    const uint8_t asc[] = {0xaf, 0, 0x11, 0x90};
    memcpy(out, asc, sizeof asc);
    return sizeof asc;
}

// Um pacote do mixer, 1024 amostras por canal. Saída de 2050 bytes no mínimo.
size_t live_audio(const int16_t *pcm, uint8_t *out) {
    if (!codec || !pcm || !out) return 0;
    static _Alignas(8) uint8_t payload[2048];
    VO_CODECBUFFER in = {.Buffer=(uint8_t *)pcm, .Length=4096};
    VO_CODECBUFFER encoded = {.Buffer=payload, .Length=sizeof payload};
    VO_AUDIO_OUTPUTINFO info = {0};
    if (api.SetInputData(codec, &in) != VO_ERR_NONE ||
        api.GetOutputData(codec, &encoded, &info) != VO_ERR_NONE ||
        !encoded.Length || encoded.Length > sizeof payload) return 0;
    out[0] = 0xaf;
    out[1] = 1;
    memcpy(out+2, payload, encoded.Length);
    return encoded.Length + 2;
}

// O gravador já separa SPS e PPS. A saída usa AVCDecoderConfigurationRecord.
size_t live_video_header(const uint8_t *sps, size_t ns, const uint8_t *pps,
                         size_t np, uint8_t *out) {
    if (!sps || !pps || ns < 4 || ns > 64 || np < 2 || np > 32) return 0;
    const uint8_t header[] = {0x17,0,0,0,0,1,sps[1],sps[2],sps[3],255,225,0,(uint8_t)ns};
    memcpy(out, header, sizeof header);
    memcpy(out+13, sps, ns);
    out[13+ns]=1; out[14+ns]=0; out[15+ns]=(uint8_t)np;
    memcpy(out+16+ns, pps, np);
    return 16+ns+np;
}

// O emissor junta estes 9 bytes à NAL sem o start code. PTS = DTS, sem B-frames.
size_t live_video_prefix(uint8_t nal_type, size_t n, uint8_t *out) {
    if ((nal_type != 1 && nal_type != 5) || !n || n > 0x54000-4) return 0;
    out[0] = nal_type == 5 ? 0x17 : 0x27;
    out[1] = 1;
    out[2] = out[3] = out[4] = out[5] = 0;
    out[6] = (uint8_t)(n>>16);
    out[7] = (uint8_t)(n>>8);
    out[8] = (uint8_t)n;
    return 9;
}
