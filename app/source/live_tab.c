#include "live_tab.h"
#include "i18n.h"
#include "live_control.h"
#include "ui_list.h"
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
        case L_SET:        return T("Chave guardada! Aperte X para preparar.",
                                    "Key ready! Press X to arm the live.");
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

// On the left, the shortcut and what is going on. On the right, the list: what it takes to go live first, details below.
enum { ROW_PLATFORM, ROW_SERVER, ROW_KEY, ROW_ARM, ROW_TEST, ROW_SOUND, ROW_QUALITY, ROW_OFFICIAL, ROW_PROGRESS, ROW_LOADING, ROW_CLEAR, ROW_COUNT };

#define ROW_X    456
#define ROW_W    768
#define PILL_W   176
#define PILL_GAP   8
#define PILL_X   (ROW_X + 20)
#define STOP_X    48
#define STOP_Y   592
#define STOP_W   352
#define STOP_H    46

static UiList g_rows = { .x = ROW_X, .y = 100, .w = ROW_W, .h = 546 };
static int    g_row  = -1; // The one in focus

static int row_h(int i, unsigned plat) {
    switch (i) {
        case ROW_PLATFORM: return 108;
        case ROW_SERVER:   return live_platform_needs_url(plat) ? 76 : 0; // Only when the person has to type it
        case ROW_OFFICIAL: return live_platform_needs_url(plat) ? 0 : 60;
        case ROW_KEY:      return 76;
        case ROW_ARM:      return 68;
        default:           return 60;
    }
}
static int row_y(int i, unsigned plat) { // ROW_COUNT gives the end of the list
    int y = 46;
    for (int k = 0; k < i; k++) {
        int h = row_h(k, plat);
        if (h) y += h + (k < ROW_TEST ? 8 : 2);
        if (k == ROW_TEST) y += 60; // "Details"
    }
    return y;
}
static int row_at(int y, unsigned plat) {
    for (int i = 0; i < ROW_COUNT; i++) if (y >= row_y(i, plat) && y < row_y(i, plat) + row_h(i, plat)) return i;
    return -1;
}

