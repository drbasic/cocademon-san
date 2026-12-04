#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ws2815.h"

enum { LED_STRIP_COUNT = 3, LED_STRIP_PIXELS = 200, LED_FRAME_PERIOD_US = 25000 };

typedef ws2815_pixel_t led_frame_t[LED_STRIP_COUNT][LED_STRIP_PIXELS];

typedef struct {
    unsigned red, green, blue;
} led_gains_t;

esp_err_t led_output_init(const gpio_num_t pins[LED_STRIP_COUNT]);
led_frame_t *led_output_begin_frame(uint32_t effect_step_us, bool playing);
void led_output_publish(led_gains_t gains);
void led_output_stop(void);
void led_output_set_blue(bool visible);
esp_err_t led_output_show_strip(unsigned ring, const ws2815_pixel_t pixels[LED_STRIP_PIXELS]);
void led_output_show_progress(const ws2815_pixel_t pixels[LED_STRIP_PIXELS]);
void led_output_hide_progress(void);
