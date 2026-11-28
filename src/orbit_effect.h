#pragma once

#include <stdint.h>

enum { ORBIT_COUNT = 3, ORBIT_CROSSINGS = 6, ORBIT_NO_PIXEL = UINT8_MAX };

typedef struct {
    uint16_t head[ORBIT_COUNT];
    uint8_t flare[ORBIT_CROSSINGS];
    uint8_t meetings;
    uint8_t sound;
    uint8_t accent;
} orbit_effect_t;

typedef struct {
    uint8_t trail;
    uint8_t white;
} orbit_light_t;

typedef struct {
    uint8_t shared_ring;
    uint8_t shared_pixel;
    uint8_t other_ring;
    uint8_t other_pixel;
    uint16_t shared_angle;
    uint16_t other_angle;
} orbit_junction_t;

extern const orbit_junction_t ORBIT_JUNCTIONS[ORBIT_CROSSINGS];

void orbit_reset(orbit_effect_t *effect);
void orbit_accent(orbit_effect_t *effect, uint8_t brightness);
void orbit_tick(orbit_effect_t *effect, uint8_t sound);
orbit_light_t orbit_sample(const orbit_effect_t *effect, unsigned ring, uint16_t angle);
