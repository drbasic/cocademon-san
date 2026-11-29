#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

enum { AUDIO_BANDS = 3, AUDIO_FFT_BANDS = 8, AUDIO_FFT_SIZE = 256 };

typedef struct {
    unsigned raw;
    unsigned edge;
    unsigned edge_gate;
    uint8_t spectral_peak;
    uint8_t response;
    uint8_t accent;
    bool sustained;
} audio_spectrum_measurement_t;

typedef struct {
    int16_t real[AUDIO_FFT_SIZE];
    int16_t imaginary[AUDIO_FFT_SIZE];
    unsigned sample_count, raw_sum, edge_sum;
    int32_t previous, decimator_sample, dc_q8;
    bool dc_initialized, decimator_pending;
    unsigned fft_reference, level_reference, level;
    uint8_t bands[AUDIO_FFT_BANDS];
    unsigned flux_average, raw_average, previous_raw, loud;
    uint32_t last_signal_ms, last_accent_ms, last_update_ms;
    uint32_t candidate_accent_ms;
    unsigned candidate_power;
    unsigned gate_history;
    bool detected;
    unsigned mix;
    float quiet_edge;
    audio_spectrum_measurement_t measurement;
} audio_spectrum_t;

void audio_spectrum_reset(audio_spectrum_t *spectrum);
audio_spectrum_measurement_t audio_spectrum_update(audio_spectrum_t *spectrum,
    const int32_t *right, size_t frames, float sensitivity, int64_t now, bool calibrating,
    uint8_t bands[AUDIO_BANDS]);
