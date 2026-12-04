#include "led_output.h"

#include <stdatomic.h>
#include <string.h>

#include "ble.h"
#include "esp_timer.h"
#include "graph_effect.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

enum {
    EFFECT_CURRENT_BUDGET_UA = 2500000, // 30 W at 12 V
    PIXEL_IDLE_CURRENT_UA = 2100,
    PIXEL_ACTIVE_CURRENT_UA = 15000,
    EFFECT_PWM_BUDGET = (EFFECT_CURRENT_BUDGET_UA - (LED_STRIP_COUNT * LED_STRIP_PIXELS + 1) * PIXEL_IDLE_CURRENT_UA)
                        * 255 / PIXEL_ACTIVE_CURRENT_UA,
    FRAME_PREPARATION_LEAD_US = 12000,
    MAX_BLEND_US = 50000,
    BLEND_SCALE = 256,
    HORIZONTAL_RING = LED_STRIP_COUNT - 1,
};

typedef struct {
    led_frame_t pixels;
    unsigned load[LED_STRIP_COUNT];
    int64_t started_at;
    int64_t ready_at;
    uint32_t blend_us;
} effect_sample_t;

typedef struct {
    led_frame_t pixels;
    unsigned load[LED_STRIP_COUNT];
    int64_t show_at;
    uint32_t preparation_us;
    bool overlapped;
} display_frame_t;

static gpio_num_t strip_pins[LED_STRIP_COUNT];
static led_frame_t displayed_pixels;
static unsigned displayed_load[LED_STRIP_COUNT];
static atomic_bool transmitting;
static SemaphoreHandle_t output_idle;
static TaskHandle_t transmit_task;
static TaskHandle_t compose_task;

static display_frame_t frames[2];
static display_frame_t *composing = &frames[0];
static display_frame_t *outgoing = &frames[1];

// The third sample gives the effect a writable buffer while the compositor reads both endpoints.
static effect_sample_t samples[3];
static effect_sample_t *rendering = &samples[0];
static effect_sample_t *previous = &samples[1];
static effect_sample_t *latest = &samples[2];
static SemaphoreHandle_t sample_lock;
static bool sample_ready;
static bool playing;
static bool still_pending;
static bool progress_visible;
static bool blue_visible;
static unsigned generation;

static int64_t render_started;
static bool render_overlapped;
static bool render_playing;

static unsigned ring_load(const ws2815_pixel_t pixels[LED_STRIP_PIXELS], unsigned ring)
{
    unsigned load = 0;
    for (unsigned i = 0; i < LED_STRIP_PIXELS; ++i) {
        load += pixels[i].red + pixels[i].green + pixels[i].blue;
    }
    // This address drives two physical LEDs on the assembled horizontal ring.
    if (ring == HORIZONTAL_RING) {
        const ws2815_pixel_t paired = pixels[graph_horizontal_shared_pixel()];
        load += paired.red + paired.green + paired.blue;
    }
    return load;
}

static void wait_until(int64_t time)
{
    const int64_t remaining = time - esp_timer_get_time();
    if (remaining > 0) {
        vTaskDelay(pdMS_TO_TICKS((remaining + 999) / 1000));
    }
}

static void transmit_frames(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const display_frame_t *frame = outgoing;
        wait_until(frame->show_at);
        const int64_t started = esp_timer_get_time();
        atomic_store(&transmitting, true);
        // Lower the load on dimming rings before increasing it on other rings.
        for (unsigned pass = 0; pass < 2; ++pass) {
            for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
                if ((frame->load[ring] > displayed_load[ring]) == (pass == 1)) {
                    ESP_ERROR_CHECK(ws2815_show(strip_pins[ring], frame->pixels[ring], LED_STRIP_PIXELS));
                }
            }
        }
        memcpy(displayed_pixels, frame->pixels, sizeof(displayed_pixels));
        memcpy(displayed_load, frame->load, sizeof(displayed_load));
        atomic_store(&transmitting, false);
        ble_report_frame(frame->overlapped, frame->preparation_us, esp_timer_get_time() - started);
        xSemaphoreGive(output_idle);
    }
}

static void compose_frame(display_frame_t *frame, int64_t show_at)
{
    const int64_t started = esp_timer_get_time();
    frame->overlapped = atomic_load(&transmitting);
    frame->show_at = show_at;
    const int64_t elapsed = show_at - latest->ready_at;
    if (latest->blend_us == 0 || elapsed >= latest->blend_us) {
        memcpy(frame->pixels, latest->pixels, sizeof(frame->pixels));
        memcpy(frame->load, latest->load, sizeof(frame->load));
    } else {
        const unsigned weight = (elapsed > 0 ? (unsigned)elapsed : 0) * BLEND_SCALE / latest->blend_us;
        const unsigned old_weight = BLEND_SCALE - weight;
        for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
            for (unsigned i = 0; i < LED_STRIP_PIXELS; ++i) {
                const ws2815_pixel_t a = previous->pixels[ring][i];
                const ws2815_pixel_t b = latest->pixels[ring][i];
                // Round down so interpolating two power-limited frames preserves the power limit.
                frame->pixels[ring][i] = (ws2815_pixel_t){
                    (a.red * old_weight + b.red * weight) / BLEND_SCALE,
                    (a.green * old_weight + b.green * weight) / BLEND_SCALE,
                    (a.blue * old_weight + b.blue * weight) / BLEND_SCALE,
                };
            }
            frame->load[ring] = ring_load(frame->pixels[ring], ring);
        }
    }
    frame->preparation_us = esp_timer_get_time() - started;
}

