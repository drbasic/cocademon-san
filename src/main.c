#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "audio_input.h"
#include "ble.h"
#include "effect_config.h"
#include "effect_tuning.h"
#include "fire_effect.h"
#include "graph_effect.h"
#include "led_output.h"
#include "log_history.h"
#include "orbit_effect.h"
#include "ota.h"
#include "ring_heights.h"
#include "spatial_effect.h"

enum {
    STRIP_COUNT = LED_STRIP_COUNT,
    STRIP_PIXELS = LED_STRIP_PIXELS,
    TOTAL_PIXELS = STRIP_COUNT * STRIP_PIXELS,
    WAVE_STEP_US = 50000,
    OTA_PROGRESS_POLL_MS = 60,
    WHITE_PULSE_US = 200000,
    WHITE_TEST_PAUSE_US = 1000000,
    WHITE_TEST_STEPS = 10,
    WHITE_TEST_MAX_LEVEL = 38,
    INSPECT_REPEAT_DELAY_US = 300000,
    INSPECT_REPEAT_STEP_US = 70000,
    BUTTON_DEBOUNCE_US = 25000,
    BLE_RESTART_HOLD_US = 1000000,
    BLE_FLASH_US = 100000,
    BUTTON_POLL_MS = 5,
    CALIBRATION_MARKERS = 8,
    CALIBRATION_RING_US = 1500000,
    CALIBRATION_MARKER_US = 1200000,
    HEIGHT_STEP = 35,
    BAND_HALF_WIDTH = 45,
    AUDIO_HEIGHT_STEP = 75,
    AUDIO_MODE_SETTLE_US = 250000,
    BASE_BRIGHTNESS = 24,
};

_Static_assert(sizeof(RING_HEIGHTS) / sizeof(RING_HEIGHTS[0]) == STRIP_COUNT,
               "Height table must match the number of rings");
_Static_assert(sizeof(RING_HEIGHTS[0]) / sizeof(RING_HEIGHTS[0][0]) == STRIP_PIXELS,
               "Height table must match the number of LEDs per ring");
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
    DISPLAY_SPOTLIGHT,
    DISPLAY_CONSTELLATIONS,
    DISPLAY_COMPASS,
    DISPLAY_IMPRINT,
    DISPLAY_PENDULUM,
    DISPLAY_EQUATOR,
    DISPLAY_SPECTRAL_RINGS,
    DISPLAY_PLANE_SWEEP,
    DISPLAY_LIGHTNING,
    DISPLAY_COUNTER_WAVES,
    DISPLAY_SOUND_PENCIL,
    DISPLAY_EQUATOR_OVERFLOW,
    DISPLAY_FLASH_SHADOW,
    DISPLAY_DOUBLE_SPIRAL,
    DISPLAY_TUNING_FORK,
} display_mode_t;

typedef struct {
    gpio_num_t pin;
    bool raw_pressed;
    bool pressed;
    int64_t changed_at;
} button_t;

static led_frame_t *render_frame;

static const char *const TAG = "cocademon";
static const char COMMAND_HELP[] =
    "Effects: a = aurora, r = tilted ring, o = orbits, f = fire, e = echo, g = faces, "
    "d = poles, u = breath, s = sparks, t = weave, z = spotlight, n = constellations, "
    "j = spectrum, i = imprint, y = pendulum, q = equator, S = spectral rings, H = sphere slice, L = inner lightning, B = counter waves, P = sound pencil, W = equator overflow, D = flash shadow, R = double spiral, V = tuning fork. "
    "Controls: c = calibration, w = running pixel, v = manual pixel, h = height sweep, "
    "m = sound sweep, M = log microphone level, p = pause, b = power test, k = clap background, + and - = mic sensitivity, x = stop, ? = help";
