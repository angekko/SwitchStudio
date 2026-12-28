#pragma once
#include <stdbool.h>
#include <string.h>

// Turns the technical "last_stop_reason" written by sys-studio into a sentence for the app.
// Unknown codes are returned unchanged, so nothing is ever hidden.
static inline const char *stop_reason_text(const char *code, bool pt) {
    static const struct { const char *prefix, *pt, *en; } k_map[] = {
        { "no_video_from_game",  "O jogo não liberou vídeo (comum em homebrews e ports)", "This title gives no video (common in homebrew and ports)" },
        { "no_keyframe_from_game", "O vídeo do jogo não iniciou a tempo; tente de novo",  "The game video did not start in time; try again" },
        { "file_create_fail",    "Não foi possível criar o arquivo no microSD",            "Could not create the file on the microSD" },
        { "sd_write_error",      "Erro ao gravar no microSD",                              "microSD write error" },
        { "mkv_write_error",     "Erro ao gravar o vídeo",                                 "Video write error" },
        { "sd_too_slow",         "O microSD parou de responder por vários segundos",       "The microSD stopped responding for several seconds" },
        { "sd_full_under_200mb", "microSD quase cheio (menos de 200 MB livres)",           "microSD almost full (under 200 MB free)" },
        { "auto_stop_sd_low",    "microSD quase cheio (menos de 200 MB livres)",           "microSD almost full (under 200 MB free)" },
        { "auto_stop_idle",      "Parou sozinho: jogo pausado ou console dormindo",        "Stopped by itself: game paused or console asleep" },
        { "live_still_closing",  "A live anterior ainda está fechando; tente de novo",     "The previous live is still closing; try again" },
        { "grcd_open_fail",      "O gravador do sistema não respondeu",                    "The system recorder did not respond" },
        { "thread_start_partial","O módulo não iniciou por completo; reinicie o console",  "The module did not start fully; reboot the console" },
        { "SAFE_MODE",           "Modo seguro neste boot; reinicie o console para voltar", "Safe mode for this boot; reboot to restore" },
        { "user_",               "Parado por você",                                        "Stopped by you" },
        { "started_by_",         "Gravando ou aguardando o jogo",                          "Recording or waiting for the game" },
        { "boot",                "Nenhuma gravação desde que o console ligou",             "No recording since the console started" },
    };
    if (!code) return "";
    for (size_t i = 0; i < sizeof(k_map) / sizeof(k_map[0]); i++) {
        if (strncmp(code, k_map[i].prefix, strlen(k_map[i].prefix)) == 0) return pt ? k_map[i].pt : k_map[i].en;
    }
    return code;
}
