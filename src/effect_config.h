#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define EFFECT_CONFIG_COMMANDS "arofegdustznjiy"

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
    EFFECT_CONFIG_BYTES = 1 + EFFECT_CONFIG_COUNT * (1 + sizeof(effect_config_t)),
    EFFECT_CONFIG_PATCH_BYTES = 3 + sizeof(effect_config_t),
};

void effect_config_load(void);
unsigned effect_config_get(unsigned index, effect_config_t *config);
void effect_config_read(uint8_t data[EFFECT_CONFIG_BYTES]);
esp_err_t effect_config_write(const uint8_t *data, size_t size);
