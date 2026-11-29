#include "audio_pulse.h"

#include <math.h>
#include <stdlib.h>

enum {
    WARMUP_US = 650000,
    CALIBRATE_US = 4000000,
    PEAK_WINDOW_US = 20000,
    RETRIGGER_US = 180000,
    MIN_BRIGHTNESS = 16,
    MAX_BRIGHTNESS = 64,
};

void audio_pulse_reset(audio_pulse_detector_t *detector, int64_t now)
{
    *detector = (audio_pulse_detector_t){
        .warm_until = now + WARMUP_US,
        .calibration_until = now + WARMUP_US + CALIBRATE_US,
    };
}

static int compare_rms(const void *left, const void *right)
{
    const float a = *(const float *)left;
    const float b = *(const float *)right;
    return (a > b) - (a < b);
}

static void track_background(audio_pulse_detector_t *detector, float rms, bool calibrating)
{
    detector->background_samples[detector->background_count++] = rms;
    if (detector->background_count < AUDIO_BACKGROUND_BLOCKS) {
        return;
    }
    qsort(detector->background_samples, AUDIO_BACKGROUND_BLOCKS, sizeof(float), compare_rms);
    // Short transients occupy too few blocks to move the 80th percentile.
    const float observed = detector->background_samples[AUDIO_BACKGROUND_BLOCKS * 4 / 5];
    const float upper = detector->background_samples[AUDIO_BACKGROUND_BLOCKS * 95 / 100];
    const float alpha = calibrating ? 0.55f : (observed > detector->noise_floor ? 0.24f : 0.14f);
    if (detector->noise_floor == 0.0f) {
        detector->noise_floor = observed;
    } else {
        detector->noise_floor += alpha * (observed - detector->noise_floor);
    }
    // A handful of loud blocks should not set the threshold for the whole room.
    if (detector->background_upper == 0.0f) {
        detector->background_upper = upper;
    } else {
        const float upper_alpha = calibrating ? 0.55f : (upper > detector->background_upper ? 0.30f : 0.12f);
        detector->background_upper += upper_alpha * (upper - detector->background_upper);
    }
    detector->background_count = 0;
}

audio_pulse_event_t audio_pulse_update(audio_pulse_detector_t *detector, float rms,
                                       float sensitivity, int64_t now)
{
    if (now < detector->warm_until) {
        return (audio_pulse_event_t){0};
    }

    const bool calibrating = now < detector->calibration_until;
    track_background(detector, rms, calibrating);
    const float floor = detector->noise_floor;
    const float threshold = fmaxf(0.0015f / sensitivity, floor * (1.0f + 0.60f / sensitivity));
    const float click_gain = fmaxf(0.5f, 1.0f - 0.50f * fmaxf(0.0f, sensitivity - 1.9f) / 1.7f);
    detector->clap_threshold = fmaxf(0.036f * click_gain / sensitivity,
                                     detector->background_upper * (1.0f + 0.90f / sensitivity));
    const float previous = detector->recent;
    detector->recent += 0.12f * (rms - detector->recent);
    if (calibrating) {
        return (audio_pulse_event_t){0};
    }

    const float release = fmaxf(threshold * 0.72f, floor + 0.30f * (threshold - floor));
    if (rms < release) {
        detector->above_threshold = false;
    }
    if (!detector->above_threshold && rms >= threshold && now >= detector->rearm_at) {
        detector->above_threshold = true;
        detector->peak = rms;
        detector->peak_threshold = threshold;
        detector->peak_clap_threshold = detector->clap_threshold;
        detector->onset_reference = fmaxf(previous, floor);
        detector->peak_until = now + PEAK_WINDOW_US;
        detector->rearm_at = now + RETRIGGER_US;
    }

    if (detector->peak_until != 0) {
        detector->peak = fmaxf(detector->peak, rms);
        if (now >= detector->peak_until) {
            detector->peak_until = 0;
            const float excess = fminf(1.0f, (detector->peak / detector->peak_threshold - 1.0f) / 3.0f);
            const float onset_ratio = 1.25f + 0.40f * fminf(1.0f, 1.9f / sensitivity);
            const bool sharp_onset = detector->peak >= detector->onset_reference * onset_ratio;
            return (audio_pulse_event_t){
                .brightness = (uint8_t)(MIN_BRIGHTNESS + (MAX_BRIGHTNESS - MIN_BRIGHTNESS) * excess),
                .clap = sharp_onset && detector->peak >= detector->peak_clap_threshold,
                .transient = sharp_onset && detector->peak >= detector->peak_threshold * 1.12f &&
                             detector->peak >= detector->background_upper * 1.18f,
            };
        }
    }
    return (audio_pulse_event_t){0};
}
