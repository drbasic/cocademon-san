#pragma once

#include "audio_pulse.h"
#include "audio_spectrum.h"

typedef struct {
    uint8_t level;
    uint8_t voice;
    uint8_t sustained_voice;
    uint8_t bands[AUDIO_BANDS];
} audio_features_t;

void audio_input_start(void);
void audio_input_recalibrate(void);
void audio_input_request_measurement(void);
void audio_input_adjust_sensitivity(bool increase);
void audio_input_discard_events(void);

// Copy the most recent levels and report whether a new audio event was available.
bool audio_input_read(audio_features_t *features, audio_pulse_event_t *event);
