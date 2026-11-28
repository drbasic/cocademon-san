#include <math.h>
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
#include "audio_pulse.h"
#include "ble.h"
#include "fire_effect.h"
#include "orbit_effect.h"
#include "ota.h"
#include "ring_angles.h"
#include "ring_heights.h"
#include "ws2815.h"

enum {
    STRIP_COUNT = 3,
    STRIP_PIXELS = 200,
    TOTAL_PIXELS = STRIP_COUNT * STRIP_PIXELS,
    WAVE_STEP_US = 50000,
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

typedef enum {
    DISPLAY_IDLE,
    DISPLAY_WAVE,
    DISPLAY_INSPECT,
    DISPLAY_CALIBRATION,
    DISPLAY_MANUAL,
    DISPLAY_HEIGHT_SWEEP,
    DISPLAY_AUDIO_SWEEP,
    DISPLAY_FIRE,
    DISPLAY_ORBITS,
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

static const char *const TAG = "cocademon";
static const char COMMAND_HELP[] = "Commands: f = fire, o = orbits, c = calibration, w = running pixel, v = manual pixel, h = height sweep, m = sound, p = pause, x = stop, ? = help";
static QueueHandle_t audio_pulses;
static QueueHandle_t audio_levels;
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

static void microphone_task(void *argument)
{
    i2s_chan_handle_t rx = argument;
    static int32_t samples[AUDIO_BLOCK_FRAMES * 2];
    unsigned sample_count = 0;
    audio_stats_t stats[2];
    audio_pulse_detector_t pulse = {0};
    float envelope = 0.0f;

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
            const uint8_t brightness = audio_pulse_update(&pulse, rms, now);
            if (brightness > 0) {
                xQueueOverwrite(audio_pulses, &brightness);
            }
            if (now >= pulse.warm_until) {
                const float floor = fmaxf(0.0015f, pulse.noise_floor);
                const float target = fminf(1.0f, fmaxf(0.0f, (rms / floor - 1.35f) / 3.5f));
                const float rate = target > envelope ? 0.42f : 0.035f;
                envelope += rate * (target - envelope);
                const uint8_t level = (uint8_t)(255.0f * envelope);
                xQueueOverwrite(audio_levels, &level);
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
    audio_pulses = xQueueCreate(1, sizeof(uint8_t));
    audio_levels = xQueueCreate(1, sizeof(uint8_t));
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

static void show_fire(const fire_effect_t *fire, const bool enabled[STRIP_COUNT])
{
    static ws2815_pixel_t pixels[STRIP_PIXELS];
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const uint8_t height = (uint8_t)(255 * (RING_HEIGHTS[ring][pixel] + OUTER_RADIUS) / (2 * OUTER_RADIUS));
            const uint8_t heat = enabled[ring] ? fire_sample(fire, fire_across(ring, pixel), height) : 0;
            pixels[pixel] = fire_color(heat);
        }
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[ring], pixels, STRIP_PIXELS));
    }
}

static ws2815_pixel_t orbit_pixel(unsigned ring, orbit_light_t light, unsigned other_ring, orbit_light_t other)
{
    static const ws2815_pixel_t colors[STRIP_COUNT] = {
        {.red = 8, .green = 69, .blue = 81},
        {.red = 85, .green = 35, .blue = 4},
        {.red = 66, .green = 13, .blue = 83},
    };
    const ws2815_pixel_t first = colors[ring];
    const ws2815_pixel_t second = colors[other_ring];
    const unsigned total = light.trail + other.trail;
    const unsigned scale = total > 255 ? total : 255;
    const unsigned white = (light.white > other.white ? light.white : other.white) * 61 / 255;
    // Compensate for the installed rings' red and green channel order.
    return (ws2815_pixel_t){
        .red = (uint8_t)((first.green * light.trail + second.green * other.trail) / scale + white),
        .green = (uint8_t)((first.red * light.trail + second.red * other.trail) / scale + white),
        .blue = (uint8_t)((first.blue * light.trail + second.blue * other.trail) / scale + white),
    };
}

static void show_orbits(const orbit_effect_t *orbits, const bool enabled[STRIP_COUNT])
{
    static ws2815_pixel_t pixels[STRIP_COUNT][STRIP_PIXELS];
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const orbit_light_t light = enabled[ring] ? orbit_sample(orbits, ring, RING_ANGLES[ring][pixel])
                                                     : (orbit_light_t){0};
            pixels[ring][pixel] = orbit_pixel(ring, light, ring, (orbit_light_t){0});
        }
    }
    for (unsigned i = 0; i < ORBIT_CROSSINGS; ++i) {
        const orbit_junction_t c = ORBIT_JUNCTIONS[i];
        const orbit_light_t first = enabled[c.shared_ring] ? orbit_sample(orbits, c.shared_ring, c.shared_angle)
                                                          : (orbit_light_t){0};
        const orbit_light_t second = enabled[c.other_ring] ? orbit_sample(orbits, c.other_ring, c.other_angle)
                                                          : (orbit_light_t){0};
        pixels[c.shared_ring][c.shared_pixel] = orbit_pixel(c.shared_ring, first, c.other_ring, second);
        if (c.other_pixel != ORBIT_NO_PIXEL) {
            pixels[c.other_ring][c.other_pixel] = (ws2815_pixel_t){0};
        }
    }
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[ring], pixels[ring], STRIP_PIXELS));
    }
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

