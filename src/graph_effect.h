#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ws2815.h"

enum { GRAPH_RINGS = 3, GRAPH_PIXELS = 200 };

typedef enum {
    GRAPH_ECHO,
    GRAPH_FACES_EFFECT,
    GRAPH_POLES,
    GRAPH_BREATH,
    GRAPH_SPARKS,
} graph_effect_kind_t;

void graph_effect_reset(graph_effect_kind_t kind, uint32_t seed);
void graph_effect_accent(uint8_t strength);
void graph_effect_tick(uint8_t sound);
void graph_effect_render(ws2815_pixel_t frame[GRAPH_RINGS][GRAPH_PIXELS]);
