#include "live_tab.h"
#include "i18n.h"
#include "live_control.h"
#include <stdio.h>
#include <string.h>

static LiveReply status;
static bool      online;
static int       key_len_hint  = 0;
static int       key_dash_hint = 0;

static const UiColor COL_TWITCH      = { 155,  92, 255, 255 };
static const UiColor COL_TWITCH_DARK = {  52,  28,  92, 255 };
static const UiColor COL_KICK        = {  83, 252,  24, 255 };
static const UiColor COL_KICK_DARK   = {  22,  68,  20, 255 };

static bool available(void) {
    FILE *f = fopen(STUDIO_LOG_PATH, "r");
    if (!f) return false;
    char buf[224];
    bool found = false;
    while (fgets(buf, sizeof buf, f)) {
        if (strncmp(buf, "live_ipc=0x0 ", 13) == 0) { found = true; break; }
    }
    fclose(f);
    return found;
}

static bool exchange(unsigned op, unsigned plat, const char *key, const char *url) {
    if (!available()) return false;
    Handle h = INVALID_HANDLE;
    if (R_FAILED(smGetServiceOriginal(&h, smEncodeName(LIVE_PORT)))) return false;
    void *tls = armGetTls();
    HipcRequest req = hipcMakeRequestInline(tls, .type = 4, .num_data_words = sizeof(LiveRequest) / 4);
    LiveRequest in;
    memset(&in, 0, sizeof in);
    in.magic    = LIVE_MAGIC;
    in.action   = op;
    in.platform = plat;
    if (key && key[0]) {
        size_t l = strlen(key);
        if (l >= sizeof in.key) l = sizeof in.key - 1;
        memcpy(in.key, key, l);
    }
    if (url && url[0]) {
        size_t l = strlen(url);
        if (l >= sizeof in.url) l = sizeof in.url - 1;
        memcpy(in.url, url, l);
    }
    memcpy(req.data_words, &in, sizeof in);
    live_wipe(&in, sizeof in);

    Result rc = svcSendSyncRequest(h);
    bool ok = false;
    if (R_SUCCEEDED(rc)) {
        HipcHeader *msg = (HipcHeader *)tls;
        if (msg->type == 0 && msg->num_data_words == sizeof status / 4) {
            memcpy(&status, msg + 1, sizeof status);
            ok = (status.magic == LIVE_MAGIC);
        }
    }
    live_wipe(tls, 0x100);
    svcCloseHandle(h);
    return ok;
}

static const char *update(unsigned op, unsigned plat, const char *key, const char *url) {
    online = exchange(op, plat, key, url);
    if (op == L_QUERY) return NULL;
    if (!online) return T("Live indisponível. Reinicie após atualizar o módulo.",
                          "Live module offline. Reboot after updating sysmodule.");
    if (status.result == 2) return T("Encerre a captura antes de alterar a live.",
                                     "Stop active capture before changing Live settings.");
    if (status.result == 4) return T("URL RTMP/RTMPS inválida. Ex: rtmps://host/app",
                                     "Invalid RTMP/RTMPS URL. Ex: rtmps://host/app");
    if (status.result) return T("Confira a chave de transmissão.",
                                "Please check your stream key.");
    switch (op) {
        case L_SET:        return T("Chave salva na RAM! Aperte X para preparar.",
                                    "Stream key in RAM! Press X to arm Live.");
        case L_CLEAR:      return T("Chave removida da memória.",
                                    "Stream key cleared from RAM.");
        case L_SET_TARGET: return T("Plataforma / servidor atualizado!",
                                    "Platform / server updated!");
        case L_ARM:        return T("Live preparada! Saia com + e segure L+R+↓ no jogo.",
                                    "Live armed! Exit with + and hold L+R+Down in-game.");
        case L_TEST:       return T("Ensaio preparado! Saia com + e segure L+R+↓ no jogo.",
                                    "Dry run armed! Exit with + and hold L+R+Down in-game.");
        default:           return T("Cancelamento solicitado.",
                                    "Cancellation requested.");
    }
}

// Unified layout coordinates matching Estúdio / Gravações / Sistema (y=88, h=570, r=16)
#define LC_X      24
#define LC_Y      88
#define LC_W     720
#define LC_H     570

#define RC_X     762
#define RC_Y      88
#define RC_W     494
#define RC_H     570

#define PLAT_Y   150
#define PLAT_H    34
#define PLAT_X0   48
#define PLAT_W   162
#define PLAT_GAP   8

#define URL_X     48
#define URL_Y    210
#define URL_W    672
#define URL_H     42

