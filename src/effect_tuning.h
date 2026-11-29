#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

enum { EFFECT_TUNING_SLOTS = 16, EFFECT_TUNING_BYTES = 3 + 4 * EFFECT_TUNING_SLOTS };

enum {
#define TUNE(effect, slot, symbol, name, value, low, high) TUNE_##symbol = slot,
#include "effect_tuning.def"
#undef TUNE
};

// The display task selects a snapshot before running the effects.
extern float effect_tuning_frame[EFFECT_TUNING_SLOTS];
#define TUNING(symbol) (effect_tuning_frame[TUNE_##symbol])

void effect_tuning_load(void);
bool effect_tuning_select(char effect);
void effect_tuning_read(char effect, uint8_t data[EFFECT_TUNING_BYTES]);
esp_err_t effect_tuning_write(char effect, const uint8_t *data, size_t size);