static void compose_frames(void *arg)
{
    (void)arg;
    int64_t show_at = 0;
    unsigned active_generation = 0;
    for (;;) {
        xSemaphoreTake(sample_lock, portMAX_DELAY);
        if (progress_visible || blue_visible || !sample_ready || (!playing && !still_pending)) {
            xSemaphoreGive(sample_lock);
            show_at = 0;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }

        const int64_t now = esp_timer_get_time();
        if (show_at == 0 || generation != active_generation) {
            // Offset the display clock from effect rendering so later steps start during DMA.
            show_at = playing ? latest->started_at + FRAME_PREPARATION_LEAD_US : now;
            active_generation = generation;
        }
        if (show_at + LED_FRAME_PERIOD_US <= now) {
            show_at = now;
        }
        const int64_t prepare_at = show_at - FRAME_PREPARATION_LEAD_US;
        if (prepare_at > now) {
            xSemaphoreGive(sample_lock);
            wait_until(prepare_at);
            continue;
        }
        compose_frame(composing, show_at);
        xSemaphoreGive(sample_lock);

        xSemaphoreTake(output_idle, portMAX_DELAY);
        xSemaphoreTake(sample_lock, portMAX_DELAY);
        if (active_generation == generation) {
            still_pending = false;
            display_frame_t *available = outgoing;
            outgoing = composing;
            composing = available;
            xTaskNotifyGive(transmit_task);
        } else {
            xSemaphoreGive(output_idle);
        }
        xSemaphoreGive(sample_lock);
        show_at += LED_FRAME_PERIOD_US;
    }
}

esp_err_t led_output_init(const gpio_num_t pins[LED_STRIP_COUNT])
{
    const esp_err_t result = ws2815_init(pins, LED_STRIP_COUNT, LED_STRIP_PIXELS);
    if (result != ESP_OK) {
        return result;
    }
    memcpy(strip_pins, pins, sizeof(strip_pins));
    sample_lock = xSemaphoreCreateMutex();
    output_idle = xSemaphoreCreateBinary();
    if (sample_lock == NULL || output_idle == NULL) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(output_idle);
    if (xTaskCreate(transmit_frames, "led_output", 3072, NULL, tskIDLE_PRIORITY + 3, &transmit_task) != pdPASS ||
        xTaskCreate(compose_frames, "led_compose", 3072, NULL, tskIDLE_PRIORITY + 2, &compose_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

led_frame_t *led_output_begin_frame(uint32_t effect_step_us, bool animate)
{
    render_started = esp_timer_get_time();
    render_overlapped = atomic_load(&transmitting);
    render_playing = animate;
    rendering->blend_us = effect_step_us > MAX_BLEND_US ? MAX_BLEND_US : effect_step_us;
    if (rendering->blend_us <= LED_FRAME_PERIOD_US) {
        rendering->blend_us = 0;
    }
    return &rendering->pixels;
}

static uint8_t scale_channel(uint8_t channel, unsigned gain)
{
    const unsigned value = (channel * gain + 5000) / 10000;
    return value > UINT8_MAX ? UINT8_MAX : value;
}

static void limit_sample(effect_sample_t *sample, led_gains_t gains)
{
    if (gains.red != 10000 || gains.green != 10000 || gains.blue != 10000) {
        for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
            for (unsigned i = 0; i < LED_STRIP_PIXELS; ++i) {
                ws2815_pixel_t *pixel = &sample->pixels[ring][i];
                pixel->red = scale_channel(pixel->red, gains.red);
                pixel->green = scale_channel(pixel->green, gains.green);
                pixel->blue = scale_channel(pixel->blue, gains.blue);
            }
        }
    }
    unsigned total = 0;
    for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
        sample->load[ring] = ring_load(sample->pixels[ring], ring);
        total += sample->load[ring];
    }
    if (total > EFFECT_PWM_BUDGET) {
        for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
            for (unsigned i = 0; i < LED_STRIP_PIXELS; ++i) {
                ws2815_pixel_t *pixel = &sample->pixels[ring][i];
                pixel->red = pixel->red * EFFECT_PWM_BUDGET / total;
                pixel->green = pixel->green * EFFECT_PWM_BUDGET / total;
                pixel->blue = pixel->blue * EFFECT_PWM_BUDGET / total;
            }
            sample->load[ring] = ring_load(sample->pixels[ring], ring);
        }
    }
}