#define KEY_X     48
#define KEY_Y    278
#define KEY_W    516
#define KEY_H     48

#define CLR_X    576
#define CLR_Y    278
#define CLR_W    144
#define CLR_H     48

#define BTN_LIVE_X   48
#define BTN_LIVE_Y  462
#define BTN_LIVE_W  328
#define BTN_LIVE_H   54

#define BTN_TEST_X  392
#define BTN_TEST_Y  462
#define BTN_TEST_W  328
#define BTN_TEST_H   54

#define BTN_STOP_X  786
#define BTN_STOP_Y  588
#define BTN_STOP_W  446
#define BTN_STOP_H   46

static void trim_str(char *buf, char **out_start, size_t *out_len) {
    char *s = buf;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r' || s[l - 1] == '\n')) s[--l] = '\0';
    *out_start = s;
    *out_len = l;
}

const char *live_tab_input(u64 down, bool tap, int x, int y, bool poll, bool mic,
                           StudioConfig *cfg, bool *cfg_changed) {
    if (cfg_changed) *cfg_changed = false;
    unsigned plat = (unsigned)(cfg->live_platform >= 0 && cfg->live_platform < L_PLAT_COUNT ? cfg->live_platform : 0);

    if (poll) update(L_QUERY, plat, NULL, cfg->live_custom_url);

    // Switch streaming platform with Left / Right or tapping platform pills
    int new_plat = -1;
    if (down & (HidNpadButton_Left | HidNpadButton_StickLLeft)) {
        new_plat = ((int)plat - 1 + L_PLAT_COUNT) % L_PLAT_COUNT;
    } else if (down & (HidNpadButton_Right | HidNpadButton_StickLRight)) {
        new_plat = ((int)plat + 1) % L_PLAT_COUNT;
    } else if (tap && y >= PLAT_Y && y < PLAT_Y + PLAT_H) {
        for (int i = 0; i < L_PLAT_COUNT; i++) {
            int px = PLAT_X0 + i * (PLAT_W + PLAT_GAP);
            if (ui_pt_in_rect(x, y, px, PLAT_Y, PLAT_W, PLAT_H)) {
                new_plat = i;
                break;
            }
        }
    }
    if (new_plat >= 0 && new_plat != (int)plat) {
        cfg->live_platform = new_plat;
        if (cfg_changed) *cfg_changed = true;
        return update(L_SET_TARGET, (unsigned)new_plat, NULL, cfg->live_custom_url);
    }

    if ((down & HidNpadButton_B) || (tap && ui_pt_in_rect(x, y, BTN_STOP_X, BTN_STOP_Y, BTN_STOP_W, BTN_STOP_H))) {
        return update(L_CANCEL, plat, NULL, NULL);
    }

    if ((down & HidNpadButton_Minus) || (tap && ui_pt_in_rect(x, y, CLR_X, CLR_Y, CLR_W, CLR_H))) {
        key_len_hint = 0;
        key_dash_hint = 0;
        return update(L_CLEAR, plat, NULL, NULL);
    }

    // Edit Server URL for Kick / Custom RTMP(S) via [ZL] or touching URL box
    bool edit_url = live_platform_needs_url(plat) &&
                    ((down & HidNpadButton_ZL) || (tap && ui_pt_in_rect(x, y, URL_X, URL_Y, URL_W, URL_H)));
    if (edit_url) {
        SwkbdConfig kbd;
        if (R_FAILED(swkbdCreate(&kbd, 0))) return T("Erro ao abrir teclado.", "Failed to open keyboard.");
        swkbdConfigMakePresetDefault(&kbd);
        swkbdConfigSetType(&kbd, SwkbdType_QWERTY);
        swkbdConfigSetPasswordFlag(&kbd, 0);
        swkbdConfigSetReturnButtonFlag(&kbd, 0);
        swkbdConfigSetHeaderText(&kbd, plat == L_PLAT_KICK
                                       ? T("URL do servidor Kick (RTMPS)", "Kick Server URL (RTMPS)")
                                       : T("URL do servidor RTMP / RTMPS", "Custom RTMP / RTMPS Server URL"));
        swkbdConfigSetGuideText(&kbd, plat == L_PLAT_KICK
                                      ? "rtmps://xxxx.global-contribute.live-video.net/app"
                                      : T("rtmps://host:443/app  ou  rtmp://192.168.0.10:1935/live",
                                          "rtmps://host:443/app  or  rtmp://192.168.0.10:1935/live"));
        swkbdConfigSetOkButtonText(&kbd, T("Salvar", "Save"));
        if (cfg->live_custom_url[0]) swkbdConfigSetInitialText(&kbd, cfg->live_custom_url);
        swkbdConfigSetStringLenMax(&kbd, 103);
        swkbdConfigSetStringLenMin(&kbd, 5);
        char urlbuf[256] = {0};
        Result rc = swkbdShow(&kbd, urlbuf, sizeof urlbuf);
        swkbdClose(&kbd);
        if (R_SUCCEEDED(rc)) {
            char *s = NULL;
            size_t slen = 0;
            trim_str(urlbuf, &s, &slen);
            RtmpEndpoint ep;
            if (slen < sizeof(cfg->live_custom_url) && rtmp_url_parse(s, &ep)) {
                memcpy(cfg->live_custom_url, s, slen + 1);
                if (cfg_changed) *cfg_changed = true;
                return update(L_SET_TARGET, plat, NULL, cfg->live_custom_url);
            }
            return T("URL inválida! Use rtmps://host/app ou rtmp://ip:1935/app",
                     "Invalid URL! Use rtmps://host/app or rtmp://ip:1935/app");
        }
        return NULL;
    }

    // Enter Stream Key (RAM-only, visible QWERTY) via [A] or touching Key box
    if ((down & HidNpadButton_A) || (tap && ui_pt_in_rect(x, y, KEY_X, KEY_Y, KEY_W, KEY_H))) {
        if (!online) return T("Aguarde a inicialização do módulo Live.", "Waiting for Live sysmodule...");
        SwkbdConfig kbd;
        if (R_FAILED(swkbdCreate(&kbd, 0))) return T("Não foi possível abrir o teclado.", "Failed to open keyboard.");
        swkbdConfigMakePresetDefault(&kbd);
        swkbdConfigSetType(&kbd, SwkbdType_QWERTY);
        swkbdConfigSetPasswordFlag(&kbd, 0);
        swkbdConfigSetReturnButtonFlag(&kbd, 0);
        char hdr[80];
        snprintf(hdr, sizeof hdr, T("Chave de transmissão — %s (visível)", "Stream Key — %s (visible)"),
                 live_platform_name(plat));
        swkbdConfigSetHeaderText(&kbd, hdr);
        swkbdConfigSetGuideText(&kbd, plat == L_PLAT_YOUTUBE
                                      ? T("Ex: abcd-1234-efgh-5678-ijkl (sem espaços)", "Ex: abcd-1234-efgh-5678-ijkl (no spaces)")
                                      : (plat == L_PLAT_TWITCH
                                         ? "Ex: live_123456789_abcdef..."
                                         : T("Digite apenas a chave de transmissão", "Enter your stream key only")));
        swkbdConfigSetOkButtonText(&kbd, T("Usar", "Apply"));
        swkbdConfigSetStringLenMax(&kbd, 103);
        swkbdConfigSetStringLenMin(&kbd, 4);
        char secret[384] = {0};
        Result rc = swkbdShow(&kbd, secret, sizeof secret);
        swkbdClose(&kbd);
        const char *msg = NULL;
        if (R_SUCCEEDED(rc)) {
            char *s = NULL;
            size_t slen = 0;
            trim_str(secret, &s, &slen);
            if (key_valid(s)) {
                msg = update(L_SET, plat, s, cfg->live_custom_url);
                if (online && status.result == 0) {
                    key_len_hint = (int)slen;
                    int d = 0;
                    for (size_t i = 0; i < slen; i++) if (s[i] == '-') d++;
                    key_dash_hint = d;
                }
            } else {
                msg = T("Use apenas a chave, sem espaços.", "Enter stream key only, without spaces.");
            }
        }
        live_wipe(secret, sizeof secret);
        return msg;
    }

    // Arm Live [X] or Dry Run [Y] — WORKS WITH OR WITHOUT MICROPHONE!
    bool live = (down & HidNpadButton_X) || (tap && ui_pt_in_rect(x, y, BTN_LIVE_X, BTN_LIVE_Y, BTN_LIVE_W, BTN_LIVE_H));
    bool test = (down & HidNpadButton_Y) || (tap && ui_pt_in_rect(x, y, BTN_TEST_X, BTN_TEST_Y, BTN_TEST_W, BTN_TEST_H));
    if (live || test) {
        bool has_audio = (cfg->game_vol_pct > 0) || (mic && cfg->mic_enabled && cfg->mic_gain_pct > 0);
        if (!has_audio) {
            return T("Aumente o Volume do Jogo (ou conecte um mic) no Estúdio.",
                     "Raise Game Volume (or connect a mic) in Studio.");
        }
        if (live_platform_needs_url(plat)) {
            RtmpEndpoint ep;
            if (!rtmp_url_parse(cfg->live_custom_url, &ep)) {
                return T("Aperte ZL para informar a URL do servidor primeiro.",
                         "Press ZL to enter the server URL first.");
            }
        }
        if (live && !status.has_key) {
            return T("Aperte A para informar sua chave de transmissão primeiro.",
                     "Press A to enter your stream key first.");
        }
        return update(live ? L_ARM : L_TEST, plat, NULL, cfg->live_custom_url);
    }
    return NULL;
}

