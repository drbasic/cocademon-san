#include "spatial_effect.h"

#include <math.h>
#include <stdbool.h>

#include "orbit_effect.h"
#include "ring_angles.h"

#define TURN 6.28318530718f
#define MIN_RING_TILT (TURN * 25.0f / 360.0f)
#define MAX_RING_TILT (TURN * 70.0f / 360.0f)

static spatial_point_t coordinates[3][200];
static bool coordinates_ready;

static spatial_point_t point_on_ring(unsigned ring, uint16_t angle)
{
    const float radians = angle * (TURN / 65536.0f);
    const float cosine = cosf(radians);
    const float sine = sinf(radians);
    if (ring == 0) {
        return (spatial_point_t){0.0f, cosine, sine};
    }
    if (ring == 1) {
        return (spatial_point_t){sine, 0.0f, cosine};
    }
    return (spatial_point_t){cosine, sine, 0.0f};
}

static void init_coordinates(void)
{
    if (coordinates_ready) {
        return;
    }
    for (unsigned ring = 0; ring < 3; ++ring) {
        for (unsigned pixel = 0; pixel < 200; ++pixel) {
            coordinates[ring][pixel] = point_on_ring(ring, RING_ANGLES[ring][pixel]);
        }
    }
    for (unsigned i = 0; i < ORBIT_CROSSINGS; ++i) {
        const orbit_junction_t junction = ORBIT_JUNCTIONS[i];
        coordinates[junction.shared_ring][junction.shared_pixel] =
            point_on_ring(junction.shared_ring, junction.shared_angle);
    }
    coordinates_ready = true;
}

const spatial_point_t *spatial_ring_points(unsigned ring)
{
    init_coordinates();
    return coordinates[ring];
}

void aurora_reset(aurora_effect_t *effect)
{
    *effect = (aurora_effect_t){0};
    init_coordinates();
}

void aurora_accent(aurora_effect_t *effect, uint8_t strength)
{
    const unsigned slot = effect->next_pulse;
    effect->pulses[slot].position = -1.18f;
    // The acoustic peak detector reports accents in the range 16–64.
    effect->pulses[slot].strength = 0.65f + 0.35f * fminf(1.0f, strength / 64.0f);
    effect->next_pulse = (slot + 1) % AURORA_PULSES;
}

void aurora_tick(aurora_effect_t *effect, uint8_t sound)
{
    const float target = sound / 255.0f;
    effect->sound += (target - effect->sound) * (target > effect->sound ? 0.38f : 0.10f);
    effect->phase += 0.011f + 0.105f * effect->sound;
    if (effect->phase >= TURN) {
        effect->phase -= TURN;
    }
    for (unsigned slot = 0; slot < AURORA_PULSES; ++slot) {
        effect->pulses[slot].position += 0.14f;
        if (effect->pulses[slot].position > 1.35f) {
            effect->pulses[slot].strength = 0.0f;
        }
    }
}

static float band(float distance, float width)
{
    const float level = fmaxf(0.0f, 1.0f - fabsf(distance) / width);
    return level * level * (3.0f - 2.0f * level);
}

void aurora_render(const aurora_effect_t *effect, unsigned ring, ws2815_pixel_t *pixels, unsigned count)
{
    const float dx = cosf(effect->phase);
    const float dy = sinf(effect->phase);
    const float width = 0.36f + 0.18f * effect->sound;
    const float ambient = 0.24f + 0.76f * effect->sound;
    const float white_peak = 110.0f;
    for (unsigned i = 0; i < count; ++i) {
        const spatial_point_t point = coordinates[ring][i];
        const float along = dx * point.x + dy * point.y;
        const float green = band(0.78f * along + 0.55f * point.z - 0.26f, width);
        const float violet = band(0.62f * along - 0.62f * point.z + 0.28f, width + 0.10f);
        const float wave_axis = 0.45f * point.x - 0.35f * point.y + 0.82f * point.z;
        float accent = 0.0f;
        for (unsigned slot = 0; slot < AURORA_PULSES; ++slot) {
            const float front = band(wave_axis - effect->pulses[slot].position, 0.31f);
            accent = fmaxf(accent, effect->pulses[slot].strength * front);
        }
        // The installed RGB channel order swaps red and green.
        pixels[i] = (ws2815_pixel_t){
            .red = (uint8_t)((1.0f - accent) * ambient * (2.0f + 14.0f * green) + white_peak * accent),
            .green = (uint8_t)((1.0f - accent) * ambient * (2.0f + 15.0f * violet) + white_peak * accent),
            .blue = (uint8_t)((1.0f - accent) * ambient * (5.0f + 6.0f * green + 13.0f * violet) + white_peak * accent),
        };
    }
}

void tilted_ring_reset(tilted_ring_effect_t *effect)
{
    *effect = (tilted_ring_effect_t){.phase = 0.45f, .tilt = MIN_RING_TILT};
    init_coordinates();
}

void tilted_ring_accent(tilted_ring_effect_t *effect, uint8_t strength)
{
    const float impulse = 0.43f + 0.30f * fminf(1.0f, strength / 64.0f);
    effect->boost = fminf(1.0f, effect->boost + impulse);
}

void tilted_ring_tick(tilted_ring_effect_t *effect, uint8_t sound)
{
    effect->phase += 0.049f + 0.25f * effect->boost;
    if (effect->phase >= TURN) {
        effect->phase -= TURN;
    }
    effect->boost *= 0.94f;
    const float desired_tilt = MIN_RING_TILT + (MAX_RING_TILT - MIN_RING_TILT) * (sound / 255.0f);
    effect->tilt += (desired_tilt - effect->tilt) * 0.065f;
}

void tilted_ring_render(const tilted_ring_effect_t *effect, unsigned ring,
                        ws2815_pixel_t *pixels, unsigned count)
{
    const float horizontal = sinf(effect->tilt);
    const float z = cosf(effect->tilt);
    const float x = horizontal * cosf(effect->phase);
    const float y = horizontal * sinf(effect->phase);
    const float lag = 0.13f + 0.20f * effect->boost;
    const float trail_x = horizontal * cosf(effect->phase - lag);
    const float trail_y = horizontal * sinf(effect->phase - lag);
    for (unsigned i = 0; i < count; ++i) {
        const spatial_point_t point = coordinates[ring][i];
        const float line = band(x * point.x + y * point.y + z * point.z, 0.135f);
        const float trail = (1.0f - line) *
            band(trail_x * point.x + trail_y * point.y + z * point.z, 0.177f);
        const float sheen = 0.5f + 0.5f * point.z;
        pixels[i] = (ws2815_pixel_t){
            .red = (uint8_t)(1.0f + (48.0f + 28.0f * sheen) * line + 5.0f * trail),
            .green = (uint8_t)(1.0f + (18.0f + 20.0f * effect->boost) * line + 23.0f * trail),
            .blue = (uint8_t)(3.0f + 97.0f * line + 31.0f * trail),
        };
    }
}
