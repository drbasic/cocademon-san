#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "audio_pulse.h"
#include "audio_spectrum.h"
#include "ble.h"
#include "effect_config.h"
#include "fire_effect.h"
#include "graph_effect.h"
#include "orbit_effect.h"
#include "ota.h"
#include "ring_angles.h"
#include "ring_heights.h"
#include "spatial_effect.h"
#include "ws2815.h"

enum {
    STRIP_COUNT = 3,
    STRIP_PIXELS = 200,
    TOTAL_PIXELS = STRIP_COUNT * STRIP_PIXELS,
    EFFECT_CURRENT_BUDGET_UA = 2500000, // 30 W at 12 V
    PIXEL_IDLE_CURRENT_UA = 2100,
    PIXEL_ACTIVE_CURRENT_UA = 15000,
    EFFECT_PWM_BUDGET = (EFFECT_CURRENT_BUDGET_UA - (TOTAL_PIXELS + 1) * PIXEL_IDLE_CURRENT_UA)
                        * 255 / PIXEL_ACTIVE_CURRENT_UA,
    WAVE_STEP_US = 50000,
    WHITE_PULSE_US = 200000,
    WHITE_TEST_PAUSE_US = 1000000,
    WHITE_TEST_STEPS = 10,
    WHITE_TEST_MAX_LEVEL = 38,
    INSPECT_REPEAT_DELAY_US = 300000,
    INSPECT_REPEAT_STEP_US = 70000,
    BUTTON_DEBOUNCE_US = 25000,
    BUTTON_POLL_MS = 5,
    SAMPLE_RATE_HZ = 32000,
    AUDIO_BLOCK_FRAMES = 320,
    CALIBRATION_MARKERS = 8,
    CALIBRATION_RING_US = 1500000,
    CALIBRATION_MARKER_US = 1200000,
    HEIGHT_STEP = 35,
    BAND_HALF_WIDTH = 45,
    AUDIO_HEIGHT_STEP = 75,
    AUDIO_MODE_SETTLE_US = 250000,
    BASE_BRIGHTNESS = 24,
    HORIZONTAL_INNER_PIXELS = 97,
};

_Static_assert(sizeof(RING_HEIGHTS) / sizeof(RING_HEIGHTS[0]) == STRIP_COUNT,
               "Height table must match the number of rings");
_Static_assert(sizeof(RING_HEIGHTS[0]) / sizeof(RING_HEIGHTS[0][0]) == STRIP_PIXELS,
               "Height table must match the number of LEDs per ring");
_Static_assert(sizeof(RING_ANGLES) / sizeof(RING_ANGLES[0]) == STRIP_COUNT &&
               sizeof(RING_ANGLES[0]) / sizeof(RING_ANGLES[0][0]) == STRIP_PIXELS,
               "Orbit angles must match the ring layout");
_Static_assert((int)GRAPH_RINGS == (int)STRIP_COUNT && (int)GRAPH_PIXELS == (int)STRIP_PIXELS,
               "Graph effect must match the ring layout");

typedef enum {
    DISPLAY_IDLE,
    DISPLAY_WHITE_PULSE,
    DISPLAY_WAVE,
    DISPLAY_INSPECT,
    DISPLAY_CALIBRATION,
    DISPLAY_MANUAL,
    DISPLAY_HEIGHT_SWEEP,
    DISPLAY_AUDIO_SWEEP,
    DISPLAY_FIRE,
    DISPLAY_AURORA,
    DISPLAY_ORBITS,
    DISPLAY_TILTED_RING,
    DISPLAY_ECHO,
    DISPLAY_FACES,
    DISPLAY_POLES,
    DISPLAY_BREATH,
    DISPLAY_SPARKS,
    DISPLAY_WEAVE,
    DISPLAY_ECLIPSE,
    DISPLAY_CONSTELLATIONS,
    DISPLAY_COMPASS,
    DISPLAY_IMPRINT,
    DISPLAY_PENDULUM,
} display_mode_t;

typedef struct {
    gpio_num_t pin;
    bool raw_pressed;
    bool pressed;
    int64_t changed_at;
} button_t;

typedef struct {
    int64_t sum;
    int64_t sum_squares;
    int32_t min;
    int32_t max;
} audio_stats_t;

typedef struct {
    uint8_t level;
    uint8_t voice;
    uint8_t sustained_voice;
    uint8_t bands[AUDIO_BANDS];
} audio_features_t;

typedef struct {
    unsigned red;
    unsigned green;
    unsigned blue;
} effect_output_t;

static const char *const TAG = "cocademon";
static const char COMMAND_HELP[] =
    "Effects: a = aurora, r = tilted ring, o = orbits, f = fire, e = echo, g = faces, "
    "d = poles, u = breath, s = sparks, t = weave, z = eclipse, n = constellations, "
    "j = spectrum, i = imprint, y = pendulum. "
    "Controls: c = calibration, w = running pixel, v = manual pixel, h = height sweep, "
    "m = sound sweep, p = pause, b = power test, k = clap background, + and - = mic sensitivity, x = stop, ? = help";
