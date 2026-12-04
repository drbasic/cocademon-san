#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ws2815.h"
#include "audio_spectrum.h"

enum { GRAPH_RINGS = 3, GRAPH_PIXELS = 200 };

typedef enum {
    GRAPH_ECHO,
    GRAPH_FACES_EFFECT,
    GRAPH_POLES,
    GRAPH_BREATH,
    GRAPH_SPARKS,
    GRAPH_WEAVE,
    GRAPH_SPOTLIGHT,
    GRAPH_CONSTELLATIONS,
    GRAPH_COMPASS,
    GRAPH_IMPRINT,
    GRAPH_PENDULUM,
    GRAPH_EQUATOR,
    GRAPH_SPECTRAL_RINGS,
    GRAPH_PLANE_SWEEP,
    GRAPH_LIGHTNING,
    GRAPH_COUNTER_WAVES,
    GRAPH_SOUND_PENCIL,
    GRAPH_EQUATOR_OVERFLOW,
    GRAPH_FLASH_SHADOW,
    GRAPH_DOUBLE_SPIRAL,
    GRAPH_TUNING_FORK,
} graph_effect_kind_t;

void graph_effect_reset(graph_effect_kind_t kind, uint32_t seed);
void graph_effect_accent(uint8_t strength);
void graph_effect_tick(uint8_t sound, const uint8_t bands[AUDIO_BANDS], uint8_t idle_speed, uint8_t sound_speed,
                       float frame_ticks);
void graph_effect_render(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS]);
void graph_join_frame(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS], bool smooth_rays);
uint16_t graph_ring_angle(unsigned ring, unsigned pixel);
uint16_t graph_horizontal_sweep_angle(unsigned pixel);
unsigned graph_horizontal_shared_pixel(void);