static void trim_str(char *buf, char **out_start, size_t *out_len) {
    char *s = buf;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    size_t l = strlen(s);
    while (l > 0 && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r' || s[l - 1] == '\n')) s[--l] = '\0';
    *out_start = s;
    *out_len = l;
}

const char *live_tab_input(u64 down, bool up, bool dn, bool touching, int edge, int x, int y, bool poll, bool mic,
                           StudioConfig *cfg, bool *cfg_changed) {
    if (cfg_changed) *cfg_changed = false;
    unsigned plat = (unsigned)(cfg->live_platform >= 0 && cfg->live_platform < L_PLAT_COUNT ? cfg->live_platform : 0);

    if (poll) update(L_QUERY, plat, NULL, cfg->live_custom_url);
    if (g_row < 0) g_row = status.has_key ? ROW_ARM : ROW_KEY; // What is missing to go live

    if (up || dn) {
        const int from = g_row;
        do g_row += dn ? 1 : -1; while (g_row >= 0 && g_row < ROW_COUNT && !row_h(g_row, plat));
        if (g_row < 0 || g_row >= ROW_COUNT) g_row = from; // The end
        ui_list_show(&g_rows, row_y(g_row, plat), row_h(g_row, plat));
    }

    // What to do now: the button of the row, A on the row in focus, or a tap on it
    int act = -1, new_plat = -1;
    if (down & HidNpadButton_A)     act = g_row;
    if (down & HidNpadButton_X)     act = ROW_ARM;
    if (down & HidNpadButton_Y)     act = ROW_TEST;
    if (down & HidNpadButton_Minus) act = ROW_CLEAR;
    if ((down & HidNpadButton_ZL) && live_platform_needs_url(plat)) act = ROW_SERVER;
    if (ui_list_touch(&g_rows, touching, edge, x, y) == UI_TOUCH_TAP) {
        int row = row_at(ui_list_touched(&g_rows), plat);
        if (row >= 0) g_row = row;
        if (row == ROW_PLATFORM) {
            int i = (g_rows.sx - PILL_X) / (PILL_W + PILL_GAP);
            if (g_rows.sx >= PILL_X && i < L_PLAT_COUNT) new_plat = i;
        } else {
            act = row;
        }
    }

    if (down & (HidNpadButton_Left | HidNpadButton_StickLLeft))        new_plat = ((int)plat - 1 + L_PLAT_COUNT) % L_PLAT_COUNT;
    else if ((down & (HidNpadButton_Right | HidNpadButton_StickLRight)) || act == ROW_PLATFORM) new_plat = ((int)plat + 1) % L_PLAT_COUNT;
    if (new_plat >= 0 && new_plat != (int)plat) {
        cfg->live_platform = new_plat;
        if (cfg_changed) *cfg_changed = true;
        if (g_row == ROW_SERVER || g_row == ROW_OFFICIAL) g_row = ROW_PLATFORM; // That row may be gone
        return update(L_SET_TARGET, (unsigned)new_plat, NULL, cfg->live_custom_url);
    }

    if ((down & HidNpadButton_B) || (edge > 0 && ui_pt_in_rect(x, y, STOP_X, STOP_Y, STOP_W, STOP_H))) {
        return update(L_CANCEL, plat, NULL, NULL);
    }

    if (act == ROW_CLEAR) {
        key_len_hint = 0;
        key_dash_hint = 0;
        return update(L_CLEAR, plat, NULL, NULL);
    }

    // The server of Kick / Custom RTMP(S)
    if (act == ROW_SERVER) {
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

    // The stream key: RAM only, typed on a visible keyboard
    if (act == ROW_KEY) {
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
                    g_row = ROW_ARM; // Next step
                }
            } else {
                msg = T("Use apenas a chave, sem espaços.", "Enter stream key only, without spaces.");
            }
        }
        live_wipe(secret, sizeof secret);
        return msg;
    }

    // Arm Live [X] or Dry Run [Y] — WORKS WITH OR WITHOUT MICROPHONE!
    bool live = act == ROW_ARM, test = act == ROW_TEST;
    if (live || test) {
        bool has_audio = (cfg->game_vol_pct > 0) || (mic && cfg->mic_enabled && cfg->mic_gain_pct > 0);
        if (!has_audio) {
            return T("Aumente o volume do jogo na aba Gravar.",
                     "Raise the game volume in the Record tab.");
        }
        if (live_platform_needs_url(plat)) {
            RtmpEndpoint ep;
            if (!rtmp_url_parse(cfg->live_custom_url, &ep)) {
                g_row = ROW_SERVER;
                return T("Digite o servidor primeiro (ZL).",
                         "Enter the server first (ZL).");
            }
        }
        if (live && !status.has_key) {
            g_row = ROW_KEY;
            ui_list_show(&g_rows, row_y(g_row, plat), row_h(g_row, plat));
            return T("Digite a chave de transmissão primeiro (A).",
                     "Enter your stream key first (A).");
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
    if (!online) return T("Falta reiniciar", "Reboot needed");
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
        default:       return status.has_key ? T("Pronto para transmitir", "Ready to stream") : T("Falta a chave", "Key needed");
    }
}

static const char *detail(unsigned plat, int fps) {
    if (!online) return T("Reinicie o console para poder transmitir.",
                          "Reboot the console to be able to stream.");
    if (status.armed) return T("Abra o jogo e segure o atalho em até 10 minutos.",
                               "Open the game and hold the shortcut within 10 minutes.");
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
        case 43: case 44: return T("Captura pausada >45s (tela sem captura).",
                                   "Capture paused >45s (screen gives no video).");
        case 30: case 36: return T("Falha no codificador de áudio AAC.",
                                   "AAC audio encoder error.");
        case 40:          return T("Memória insuficiente para iniciar.",
                                   "Insufficient memory to start.");
        default:          return T("Verifique Wi-Fi, URL e o log em Sistema.",
                                   "Check Wi-Fi, server URL & System log.");
    }
}

// A row that opens something: the button it answers to, on the right. Gives where the words must stop.
static int draw_row_button(UiGfx *u, int cy, const char *key, const char *label, UiColor bg, UiColor line, UiColor fg) {
    int w = ui_text_width(u, FONT_SM, label) + ui_text_width(u, FONT_XS, key) + 64;
    if (w < 130) w = 130;
    ui_draw_action_btn(u, ROW_X + ROW_W - 20 - w, cy - 19, w, 38, 12, FONT_SM, key, label, bg, line, fg);
    return ROW_X + ROW_W - 20 - w;
}

