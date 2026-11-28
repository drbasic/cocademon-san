#include "audio_pulse.h"

#include <math.h>

enum {
    WARMUP_US = 350000,
    PEAK_WINDOW_US = 20000,
    RETRIGGER_US = 180000,
    MIN_BRIGHTNESS = 16,
    MAX_BRIGHTNESS = 64,
};

uint8_t audio_pulse_update(audio_pulse_detector_t *detector, float rms, int64_t now)
{
    if (detector->warm_until == 0) {
        detector->warm_until = now + WARMUP_US;
    }
    if (now < detector->warm_until) {
        detector->noise_floor = rms;
        return 0;
    }

    const float threshold = fmaxf(0.0015f, detector->noise_floor * 2.5f);
    if (rms < threshold * 0.65f) {
        detector->above_threshold = false;
    }
    if (!detector->above_threshold && rms >= threshold && now >= detector->rearm_at) {
        detector->above_threshold = true;
        detector->peak = rms;
        detector->peak_threshold = threshold;
        detector->peak_until = now + PEAK_WINDOW_US;
        detector->rearm_at = now + RETRIGGER_US;
    }

    if (detector->peak_until != 0) {
        detector->peak = fmaxf(detector->peak, rms);
        if (now >= detector->peak_until) {
            detector->peak_until = 0;
            const float excess = fminf(1.0f, (detector->peak / detector->peak_threshold - 1.0f) / 3.0f);
            return (uint8_t)(MIN_BRIGHTNESS + (MAX_BRIGHTNESS - MIN_BRIGHTNESS) * excess);
        }
    } else if (!detector->above_threshold && rms < threshold) {
        const float rate = rms < detector->noise_floor ? 0.02f : 0.005f;
        detector->noise_floor += rate * (rms - detector->noise_floor);
    }
    return 0;
}
