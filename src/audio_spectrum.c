#include "audio_spectrum.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// The window, twiddles and band boundaries come from Implulses.
#include "implulses_spectrum_tables.h"

enum {
    GATE_HOLD_MS = 700,
    ACCENT_INTERVAL_MS = 220,
    REFERENCE_MIN = 192,
    FFT_REFERENCE_MIN = 4,
};

void audio_spectrum_reset(audio_spectrum_t *s)
{
    memset(s, 0, sizeof(*s));
    s->fft_reference = FFT_REFERENCE_MIN;
    s->level_reference = REFERENCE_MIN;
}

static void compute_fft(audio_spectrum_t *s)
{
    int32_t mean = 0;
    for (unsigned i = 0; i < AUDIO_FFT_SIZE; ++i) {
        mean += s->real[i];
    }
    mean /= AUDIO_FFT_SIZE;
    for (unsigned i = 0; i < AUDIO_FFT_SIZE; ++i) {
        const int32_t windowed = ((int32_t)s->real[i] - mean) * fft_window[i] / 32768;
        s->real[i] = windowed > INT16_MAX ? INT16_MAX : windowed < INT16_MIN ? INT16_MIN : windowed;
        s->imaginary[i] = 0;
    }
    for (unsigned i = 1, j = 0; i < AUDIO_FFT_SIZE; ++i) {
        unsigned bit = AUDIO_FFT_SIZE / 2;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            const int16_t value = s->real[j];
            s->real[j] = s->real[i];
            s->real[i] = value;
        }
    }
    for (unsigned size = 2; size <= AUDIO_FFT_SIZE; size *= 2) {
        const unsigned half = size / 2;
        const unsigned stride = AUDIO_FFT_SIZE / size;
        for (unsigned first = 0; first < AUDIO_FFT_SIZE; first += size) {
            for (unsigned j = 0; j < half; ++j) {
                const unsigned k = j * stride;
                const int32_t wr = fft_sin[(k + 64) & 255];
                const int32_t wi = -fft_sin[k];
                const unsigned a = first + j, b = first + j + half;
                const int32_t ar = s->real[a], ai = s->imaginary[a];
                const int32_t tr = (wr * s->real[b] - wi * s->imaginary[b]) / 32768;
                const int32_t ti = (wr * s->imaginary[b] + wi * s->real[b]) / 32768;
                s->real[a] = (ar + tr) / 2;
                s->imaginary[a] = (ai + ti) / 2;
                s->real[b] = (ar - tr) / 2;
                s->imaginary[b] = (ai - ti) / 2;
            }
        }
    }
}

static unsigned update_bands(audio_spectrum_t *s)
{
    static const uint8_t ends[AUDIO_FFT_BANDS] = {2, 4, 8, 16, 32, 64, 96, 129};
    unsigned energies[AUDIO_FFT_BANDS];
    unsigned strongest = 0;
    for (unsigned band = 0, first = 1; band < AUDIO_FFT_BANDS; ++band) {
        unsigned maximum = 0;
        for (unsigned i = first; i < ends[band]; ++i) {
            const unsigned value = abs(s->real[i]) + abs(s->imaginary[i]);
            if (value > maximum) {
                maximum = value;
            }
        }
        energies[band] = maximum;
        if (maximum > strongest) {
            strongest = maximum;
        }
        first = ends[band];
    }
    if (strongest > s->fft_reference) {
        s->fft_reference = strongest;
    } else if (s->fft_reference > FFT_REFERENCE_MIN) {
        s->fft_reference -= (s->fft_reference - FFT_REFERENCE_MIN) / 100 + 1;
    }

    unsigned flux = 0;
    s->measurement.spectral_peak = 0;
    for (unsigned i = 0; i < AUDIO_FFT_BANDS; ++i) {
        const unsigned previous = s->bands[i];
        unsigned target = energies[i] > 2 ? (energies[i] - 2) * 255 / s->fft_reference : 0;
        if (target > 255) {
            target = 255;
        }
        s->bands[i] = target > previous ? (previous + target * 3) / 4 : (previous * 7 + target) / 8;
        if (s->bands[i] > previous) {
            flux += s->bands[i] - previous;
        }
        if (s->bands[i] > s->measurement.spectral_peak) {
            s->measurement.spectral_peak = s->bands[i];
        }
    }
    return flux;
}