void live_tab_draw(UiGfx *u, bool mic, const StudioConfig *cfg, int32_t peak, int fps) {
    unsigned plat = (unsigned)(cfg->live_platform >= 0 && cfg->live_platform < L_PLAT_COUNT ? cfg->live_platform : 0);
    bool has       = online && status.has_key;
    bool mic_ready = mic && cfg->mic_enabled && cfg->mic_gain_pct > 0;
    bool on_air    = online && (status.state == L_ON || status.state == L_CHECK);
    UiColor acc = platform_accent(plat), acc_dark = platform_bg_dark(plat);
    RtmpEndpoint ep;
    bool ep_ok = live_resolve_endpoint(plat, cfg->live_custom_url, &ep);

    // ---- The shortcut and what is going on
    ui_draw_card(u, 24, 88, 400, 570, 16, false);
    bool no_key = online && !status.has_key && !status.armed && status.state == L_OFF;
    UiColor c = !online || no_key || status.state == L_ERROR ? COL_AMBER : on_air ? COL_CORAL : status.armed ? COL_CYAN : COL_GREEN;
    ui_fill_circle(u, 55, 126, 7, c);
    ui_text_clipped_mid(u, FONT_XL, 74, 125, 326, COL_WHITE, state_title());
    ui_text_wrap(u, FONT_SM, 48, 150, 352, 2, !online || status.state == L_ERROR ? COL_AMBER : COL_MUTED, detail(plat, fps));

    ui_fill_rrect(u, 48, 206, 352, 148, 14, COL_SURFACE);
    ui_stroke_rrect(u, 48, 206, 352, 148, 14, status.armed ? COL_CYAN : (UiColor){ 32, 44, 66, 255 });
    ui_draw_keys(u, 224, 262, 64, "L+R+↓");
    ui_text_center_xy(u, FONT_SM, 224, 322, COL_TEXT, T("Segure 1,5 s para começar e para encerrar", "Hold 1.5 s to start and to stop"));

    ui_text(u, FONT_SM, 48, 378, COL_MUTED, T("Passo a passo", "Step by step"));
    ui_draw_step(u, 48, 424, 352, "1", T("Escolha o site e digite a chave", "Pick the site, enter the key"));
    ui_draw_step(u, 48, 470, 352, "2", T("Aperte X e saia com +", "Press X, then exit with +"));
    ui_draw_step(u, 48, 516, 352, "3", T("Abra o jogo e segure o atalho", "Open the game, hold the shortcut"));

    ui_draw_action_btn(u, STOP_X, STOP_Y, STOP_W, STOP_H, 12, FONT_MD, "B", T("Cancelar ou encerrar", "Cancel or stop"),
                       on_air ? COL_CORAL_DARK : status.armed ? COL_CARD_HI : COL_SURFACE, on_air ? COL_CORAL : COL_BORDER,
                       on_air ? COL_WHITE : status.armed ? COL_TEXT : COL_MUTED);

    // ---- The list
    ui_draw_card(u, 440, 88, 816, 570, 16, false);
    g_rows.content = row_y(ROW_COUNT, plat) + 8;
    const int top = ui_list_begin(u, &g_rows);
    ui_text_mid(u, FONT_LG, ROW_X + 4, top + 20, COL_TEXT, T("Sua live", "Your live"));
    ui_text_mid(u, FONT_LG, ROW_X + 4, top + row_y(ROW_SOUND, plat) - 26, COL_TEXT, T("Detalhes", "Details"));
    for (int i = 0; i < ROW_COUNT; i++) {
        const int h = row_h(i, plat), y = top + row_y(i, plat), cy = y + h / 2, right = ROW_X + ROW_W - 20;
        if (!h || y > g_rows.y + g_rows.h || y + h < g_rows.y) continue;
        const bool foc = i == g_row;

        if (i == ROW_ARM) {
            bool can = has && ep_ok && !on_air && !status.armed;
            const char *label = on_air ? T("Em andamento", "In progress") : status.armed ? T("Tudo pronto • agora segure L + R + ↓", "All set • now hold L + R + ↓")
                                                                                         : T("Preparar live", "Arm live");
            if (foc) ui_fill_rrect(u, ROW_X - 1, y - 1, ROW_W + 2, h + 2, 16, can ? COL_WHITE : COL_CYAN);
            ui_draw_action_btn(u, ROW_X + 2, y + 2, ROW_W - 4, h - 4, 14, FONT_LG, "X", label,
                               can ? acc : COL_CARD_HI, can ? ui_alpha(COL_WHITE, 90) : COL_BORDER,
                               can ? (plat == L_PLAT_KICK ? COL_BLACK : COL_WHITE) : COL_MUTED);
            continue;
        }

        ui_draw_row(u, ROW_X, y, ROW_W, h, i < ROW_ARM, foc);
        if (i == ROW_PLATFORM) {
            ui_text_mid(u, FONT_LG, ROW_X + 20, y + 28, foc ? COL_WHITE : COL_TEXT, T("Onde transmitir", "Where to stream"));
            for (int k = 0; k < L_PLAT_COUNT; k++) {
                bool sel = (unsigned)k == plat;
                int  px  = PILL_X + k * (PILL_W + PILL_GAP);
                ui_fill_rrect(u, px, y + 52, PILL_W, 42, 12, sel ? platform_bg_dark((unsigned)k) : COL_CARD);
                ui_stroke_rrect(u, px, y + 52, PILL_W, 42, 12, sel ? platform_accent((unsigned)k) : COL_BORDER);
                ui_text_center_xy(u, FONT_MD, px + PILL_W / 2, y + 73, sel ? COL_WHITE : COL_MUTED, live_platform_name((unsigned)k));
            }
            continue;
        }

        char title[64] = "", sub[160] = "", val[40] = "";
        int  left_of = right;
        UiColor sub_col = COL_MUTED, val_col = COL_TEXT;
        switch (i) {
            case ROW_SERVER:
                snprintf(title, sizeof title, "%s", T("Servidor", "Server"));
                snprintf(sub, sizeof sub, "%s", cfg->live_custom_url[0] ? cfg->live_custom_url
                         : plat == L_PLAT_KICK ? T("Copie o endereço RTMPS do painel do Kick", "Copy the RTMPS address from the Kick dashboard")
                                               : T("Exemplo: rtmps://host/app ou rtmp://ip:1935/live", "Example: rtmps://host/app or rtmp://ip:1935/live"));
                sub_col = ep_ok ? COL_TEXT : COL_AMBER;
                left_of = draw_row_button(u, cy, "ZL", cfg->live_custom_url[0] ? T("Trocar", "Change") : T("Digitar", "Enter"), acc_dark, acc, COL_WHITE);
                break;
            case ROW_KEY:
                snprintf(title, sizeof title, T("Chave do %s", "%s stream key"), live_platform_name(plat));
                if (has && key_len_hint > 0) snprintf(sub, sizeof sub, T("Pronta: %d letras, %d hífens • some ao desligar", "Ready: %d characters, %d dashes • gone at power off"), key_len_hint, key_dash_hint);
                else snprintf(sub, sizeof sub, "%s", has ? T("Pronta • some ao desligar o console", "Ready • gone when the console turns off")
                                                         : T("Fica só na memória, nunca vai para o cartão", "Stays in memory, never saved to the card"));
                if (has) sub_col = COL_GREEN;
                left_of = has ? draw_row_button(u, cy, "A", T("Trocar", "Change"), COL_CARD, COL_BORDER, COL_TEXT)
                              : draw_row_button(u, cy, "A", T("Digitar", "Enter"), COL_CYAN_DARK, COL_CYAN, COL_WHITE);
                break;
            case ROW_TEST:
                snprintf(title, sizeof title, "%s", T("Ensaio de 15 segundos", "15-second dry run"));
                snprintf(sub, sizeof sub, "%s", T("Confere conexão, imagem e som sem publicar nada", "Checks connection, picture and sound, publishes nothing"));
                left_of = draw_row_button(u, cy, "Y", T("Ensaiar", "Dry run"), COL_CYAN_DARK, ui_alpha(COL_CYAN, 170), COL_TEXT);
                break;
            case ROW_SOUND:
                snprintf(title, sizeof title, "%s", T("Som da live", "Live sound"));
                snprintf(sub, sizeof sub, "%s", T("Para mudar os volumes, use a aba Gravar", "Change the volumes in the Record tab"));
                if (mic_ready) snprintf(val, sizeof val, T("Voz %d%% • Jogo %d%%", "Voice %d%% • Game %d%%"), cfg->mic_gain_pct, cfg->game_vol_pct);
                else           snprintf(val, sizeof val, T("Só o jogo, %d%%", "Game only, %d%%"), cfg->game_vol_pct);
                break;
            case ROW_QUALITY:
                snprintf(title, sizeof title, "%s", T("Qualidade", "Quality"));
                snprintf(sub, sizeof sub, "%s", T("Som AAC 128k, 48 kHz • mude os quadros na aba Gravar", "AAC 128k, 48 kHz sound • change the fps in the Record tab"));
                snprintf(val, sizeof val, "720p • %d fps", fps == 60 ? 60 : 30);
                break;
            case ROW_OFFICIAL:
                snprintf(title, sizeof title, "%s", T("Servidor", "Server"));
                snprintf(sub, sizeof sub, "%s", ep.tc_url);
                snprintf(val, sizeof val, "%s", T("Automático", "Automatic"));
                break;
            case ROW_PROGRESS:
                snprintf(title, sizeof title, "%s", T("Andamento", "Progress"));
                snprintf(sub, sizeof sub, T("Quadros %u • Blocos de som %u • Perdas %u", "Frames %u • Sound blocks %u • Drops %u"), status.frames, status.audio, status.dropped);
                if (status.dropped) sub_col = COL_AMBER;
                if (status.error) snprintf(val, sizeof val, T("Erro E%02u", "Error E%02u"), status.error);
                else              snprintf(val, sizeof val, "%s", T("Sem erros", "No errors"));
                val_col = status.error ? COL_CORAL : COL_GREEN;
                break;
            case ROW_LOADING:
                snprintf(title, sizeof title, "%s", T("Telas de carregamento", "Loading screens"));
                snprintf(sub, sizeof sub, "%s", T("A live continua se a imagem parar por até 45 segundos", "The live goes on if the picture stops for up to 45 seconds"));
                break;
            default: // ROW_CLEAR
                snprintf(title, sizeof title, "%s", T("Apagar a chave", "Clear the key"));
                snprintf(sub, sizeof sub, "%s", T("Tira a chave da memória agora", "Removes the key from memory now"));
                left_of = draw_row_button(u, cy, "-", T("Apagar", "Clear"), has ? COL_CORAL_DARK : COL_SURFACE, has ? ui_alpha(COL_CORAL, 180) : COL_BORDER, has ? COL_WHITE : COL_DIM);
        }
        if (val[0]) {
            ui_text_mid_right(u, FONT_MD, right, cy, val_col, val);
            left_of = right - ui_text_width(u, FONT_MD, val);
        }
        if (i == ROW_SOUND && mic_ready) { // Is the voice coming in?
            int w = peak > 0 ? (int)((int64_t)peak * cfg->mic_gain_pct / 100 * 110 / 32767) : 0;
            left_of -= 130;
            ui_fill_rrect(u, left_of, cy - 4, 110, 8, 4, COL_SURFACE);
            if (w > 7) ui_fill_rrect(u, left_of, cy - 4, w > 110 ? 110 : w, 8, 4, w > 100 ? COL_AMBER : COL_CYAN);
        }
        const bool big = i < ROW_ARM;
        const int  tw  = left_of - 24 - (ROW_X + 20);
        ui_text_clipped_mid(u, big ? FONT_LG : FONT_MD, ROW_X + 20, cy - (big ? 13 : 11), tw, foc ? COL_WHITE : COL_TEXT, title);
        ui_text_clipped_mid(u, FONT_SM, ROW_X + 20, cy + (big ? 15 : 13), tw, sub_col, sub);
    }
    ui_list_end(u, &g_rows, COL_CARD);
}