static const display_mode_t EFFECTS[] = {
    DISPLAY_AURORA, DISPLAY_TILTED_RING, DISPLAY_ORBITS, DISPLAY_FIRE,
    DISPLAY_ECHO, DISPLAY_FACES, DISPLAY_POLES, DISPLAY_BREATH, DISPLAY_SPARKS,
    DISPLAY_WEAVE, DISPLAY_SPOTLIGHT, DISPLAY_CONSTELLATIONS, DISPLAY_COMPASS, DISPLAY_IMPRINT, DISPLAY_PENDULUM,
    DISPLAY_EQUATOR, DISPLAY_SPECTRAL_RINGS, DISPLAY_PLANE_SWEEP, DISPLAY_LIGHTNING, DISPLAY_COUNTER_WAVES, DISPLAY_SOUND_PENCIL, DISPLAY_EQUATOR_OVERFLOW, DISPLAY_FLASH_SHADOW, DISPLAY_DOUBLE_SPIRAL, DISPLAY_TUNING_FORK,
};
static const char EFFECT_COMMANDS[] = EFFECT_CONFIG_COMMANDS;
enum { EFFECT_COUNT = sizeof(EFFECTS) / sizeof(EFFECTS[0]) };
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

static void show_strip(unsigned ring, const ws2815_pixel_t pixels[STRIP_PIXELS])
{
    ESP_ERROR_CHECK(led_output_show_strip(ring, pixels));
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
        show_strip(strip, pixels);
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
        show_strip(ring, pixels);
    }
}

static uint8_t fire_across(unsigned ring, unsigned pixel)
{
    if (ring == STRIP_COUNT - 1) {
        return graph_horizontal_sweep_angle(pixel) >> 8;
    }
    // Use the physical half of the ring. The inner LEDs are wired in reverse.
    const uint16_t angle = graph_ring_angle(ring, pixel) + (ring == 0 ? 16384 : 0);
    const bool positive_side = angle < 32768;
    return (uint8_t)(256 * (2 * ring + positive_side) / FIRE_COLUMNS);
}

static ws2815_pixel_t fire_color(uint8_t heat)
{
    const uint8_t red = heat < 128 ? heat / 2 : 64 + (heat - 128) / 16;
    const uint8_t green = heat > 56 ? (heat - 56) / 3 : 0;
    const uint8_t blue = heat > 220 ? (heat - 220) / 4 : 0;
    // The installed rings exchange red and green with the driver's current channel order.
    return (ws2815_pixel_t){
        .red = fminf(255.0f, green * TUNING(FIRE_GREEN_GLOW)),
        .green = fminf(255.0f, red * TUNING(FIRE_RED_GLOW)),
        .blue = fminf(255.0f, blue * TUNING(FIRE_BLUE_GLOW)),
    };
}

static unsigned blend_percent(unsigned idle, unsigned sound, uint8_t level)
{
    return (idle * (255 - level) + sound * level + 127) / 255;
}

static led_gains_t effect_output(const effect_config_t *config, uint8_t level)
{
    const unsigned brightness = blend_percent(config->idle_brightness, config->sound_brightness, level);
    // The installed rings exchange red and green with the driver's current channel order.
    return (led_gains_t){brightness * config->green, brightness * config->red, brightness * config->blue};
}

static uint8_t effect_accent_strength(uint8_t strength, const effect_config_t *config)
{
    const unsigned scaled = (strength * config->accent + 50) / 100;
    return scaled > 64 ? 64 : scaled;
}

static uint8_t effect_sound_level(display_mode_t mode, const audio_features_t *audio)
{
    if (mode == DISPLAY_SOUND_PENCIL || mode == DISPLAY_EQUATOR_OVERFLOW) {
        return audio->sustained_voice > audio->level ? audio->sustained_voice : audio->level;
    }
    if (mode == DISPLAY_PLANE_SWEEP) {
        return 0;
    }
    if (mode == DISPLAY_AURORA) {
        return audio->sustained_voice;
    }
    if (mode == DISPLAY_TILTED_RING && audio->sustained_voice > audio->level) {
        return audio->sustained_voice;
    }
    if ((mode == DISPLAY_FIRE || mode == DISPLAY_SPARKS || mode == DISPLAY_SPOTLIGHT ||
         mode == DISPLAY_CONSTELLATIONS || mode == DISPLAY_PENDULUM) &&
        audio->sustained_voice / 2 > audio->level) {
        return audio->sustained_voice / 2;
    }
    return mode == DISPLAY_BREATH ? audio->voice : audio->level;
}

