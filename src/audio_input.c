#include "audio_input.h"

#include <math.h>
#include <stdatomic.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "ble.h"

enum { SAMPLE_RATE_HZ = 32000, AUDIO_BLOCK_FRAMES = 320 };

typedef struct {
    int64_t sum;
    int64_t sum_squares;
    int32_t min;
    int32_t max;
} audio_stats_t;

static const char *const TAG = "microphone";
static QueueHandle_t audio_pulses;
static QueueHandle_t audio_levels;
static const float MIC_SENSITIVITY[] = {0.55f, 0.90f, 1.0f, 1.4f, 1.9f, 2.6f, 3.6f};
static atomic_uint mic_sensitivity_index = 1;
static atomic_bool calibration_requested = true;
static atomic_bool measurement_requested;
enum { MIC_SENSITIVITY_COUNT = sizeof(MIC_SENSITIVITY) / sizeof(MIC_SENSITIVITY[0]) };

static uint16_t microphone_level(float rms)
{
    return (uint16_t)(65535.0f * fminf(1.0f, rms) + 0.5f);
}

void audio_input_adjust_sensitivity(bool increase)
{
    const unsigned current = atomic_load(&mic_sensitivity_index);
    unsigned next = current;
    if (increase && current + 1 < MIC_SENSITIVITY_COUNT) {
        ++next;
    } else if (!increase && current > 0) {
        --next;
    }
    atomic_store(&mic_sensitivity_index, next);
    ble_report_sensitivity(next + 1, MIC_SENSITIVITY_COUNT);
    ESP_LOGI(TAG, "Microphone sensitivity %u/%u", next + 1, MIC_SENSITIVITY_COUNT);
}

void audio_input_request_measurement(void)
{
    atomic_store(&measurement_requested, true);
}

static void microphone_task(void *argument)
{
    i2s_chan_handle_t rx = argument;
    static int32_t samples[AUDIO_BLOCK_FRAMES * 2];
    unsigned sample_count = 0;
    bool measuring = false;
    audio_stats_t stats[2];
    audio_pulse_detector_t pulse = {0};
    static audio_spectrum_t spectrum;
    float envelope = 0.0f;
    uint8_t clap_count = 0;
    uint8_t voice_count = 0;

    for (size_t i = 0; i < 2; ++i) {
        stats[i] = (audio_stats_t){.min = INT32_MAX, .max = INT32_MIN};
    }

    for (;;) {
        if (atomic_exchange(&measurement_requested, false) && !measuring) {
            measuring = true;
            sample_count = 0;
            for (size_t slot = 0; slot < 2; ++slot) {
                stats[slot] = (audio_stats_t){.min = INT32_MAX, .max = INT32_MIN};
            }
        }
        size_t bytes_read = 0;
        const esp_err_t result = i2s_channel_read(rx, samples, sizeof(samples), &bytes_read, 100);
        if (result != ESP_ERR_TIMEOUT) {
            ESP_ERROR_CHECK(result);
        }

        const size_t words_read = bytes_read / sizeof(samples[0]);
        const int64_t right_sum_before = stats[1].sum;
        const int64_t right_squares_before = stats[1].sum_squares;
        for (size_t i = 0; i + 1 < words_read; i += 2) {
            for (size_t slot = 0; slot < 2; ++slot) {
                const int32_t sample = samples[i + slot] >> 8;
                audio_stats_t *channel = &stats[slot];
                channel->sum += sample;
                channel->sum_squares += (int64_t)sample * sample;
                if (sample < channel->min) {
                    channel->min = sample;
                }
                if (sample > channel->max) {
                    channel->max = sample;
                }
            }
            ++sample_count;
        }
        const size_t frames = words_read / 2;
        if (frames > 0) {
            const float scale = 8388608.0f;
            const float mean = (float)(stats[1].sum - right_sum_before) / frames / scale;
            const float mean_square = (float)(stats[1].sum_squares - right_squares_before) / frames / (scale * scale);
            const float rms = sqrtf(fmaxf(0.0f, mean_square - mean * mean));
            const int64_t now = esp_timer_get_time();
            const float sensitivity = MIC_SENSITIVITY[atomic_load(&mic_sensitivity_index)];
            const float continuous_sensitivity = fminf(sensitivity, 1.9f);
            if (atomic_exchange(&calibration_requested, false)) {
                audio_pulse_reset(&pulse, now);
                audio_spectrum_reset(&spectrum);
                envelope = 0.0f;
                const audio_features_t quiet = {0};
                xQueueOverwrite(audio_levels, &quiet);
                xQueueReset(audio_pulses);
            }
            const bool calibrating = now < pulse.calibration_until;
            audio_pulse_event_t event = audio_pulse_update(&pulse, rms, sensitivity, now);
            audio_features_t features = {0};
            audio_spectrum_measurement_t signal = {0};
            if (now >= pulse.warm_until) {
                signal = audio_spectrum_update(&spectrum, samples + 1, frames, sensitivity, now,
                                               calibrating, features.bands);
            }
            event.voice = signal.accent;
            if (event.voice > 0) {
                ++voice_count;
            }
            features.voice = signal.response;
            features.sustained_voice = signal.sustained ? signal.response : 0;
            ble_report_voice(signal.raw, signal.edge, signal.edge_gate, signal.spectral_peak,
                             features.voice, voice_count);
            if (event.brightness > 0 || event.voice > 0) {
                if (event.clap) {
                    ++clap_count;
                }
                xQueueOverwrite(audio_pulses, &event);
            }
            ble_report_microphone(microphone_level(rms), microphone_level(pulse.noise_floor),
                                  microphone_level(pulse.clap_threshold), calibrating, clap_count);
            if (!calibrating) {
                const float floor = fmaxf(0.0015f, pulse.noise_floor);
                const float excess = (rms / floor - 1.0f) * continuous_sensitivity;
                const float target = fminf(1.0f, fmaxf(0.0f, (excess - 0.35f) / 3.5f));
                const float rate = target > envelope ? 0.42f : 0.035f;
                envelope += rate * (target - envelope);
                features.level = (uint8_t)(255.0f * envelope);
                xQueueOverwrite(audio_levels, &features);
            }
        }
        if (sample_count >= SAMPLE_RATE_HZ) {
            for (size_t slot = 0; slot < 2; ++slot) {
                audio_stats_t *channel = &stats[slot];
                if (measuring) {
                    const double mean = (double)channel->sum / sample_count;
                    const double variance = (double)channel->sum_squares / sample_count - mean * mean;
                    const double rms = sqrt(fmax(variance, 1.0));
                    ESP_LOGI(TAG, "Microphone %c: %.1f dBFS, range [%ld, %ld]",
                             slot == 0 ? 'L' : 'R', 20.0 * log10(rms / 8388608.0),
                             (long)channel->min, (long)channel->max);
                }
                *channel = (audio_stats_t){.min = INT32_MAX, .max = INT32_MIN};
            }
            sample_count = 0;
            measuring = false;
        }
    }
}

