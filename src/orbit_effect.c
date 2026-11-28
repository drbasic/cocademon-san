#include "orbit_effect.h"

#include <stdbool.h>

enum {
    QUARTER_TURN = 16384,
    HALF_TURN = 32768,
    THREE_QUARTERS = 49152,
    MEETING_RADIUS = 1450,
    TRAIL_LENGTH = 11300,
    HEAD_RADIUS = 1000,
    FLASH_RADIUS = 3650,
};

static const int16_t STEPS[ORBIT_COUNT] = {830, -690, 560};

// Ring 1 uses axes Y/Z, ring 2 uses Z/X, and ring 3 uses X/Y.
// Each junction uses one measured pixel as the output for both logical rings.
const orbit_junction_t ORBIT_JUNCTIONS[ORBIT_CROSSINGS] = {
    {.shared_ring = 1, .shared_pixel = 48, .other_ring = 0, .other_pixel = 49,
     .shared_angle = 0, .other_angle = QUARTER_TURN},
    // Ring 1 has a gap between LEDs 96 and 183 at this junction.
    {.shared_ring = 1, .shared_pixel = 120, .other_ring = 0, .other_pixel = ORBIT_NO_PIXEL,
     .shared_angle = HALF_TURN, .other_angle = THREE_QUARTERS},
    // Ring 1 has a gap between LEDs 23 and 24 at this junction.
    {.shared_ring = 2, .shared_pixel = 175, .other_ring = 0, .other_pixel = ORBIT_NO_PIXEL,
     .shared_angle = QUARTER_TURN, .other_angle = 0},
    // Ring 1 has a gap between LEDs 71 and 72 at this junction.
    {.shared_ring = 2, .shared_pixel = 123, .other_ring = 0, .other_pixel = ORBIT_NO_PIXEL,
     .shared_angle = THREE_QUARTERS, .other_angle = HALF_TURN},
    // Ring 2 has a gap between LEDs 23 and 24 at this junction.
    {.shared_ring = 2, .shared_pixel = 149, .other_ring = 1, .other_pixel = ORBIT_NO_PIXEL,
     .shared_angle = 0, .other_angle = QUARTER_TURN},
    // Ring 2 has a gap between LEDs 72 and 73 at this junction.
    // On this assembly, ring 3 address 97 lights both the inner and outer LEDs.
    {.shared_ring = 2, .shared_pixel = 97, .other_ring = 1, .other_pixel = ORBIT_NO_PIXEL,
     .shared_angle = HALF_TURN, .other_angle = THREE_QUARTERS},
};

static unsigned angle_distance(uint16_t first, uint16_t second)
{
    const uint16_t distance = (uint16_t)(first - second);
    return distance > HALF_TURN ? 65536u - distance : distance;
}

static uint8_t light_falloff(unsigned distance, unsigned radius)
{
    if (distance >= radius) {
        return 0;
    }
    const unsigned level = 255 * (radius - distance) / radius;
    return (uint8_t)(level * level / 255);
}

void orbit_reset(orbit_effect_t *effect)
{
    // Arrange the first meeting shortly after the effect starts.
    *effect = (orbit_effect_t){.head = {QUARTER_TURN - 15 * 830, 15 * 690, 44400}};
}

void orbit_accent(orbit_effect_t *effect, uint8_t brightness)
{
    const unsigned strength = 84 + 2 * (unsigned)brightness;
    const uint8_t accent = strength > 255 ? 255 : (uint8_t)strength;
    if (accent > effect->accent) {
        effect->accent = accent;
    }
}

void orbit_tick(orbit_effect_t *effect, uint8_t sound)
{
    effect->sound = sound;
    effect->accent = effect->accent > 15 ? effect->accent - 15 : 0;
    for (unsigned ring = 0; ring < ORBIT_COUNT; ++ring) {
        const int step = STEPS[ring] * (256 + sound) / 256;
        effect->head[ring] = (uint16_t)(effect->head[ring] + step);
    }
    uint8_t meetings = 0;
    for (unsigned n = 0; n < ORBIT_CROSSINGS; ++n) {
        const orbit_junction_t c = ORBIT_JUNCTIONS[n];
        const uint8_t bit = (uint8_t)(1u << n);
        const bool meeting = angle_distance(effect->head[c.shared_ring], c.shared_angle) < MEETING_RADIUS &&
                             angle_distance(effect->head[c.other_ring], c.other_angle) < MEETING_RADIUS;
        effect->flare[n] = effect->flare[n] > 25 ? effect->flare[n] - 25 : 0;
        if (meeting && !(effect->meetings & bit)) {
            effect->flare[n] = 255;
        }
        if (meeting) {
            meetings |= bit;
        }
    }
    effect->meetings = meetings;
}

orbit_light_t orbit_sample(const orbit_effect_t *effect, unsigned ring, uint16_t angle)
{
    const uint16_t head = effect->head[ring];
    const uint16_t behind = STEPS[ring] > 0 ? (uint16_t)(head - angle) : (uint16_t)(angle - head);
    const unsigned head_radius = HEAD_RADIUS + 3 * (unsigned)effect->sound + 2 * (unsigned)effect->accent;
    const unsigned trail_length = TRAIL_LENGTH + 31 * (unsigned)effect->sound + 13 * (unsigned)effect->accent;
    const unsigned point = light_falloff(angle_distance(head, angle), head_radius);
    const unsigned tail = light_falloff(behind, trail_length);
    unsigned white = point / 3 + point * effect->accent / 320;

    for (unsigned n = 0; n < ORBIT_CROSSINGS; ++n) {
        const orbit_junction_t c = ORBIT_JUNCTIONS[n];
        if (effect->flare[n] > 0 && (ring == c.shared_ring || ring == c.other_ring)) {
            const uint16_t center = ring == c.shared_ring ? c.shared_angle : c.other_angle;
            white += effect->flare[n] * light_falloff(angle_distance(angle, center), FLASH_RADIUS) / 255;
        }
    }
    return (orbit_light_t){.trail = tail > point ? tail : point, .white = white > 255 ? 255 : white};
}