static void clear_strips(void)
{
    static const ws2815_pixel_t black[STRIP_PIXELS];
    for (size_t strip = 0; strip < STRIP_COUNT; ++strip) {
        ESP_ERROR_CHECK(ws2815_show(STRIP_PINS[strip], black, STRIP_PIXELS));
    }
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

    bool enabled[STRIP_COUNT] = {true, true, true};
    bool paused = false;
    unsigned position = 0;
    fire_effect_t fire;
    orbit_effect_t orbits;
    fire_reset(&fire, esp_random());
    ESP_ERROR_CHECK(ws2815_init(STRIP_PINS, STRIP_COUNT, STRIP_PIXELS));
    show_fire(&fire, enabled);
    ESP_LOGI(TAG, "Fire effect started at boot");
    ESP_ERROR_CHECK(ota_start());
    ESP_ERROR_CHECK(ble_start(STRIP_COUNT, STRIP_PIXELS));
    ESP_LOGI(TAG, "%s", COMMAND_HELP);
    display_mode_t mode = DISPLAY_FIRE;
    unsigned cal_frame = 0;
    int band_height = OUTER_RADIUS;
    bool audio_active = false;
    uint8_t audio_brightness = 0;
    uint8_t audio_level = 0;
    int64_t audio_armed_at = 0;
    int64_t next_step = 0;
    static ws2815_pixel_t manual_pixels[STRIP_COUNT][STRIP_PIXELS];
    unsigned selected = TOTAL_PIXELS;
    bool movable = false;
    unsigned inspect_ring = 0;
    unsigned inspect_pixel = 0;
    int64_t inspect_repeat_at = 0;
    const bool inspect_enabled[STRIP_COUNT] = {true, true, true};

    for (;;) {
        const int64_t now = esp_timer_get_time();
        const bool was_manual = mode == DISPLAY_MANUAL;
        const unsigned previous_highlight = movable ? selected : TOTAL_PIXELS;
        unsigned manual_dirty = 0;
        ble_command_t message = {0};
        const bool from_ble = ble_read_command(&message);
        char command = message.code;
        if (from_ble || usb_serial_jtag_read_bytes(&command, 1, 0) == 1) {
            ESP_LOGI(TAG, "%s command: %c", from_ble ? "BLE" : "USB", command);
            const bool set_pixel = from_ble && command == 'l';
            if (set_pixel) {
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
            } else if (command == 'f') {
                mode = DISPLAY_FIRE;
                paused = false;
                fire_reset(&fire, esp_random());
                next_step = now;
                ESP_LOGI(TAG, "Fire effect started");
            } else if (command == 'o') {
                mode = DISPLAY_ORBITS;
                paused = false;
                orbit_reset(&orbits);
                next_step = now;
                ESP_LOGI(TAG, "Orbits effect started");
            } else if (command == 'p' && (mode == DISPLAY_WAVE || mode == DISPLAY_HEIGHT_SWEEP ||
                                          mode == DISPLAY_AUDIO_SWEEP || mode == DISPLAY_FIRE ||
                                          mode == DISPLAY_ORBITS)) {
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
        xQueuePeek(audio_levels, &audio_level, 0);
        uint8_t pulse_brightness;
        const bool has_pulse = xQueueReceive(audio_pulses, &pulse_brightness, 0) == pdTRUE;
        if (has_pulse && mode == DISPLAY_ORBITS && !paused) {
            orbit_accent(&orbits, pulse_brightness);
        } else if (has_pulse && mode == DISPLAY_AUDIO_SWEEP && !paused && now >= audio_armed_at) {
            if (!audio_active) {
                audio_active = true;
                audio_brightness = pulse_brightness;
                band_height = -OUTER_RADIUS - AUDIO_HEIGHT_STEP;
                next_step = now;
                ESP_LOGI(TAG, "Sound sweep started at brightness %u", audio_brightness);
            } else if (pulse_brightness > audio_brightness) {
                audio_brightness = pulse_brightness;
            }
        }
        bool refresh = false;
        const bool animated = mode == DISPLAY_WAVE || mode == DISPLAY_HEIGHT_SWEEP ||
                              mode == DISPLAY_AUDIO_SWEEP || mode == DISPLAY_FIRE || mode == DISPLAY_ORBITS;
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
        for (size_t i = 0; i < STRIP_COUNT; ++i) {
            if (pressed[i] && animated) {
                enabled[i] = !enabled[i];
                refresh = true;
            }
        }
        if (pressed[STRIP_COUNT] && animated) {
            paused = !paused;
            next_step = now + WAVE_STEP_US;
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
        if (animated && !paused && (mode != DISPLAY_AUDIO_SWEEP || audio_active) && now >= next_step) {
            if (mode == DISPLAY_WAVE) {
                position = advance_position(position, enabled);
            } else if (mode == DISPLAY_FIRE) {
                fire_tick(&fire, audio_level);
            } else if (mode == DISPLAY_ORBITS) {
                orbit_tick(&orbits, audio_level);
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
            next_step = now + WAVE_STEP_US;
            refresh = true;
        }
        if (refresh && mode == DISPLAY_WAVE) {
            show_wave(position, enabled);
        } else if (refresh && mode == DISPLAY_HEIGHT_SWEEP) {
            show_height_band(band_height, BASE_BRIGHTNESS, enabled);
        } else if (refresh && mode == DISPLAY_AUDIO_SWEEP && audio_active) {
            show_height_band(band_height, audio_brightness, enabled);
        } else if (refresh && mode == DISPLAY_FIRE) {
            show_fire(&fire, enabled);
        } else if (refresh && mode == DISPLAY_ORBITS) {
            show_orbits(&orbits, enabled);
        }
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
    }
}