static QueueHandle_t audio_pulses;
static QueueHandle_t audio_levels;
static const float MIC_SENSITIVITY[] = {0.55f, 0.90f, 1.0f, 1.4f, 1.9f, 2.6f, 3.6f};
static atomic_uint mic_sensitivity_index = 1;
static atomic_bool recalibrate_clap = true;
static const display_mode_t EFFECTS[] = {
    DISPLAY_AURORA, DISPLAY_TILTED_RING, DISPLAY_ORBITS, DISPLAY_FIRE,
    DISPLAY_ECHO, DISPLAY_FACES, DISPLAY_POLES, DISPLAY_BREATH, DISPLAY_SPARKS,
    DISPLAY_WEAVE, DISPLAY_ECLIPSE, DISPLAY_CONSTELLATIONS, DISPLAY_COMPASS, DISPLAY_IMPRINT, DISPLAY_PENDULUM,
};
static const char EFFECT_COMMANDS[] = EFFECT_CONFIG_COMMANDS;
enum { EFFECT_COUNT = sizeof(EFFECTS) / sizeof(EFFECTS[0]),
       MIC_SENSITIVITY_COUNT = sizeof(MIC_SENSITIVITY) / sizeof(MIC_SENSITIVITY[0]) };
_Static_assert(sizeof(EFFECT_COMMANDS) - 1 == EFFECT_COUNT, "Each effect needs one command");
static const gpio_num_t STRIP_PINS[STRIP_COUNT] = {GPIO_NUM_5, GPIO_NUM_6, GPIO_NUM_7};
static const ws2815_pixel_t WAVE_COLORS[STRIP_COUNT] = {
    {.red = BASE_BRIGHTNESS},
    {.green = BASE_BRIGHTNESS},
    {.blue = BASE_BRIGHTNESS},
};
static button_t buttons[] = {
    {.pin = GPIO_NUM_0},
    {.pin = GPIO_NUM_1},
    {.pin = GPIO_NUM_3},
    {.pin = GPIO_NUM_4},
};

static uint16_t microphone_level(float rms)
{
    return (uint16_t)(65535.0f * fminf(1.0f, rms) + 0.5f);
}

static void adjust_mic_sensitivity(bool increase)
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

static void microphone_task(void *argument)
{
    i2s_chan_handle_t rx = argument;
    static int32_t samples[AUDIO_BLOCK_FRAMES * 2];
    unsigned sample_count = 0;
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
            if (atomic_exchange(&recalibrate_clap, false)) {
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
                const double mean = (double)channel->sum / sample_count;
                const double variance = (double)channel->sum_squares / sample_count - mean * mean;
                const double rms = sqrt(fmax(variance, 1.0));
                ESP_LOGI(TAG, "Microphone %c: %.1f dBFS, range [%ld, %ld]",
                         slot == 0 ? 'L' : 'R', 20.0 * log10(rms / 8388608.0),
                         (long)channel->min, (long)channel->max);
                *channel = (audio_stats_t){.min = INT32_MAX, .max = INT32_MIN};
            }
            sample_count = 0;
        }
    }
}

static void start_microphone(void)
{
    audio_pulses = xQueueCreate(1, sizeof(audio_pulse_event_t));
    audio_levels = xQueueCreate(1, sizeof(audio_features_t));
    ESP_ERROR_CHECK(audio_pulses == NULL || audio_levels == NULL ? ESP_ERR_NO_MEM : ESP_OK);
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

static void init_buttons(void)
{
    uint64_t pin_mask = 0;
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
        pin_mask |= 1ULL << buttons[i].pin;
    }
    const gpio_config_t inputs = {
        .pin_bit_mask = pin_mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
}

static bool button_pressed(button_t *button, int64_t now)
{
    const bool raw_pressed = gpio_get_level(button->pin) == 0;
    if (raw_pressed != button->raw_pressed) {
        button->raw_pressed = raw_pressed;
        button->changed_at = now;
    }
    if (raw_pressed != button->pressed && now - button->changed_at >= BUTTON_DEBOUNCE_US) {
        button->pressed = raw_pressed;
        return raw_pressed;
    }
    return false;
}

static void show_wave(unsigned position, const bool enabled[STRIP_COUNT])
{
    static ws2815_pixel_t pixels[STRIP_PIXELS];
    const unsigned active_strip = position / STRIP_PIXELS;
    const unsigned active_pixel = position % STRIP_PIXELS;
    for (unsigned offset = 1; offset <= STRIP_COUNT; ++offset) {
        const unsigned strip = (active_strip + offset) % STRIP_COUNT;
        pixels[active_pixel] = strip == active_strip && enabled[strip]
                                  ? WAVE_COLORS[strip] : (ws2815_pixel_t){0};
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[strip], pixels, STRIP_PIXELS));
    }
    pixels[active_pixel] = (ws2815_pixel_t){0};
}

static unsigned advance_position(unsigned position, const bool enabled[STRIP_COUNT])
{
    unsigned next = (position + 1) % TOTAL_PIXELS;
    for (unsigned checked = 0; checked < STRIP_COUNT; ++checked) {
        const unsigned strip = next / STRIP_PIXELS;
        if (enabled[strip]) {
            break;
        }
        next = ((strip + 1) % STRIP_COUNT) * STRIP_PIXELS;
    }
    return next;
}