static void show_joined_effect_frame(bool smooth_rays, led_gains_t output)
{
    graph_join_frame(*render_frame, smooth_rays);
    led_output_publish(output);
}

static void show_fire(const fire_effect_t *fire, const bool enabled[STRIP_COUNT], led_gains_t output)
{
    ws2815_pixel_t (*pixels)[STRIP_PIXELS] = *render_frame;
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const uint8_t height = 255 * (RING_HEIGHTS[ring][pixel] + OUTER_RADIUS) / (2 * OUTER_RADIUS);
            const uint8_t heat = enabled[ring] ? fire_sample(fire, fire_across(ring, pixel), height) : 0;
            pixels[ring][pixel] = fire_color(heat);
        }
    }
    show_joined_effect_frame(true, output);
}

static bool is_effect(display_mode_t mode)
{
    return mode >= DISPLAY_FIRE && mode <= DISPLAY_TUNING_FORK;
}

static bool is_graph_effect(display_mode_t mode)
{
    return mode >= DISPLAY_ECHO && mode <= DISPLAY_TUNING_FORK;
}

static void show_graph_effect(display_mode_t mode, led_gains_t output)
{
    graph_effect_render(*render_frame);
    if (mode == DISPLAY_SPARKS || mode == DISPLAY_SPOTLIGHT || mode == DISPLAY_CONSTELLATIONS ||
        mode == DISPLAY_EQUATOR || mode == DISPLAY_SPECTRAL_RINGS || mode == DISPLAY_PLANE_SWEEP ||
        mode == DISPLAY_COUNTER_WAVES || mode == DISPLAY_EQUATOR_OVERFLOW ||
        mode == DISPLAY_DOUBLE_SPIRAL) {
        led_output_publish(output);
        return;
    }
    const bool smooth_rays = mode == DISPLAY_POLES || mode == DISPLAY_BREATH ||
                             mode == DISPLAY_COMPASS || mode == DISPLAY_IMPRINT;
    show_joined_effect_frame(smooth_rays, output);
}

static void show_spatial_effect(display_mode_t mode, const aurora_effect_t *aurora,
                                const tilted_ring_effect_t *tilted, const bool enabled[STRIP_COUNT],
                                led_gains_t output)
{
    ws2815_pixel_t (*pixels)[STRIP_PIXELS] = *render_frame;
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        if (!enabled[ring]) {
            memset(pixels[ring], 0, sizeof(pixels[ring]));
        } else if (mode == DISPLAY_AURORA) {
            aurora_render(aurora, ring, pixels[ring], STRIP_PIXELS);
        } else {
            tilted_ring_render(tilted, ring, pixels[ring], STRIP_PIXELS);
        }
    }
    show_joined_effect_frame(true, output);
}

