#include "led.h"

#include <string.h>
#include <switch.h>

static void apply_pattern_to_npad(HidNpadIdType id, const HidsysNotificationLedPattern *pat) {
    HidsysUniquePadId pads[4];
    s32 total = 0;
    Result rc = hidsysGetUniquePadsFromNpad(id, pads, 4, &total);
    if (R_SUCCEEDED(rc) && total > 0) {
        if (total > 4) total = 4;
        for (s32 i = 0; i < total; i++) {
            hidsysSetNotificationLedPattern(pat, pads[i]);
        }
    }
}

void studio_led_set(StudioLedMode mode, bool enabled) {
    HidsysNotificationLedPattern pat;
    memset(&pat, 0, sizeof(pat));

    if (!enabled && mode != STUDIO_LED_OFF) {
        return;
    }

    switch (mode) {
        case STUDIO_LED_OFF:
            // baseMiniCycleDuration = 0, startIntensity = 0 => LED OFF
            pat.baseMiniCycleDuration = 0x0;
            pat.totalMiniCycles       = 0x0;
            pat.totalFullCycles       = 0x0;
            pat.startIntensity        = 0x0;
            break;

        case STUDIO_LED_WAITING:
            // Fast pulse (100ms on / 100ms off, repeat forever)
            pat.baseMiniCycleDuration = 0x4; // 50ms
            pat.totalMiniCycles       = 0x1; // 2 mini cycles
            pat.totalFullCycles       = 0x0; // repeat forever
            pat.startIntensity        = 0xF;
            pat.miniCycles[0].ledIntensity      = 0xF;
            pat.miniCycles[0].transitionSteps   = 0x1;
            pat.miniCycles[0].finalStepDuration = 0x2;
            pat.miniCycles[1].ledIntensity      = 0x0;
            pat.miniCycles[1].transitionSteps   = 0x1;
            pat.miniCycles[1].finalStepDuration = 0x2;
            break;

        case STUDIO_LED_RECORDING:
            // Smooth breathing tally light (bright 0xF -> soft 0x4 -> 0xF forever)
            pat.baseMiniCycleDuration = 0x8; // 100ms
            pat.totalMiniCycles       = 0x1; // 2 mini cycles
            pat.totalFullCycles       = 0x0; // repeat forever
            pat.startIntensity        = 0xF;
            pat.miniCycles[0].ledIntensity      = 0x4;
            pat.miniCycles[0].transitionSteps   = 0x8;
            pat.miniCycles[0].finalStepDuration = 0x2;
            pat.miniCycles[1].ledIntensity      = 0xF;
            pat.miniCycles[1].transitionSteps   = 0x8;
            pat.miniCycles[1].finalStepDuration = 0x4;
            break;

        case STUDIO_LED_MARKER:
            // 2 sharp bright flashes to confirm Highlight Marker!
            pat.baseMiniCycleDuration = 0x3; // 37.5ms
            pat.totalMiniCycles       = 0x1;
            pat.totalFullCycles       = 0x2;
            pat.startIntensity        = 0x0;
            pat.miniCycles[0].ledIntensity      = 0xF;
            pat.miniCycles[0].transitionSteps   = 0x0;
            pat.miniCycles[0].finalStepDuration = 0x2;
            pat.miniCycles[1].ledIntensity      = 0x0;
            pat.miniCycles[1].transitionSteps   = 0x0;
            pat.miniCycles[1].finalStepDuration = 0x2;
            break;

        case STUDIO_LED_SAVED:
            // 3 crisp confirmation blinks then OFF
            pat.baseMiniCycleDuration = 0x4; // 50ms
            pat.totalMiniCycles       = 0x1; // 2 mini cycles
            pat.totalFullCycles       = 0x3; // 3 full cycles then off
            pat.startIntensity        = 0x0;
            pat.miniCycles[0].ledIntensity      = 0xF;
            pat.miniCycles[0].transitionSteps   = 0x0;
            pat.miniCycles[0].finalStepDuration = 0x2;
            pat.miniCycles[1].ledIntensity      = 0x0;
            pat.miniCycles[1].transitionSteps   = 0x0;
            pat.miniCycles[1].finalStepDuration = 0x2;
            break;

        case STUDIO_LED_ERROR:
            // 5 rapid warning flashes then OFF
            pat.baseMiniCycleDuration = 0x2; // 25ms
            pat.totalMiniCycles       = 0x1;
            pat.totalFullCycles       = 0x5;
            pat.startIntensity        = 0x0;
            pat.miniCycles[0].ledIntensity      = 0xF;
            pat.miniCycles[0].transitionSteps   = 0x0;
            pat.miniCycles[0].finalStepDuration = 0x2;
            pat.miniCycles[1].ledIntensity      = 0x0;
            pat.miniCycles[1].transitionSteps   = 0x0;
            pat.miniCycles[1].finalStepDuration = 0x2;
            break;
    }

    // Apply to Player 1 (docked Joy-Con pair / Pro Controller), Handheld, and Player 2 fallback
    apply_pattern_to_npad(HidNpadIdType_No1, &pat);
    apply_pattern_to_npad(HidNpadIdType_Handheld, &pat);
    apply_pattern_to_npad(HidNpadIdType_No2, &pat);
}