static void show_height_band(int height, uint8_t brightness, const bool enabled[STRIP_COUNT])
{
    static ws2815_pixel_t pixels[STRIP_PIXELS];
    for (size_t ring = 0; ring < STRIP_COUNT; ++ring) {
        const ws2815_pixel_t base = WAVE_COLORS[ring];
        const ws2815_pixel_t color = {
            base.red * brightness / BASE_BRIGHTNESS,
            base.green * brightness / BASE_BRIGHTNESS,
            base.blue * brightness / BASE_BRIGHTNESS,
        };
        for (size_t pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const int offset = RING_HEIGHTS[ring][pixel] - height;
            const bool in_band = offset >= -BAND_HALF_WIDTH && offset <= BAND_HALF_WIDTH;
            pixels[pixel] = enabled[ring] && in_band ? color : (ws2815_pixel_t){0};
        }
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[ring], pixels, STRIP_PIXELS));
    }
}

static uint8_t fire_across(unsigned ring, unsigned pixel)
{
    if (ring == STRIP_COUNT - 1) {
        const bool inner = pixel < HORIZONTAL_INNER_PIXELS;
        const unsigned offset = inner ? pixel : pixel - HORIZONTAL_INNER_PIXELS;
        const unsigned count = inner ? HORIZONTAL_INNER_PIXELS : STRIP_PIXELS - HORIZONTAL_INNER_PIXELS;
        return (uint8_t)(256 * offset / count);
    }
    const unsigned before = pixel == 0 ? pixel : pixel - 1;
    const unsigned after = pixel == STRIP_PIXELS - 1 ? pixel : pixel + 1;
    const bool rising = RING_HEIGHTS[ring][after] >= RING_HEIGHTS[ring][before];
    return (uint8_t)(256 * (2 * ring + rising) / FIRE_COLUMNS);
}

static ws2815_pixel_t fire_color(uint8_t heat)
{
    const uint8_t red = heat < 128 ? heat / 2 : 64 + (heat - 128) / 16;
    const uint8_t green = heat > 56 ? (heat - 56) / 3 : 0;
    const uint8_t blue = heat > 220 ? (heat - 220) / 4 : 0;
    // The installed rings exchange red and green with the driver's current channel order.
    return (ws2815_pixel_t){.red = green, .green = red, .blue = blue};
}

static unsigned effect_ring_load(const ws2815_pixel_t pixels[STRIP_PIXELS], unsigned ring)
{
    unsigned load = 0;
    for (unsigned i = 0; i < STRIP_PIXELS; ++i) {
        load += pixels[i].red + pixels[i].green + pixels[i].blue;
    }
    // This address drives two physical LEDs on the assembled horizontal ring.
    if (ring == 2) {
        const ws2815_pixel_t paired = pixels[97];
        load += paired.red + paired.green + paired.blue;
    }
    return load;
}

static unsigned blend_percent(unsigned idle, unsigned sound, uint8_t level)
{
    return (idle * (255 - level) + sound * level + 127) / 255;
}

static effect_output_t effect_output(const effect_config_t *config, uint8_t level)
{
    const unsigned brightness = blend_percent(config->idle_brightness, config->sound_brightness, level);
    // The installed rings exchange red and green with the driver's current channel order.
    return (effect_output_t){brightness * config->green, brightness * config->red, brightness * config->blue};
}

static uint8_t scale_channel(uint8_t channel, unsigned gain)
{
    const unsigned value = (channel * gain + 5000) / 10000;
    return value > UINT8_MAX ? UINT8_MAX : value;
}

static uint8_t effect_accent_strength(uint8_t strength, const effect_config_t *config)
{
    const unsigned scaled = (strength * config->accent + 50) / 100;
    return scaled > 64 ? 64 : scaled;
}

static uint8_t effect_sound_level(display_mode_t mode, const audio_features_t *audio)
{
    if (mode == DISPLAY_AURORA) {
        return audio->sustained_voice;
    }
    return mode == DISPLAY_BREATH ? audio->voice : audio->level;
}

static void show_effect_frame(ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS], bool smooth_rays,
                              const effect_output_t *output)
{
    static unsigned previous_load[STRIP_COUNT];
    graph_join_frame(pixels, smooth_rays);
    if (output->red != 10000 || output->green != 10000 || output->blue != 10000) {
        for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
            for (unsigned i = 0; i < STRIP_PIXELS; ++i) {
                ws2815_pixel_t *pixel = &pixels[ring][i];
                pixel->red = scale_channel(pixel->red, output->red);
                pixel->green = scale_channel(pixel->green, output->green);
                pixel->blue = scale_channel(pixel->blue, output->blue);
            }
        }
    }
    unsigned load[STRIP_COUNT];
    unsigned total = 0;
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        load[ring] = effect_ring_load(pixels[ring], ring);
        total += load[ring];
    }
    // Sum the channel PWM duties as an upper estimate of active time.
    if (total > EFFECT_PWM_BUDGET) {
        for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
            for (unsigned i = 0; i < STRIP_PIXELS; ++i) {
                ws2815_pixel_t *pixel = &pixels[ring][i];
                pixel->red = pixel->red * EFFECT_PWM_BUDGET / total;
                pixel->green = pixel->green * EFFECT_PWM_BUDGET / total;
                pixel->blue = pixel->blue * EFFECT_PWM_BUDGET / total;
            }
            load[ring] = effect_ring_load(pixels[ring], ring);
        }
    }
    // Lower the load on the dimming rings before updating the brightening rings.
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
            if ((load[ring] > previous_load[ring]) == (pass == 1)) {
                ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[ring], pixels[ring], STRIP_PIXELS));
            }
        }
    }
    memcpy(previous_load, load, sizeof(load));
}