static display_mode_t start_effect(unsigned index, aurora_effect_t *aurora, tilted_ring_effect_t *tilted,
                                   orbit_effect_t *orbits, fire_effect_t *fire, bool enabled[STRIP_COUNT])
{
    led_output_stop();
    const display_mode_t mode = EFFECTS[index];
    effect_tuning_select(EFFECT_COMMANDS[index]);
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
            [DISPLAY_SPOTLIGHT - DISPLAY_ECHO] = GRAPH_SPOTLIGHT,
            [DISPLAY_CONSTELLATIONS - DISPLAY_ECHO] = GRAPH_CONSTELLATIONS,
            [DISPLAY_COMPASS - DISPLAY_ECHO] = GRAPH_COMPASS,
            [DISPLAY_IMPRINT - DISPLAY_ECHO] = GRAPH_IMPRINT,
            [DISPLAY_PENDULUM - DISPLAY_ECHO] = GRAPH_PENDULUM,
            [DISPLAY_EQUATOR - DISPLAY_ECHO] = GRAPH_EQUATOR,
            [DISPLAY_SPECTRAL_RINGS - DISPLAY_ECHO] = GRAPH_SPECTRAL_RINGS,
            [DISPLAY_PLANE_SWEEP - DISPLAY_ECHO] = GRAPH_PLANE_SWEEP,
            [DISPLAY_LIGHTNING - DISPLAY_ECHO] = GRAPH_LIGHTNING,
            [DISPLAY_COUNTER_WAVES - DISPLAY_ECHO] = GRAPH_COUNTER_WAVES,
            [DISPLAY_SOUND_PENCIL - DISPLAY_ECHO] = GRAPH_SOUND_PENCIL,
            [DISPLAY_EQUATOR_OVERFLOW - DISPLAY_ECHO] = GRAPH_EQUATOR_OVERFLOW,
            [DISPLAY_FLASH_SHADOW - DISPLAY_ECHO] = GRAPH_FLASH_SHADOW,
            [DISPLAY_DOUBLE_SPIRAL - DISPLAY_ECHO] = GRAPH_DOUBLE_SPIRAL,
            [DISPLAY_TUNING_FORK - DISPLAY_ECHO] = GRAPH_TUNING_FORK,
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

static void show_orbits(const orbit_effect_t *orbits, const bool enabled[STRIP_COUNT], led_gains_t output)
{
    ws2815_pixel_t (*pixels)[STRIP_PIXELS] = *render_frame;
    for (unsigned ring = 0; ring < STRIP_COUNT; ++ring) {
        for (unsigned pixel = 0; pixel < STRIP_PIXELS; ++pixel) {
            const orbit_light_t light = enabled[ring] ? orbit_sample(orbits, ring, graph_ring_angle(ring, pixel))
                                                     : (orbit_light_t){0};
            pixels[ring][pixel] = orbit_pixel(ring, light);
        }
    }
    show_joined_effect_frame(true, output);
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
        show_strip(strip, pixels);
        if (strip == ring) {
            memset(pixels, 0, sizeof(pixels));
        }
    }
    return outline ? CALIBRATION_RING_US : CALIBRATION_MARKER_US;
}

static void show_all_strips(const ws2815_pixel_t pixels[STRIP_PIXELS])
{
    for (size_t strip = 0; strip < STRIP_COUNT; ++strip) {
        show_strip(strip, pixels);
    }
}

static void clear_strips(void)
{
    static const ws2815_pixel_t black[STRIP_PIXELS];
    show_all_strips(black);
}

static void show_ota_progress(unsigned progress)
{
    static ws2815_pixel_t pixels[STRIP_PIXELS];
    const unsigned arc = progress * 65536 / OTA_PROGRESS_FULL;
    // Keep the entire ring within the power budget, including the shared address.
    const ws2815_pixel_t color = progress == OTA_PROGRESS_FULL ? (ws2815_pixel_t){70, 3, 9} :
                                                                (ws2815_pixel_t){22, 2, 65};
    for (unsigned i = 0; i < STRIP_PIXELS; ++i) {
        const uint16_t angle = graph_horizontal_sweep_angle(i);
        pixels[i] = progress > 0 && angle <= arc ? color : (ws2815_pixel_t){0};
    }
    led_output_show_progress(pixels);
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
        show_strip(ring, pixels);
        return;
    }
    const unsigned pixel = highlight % STRIP_PIXELS;
    const ws2815_pixel_t color = pixels[pixel];
    pixels[pixel] = (ws2815_pixel_t){
        highlight_channel(color.red), highlight_channel(color.green), highlight_channel(color.blue),
    };
    show_strip(ring, pixels);
    pixels[pixel] = color;
}