static UiColor platform_accent(unsigned plat) {
    switch (plat) {
        case L_PLAT_YOUTUBE: return COL_CORAL;
        case L_PLAT_TWITCH:  return COL_TWITCH;
        case L_PLAT_KICK:    return COL_KICK;
        default:             return COL_CYAN;
    }
}

static UiColor platform_bg_dark(unsigned plat) {
    switch (plat) {
        case L_PLAT_YOUTUBE: return COL_CORAL_DARK;
        case L_PLAT_TWITCH:  return COL_TWITCH_DARK;
        case L_PLAT_KICK:    return COL_KICK_DARK;
        default:             return COL_CYAN_DARK;
    }
}

static const char *state_title(void) {
    if (!online) return T("Módulo indisponível", "Module offline");
    if (status.armed == L_TEST) return T("Ensaio preparado", "Dry run armed");
    if (status.armed == L_ARM)  return T("Live preparada", "Live armed");
    switch (status.state) {
        case L_WAIT:   return T("Aguardando o jogo", "Waiting for game");
        case L_TLS:    return T("Conectando servidor", "Connecting server");
        case L_AUTH:   return T("Autenticando RTMP", "Authenticating RTMP");
        case L_IDR:    return T("Aguardando vídeo", "Waiting for video");
        case L_ON:     return T("AO VIVO agora!", "LIVE on air!");
        case L_RETRY:  return T("Reconectando...", "Reconnecting...");
        case L_FINISH: return T("Encerrando...", "Stopping...");
        case L_ERROR:  return T("Live interrompida", "Stream stopped");
        case L_CHECK:  return T("Ensaio rodando", "Dry run active");
        case L_PASSED: return T("Ensaio concluído!", "Dry run passed!");
        default:       return T("Pronto pra transmitir", "Ready to stream");
    }
}

