#pragma once

#include <stdbool.h>
#include <switch.h>
#include "studio_config.h"

#ifdef __cplusplus
extern "C" {
#endif

extern bool g_lang_pt;
extern bool g_sys_lang_pt;

#define T(pt, en) (g_lang_pt ? (pt) : (en))

static inline void i18n_detect_system(void) {
    g_sys_lang_pt = false;
    if (R_SUCCEEDED(setInitialize())) {
        u64 code = 0;
        SetLanguage lang = SetLanguage_ENUS;
        if (R_SUCCEEDED(setGetSystemLanguage(&code)) && R_SUCCEEDED(setMakeLanguage(code, &lang))) {
            g_sys_lang_pt = (lang == SetLanguage_PT || lang == SetLanguage_PTBR);
        }
        setExit();
    }
}

static inline void i18n_apply(int lang_mode) {
    if (lang_mode == STUDIO_LANG_PT)      g_lang_pt = true;
    else if (lang_mode == STUDIO_LANG_EN) g_lang_pt = false;
    else                                  g_lang_pt = g_sys_lang_pt;
}

#ifdef __cplusplus
}
#endif