static void finish_block(audio_spectrum_t *s, float sensitivity, uint32_t now, bool calibrating)
{
    const unsigned raw = s->raw_sum / AUDIO_FFT_SIZE;
    const unsigned edge = s->edge_sum / AUDIO_FFT_SIZE;
    s->sample_count = 0;
    s->raw_sum = 0;
    s->edge_sum = 0;
    compute_fft(s);
    const unsigned flux = update_bands(s);

    if (raw > s->level_reference) {
        s->level_reference = raw;
    } else if (s->level_reference > REFERENCE_MIN) {
        s->level_reference -= (s->level_reference - REFERENCE_MIN) / 128 + 1;
    }
    const unsigned target = raw > 18 ? (raw - 18) * 255 / (s->level_reference * 2) : 0;
    s->level = target > s->level ? (s->level + target * 3) / 4 : (s->level * 7 + target) / 8;

    // Translate the original thresholds to this microphone and retain the trim buttons.
    const float trim = 0.90f / sensitivity;
    if (calibrating) {
        const float rate = edge < s->quiet_edge ? 0.06f : 0.008f;
        s->quiet_edge += rate * (edge - s->quiet_edge);
    }
    const unsigned edge_gate = (unsigned)ceilf(fmaxf(18.0f * trim, s->quiet_edge * (1.0f + 0.62f * trim)));
    const bool above_gate = raw > 6.0f * trim && edge > edge_gate && s->measurement.spectral_peak > 12;
    s->gate_history = calibrating ? 0 : ((s->gate_history << 1) | above_gate) & 0xffffU;
    // Keep the short Implulses gate for Breath and require a longer rise for Aurora.
    const bool stable_signal = __builtin_popcount(s->gate_history & 0x1fU) >= 3;
    s->measurement.sustained = __builtin_popcount(s->gate_history) >= 8;
    if (above_gate && stable_signal) {
        s->last_signal_ms = now;
        s->detected = true;
    }
    s->measurement.raw = raw;
    s->measurement.edge = edge;
    s->measurement.edge_gate = edge_gate;

    if (s->raw_average == 0) {
        s->raw_average = raw;
    }
    const unsigned loud_gate = s->raw_average + s->raw_average / 2 + 30;
    unsigned loud = edge > edge_gate && raw > loud_gate ?
                    (raw - loud_gate) * 255 / (s->raw_average * 2 + 64) : 0;
    if (loud > 255) {
        loud = 255;
    }
    s->loud = loud > s->loud ? loud : s->loud * 15 / 16;
    const bool rising = raw > s->raw_average + s->raw_average / 2 + 20 &&
                        raw > s->previous_raw + s->previous_raw / 5 + 4;
    const bool spectral_accent = flux > s->flux_average + 55 && flux > 80;
    if (!calibrating && (rising || spectral_accent) && edge > edge_gate && raw > 10.0f * trim) {
        s->candidate_power = s->level > 55 ? s->level : 55;
        s->candidate_accent_ms = now;
    }
    if (stable_signal && above_gate && s->candidate_power != 0 && now - s->candidate_accent_ms <= 80 &&
        now - s->last_accent_ms > ACCENT_INTERVAL_MS) {
        s->measurement.accent = 16 + s->candidate_power * 48 / 255;
        s->last_accent_ms = now;
        s->candidate_power = 0;
    }
    s->flux_average = (s->flux_average * 15 + flux) / 16;
    s->raw_average = (s->raw_average * 31 + raw) / 32;
    s->previous_raw = raw;
}

static void consume_sample(audio_spectrum_t *s, int32_t sample)
{
    const int32_t target = sample * 256;
    if (!s->dc_initialized) {
        s->dc_q8 = target;
        s->previous = sample;
        s->dc_initialized = true;
    }
    s->dc_q8 += (target - s->dc_q8) / 256;
    s->raw_sum += abs(sample - s->dc_q8 / 256);
    s->edge_sum += abs(sample - s->previous);
    s->previous = sample;
    s->real[s->sample_count++] = sample;
}

audio_spectrum_measurement_t audio_spectrum_update(audio_spectrum_t *s,
    const int32_t *right, size_t frames, float sensitivity, int64_t now, bool calibrating,
    uint8_t bands[AUDIO_BANDS])
{
    const uint32_t time_ms = (uint32_t)(now / 1000);
    s->measurement.accent = 0;
    for (size_t i = 0; i < frames; ++i) {
        const int32_t input = right[2 * i] >> 16;
        if (!s->decimator_pending) {
            s->decimator_sample = input;
            s->decimator_pending = true;
            continue;
        }
        s->decimator_pending = false;
        consume_sample(s, (s->decimator_sample + input) / 2);
        if (s->sample_count == AUDIO_FFT_SIZE) {
            finish_block(s, sensitivity, time_ms, calibrating);
        }
    }

    const bool active = !calibrating && s->detected && time_ms - s->last_signal_ms < GATE_HOLD_MS;
    const uint32_t elapsed = time_ms - s->last_update_ms;
    s->last_update_ms = time_ms;
    const int32_t dt = elapsed > 100 ? 100 : (int32_t)elapsed;
    const int32_t difference = (active ? 65535 : 0) - (int32_t)s->mix;
    int32_t change = difference * dt / (active ? 180 : 1800);
    if (dt > 0 && change == 0 && difference != 0) {
        change = difference > 0 ? 1 : -1;
    }
    s->mix = (unsigned)((int32_t)s->mix + change);
    const unsigned response = (s->mix >> 8) + (active ? s->loud / 3 : 0);
    s->measurement.response = response > 255 ? 255 : response;

    bands[0] = (s->bands[0] + s->bands[1]) / 2;
    bands[1] = (s->bands[2] + s->bands[3] + s->bands[4]) / 3;
    bands[2] = (s->bands[5] + s->bands[6] + s->bands[7]) / 3;
    return s->measurement;
}