static const char *detail(unsigned plat, int fps) {
    if (!online) return T("Reinicie o Switch após atualizar o sysmodule.",
                          "Reboot Switch after updating sys-studio.");
    if (status.armed) return T("Atalho armado por 10 min • 1 sessão.",
                               "Shortcut armed for 10 min • 1 session.");
    switch (status.error) {
        case 0:
            if (status.state == L_PASSED) return T("Conexão, vídeo e AAC validados sem publicar!",
                                                   "Connection, video & AAC verified (not published)!");
            if (status.state == L_ON)     return fps == 60
                                              ? T("Enviando 720p60 + AAC estéreo em tempo real.", "Streaming 720p60 + stereo AAC in real time.")
                                              : T("Enviando 720p30 + AAC estéreo em tempo real.", "Streaming 720p30 + stereo AAC in real time.");
            if (plat == L_PLAT_YOUTUBE)   return T("No YouTube Studio: Público + Início automático.",
                                                   "YouTube Studio: Public + Auto-start ON.");
            if (fps == 60 && plat == L_PLAT_TWITCH) return T("A 60 fps a live usa 8 Mb/s. A Twitch recomenda até 6.",
                                                            "At 60 fps the live uses 8 Mb/s. Twitch recommends up to 6.");
            if (plat == L_PLAT_TWITCH)    return T("Twitch Ingest Global RTMPS pronto!",
                                                   "Twitch Global RTMPS Ingest ready!");
            if (plat == L_PLAT_KICK)      return T("Copie a URL RTMPS e Chave no painel do Kick.",
                                                   "Copy RTMPS URL & Stream Key from Kick Dashboard.");
            if (fps == 60)                return T("A 60 fps, prefira 10 Mb/s ou mais de envio.",
                                                   "At 60 fps, 10 Mb/s or more of upload is best.");
            return T("Aceita rtmps:// (TLS) ou rtmp:// (TCP/OBS LAN).",
                     "Supports rtmps:// (TLS) or rtmp:// (TCP/OBS LAN).");
        case 24: case 25: return T("Servidor recusou a chave ou canal sem live ativa.",
                                   "Server rejected stream key or channel not live-enabled.");
        case 41:          return T("Confira volume do jogo ou encerre outra gravação.",
                                   "Check game volume or stop local recording first.");
        case 43: case 44: return T("Captura pausada >45s (HOME ou jogo sem captura).",
                                   "Capture paused >45s (HOME or unsupported game).");
        case 30: case 36: return T("Falha no codificador de áudio AAC.",
                                   "AAC audio encoder error.");
        case 40:          return T("Memória insuficiente para iniciar.",
                                   "Insufficient memory to start.");
        default:          return T("Verifique Wi-Fi, URL e o log em Sistema.",
                                   "Check Wi-Fi, server URL & System log.");
    }
}

