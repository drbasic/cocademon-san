#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define EFFECT_CONFIG_COMMANDS "arofegdustznjiyqSHLBPWDRV"

typedef struct {
    uint8_t idle_brightness;
    uint8_t sound_brightness;
    uint8_t idle_speed;
    uint8_t sound_speed;
    uint8_t accent;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} effect_config_t;

enum {
    EFFECT_CONFIG_COUNT = sizeof(EFFECT_CONFIG_COMMANDS) - 1,
    EFFECT_CONFIG_RECORD_BYTES = 1 + sizeof(effect_config_t),
    EFFECT_CONFIG_MIN_BYTES = 1 + 15 * EFFECT_CONFIG_RECORD_BYTES,
    EFFECT_CONFIG_BYTES = 1 + EFFECT_CONFIG_COUNT * EFFECT_CONFIG_RECORD_BYTES,
    EFFECT_CONFIG_PATCH_BYTES = 3 + sizeof(effect_config_t),
};

static inline bool effect_config_profile_size(size_t size)
{
    return size >= EFFECT_CONFIG_MIN_BYTES && size <= EFFECT_CONFIG_BYTES &&
           (size - 1) % EFFECT_CONFIG_RECORD_BYTES == 0;
}

void effect_config_load(void);
unsigned effect_config_get(unsigned index, effect_config_t *config);
void effect_config_read(uint8_t data[EFFECT_CONFIG_BYTES]);
esp_err_t effect_config_write(const uint8_t *data, size_t size);