void led_output_publish(led_gains_t gains)
{
    limit_sample(rendering, gains);
    const uint32_t render_us = esp_timer_get_time() - render_started;
    xSemaphoreTake(sample_lock, portMAX_DELAY);
    const bool wake = !sample_ready || !playing;
    if (wake || !render_playing) {
        rendering->blend_us = 0;
    }
    if (!render_playing) {
        ++generation;
    }
    rendering->started_at = render_started;
    rendering->ready_at = esp_timer_get_time();
    effect_sample_t *available = previous;
    previous = latest;
    latest = rendering;
    rendering = available;
    playing = render_playing;
    still_pending = !playing;
    sample_ready = true;
    xSemaphoreGive(sample_lock);
    ble_report_render(render_overlapped, render_us);
    if (wake) {
        xTaskNotifyGive(compose_task);
    }
}

static void cancel_effect_frames(void)
{
    xSemaphoreTake(sample_lock, portMAX_DELAY);
    if (sample_ready) {
        ++generation;
        sample_ready = false;
        playing = false;
        still_pending = false;
    }
    xSemaphoreGive(sample_lock);
}

void led_output_stop(void)
{
    cancel_effect_frames();
    xSemaphoreTake(output_idle, portMAX_DELAY);
    xSemaphoreGive(output_idle);
}

esp_err_t led_output_show_strip(unsigned ring, const ws2815_pixel_t pixels[LED_STRIP_PIXELS])
{
    cancel_effect_frames();
    xSemaphoreTake(output_idle, portMAX_DELAY);
    const esp_err_t result = ws2815_show(strip_pins[ring], pixels, LED_STRIP_PIXELS);
    if (result == ESP_OK) {
        memcpy(displayed_pixels[ring], pixels, sizeof(displayed_pixels[ring]));
        displayed_load[ring] = ring_load(pixels, ring);
    }
    xSemaphoreGive(output_idle);
    return result;
}

static const ws2815_pixel_t black_strip[LED_STRIP_PIXELS];

void led_output_set_blue(bool visible)
{
    enum { BLUE_LEVEL = 32 };
    _Static_assert(BLUE_LEVEL * (LED_STRIP_COUNT * LED_STRIP_PIXELS + 1) <= EFFECT_PWM_BUDGET,
                   "BLE flash must stay within the power limit");
    static ws2815_pixel_t blue_strip[LED_STRIP_PIXELS];
    for (unsigned pixel = 0; pixel < LED_STRIP_PIXELS; ++pixel) {
        blue_strip[pixel].blue = BLUE_LEVEL;
    }
    xSemaphoreTake(sample_lock, portMAX_DELAY);
    if (blue_visible == visible || progress_visible) {
        xSemaphoreGive(sample_lock);
        return;
    }
    if (visible) {
        blue_visible = true;
        ++generation;
    }
    xSemaphoreGive(sample_lock);

    xSemaphoreTake(output_idle, portMAX_DELAY);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
            const unsigned blue_load = BLUE_LEVEL * (LED_STRIP_PIXELS + (ring == HORIZONTAL_RING));
            const bool brightens = visible ? blue_load > displayed_load[ring]
                                           : displayed_load[ring] > blue_load;
            if (brightens == (pass == 1)) {
                const ws2815_pixel_t *pixels = visible ? blue_strip : displayed_pixels[ring];
                ESP_ERROR_CHECK(ws2815_show(strip_pins[ring], pixels, LED_STRIP_PIXELS));
            }
        }
    }
    xSemaphoreGive(output_idle);
    if (!visible) {
        xSemaphoreTake(sample_lock, portMAX_DELAY);
        blue_visible = false;
        ++generation;
        xSemaphoreGive(sample_lock);
        xTaskNotifyGive(compose_task);
    }
}

void led_output_show_progress(const ws2815_pixel_t pixels[LED_STRIP_PIXELS])
{
    xSemaphoreTake(sample_lock, portMAX_DELAY);
    const bool first = !progress_visible;
    if (first) {
        progress_visible = true;
        blue_visible = false;
        ++generation;
    }
    xSemaphoreGive(sample_lock);

    xSemaphoreTake(output_idle, portMAX_DELAY);
    if (first) {
        for (unsigned ring = 0; ring < HORIZONTAL_RING; ++ring) {
            ESP_ERROR_CHECK(ws2815_show(strip_pins[ring], black_strip, LED_STRIP_PIXELS));
        }
    }
    // Keep the last regular frame so a cancelled upload can restore it.
    ESP_ERROR_CHECK(ws2815_show(strip_pins[HORIZONTAL_RING], pixels, LED_STRIP_PIXELS));
    xSemaphoreGive(output_idle);
}

void led_output_hide_progress(void)
{
    xSemaphoreTake(output_idle, portMAX_DELAY);
    ESP_ERROR_CHECK(ws2815_show(strip_pins[HORIZONTAL_RING], black_strip, LED_STRIP_PIXELS));
    for (unsigned ring = 0; ring < LED_STRIP_COUNT; ++ring) {
        ESP_ERROR_CHECK(ws2815_show(strip_pins[ring], displayed_pixels[ring], LED_STRIP_PIXELS));
    }
    xSemaphoreGive(output_idle);

    xSemaphoreTake(sample_lock, portMAX_DELAY);
    progress_visible = false;
    ++generation;
    xSemaphoreGive(sample_lock);
    xTaskNotifyGive(compose_task);
}