static void draw_step_row(UiGfx *u, int x, int cy, const char *num, const char *text) {
    ui_fill_circle(u, x + 13, cy, 13, COL_CYAN_DARK);
    ui_stroke_rrect(u, x, cy - 13, 26, 26, 13, ui_alpha(COL_CYAN, 170));
    ui_text_center_xy(u, FONT_XS, x + 13, cy, COL_CYAN, num);
    ui_text_mid(u, FONT_MD, x + 38, cy, COL_TEXT, text);
}

static void draw_metric_box(UiGfx *u, int x, int y, int w, int h, const char *label, const char *val, UiColor val_col) {
    ui_fill_rrect(u, x, y, w, h, 10, COL_SURFACE);
    ui_stroke_rrect(u, x, y, w, h, 10, (UiColor){ 32, 44, 66, 255 });
    ui_text_center_xy(u, FONT_XS, x + w / 2, y + 15, COL_DIM, label);
    ui_text_center_xy(u, FONT_MD, x + w / 2, y + 36, val_col, val);
}

void live_tab_draw(UiGfx *u, bool mic, const StudioConfig *cfg, int32_t peak, int fps) {
    char buf[140];
    unsigned plat = (unsigned)(cfg->live_platform >= 0 && cfg->live_platform < L_PLAT_COUNT ? cfg->live_platform : 0);
    bool has  = online && status.has_key;
    bool mic_ready = mic && cfg->mic_enabled && cfg->mic_gain_pct > 0;
    UiColor acc = platform_accent(plat);
    UiColor acc_dark = platform_bg_dark(plat);

    // -----------------------------------------------------------------------
    // LEFT CARD: Multi-Platform Live Configuration & Audio Mix (24, 88, 720, 570)
    // -----------------------------------------------------------------------
    ui_draw_card(u, LC_X, LC_Y, LC_W, LC_H, 16, false);

    // Header row (cy = 120)
    ui_fill_rrect(u, 48, 104, 44, 32, 9, acc);
    ui_draw_play_triangle(u, 71, 120, 12, (plat == L_PLAT_KICK) ? COL_BLACK : COL_WHITE);
    snprintf(buf, sizeof buf, "%s Live", live_platform_name(plat));
    ui_text_mid(u, FONT_XL, 104, 120, COL_TEXT, buf);

    RtmpEndpoint ep_preview;
    bool ep_ok = live_resolve_endpoint(plat, cfg->live_custom_url, &ep_preview);
    const char *proto_lbl = (ep_ok && !ep_preview.use_tls) ? "RTMP" : "RTMPS";
    int rx_end = LC_X + LC_W - 24;
    int p1w = ui_text_width(u, FONT_XS, proto_lbl) + 22;
    const char *mode_lbl = fps == 60 ? "720p • 60 fps" : "720p • 30 fps";
    int p2w = ui_text_width(u, FONT_XS, mode_lbl) + 22;
    ui_draw_pill_h(u, rx_end - p1w, 107, 26, FONT_XS, proto_lbl, COL_SURFACE, COL_BORDER, COL_MUTED);
    ui_draw_pill_h(u, rx_end - p1w - 8 - p2w, 107, 26, FONT_XS, mode_lbl, COL_CYAN_DARK, ui_alpha(COL_CYAN, 150), COL_CYAN);

    // 4 Platform Selector Pills (YouTube / Twitch / Kick / Custom RTMP)
    for (int i = 0; i < L_PLAT_COUNT; i++) {
        int px = PLAT_X0 + i * (PLAT_W + PLAT_GAP);
        bool sel = ((unsigned)i == plat);
        UiColor pa = platform_accent((unsigned)i);
        UiColor pb = platform_bg_dark((unsigned)i);
        ui_fill_rrect(u, px, PLAT_Y, PLAT_W, PLAT_H, 10, sel ? pb : COL_SURFACE);
        ui_stroke_rrect(u, px, PLAT_Y, PLAT_W, PLAT_H, 10, sel ? pa : COL_BORDER);
        ui_text_center_xy(u, FONT_SM, px + PLAT_W / 2, PLAT_Y + PLAT_H / 2,
                          sel ? (i == L_PLAT_KICK ? COL_KICK : COL_WHITE) : COL_MUTED,
                          live_platform_name((unsigned)i));
    }

    // Server URL Bar (preset read-only for YouTube/Twitch; editable [ZL] for Kick/Custom!)
    ui_text_mid(u, FONT_XS, 48, 198, COL_MUTED,
                live_platform_needs_url(plat)
                    ? T("SERVIDOR RTMP / RTMPS (TOQUE OU APERTE ZL)", "RTMP / RTMPS SERVER (TAP OR PRESS ZL)")
                    : T("SERVIDOR OFICIAL (AUTOMÁTICO)", "OFFICIAL INGEST SERVER (AUTO)"));

    bool needs_url = live_platform_needs_url(plat);
    ui_fill_rrect(u, URL_X, URL_Y, URL_W, URL_H, 10, COL_SURFACE);
    ui_stroke_rrect(u, URL_X, URL_Y, URL_W, URL_H, 10,
                    needs_url ? (ep_ok ? acc : COL_AMBER) : (UiColor){ 32, 44, 66, 255 });
    if (needs_url) {
        ui_fill_rrect(u, URL_X + 12, URL_Y + 9, 32, 24, 12, acc_dark);
        ui_stroke_rrect(u, URL_X + 12, URL_Y + 9, 32, 24, 12, acc);
        ui_text_center_xy(u, FONT_XS, URL_X + 28, URL_Y + URL_H / 2, (plat == L_PLAT_KICK) ? COL_KICK : COL_WHITE, "ZL");
        ui_text_clipped_mid(u, FONT_SM, URL_X + 54, URL_Y + URL_H / 2, URL_W - 68,
                            ep_ok ? COL_TEXT : COL_AMBER,
                            cfg->live_custom_url[0] ? cfg->live_custom_url
                                                    : (plat == L_PLAT_KICK
                                                       ? T("Digite a URL RTMPS do painel do Kick...", "Enter your Kick Dashboard RTMPS URL...")
                                                       : T("Digite rtmps://host/app ou rtmp://ip:1935/live", "Enter rtmps://host/app or rtmp://ip:1935/live")));
    } else {
        ui_text_clipped_mid(u, FONT_SM, URL_X + 16, URL_Y + URL_H / 2, URL_W - 32, COL_MUTED, ep_preview.tc_url);
    }

    // Stream Key Bar + [−] Clear Button
    ui_text_mid(u, FONT_XS, 48, 266, COL_MUTED,
                T("CHAVE DE TRANSMISSÃO (SOMENTE NA RAM — NUNCA SALVA NO SD)",
                  "STREAM KEY (RAM ONLY — NEVER SAVED TO SD CARD)"));

    ui_fill_rrect(u, KEY_X, KEY_Y, KEY_W, KEY_H, 12, COL_SURFACE);
    ui_stroke_rrect(u, KEY_X, KEY_Y, KEY_W, KEY_H, 12, has ? COL_GREEN : COL_BORDER_HI);
    ui_fill_rrect(u, KEY_X + 12, KEY_Y + 12, 28, 24, 12, has ? COL_GREEN_DARK : COL_CYAN_DARK);
    ui_stroke_rrect(u, KEY_X + 12, KEY_Y + 12, 28, 24, 12, has ? COL_GREEN : COL_CYAN);
    ui_text_center_xy(u, FONT_XS, KEY_X + 26, KEY_Y + KEY_H / 2, has ? COL_GREEN : COL_CYAN, "A");

    char key_lbl[88];
    if (has && key_len_hint > 0) {
        snprintf(key_lbl, sizeof key_lbl, T("Chave na memória (%d chars, %d hífens)  •  Trocar",
                                           "Key in RAM (%d chars, %d dashes)  •  Change"),
                 key_len_hint, key_dash_hint);
    } else if (has) {
        snprintf(key_lbl, sizeof key_lbl, "%s", T("Chave carregada na memória  •  Trocar", "Stream key loaded in RAM  •  Change"));
    } else {
        snprintf(key_lbl, sizeof key_lbl, T("Digitar chave do %s", "Enter %s stream key"), live_platform_name(plat));
    }
    ui_text_clipped_mid(u, FONT_MD, KEY_X + 50, KEY_Y + KEY_H / 2, KEY_W - 64, has ? COL_GREEN : COL_TEXT, key_lbl);

    ui_draw_action_btn(u, CLR_X, CLR_Y, CLR_W, CLR_H, 12, FONT_MD, "-", T("Apagar", "Clear"),
                       has ? COL_CORAL_DARK : COL_SURFACE,
                       has ? ui_alpha(COL_CORAL, 180) : COL_BORDER,
                       has ? COL_CORAL : COL_DIM);

    // Divider
    ui_fill_rect(u, 48, 340, LC_W - 48, 1, COL_BORDER);

    // Audio Mix & Recessed VU Meter (Supports Game+Mic OR Game-Only!)
    ui_text_mid(u, FONT_XS, 48, 358, COL_MUTED, T("ÁUDIO DA TRANSMISSÃO", "STREAM AUDIO MIX"));

    ui_draw_mic_icon(u, 60, 384, mic_ready ? COL_CYAN : COL_MUTED);
    if (mic_ready) {
        snprintf(buf, sizeof buf, T("Voz %d%%   •   Jogo %d%%   •   Duck %d%%",
                                    "Voice %d%%   •   Game %d%%   •   Duck %d%%"),
                 cfg->mic_gain_pct, cfg->game_vol_pct, cfg->auto_duck_pct);
    } else {
        snprintf(buf, sizeof buf, T("Somente Áudio do Jogo (%d%%)  •  Sem microfone",
                                    "Game Audio Only (%d%%)  •  No mic connected"),
                 cfg->game_vol_pct);
    }
    ui_text_clipped_mid(u, FONT_SM, 80, 384, 440, mic_ready ? COL_TEXT : COL_CYAN, buf);

    const char *aac_lbl = "AAC 128k • 48 kHz";
    int aw = ui_text_width(u, FONT_XS, aac_lbl) + 20;
    ui_draw_pill_h(u, rx_end - aw, 371, 26, FONT_XS, aac_lbl, COL_SURFACE, COL_BORDER, COL_MUTED);

    // Recessed VU well (x=48, y=406, w=672, h=38) with 52 centered LED segments
    ui_fill_rrect(u, 48, 406, 672, 38, 10, COL_SURFACE);
    ui_stroke_rrect(u, 48, 406, 672, 38, 10, (UiColor){ 30, 41, 63, 255 });
    float amp = mic_ready ? (peak * (float)cfg->mic_gain_pct / 3276700.0f) : 0.0f;
    if (amp > 1.0f) amp = 1.0f;
    const int bars = 52;
    const int step = 12;
    int bx0 = 48 + (672 - (bars * step - 3)) / 2;
    for (int i = 0; i < bars; i++) {
        UiColor c = (i >= 45) ? COL_CORAL : ((i >= 36) ? COL_AMBER : COL_CYAN);
        bool lit = (amp * (float)bars > (float)i);
        ui_fill_rrect(u, bx0 + i * step, 417, 9, 16, 3, lit ? c : (UiColor){ 30, 41, 62, 255 });
    }

    // Primary Action Buttons
    bool can_arm = has && ep_ok;
    ui_draw_action_btn(u, BTN_LIVE_X, BTN_LIVE_Y, BTN_LIVE_W, BTN_LIVE_H, 14, FONT_LG,
                       "X", T("Preparar Live", "Arm Live"),
                       can_arm ? acc : COL_CARD_HI,
                       can_arm ? ui_alpha(COL_WHITE, 90) : COL_BORDER,
                       can_arm ? ((plat == L_PLAT_KICK) ? COL_BLACK : COL_WHITE) : COL_DIM);

    ui_draw_action_btn(u, BTN_TEST_X, BTN_TEST_Y, BTN_TEST_W, BTN_TEST_H, 14, FONT_LG,
                       "Y", T("Ensaio de 15 s", "15s Dry Run"),
                       COL_CYAN_DARK, ui_alpha(COL_CYAN, 200), COL_CYAN);

    // Bottom Tips Card (y=530..638)
    ui_fill_rrect(u, 48, 530, 672, 106, 12, COL_SURFACE);
    ui_stroke_rrect(u, 48, 530, 672, 106, 12, (UiColor){ 30, 41, 63, 255 });
    ui_text_mid(u, FONT_SM, 64, 553, COL_TEXT,
                T("•  Use Esq / Dir (ou toque) para alternar YouTube, Twitch, Kick e Custom.",
                  "•  Press Left / Right (or tap) to switch YouTube, Twitch, Kick & Custom."));
    ui_text_mid(u, FONT_SM, 64, 583, COL_MUTED,
                T("•  Funciona com headset USB/P2 OU somente som do jogo (sem microfone!).",
                  "•  Works with USB/3.5mm headset OR game audio only (no mic required!)."));
    ui_text_mid(u, FONT_SM, 64, 613, COL_DIM,
                T("•  Fila com áudio prioritário • Tolerância de 45 s para loadings.",
                  "•  Audio-priority queue • 45 s loading-screen resilience."));

    // -----------------------------------------------------------------------
    // RIGHT CARD: Session Status, Step Guide & 2x2 Telemetry Grid (762, 88, 494, 570)
    // -----------------------------------------------------------------------
    ui_draw_card(u, RC_X, RC_Y, RC_W, RC_H, 16, false);

    ui_text_mid(u, FONT_XS, 786, 120, COL_MUTED, T("STATUS DA SESSÃO", "SESSION STATUS"));

    const char *pill_txt = "OFFLINE";
    UiColor pill_bg = COL_SURFACE, pill_bd = COL_BORDER, pill_fg = COL_MUTED;
    if (online) {
        if (status.state == L_ON || status.state == L_CHECK) {
            pill_txt = (status.state == L_ON) ? T("AO VIVO", "LIVE") : T("ENSAIO", "DRY RUN");
            pill_bg = COL_CORAL_DARK; pill_bd = COL_CORAL; pill_fg = COL_CORAL;
        } else if (status.armed) {
            pill_txt = T("ARMADO", "ARMED");
            pill_bg = COL_CYAN_DARK; pill_bd = COL_CYAN; pill_fg = COL_CYAN;
        } else if (status.state == L_ERROR) {
            pill_txt = T("ERRO", "ERROR");
            pill_bg = COL_AMBER_DARK; pill_bd = COL_AMBER; pill_fg = COL_AMBER;
        } else {
            pill_txt = T("PRONTO", "READY");
            pill_bg = COL_GREEN_DARK; pill_bd = ui_alpha(COL_GREEN, 180); pill_fg = COL_GREEN;
        }
    }
    int spw = ui_text_width(u, FONT_XS, pill_txt) + 22;
    ui_draw_pill_h(u, RC_X + RC_W - 24 - spw, 107, 26, FONT_XS, pill_txt, pill_bg, pill_bd, pill_fg);

    ui_text_clipped_mid(u, FONT_XL, 786, 162, 446, COL_WHITE, state_title());
    ui_text_clipped_mid(u, FONT_SM, 786, 198, 446, COL_MUTED, detail(plat, fps));

    ui_fill_rect(u, 786, 224, 446, 1, COL_BORDER);

    draw_step_row(u, 786, 254, "1", T("Aperte X (ou Y) e saia com +", "Press X (or Y) and exit with +"));
    draw_step_row(u, 786, 294, "2", T("Abra o jogo e segure por 1,5 s:", "Open your game and hold 1.5 s:"));

    ui_fill_rrect(u, 786, 322, 446, 68, 14, COL_SURFACE);
    ui_stroke_rrect(u, 786, 322, 446, 68, 14, ui_alpha(COL_CYAN, 170));
    ui_text_center_xy(u, FONT_XL, 786 + 223, 356, COL_CYAN, "L   +   R   +   ↓");

    draw_step_row(u, 786, 418, "3", T("Repita o atalho para encerrar", "Repeat the combo to stop live"));

    char v_fr[24], v_aa[24], v_dr[24], v_er[24];
    snprintf(v_fr, sizeof v_fr, "%u", status.frames);
    snprintf(v_aa, sizeof v_aa, "%u", status.audio);
    snprintf(v_dr, sizeof v_dr, "%u", status.dropped);
    if (status.error == 0) snprintf(v_er, sizeof v_er, "OK");
    else                   snprintf(v_er, sizeof v_er, "E%02u", status.error);

    draw_metric_box(u, 786,       446, 217, 54, T("QUADROS H.264", "H.264 FRAMES"), v_fr, COL_TEXT);
    draw_metric_box(u, 786 + 229, 446, 217, 54, T("BLOCOS AAC",    "AAC BLOCKS"),   v_aa, COL_CYAN);
    draw_metric_box(u, 786,       512, 217, 54, T("PERDAS FILA",   "QUEUE DROPS"),  v_dr, status.dropped > 0 ? COL_AMBER : COL_GREEN);
    draw_metric_box(u, 786 + 229, 512, 217, 54, T("STATUS / CÓD.", "STATUS / CODE"), v_er, status.error > 0 ? COL_CORAL : COL_GREEN);

    ui_draw_action_btn(u, BTN_STOP_X, BTN_STOP_Y, BTN_STOP_W, BTN_STOP_H, 12, FONT_MD,
                       "B", T("Cancelar ou Encerrar", "Cancel or Stop"),
                       COL_CARD_HI, COL_BORDER, COL_TEXT);
}