static void show_fire(const fire_effect_t *fire, const bool enabled[STRIP_COUNT], const effect_output_t *output)
{
    static ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS];
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const uint8_t height = (uint8_t)(255 * (RING_HEIGHTS[ring][pixel] + OUTER_RADIUS) / (2 * OUTER_RADIUS));
            const uint8_t heat = enabled[ring] ? fire_sample(fire, fire_across(ring, pixel), height) : 0;
            pixels[ring][pixel] = fire_color(heat);
        }
    }
    show_effect_frame(pixels, true, output);
}

static bool is_effect(display_mode_t mode)
{
    return mode >= DISPLAY_FIRE && mode <= DISPLAY_PENDULUM;
}

static bool is_graph_effect(display_mode_t mode)
{
    return mode >= DISPLAY_ECHO && mode <= DISPLAY_PENDULUM;
}

static void show_graph_effect(display_mode_t mode, const effect_output_t *output)
{
    static ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS];
    graph_effect_render(pixels);
    const bool smooth_rays = mode == DISPLAY_POLES || mode == DISPLAY_BREATH ||
                             mode == DISPLAY_ECLIPSE || mode == DISPLAY_COMPASS || mode == DISPLAY_IMPRINT;
    show_effect_frame(pixels, smooth_rays, output);
}

static void show_spatial_effect(display_mode_t mode, const aurora_effect_t *aurora,
                                const tilted_ring_effect_t *tilted, const bool enabled[STRIP_COUNT],
                                const effect_output_t *output)
{
    static ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS];
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        if (!enabled[ring]) {
            memset(pixels[ring], 0, sizeof(pixels[ring]));
        } else if (mode == DISPLAY_AURORA) {
            aurora_render(aurora, ring, pixels[ring], STRIP_PIXELS);
        } else {
            tilted_ring_render(tilted, ring, pixels[ring], STRIP_PIXELS);
        }
    }
    show_effect_frame(pixels, true, output);
}

static display_mode_t start_effect(unsigned index, aurora_effect_t *aurora, tilted_ring_effect_t *tilted,
                                   orbit_effect_t *orbits, fire_effect_t *fire, bool enabled[STRIP_COUNT])
{
    const display_mode_t mode = EFFECTS[index];
    if (mode == DISPLAY_AURORA) {
        aurora_reset(aurora);
    } else if (mode == DISPLAY_TILTED_RING) {
        tilted_ring_reset(tilted);
    } else if (mode == DISPLAY_ORBITS) {
        orbit_reset(orbits);
    } else if (is_graph_effect(mode)) {
        static const graph_effect_kind_t graph_kinds[] = {
            [DISPLAY_ECHO - DISPLAY_ECHO] = GRAPH_ECHO,
            [DISPLAY_FACES - DISPLAY_ECHO] = GRAPH_FACES_EFFECT,
            [DISPLAY_POLES - DISPLAY_ECHO] = GRAPH_POLES,
            [DISPLAY_BREATH - DISPLAY_ECHO] = GRAPH_BREATH,
            [DISPLAY_SPARKS - DISPLAY_ECHO] = GRAPH_SPARKS,
            [DISPLAY_WEAVE - DISPLAY_ECHO] = GRAPH_WEAVE,
            [DISPLAY_ECLIPSE - DISPLAY_ECHO] = GRAPH_ECLIPSE,
            [DISPLAY_CONSTELLATIONS - DISPLAY_ECHO] = GRAPH_CONSTELLATIONS,
            [DISPLAY_COMPASS - DISPLAY_ECHO] = GRAPH_COMPASS,
            [DISPLAY_IMPRINT - DISPLAY_ECHO] = GRAPH_IMPRINT,
            [DISPLAY_PENDULUM - DISPLAY_ECHO] = GRAPH_PENDULUM,
        };
        graph_effect_reset(graph_kinds[mode - DISPLAY_ECHO], esp_random());
    } else {
        fire_reset(fire, esp_random());
    }
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        enabled[ring] = true;
    }
    ESP_LOGI(TAG, "Effect %c started", EFFECT_COMMANDS[index]);
    return mode;
}

static ws2815_pixel_t orbit_pixel(unsigned ring, orbit_light_t light)
{
    static const ws2815_pixel_t colors[STRIP_COUNT] = {
        {.red = 8, .green = 69, .blue = 81},
        {.red = 85, .green = 35, .blue = 4},
        {.red = 66, .green = 13, .blue = 83},
    };
    const ws2815_pixel_t color = colors[ring];
    const unsigned white = light.white * 61 / 255;
    // Compensate for the installed rings' red and green channel order.
    return (ws2815_pixel_t){
        .red = (uint8_t)(color.green * light.trail / 255 + white),
        .green = (uint8_t)(color.red * light.trail / 255 + white),
        .blue = (uint8_t)(color.blue * light.trail / 255 + white),
    };
}

static void show_orbits(const orbit_effect_t *orbits, const bool enabled[STRIP_COUNT], const effect_output_t *output)
{
    static ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS];
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const orbit_light_t light = enabled[ring] ? orbit_sample(orbits, ring, RING_ANGLES[ring][pixel])
                                                     : (orbit_light_t){0};
            pixels[ring][pixel] = orbit_pixel(ring, light);
        }
    }
    show_effect_frame(pixels, true, output);
}

