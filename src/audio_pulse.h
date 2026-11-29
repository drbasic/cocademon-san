#pragma once

#include <stdbool.h>
#include <stdint.h>

enum { AUDIO_BACKGROUND_BLOCKS = 100 };

typedef struct {
    uint8_t brightness;
    bool clap;
    bool transient;
    uint8_t voice;
} audio_pulse_event_t;

typedef struct {
    float background_samples[AUDIO_BACKGROUND_BLOCKS];
    unsigned background_count;
    float noise_floor;
    float background_upper;
    float clap_threshold;
    float recent;
    float peak;
    float peak_threshold;
    float peak_clap_threshold;
    float onset_reference;
    int64_t warm_until;
    int64_t calibration_until;
    int64_t peak_until;
    int64_t rearm_at;
    bool above_threshold;
} audio_pulse_detector_t;

void audio_pulse_reset(audio_pulse_detector_t *detector, int64_t now);
audio_pulse_event_t audio_pulse_update(audio_pulse_detector_t *detector, float rms,
                                       float sensitivity, int64_t now);
