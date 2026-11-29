#pragma once

#include <stdint.h>

enum { FIRE_COLUMNS = 6, FIRE_ROWS = 32 };

typedef struct {
    uint8_t heat[FIRE_COLUMNS][FIRE_ROWS];
    uint32_t random_state;
    float sound;
    float burst;
} fire_effect_t;

void fire_reset(fire_effect_t *fire, uint32_t seed);
void fire_accent(fire_effect_t *fire, uint8_t strength);
void fire_tick(fire_effect_t *fire, uint8_t sound);
uint8_t fire_activity(const fire_effect_t *fire);
uint8_t fire_sample(const fire_effect_t *fire, uint8_t across, uint8_t height);