static int64_t show_calibration_frame(unsigned frame)
{
    static ws2815_pixel_t pixels[STRIP_PIXELS];
    const unsigned ring = frame / (CALIBRATION_MARKERS + 1);
    const unsigned marker = frame % (CALIBRATION_MARKERS + 1);
    const bool outline = marker == 0;

    memset(pixels, 0, sizeof(pixels));
    for (unsigned strip = 0; strip < STRIP_COUNT; ++strip) {
        if (strip == ring) {
            const ws2815_pixel_t color = WAVE_COLORS[ring];
            if (outline) {
                const ws2815_pixel_t dim = {color.red / 3, color.green / 3, color.blue / 3};
                for (size_t i = 0; i < STRIP_PIXELS; ++i) {
                    pixels[i] = dim;
                }
                ESP_LOGI(TAG, "Calibration ring %u outline", ring + 1);
            } else {
                const unsigned pixel = (marker - 1) * STRIP_PIXELS / CALIBRATION_MARKERS;
                pixels[pixel] = color;
                ESP_LOGI(TAG, "Calibration ring %u LED %u", ring + 1, pixel);
            }
        }
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[strip], pixels, STRIP_PIXELS));
        if (strip == ring) {
            memset(pixels, 0, sizeof(pixels));
        }
    }
    return outline ? CALIBRATION_RING_US : CALIBRATION_MARKER_US;
}

static void show_all_strips(const ws2815_pixel_t pixels[STRIP_PIXELS])
{
    for (size_t strip = 0; strip < STRIP_COUNT; ++strip) {
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[strip], pixels, STRIP_PIXELS));
    }
}

static void clear_strips(void)
{
    static const ws2815_pixel_t black[STRIP_PIXELS];
    show_all_strips(black);
}

static void show_white(uint8_t level)
{
    ws2815_pixel_t white[STRIP_PIXELS];
    memset(white, level, sizeof(white));
    show_all_strips(white);
}

static bool pixel_is_lit(ws2815_pixel_t color)
{
    return color.red || color.green || color.blue;
}

static void report_manual_points(const ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS])
{
    _Static_assert(BLE_POINT_MAP_BYTES * 8 == TOTAL_PIXELS, "Point map must cover all LEDs");
    uint8_t points[BLE_POINT_MAP_BYTES] = {0};
    if (pixels != NULL) {
        for (unsigned address = 0; address < TOTAL_PIXELS; ++address) {
            if (pixel_is_lit(pixels[address / STRIP_PIXELS][address % STRIP_PIXELS])) {
                points[address / 8] |= 1U << (address % 8);
            }
        }
    }
    ble_report_point_map(points);
}

static uint8_t highlight_channel(uint8_t channel)
{
    return channel > UINT8_MAX / 3 ? UINT8_MAX : channel * 3;
}

static void show_manual_ring(unsigned ring, ws2815_pixel_t *pixels, unsigned highlight)
{
    if (highlight / STRIP_PIXELS != ring) {
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[ring], pixels, STRIP_PIXELS));
        return;
    }
    const unsigned pixel = highlight % STRIP_PIXELS;
    const ws2815_pixel_t color = pixels[pixel];
    pixels[pixel] = (ws2815_pixel_t){
        highlight_channel(color.red), highlight_channel(color.green), highlight_channel(color.blue),
    };
    const esp_err_t result = ws2815_show(STRIP_PINS[ring], pixels, STRIP_PIXELS);
    pixels[pixel] = color;
    ESP_ERROR_CHECK(result);
}

