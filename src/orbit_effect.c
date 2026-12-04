#include "orbit_effect.h"

#include <stdbool.h>

#include "effect_tuning.h"

enum {
    QUARTER_TURN = 16384,
    HALF_TURN = 32768,
};

static const unsigned STEP_SETTINGS[ORBIT_COUNT] = {
    TUNE_ORBITS_RING1_STEP, TUNE_ORBITS_RING2_STEP, TUNE_ORBITS_RING3_STEP,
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
    const unsigned strength = TUNING(ORBITS_ACCENT_BASE) + TUNING(ORBITS_ACCENT_GAIN) * brightness;
    const uint8_t accent = strength > 255 ? 255 : (uint8_t)strength;
    if (accent > effect->accent) {
        effect->accent = accent;
    }
}

void orbit_tick(orbit_effect_t *effect, uint8_t sound, unsigned idle_speed, unsigned sound_speed)
{
    effect->sound = sound;
    const unsigned impulse = effect->accent * TUNING(ORBITS_CLAP_ACCELERATION) / 100;
    unsigned motion = impulse > sound ? impulse : sound;
    if (motion > 255) {
        motion = 255;
    }
    const float speed_percent = idle_speed + ((float)sound_speed - idle_speed) * motion / 255.0f;
    const float acceleration = 1.0f + TUNING(ORBITS_ACCELERATION) * motion / 25600.0f;
    const unsigned accent_decay = TUNING(ORBITS_ACCENT_DECAY);
    effect->accent = effect->accent > accent_decay ? effect->accent - accent_decay : 0;
    for (unsigned ring = 0; ring < ORBIT_COUNT; ++ring) {
        const int step = effect_tuning_frame[STEP_SETTINGS[ring]] * speed_percent / 100.0f * acceleration;
        effect->head[ring] = (uint16_t)(effect->head[ring] + (ring == 1 ? -step : step));
    }
    uint8_t meetings = 0;
    const unsigned meeting_radius = TUNING(ORBITS_MEETING_RADIUS);
    const unsigned flare_decay = TUNING(ORBITS_FLARE_DECAY);
    for (unsigned n = 0; n < ORBIT_CROSSINGS; ++n) {
        const orbit_junction_t c = ORBIT_JUNCTIONS[n];
        const uint8_t bit = (uint8_t)(1u << n);
        const bool meeting = angle_distance(effect->head[c.shared_ring], c.shared_angle) < meeting_radius &&
                             angle_distance(effect->head[c.other_ring], c.other_angle) < meeting_radius;
        effect->flare[n] = effect->flare[n] > flare_decay ? effect->flare[n] - flare_decay : 0;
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
    const uint16_t behind = ring == 1 ? (uint16_t)(angle - head) : (uint16_t)(head - angle);
    const unsigned head_radius = TUNING(ORBITS_HEAD_RADIUS) + TUNING(ORBITS_SOUND_HEAD) * effect->sound +
                                 2 * (unsigned)effect->accent;
    const unsigned trail_length = TUNING(ORBITS_TRAIL_LENGTH) + TUNING(ORBITS_SOUND_TRAIL) * effect->sound +
                                  TUNING(ORBITS_ACCENT_TRAIL) * effect->accent;
    const unsigned point = light_falloff(angle_distance(head, angle), head_radius);
    const unsigned tail = light_falloff(behind, trail_length);
    unsigned white = point / 3 + point * effect->accent / 320;

    for (unsigned n = 0; n < ORBIT_CROSSINGS; ++n) {
        const orbit_junction_t c = ORBIT_JUNCTIONS[n];
        if (effect->flare[n] > 0 && (ring == c.shared_ring || ring == c.other_ring)) {
            const uint16_t center = ring == c.shared_ring ? c.shared_angle : c.other_angle;
            white += effect->flare[n] * light_falloff(angle_distance(angle, center), TUNING(ORBITS_FLARE_RADIUS)) / 255;
        }
    }
    return (orbit_light_t){.trail = tail > point ? tail : point, .white = white > 255 ? 255 : white};
}
