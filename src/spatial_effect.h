#pragma once

#include <stdint.h>

#include "ws2815.h"

typedef struct {
    float x, y, z;
} spatial_point_t;

const spatial_point_t *spatial_ring_points(unsigned ring);

enum { AURORA_PULSES = 3 };

typedef struct {
    float phase;
    float sound;
    unsigned next_pulse;
    struct {
        float position;
        float strength;
    } pulses[AURORA_PULSES];
} aurora_effect_t;

void aurora_reset(aurora_effect_t *effect);
void aurora_accent(aurora_effect_t *effect, uint8_t strength);
void aurora_tick(aurora_effect_t *effect, uint8_t sound);
void aurora_render(const aurora_effect_t *effect, unsigned ring, ws2815_pixel_t *pixels, unsigned count);

typedef struct {
    float phase;
    float boost;
    float tilt;
    float sound;
} tilted_ring_effect_t;

void tilted_ring_reset(tilted_ring_effect_t *effect);
void tilted_ring_accent(tilted_ring_effect_t *effect, uint8_t strength);
void tilted_ring_tick(tilted_ring_effect_t *effect, uint8_t sound);
void tilted_ring_render(const tilted_ring_effect_t *effect, unsigned ring,
                        ws2815_pixel_t *pixels, unsigned count);