void app_main(void)
{
    init_buttons();
    const usb_serial_jtag_driver_config_t usb = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&usb));
    usb_serial_jtag_vfs_use_driver();
    log_history_start();
    audio_input_start();

    bool enabled[STRIP_COUNT] = {true, true, true};
    bool paused = false;
    unsigned position = 0;
    fire_effect_t fire;
    aurora_effect_t aurora;
    tilted_ring_effect_t tilted;
    orbit_effect_t orbits;
    ESP_ERROR_CHECK(led_output_init(STRIP_PINS));
    clear_strips();
    ESP_ERROR_CHECK(nvs_flash_init());
    effect_config_load();
    effect_tuning_load();
    effect_tuning_select(EFFECT_COMMANDS[0]);
    effect_config_t config;
    unsigned last_effect_revision = effect_config_get(0, &config);
    const led_gains_t boot_output = effect_output(&config, 0);
    aurora_reset(&aurora);
    render_frame = led_output_begin_frame(0, true);
    show_spatial_effect(DISPLAY_AURORA, &aurora, &tilted, enabled, boot_output);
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
    int64_t ble_restart_at = 0;
    int64_t ble_flash_until = 0;
    int mic_adjustment = 0;
    bool ble_reset_notice = false;
    int64_t last_timed_step = 0;
    int64_t white_pulse_end = 0;
    unsigned white_test_step = 0;
    bool white_on = false;
    int last_ota_progress = OTA_PROGRESS_IDLE;
    int64_t ota_display_started = 0;
    static ws2815_pixel_t manual_pixels[STRIP_COUNT][STRIP_PIXELS];
    unsigned selected = TOTAL_PIXELS;
    bool movable = false;
    unsigned inspect_ring = 0;
    unsigned inspect_pixel = 0;
    int64_t inspect_repeat_at = 0;
    const bool inspect_enabled[STRIP_COUNT] = {true, true, true};

    for (;;) {
        int64_t now = esp_timer_get_time();
        bool pressed[STRIP_COUNT + 1];
        for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
            pressed[i] = button_pressed(&buttons[i], now);
        }
        if (buttons[2].pressed && buttons[3].pressed) {
            pressed[2] = pressed[3] = false;
            mic_adjustment = 0;
            if (ble_restart_at == 0) {
                ble_restart_at = now + BLE_RESTART_HOLD_US;
            } else if (ble_restart_at > 0 && now >= ble_restart_at) {
                ble_restart_at = -1;
                ESP_LOGI(TAG, "BLE restart requested with sensitivity buttons");
                ble_restart();
                ble_reset_notice = true;
            }
        } else if (!buttons[2].pressed && !buttons[3].pressed) {
            ble_restart_at = 0;
        }

        const int progress = ota_progress();
        if (progress != OTA_PROGRESS_IDLE) {
            ble_take_flash_notice();
            ble_flash_until = 0;
            if (last_ota_progress == OTA_PROGRESS_IDLE) {
                ota_display_started = now;
                ESP_LOGI(TAG, "OTA progress display started");
            }
            if (progress != last_ota_progress) {
                show_ota_progress(progress);
                last_ota_progress = progress;
            }
            vTaskDelay(pdMS_TO_TICKS(OTA_PROGRESS_POLL_MS));
            continue;
        }
        if (last_ota_progress != OTA_PROGRESS_IDLE) {
            led_output_hide_progress();
            ESP_LOGI(TAG, "OTA progress display ended");
            last_ota_progress = OTA_PROGRESS_IDLE;
            now = esp_timer_get_time();
            const int64_t elapsed = now - ota_display_started;
            next_step += elapsed;
            white_pulse_end += elapsed;
            audio_armed_at += elapsed;
            if (inspect_repeat_at > 0) {
                inspect_repeat_at += elapsed;
            }
            if (last_timed_step > 0) {
                last_timed_step += elapsed;
            }
            audio_input_discard_events();
        }
        if (ble_flash_until != 0) {
            if (now < ble_flash_until) {
                vTaskDelay(1);
                continue;
            }
            led_output_set_blue(false);
            ble_flash_until = 0;
            now = esp_timer_get_time();
        }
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
                audio_input_recalibrate();
            } else if (command == '+' || command == '-') {
                audio_input_adjust_sensitivity(command == '+');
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
            } else if (command == 'M') {
                audio_input_request_measurement();
            } else if (command == 'm') {
                mode = DISPLAY_AUDIO_SWEEP;
                audio_active = false;
                audio_armed_at = now + AUDIO_MODE_SETTLE_US;
                paused = false;
                audio_input_discard_events();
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
                now = esp_timer_get_time();
                next_step = now;
                last_timed_step = 0;
            } else if (command == 'p' && (is_effect(mode) || mode == DISPLAY_WAVE ||
                                          mode == DISPLAY_HEIGHT_SWEEP || mode == DISPLAY_AUDIO_SWEEP)) {
                paused = !paused;
                if (paused && is_effect(mode)) {
                    led_output_stop();
                }
                next_step = now + WAVE_STEP_US;
                last_timed_step = 0;
            } else if (command == 'x') {
                clear_strips();
                mode = DISPLAY_IDLE;
                ESP_LOGI(TAG, "LED output idle");
            } else if (command == '?') {
                ESP_LOGI(TAG, "%s", COMMAND_HELP);
            }
        }
        unsigned effect_revision = effect_config_get(effect_index, &config);
        const bool tuning_changed = effect_tuning_select(EFFECT_COMMANDS[effect_index]);
        audio_pulse_event_t audio_event;
        const bool has_pulse = audio_input_read(&audio, &audio_event);
        const uint8_t clap = has_pulse ? effect_accent_strength(audio_event.brightness, &config) : 0;
        const uint8_t voice = has_pulse ? effect_accent_strength(audio_event.voice, &config) : 0;
        const bool sharp_impulse = has_pulse && (audio_event.clap || audio_event.transient);
        if (has_pulse && mode == DISPLAY_AURORA && !paused && (clap || voice) &&
            ((audio_event.clap && audio_event.brightness >= 32) ||
             (audio.sustained_voice > 0 && voice))) {
            const uint8_t clap_strength = audio_event.clap && audio_event.brightness >= 32 ? clap : 0;
            aurora_accent(&aurora, voice > clap_strength ? voice : clap_strength);
            aurora_reacting = audio.sustained_voice > 0;
        } else if (has_pulse && mode == DISPLAY_TILTED_RING && !paused &&
                   ((sharp_impulse && clap) || (audio.sustained_voice > 0 && voice))) {
            const uint8_t clap_strength = sharp_impulse ? clap : 0;
            const uint8_t voice_strength = audio.sustained_voice > 0 ? voice : 0;
            tilted_ring_accent(&tilted, voice_strength > clap_strength ? voice_strength : clap_strength);
        } else if (mode == DISPLAY_ORBITS && !paused && sharp_impulse && clap) {
            orbit_accent(&orbits, clap);
        } else if (mode == DISPLAY_FIRE && !paused && sharp_impulse && clap) {
            fire_accent(&fire, clap);
        } else if ((mode == DISPLAY_EQUATOR || mode == DISPLAY_FLASH_SHADOW) &&
                   !paused && sharp_impulse && clap) {
            graph_effect_accent(clap);
        } else if (mode == DISPLAY_PLANE_SWEEP && !paused && has_pulse) {
            if (clap && (audio_event.clap ||
                         (audio_event.transient && audio_event.brightness >= TUNING(PLANE_TRANSIENT_THRESHOLD)))) {
                graph_effect_accent(clap);
            }
        } else if ((mode == DISPLAY_ECHO || mode == DISPLAY_SPARKS || mode == DISPLAY_SPOTLIGHT ||
                    mode == DISPLAY_CONSTELLATIONS || mode == DISPLAY_PENDULUM || mode == DISPLAY_LIGHTNING ||
                    mode == DISPLAY_COUNTER_WAVES || mode == DISPLAY_SOUND_PENCIL ||
                    mode == DISPLAY_EQUATOR_OVERFLOW || mode == DISPLAY_DOUBLE_SPIRAL ||
                    mode == DISPLAY_TUNING_FORK) &&
                   !paused && has_pulse) {
            const uint8_t impulse = sharp_impulse ? clap : 0;
            const uint8_t spectral = audio.sustained_voice > 0 ? voice : 0;
            const uint8_t strength = impulse > spectral ? impulse : spectral;
            if (strength > 0) {
                graph_effect_accent(strength);
            }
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
        const bool flash_notice = ble_take_flash_notice();
        if ((ble_reset_notice || flash_notice) && ota_progress() == OTA_PROGRESS_IDLE) {
            ble_reset_notice = false;
            led_output_set_blue(true);
            ble_flash_until = esp_timer_get_time() + BLE_FLASH_US;
            continue;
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
                now = esp_timer_get_time();
                next_step = now;
                last_timed_step = 0;
            }
            if (ble_restart_at == 0 && pressed[2] != pressed[3]) {
                mic_adjustment = pressed[3] ? 1 : -1;
            }
            if (mic_adjustment != 0 && !buttons[2].pressed && !buttons[3].pressed) {
                audio_input_adjust_sensitivity(mic_adjustment > 0);
                mic_adjustment = 0;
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
        if (effect_revision != last_effect_revision || tuning_changed) {
            last_effect_revision = effect_revision;
            if (is_effect(mode)) {
                next_step = now;
                refresh = true;
            }
        }
        const bool time_based_motion = mode == DISPLAY_SPECTRAL_RINGS || mode == DISPLAY_PLANE_SWEEP;
        uint32_t effect_step_us = 0;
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
                orbit_tick(&orbits, sound_level, config.idle_speed, config.sound_speed);
            } else if (is_graph_effect(mode)) {
                float frame_ticks = 1.0f;
                if (time_based_motion) {
                    const int64_t elapsed = last_timed_step == 0 ? LED_FRAME_PERIOD_US : now - last_timed_step;
                    frame_ticks = elapsed < WAVE_STEP_US ? elapsed / (float)WAVE_STEP_US : 1.0f;
                    last_timed_step = now;
                }
                graph_effect_tick(sound_level, audio.bands, config.idle_speed, config.sound_speed, frame_ticks);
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
                blend_percent(config.idle_speed, config.sound_speed,
                              mode == DISPLAY_FIRE ? fire_activity(&fire) : sound_level) : 100;
            const int64_t interval = time_based_motion ? LED_FRAME_PERIOD_US :
                                     mode == DISPLAY_ORBITS ? WAVE_STEP_US : WAVE_STEP_US * 100 / speed;
            if (is_effect(mode)) {
                if (!refresh) {
                    effect_step_us = interval;
                }
                next_step += interval;
                if (next_step <= now) {
                    next_step = now + interval;
                }
            } else {
                next_step = now + interval;
            }
            refresh = true;
        }
        const led_gains_t output = effect_output(&config, mode == DISPLAY_FIRE ? fire_activity(&fire) : sound_level);
        if (refresh && is_effect(mode)) {
            render_frame = led_output_begin_frame(effect_step_us, !paused);
        }
        if (refresh && mode == DISPLAY_WAVE) {
            show_wave(position, enabled);
        } else if (refresh && mode == DISPLAY_HEIGHT_SWEEP) {
            show_height_band(band_height, BASE_BRIGHTNESS, enabled);
        } else if (refresh && mode == DISPLAY_AUDIO_SWEEP && audio_active) {
            show_height_band(band_height, audio_brightness, enabled);
        } else if (refresh && mode == DISPLAY_FIRE) {
            show_fire(&fire, enabled, output);
        } else if (refresh && (mode == DISPLAY_AURORA || mode == DISPLAY_TILTED_RING)) {
            show_spatial_effect(mode, &aurora, &tilted, enabled, output);
        } else if (refresh && mode == DISPLAY_ORBITS) {
            show_orbits(&orbits, enabled, output);
        } else if (refresh && is_graph_effect(mode)) {
            show_graph_effect(mode, output);
        }
        if (mode != DISPLAY_AURORA) {
            aurora_reacting = false;
        }
        TickType_t delay = pdMS_TO_TICKS(BUTTON_POLL_MS);
        if (is_effect(mode) && !paused) {
            const int64_t until_step = next_step - esp_timer_get_time();
            if (until_step < BUTTON_POLL_MS * 1000) {
                delay = until_step > 0 ? pdMS_TO_TICKS((until_step + 999) / 1000) : 1;
            }
        }
        vTaskDelay(delay);
    }
}