void app_main(void)
{
    init_buttons();
    const usb_serial_jtag_driver_config_t usb = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    usb_serial_jtag_vfs_use_driver();
    start_microphone();
    ble_report_sensitivity(atomic_load(&mic_sensitivity_index) + 1, MIC_SENSITIVITY_COUNT);

    bool enabled[STRIP_COUNT] = {true, true, true};
    bool paused = false;
    unsigned position = 0;
    fire_effect_t fire;
    aurora_effect_t aurora;
    tilted_ring_effect_t tilted;
    orbit_effect_t orbits;
    ESP_ERROR_CHECK(ws2815_init(STRIP_PINS, STRIP_COUNT, STRIP_PIXELS));
    ESP_ERROR_CHECK(nvs_flash_init());
    effect_config_load();
    effect_config_t config;
    unsigned last_effect_revision = effect_config_get(0, &config);
    const effect_output_t boot_output = effect_output(&config, 0);
    aurora_reset(&aurora);
    show_spatial_effect(DISPLAY_AURORA, &aurora, &tilted, enabled, &boot_output);
    ESP_LOGI(TAG, "Aurora effect started at boot");
    ESP_ERROR_CHECK(ota_start());
    ESP_ERROR_CHECK(ble_start(STRIP_COUNT, STRIP_PIXELS));
    ESP_LOGI(TAG, "%s", COMMAND_HELP);
    display_mode_t mode = DISPLAY_AURORA;
    unsigned effect_index = 0;
    bool aurora_reacting = false;
    unsigned cal_frame = 0;
    int band_height = OUTER_RADIUS;
    bool audio_active = false;
    uint8_t audio_brightness = 0;
    audio_features_t audio = {0};
    int64_t audio_armed_at = 0;
    int64_t next_step = 0;
    int64_t white_pulse_end = 0;
    unsigned white_test_step = 0;
    bool white_on = false;
    static ws2815_pixel_t manual_pixels[STRIP_COUNT][STRIP_PIXELS];
    unsigned selected = TOTAL_PIXELS;
    bool movable = false;
    unsigned inspect_ring = 0;
    unsigned inspect_pixel = 0;
    int64_t inspect_repeat_at = 0;
    const bool inspect_enabled[STRIP_COUNT] = {true, true, true};

    for (;;) {
        const int64_t now = esp_timer_get_time();
        if (mode == DISPLAY_WHITE_PULSE && now >= white_pulse_end) {
            if (white_on) {
                clear_strips();
                white_on = false;
                if (white_test_step == WHITE_TEST_STEPS) {
                    mode = DISPLAY_IDLE;
                    ESP_LOGI(TAG, "White power test complete");
                } else {
                    white_pulse_end = esp_timer_get_time() + WHITE_TEST_PAUSE_US;
                }
            } else {
                ++white_test_step;
                const uint8_t level = (WHITE_TEST_MAX_LEVEL * white_test_step + WHITE_TEST_STEPS / 2)
                                      / WHITE_TEST_STEPS;
                ESP_LOGI(TAG, "White power test %u/%u, RGB %u", white_test_step, WHITE_TEST_STEPS, level);
                show_white(level);
                white_on = true;
                white_pulse_end = esp_timer_get_time() + WHITE_PULSE_US;
            }
        }
        const bool was_manual = mode == DISPLAY_MANUAL;
        const unsigned previous_highlight = movable ? selected : TOTAL_PIXELS;
        unsigned manual_dirty = 0;
        ble_command_t message = {0};
        const bool from_ble = ble_read_command(&message);
        char command = message.code;
        if (from_ble || usb_serial_jtag_read_bytes(&command, 1, 0) == 1) {
            ESP_LOGI(TAG, "%s command: %c", from_ble ? "BLE" : "USB", command);
            const bool set_pixel = from_ble && command == 'l';
            const char *effect_command = command == '\0' ? NULL : strchr(EFFECT_COMMANDS, command);
            if (mode == DISPLAY_WHITE_PULSE && command != 'x') {
                // Keep the pulse bounded even if other commands arrive.
            } else if (command == 'b') {
                clear_strips();
                white_test_step = 0;
                white_on = false;
                white_pulse_end = esp_timer_get_time();
                mode = DISPLAY_WHITE_PULSE;
            } else if (set_pixel) {
                if (mode != DISPLAY_MANUAL) {
                    clear_strips();
                    memset(manual_pixels, 0, sizeof(manual_pixels));
                    mode = DISPLAY_MANUAL;
                }
                const unsigned ring = message.ring - 1;
                manual_pixels[ring][message.pixel] = (ws2815_pixel_t){message.red, message.green, message.blue};
                const unsigned address = ring * STRIP_PIXELS + message.pixel;
                if (pixel_is_lit(manual_pixels[ring][message.pixel])) {
                    selected = address;
                    movable = true;
                } else if (selected == address) {
                    selected = TOTAL_PIXELS;
                    movable = false;
                }
                manual_dirty |= 1U << ring;
                ESP_LOGI(TAG, "Ring %u LED %u = #%02X%02X%02X", message.ring, message.pixel,
                         message.red, message.green, message.blue);
            } else if (command == 'k') {
                atomic_store(&recalibrate_clap, true);
                ESP_LOGI(TAG, "Restarting automatic microphone calibration");
            } else if (command == '+' || command == '-') {
                adjust_mic_sensitivity(command == '+');
            } else if (command == 'v') {
                mode = DISPLAY_INSPECT;
                inspect_ring = 0;
                inspect_pixel = 0;
                inspect_repeat_at = 0;
                show_wave(0, inspect_enabled);
            } else if (command == 'c' || command == 'w') {
                mode = command == 'c' ? DISPLAY_CALIBRATION : DISPLAY_WAVE;
                cal_frame = 0;
                position = TOTAL_PIXELS - 1;
                paused = false;
                next_step = now;
            } else if (command == 'h') {
                mode = DISPLAY_HEIGHT_SWEEP;
                band_height = OUTER_RADIUS;
                paused = false;
                next_step = now;
                ESP_LOGI(TAG, "Height sweep started");
            } else if (command == 'm') {
                mode = DISPLAY_AUDIO_SWEEP;
                audio_active = false;
                audio_armed_at = now + AUDIO_MODE_SETTLE_US;
                paused = false;
                xQueueReset(audio_pulses);
                clear_strips();
                ESP_LOGI(TAG, "Sound sweep armed on right I2S channel");
            } else if (effect_command != NULL) {
                if (!is_effect(mode)) {
                    clear_strips();
                }
                effect_index = effect_command - EFFECT_COMMANDS;
                mode = start_effect(effect_index, &aurora, &tilted, &orbits, &fire, enabled);
                aurora_reacting = false;
                paused = false;
                next_step = now;
            } else if (command == 'p' && (is_effect(mode) || mode == DISPLAY_WAVE ||
                                          mode == DISPLAY_HEIGHT_SWEEP || mode == DISPLAY_AUDIO_SWEEP)) {
                paused = !paused;
                next_step = now + WAVE_STEP_US;
            } else if (command == 'x') {
                clear_strips();
                mode = DISPLAY_IDLE;
                ESP_LOGI(TAG, "LED output idle");
            } else if (command == '?') {
                ESP_LOGI(TAG, "%s", COMMAND_HELP);
            }
        }
        xQueuePeek(audio_levels, &audio, 0);
        unsigned effect_revision = effect_config_get(effect_index, &config);
        audio_pulse_event_t audio_event;
        const bool has_pulse = xQueueReceive(audio_pulses, &audio_event, 0) == pdTRUE;
        const uint8_t clap = has_pulse ? effect_accent_strength(audio_event.brightness, &config) : 0;
        const uint8_t voice = has_pulse ? effect_accent_strength(audio_event.voice, &config) : 0;
        if (has_pulse && mode == DISPLAY_AURORA && !paused && (clap || voice) &&
            ((audio_event.clap && audio_event.brightness >= 32) ||
             (audio.sustained_voice > 0 && voice))) {
            const uint8_t clap_strength = audio_event.clap && audio_event.brightness >= 32 ? clap : 0;
            aurora_accent(&aurora, voice > clap_strength ? voice : clap_strength);
            aurora_reacting = audio.sustained_voice > 0;
        } else if (has_pulse && mode == DISPLAY_TILTED_RING && !paused && audio_event.clap && clap) {
            tilted_ring_accent(&tilted, clap);
        } else if (mode == DISPLAY_ORBITS && !paused && clap) {
            orbit_accent(&orbits, clap);
        } else if (has_pulse && is_graph_effect(mode) && !paused &&
                   ((audio_event.clap && clap) || (mode == DISPLAY_BREATH && voice))) {
            graph_effect_accent(mode == DISPLAY_BREATH && voice > clap ? voice : clap);
        } else if (has_pulse && mode == DISPLAY_AUDIO_SWEEP && !paused && now >= audio_armed_at &&
                   audio_event.brightness > 0) {
            if (!audio_active) {
                audio_active = true;
                audio_brightness = audio_event.brightness;
                band_height = -OUTER_RADIUS - AUDIO_HEIGHT_STEP;
                next_step = now;
                ESP_LOGI(TAG, "Sound sweep started at brightness %u", audio_brightness);
            } else if (audio_event.brightness > audio_brightness) {
                audio_brightness = audio_event.brightness;
            }
        }
        bool refresh = false;
        const bool playing_effect = is_effect(mode);
        const bool diagnostic_animation = mode == DISPLAY_WAVE || mode == DISPLAY_HEIGHT_SWEEP ||
                                          mode == DISPLAY_AUDIO_SWEEP;
        bool pressed[STRIP_COUNT + 1];
        for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
            pressed[i] = button_pressed(&buttons[i], now);
        }
        if (mode == DISPLAY_MANUAL) {
            if (pressed[2]) {
                for (unsigned offset = 1; offset <= TOTAL_PIXELS; ++offset) {
                    const unsigned candidate = ((selected == TOTAL_PIXELS ? TOTAL_PIXELS - 1 : selected)
                                                + offset) % TOTAL_PIXELS;
                    if (pixel_is_lit(manual_pixels[candidate / STRIP_PIXELS][candidate % STRIP_PIXELS])) {
                        selected = candidate;
                        movable = true;
                        break;
                    }
                }
            }
            if (pressed[3]) {
                movable = false;
            }
            if (movable && pressed[0] != pressed[1]) {
                const unsigned ring = selected / STRIP_PIXELS;
                const unsigned pixel = selected % STRIP_PIXELS;
                const unsigned next = (pixel + (pressed[0] ? STRIP_PIXELS - 1 : 1)) % STRIP_PIXELS;
                if (!pixel_is_lit(manual_pixels[ring][next])) {
                    manual_pixels[ring][next] = manual_pixels[ring][pixel];
                    manual_pixels[ring][pixel] = (ws2815_pixel_t){0};
                    selected = ring * STRIP_PIXELS + next;
                    manual_dirty |= 1U << ring;
                }
            }
            const unsigned highlight = movable ? selected : TOTAL_PIXELS;
            if (previous_highlight != highlight) {
                manual_dirty |= (1U << (previous_highlight / STRIP_PIXELS)) |
                                (1U << (highlight / STRIP_PIXELS));
            }
            for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
                if (manual_dirty & (1U << ring)) {
                    show_manual_ring(ring, manual_pixels[ring], highlight);
                }
            }
            if (manual_dirty != 0) {
                report_manual_points(manual_pixels);
            }
        } else {
            if (was_manual) {
                report_manual_points(NULL);
            }
            selected = TOTAL_PIXELS;
            movable = false;
        }
        if (mode == DISPLAY_INSPECT) {
            const bool backward = buttons[0].pressed;
            const bool forward = buttons[1].pressed;
            bool step = false;
            if (backward == forward) {
                inspect_repeat_at = 0;
            } else if (pressed[0] || pressed[1] || inspect_repeat_at == 0) {
                step = true;
                inspect_repeat_at = now + INSPECT_REPEAT_DELAY_US;
            } else if (now >= inspect_repeat_at) {
                step = true;
                inspect_repeat_at = now + INSPECT_REPEAT_STEP_US;
            }
            if (pressed[2]) {
                inspect_ring = (inspect_ring + 1) % STRIP_COUNT;
            }
            if (pressed[3]) {
                inspect_pixel = 0;
            } else if (step) {
                inspect_pixel = (inspect_pixel + (backward ? STRIP_PIXELS - 1 : 1)) % STRIP_PIXELS;
            }
            if (step || pressed[2] || pressed[3]) {
                show_wave(inspect_ring * STRIP_PIXELS + inspect_pixel, inspect_enabled);
            }
            ble_report_point(inspect_ring + 1, inspect_pixel, true);
        } else {
            ble_report_point(selected == TOTAL_PIXELS ? 0 : selected / STRIP_PIXELS + 1,
                             selected == TOTAL_PIXELS ? 0 : selected % STRIP_PIXELS, movable);
        }
        if (playing_effect || mode == DISPLAY_IDLE) {
            if (pressed[0] != pressed[1]) {
                effect_index = (effect_index + (pressed[0] ? EFFECT_COUNT - 1 : 1)) % EFFECT_COUNT;
                mode = start_effect(effect_index, &aurora, &tilted, &orbits, &fire, enabled);
                effect_revision = effect_config_get(effect_index, &config);
                aurora_reacting = false;
                paused = false;
                next_step = now;
            }
            if (pressed[2] != pressed[3]) {
                adjust_mic_sensitivity(pressed[3]);
            }
        } else if (diagnostic_animation) {
            for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
                if (pressed[ring]) {
                    enabled[ring] = !enabled[ring];
                    refresh = true;
                }
            }
            if (pressed[3]) {
                paused = !paused;
                next_step = now + WAVE_STEP_US;
            }
        }
        if (mode == DISPLAY_CALIBRATION && now >= next_step) {
            if (cal_frame == STRIP_COUNT * (CALIBRATION_MARKERS + 1)) {
                clear_strips();
                mode = DISPLAY_IDLE;
                ESP_LOGI(TAG, "Calibration complete");
            } else {
                const int64_t frame_length = show_calibration_frame(cal_frame++);
                next_step = esp_timer_get_time() + frame_length;
            }
        }
        const uint8_t sound_level = effect_sound_level(mode, &audio);
        if (effect_revision != last_effect_revision) {
            last_effect_revision = effect_revision;
            if (is_effect(mode)) {
                next_step = now;
                refresh = true;
            }
        }
        if ((diagnostic_animation || is_effect(mode)) &&
            !paused && (mode != DISPLAY_AUDIO_SWEEP || audio_active) && now >= next_step) {
            if (mode == DISPLAY_WAVE) {
                position = advance_position(position, enabled);
            } else if (mode == DISPLAY_FIRE) {
                fire_tick(&fire, sound_level);
            } else if (mode == DISPLAY_AURORA) {
                const bool reacting = sound_level > 0;
                const uint8_t strength = effect_accent_strength(44, &config);
                if (reacting && !aurora_reacting && strength) {
                    aurora_accent(&aurora, strength);
                }
                aurora_reacting = reacting;
                aurora_tick(&aurora, sound_level);
            } else if (mode == DISPLAY_TILTED_RING) {
                tilted_ring_tick(&tilted, sound_level);
            } else if (mode == DISPLAY_ORBITS) {
                orbit_tick(&orbits, sound_level);
            } else if (is_graph_effect(mode)) {
                graph_effect_tick(sound_level, audio.bands);
            } else {
                band_height += mode == DISPLAY_AUDIO_SWEEP ? AUDIO_HEIGHT_STEP : HEIGHT_STEP;
                if (band_height > OUTER_RADIUS) {
                    if (mode == DISPLAY_AUDIO_SWEEP) {
                        clear_strips();
                        audio_active = false;
                        ESP_LOGI(TAG, "Sound sweep complete");
                    } else {
                        band_height = -OUTER_RADIUS;
                    }
                }
            }
            const unsigned speed = is_effect(mode) ?
                                   blend_percent(config.idle_speed, config.sound_speed, sound_level) : 100;
            next_step = now + WAVE_STEP_US * 100 / speed;
            refresh = true;
        }
        const effect_output_t output = effect_output(&config, sound_level);
        if (refresh && mode == DISPLAY_WAVE) {
            show_wave(position, enabled);
        } else if (refresh && mode == DISPLAY_HEIGHT_SWEEP) {
            show_height_band(band_height, BASE_BRIGHTNESS, enabled);
        } else if (refresh && mode == DISPLAY_AUDIO_SWEEP && audio_active) {
            show_height_band(band_height, audio_brightness, enabled);
        } else if (refresh && mode == DISPLAY_FIRE) {
            show_fire(&fire, enabled, &output);
        } else if (refresh && (mode == DISPLAY_AURORA || mode == DISPLAY_TILTED_RING)) {
            show_spatial_effect(mode, &aurora, &tilted, enabled, &output);
        } else if (refresh && mode == DISPLAY_ORBITS) {
            show_orbits(&orbits, enabled, &output);
        } else if (refresh && is_graph_effect(mode)) {
            show_graph_effect(mode, &output);
        }
        if (mode != DISPLAY_AURORA) {
            aurora_reacting = false;
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
}
