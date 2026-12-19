#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    STUDIO_LED_OFF = 0,
    STUDIO_LED_WAITING,    // Fast pulse: waiting for first game keyframe
    STUDIO_LED_RECORDING,  // Smooth breathing solid blue: RECORDING LIVE
    STUDIO_LED_MARKER,     // Crisp highlight confirmation flash, then returns to breathing
    STUDIO_LED_SAVED,      // 3 crisp blinks then OFF: cleanly saved to SD
    STUDIO_LED_ERROR       // 5 quick flashes then OFF: disk full / error
} StudioLedMode;

void studio_led_set(StudioLedMode mode, bool enabled);

#ifdef __cplusplus
}
#endif
