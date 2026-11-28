#pragma once

#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_err.h"

typedef struct {
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} ws2815_pixel_t;

esp_err_t ws2815_init(const gpio_num_t *pins, size_t pin_count, size_t max_pixels);
esp_err_t ws2815_show(gpio_num_t pin, const ws2815_pixel_t *pixels, size_t count);