void audio_input_start(void)
{
    audio_pulses = xQueueCreate(1, sizeof(audio_pulse_event_t));
    audio_levels = xQueueCreate(1, sizeof(audio_features_t));
    ESP_ERROR_CHECK(audio_pulses == NULL || audio_levels == NULL ? ESP_ERR_NO_MEM : ESP_OK);
    ble_report_sensitivity(atomic_load(&mic_sensitivity_index) + 1, MIC_SENSITIVITY_COUNT);
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_frame_num = AUDIO_BLOCK_FRAMES;
    const i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = GPIO_NUM_10,
            .ws = GPIO_NUM_21,
            .dout = I2S_GPIO_UNUSED,
            .din = GPIO_NUM_20,
        },
    };
    i2s_chan_handle_t rx;
    ESP_ERROR_CHECK(i2s_new_channel(&channel, NULL, &rx));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &config));
    ESP_ERROR_CHECK(gpio_set_pull_mode(config.gpio_cfg.din, GPIO_PULLDOWN_ONLY));
    ESP_ERROR_CHECK(i2s_channel_enable(rx));
    ESP_ERROR_CHECK(xTaskCreate(microphone_task, "microphone", 4096, rx, 5, NULL) == pdPASS
                        ? ESP_OK : ESP_ERR_NO_MEM);
}

void audio_input_recalibrate(void)
{
    atomic_store(&calibration_requested, true);
    ESP_LOGI(TAG, "Restarting automatic microphone calibration");
}

void audio_input_discard_events(void)
{
    xQueueReset(audio_pulses);
}

bool audio_input_read(audio_features_t *features, audio_pulse_event_t *event)
{
    xQueuePeek(audio_levels, features, 0);
    return xQueueReceive(audio_pulses, event, 0) == pdTRUE;
}
