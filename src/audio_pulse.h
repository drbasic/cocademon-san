#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float noise_floor;
    float peak;
    float peak_threshold;
    int64_t warm_until;
    int64_t peak_until;
    int64_t rearm_at;
    bool above_threshold;
} audio_pulse_detector_t;

uint8_t audio_pulse_update(audio_pulse_detector_t *detector, float rms, int64_t now);
