#include "spatial_effect.h"

#include <math.h>
#include <stdbool.h>

#include "effect_tuning.h"
#include "orbit_effect.h"
#include "ring_angles.h"

#define TURN 6.28318530718f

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
    effect->pulses[slot].position = -0.87f - TUNING(AURORA_PULSE_WIDTH);
    // The acoustic peak detector reports accents in the range 16–64.
    effect->pulses[slot].strength = fminf(1.0f,
        TUNING(AURORA_ACCENT_BASE) + TUNING(AURORA_ACCENT_GAIN) * strength / 64.0f);
    effect->next_pulse = (slot + 1) % AURORA_PULSES;
}

void aurora_tick(aurora_effect_t *effect, uint8_t sound)
{
    const float target = sound / 255.0f;
    effect->sound += (target - effect->sound) *
                     (target > effect->sound ? TUNING(AURORA_ATTACK) : TUNING(AURORA_RELEASE));
    effect->phase += TUNING(AURORA_IDLE_STEP) + TUNING(AURORA_SOUND_STEP) * effect->sound;
    if (effect->phase >= TURN) {
        effect->phase -= TURN;
    }
    for (unsigned slot = 0; slot < AURORA_PULSES; ++slot) {
        effect->pulses[slot].position += TUNING(AURORA_PULSE_SPEED);
        if (effect->pulses[slot].position > 1.04f + TUNING(AURORA_PULSE_WIDTH)) {
            effect->pulses[slot].strength = 0.0f;
        }
    }
}

static float band(float distance, float inverse_width)
{
    const float level = 1.0f - fabsf(distance) * inverse_width;
    if (level <= 0.0f) {
        return 0.0f;
    }
    return level * level * (3.0f - 2.0f * level);
}

void aurora_render(const aurora_effect_t *effect, unsigned ring, ws2815_pixel_t *pixels, unsigned count)
{
    const float dx = cosf(effect->phase);
    const float dy = sinf(effect->phase);
    const float width = TUNING(AURORA_BAND_WIDTH) + TUNING(AURORA_SOUND_WIDTH) * effect->sound;
    const float green_width = 1.0f / width;
    const float violet_width = 1.0f / (width + TUNING(AURORA_VIOLET_WIDTH));
    const float pulse_width = 1.0f / TUNING(AURORA_PULSE_WIDTH);
    const float quiet_glow = TUNING(AURORA_IDLE_GLOW);
    const float ambient = quiet_glow + (1.0f - quiet_glow) * effect->sound;
    const float white_peak = TUNING(AURORA_WHITE_PEAK);
    unsigned active[AURORA_PULSES];
    unsigned active_count = 0;
    for (unsigned slot = 0; slot < AURORA_PULSES; ++slot) {
        if (effect->pulses[slot].strength > 0.0f) {
            active[active_count++] = slot;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        const spatial_point_t point = coordinates[ring][i];
        const float along = dx * point.x + dy * point.y;
        const float green = band(0.78f * along + 0.55f * point.z - 0.26f, green_width);
        const float violet = band(0.62f * along - 0.62f * point.z + 0.28f, violet_width);
        float accent = 0.0f;
        if (active_count > 0) {
            const float wave_axis = 0.45f * point.x - 0.35f * point.y + 0.82f * point.z;
            for (unsigned index = 0; index < active_count; ++index) {
                const unsigned slot = active[index];
                const float front = band(wave_axis - effect->pulses[slot].position, pulse_width);
                accent = fmaxf(accent, effect->pulses[slot].strength * front);
            }
        }
        const float base = (1.0f - accent) * ambient;
        const float white = white_peak * accent;
        // The installed RGB channel order swaps red and green.
        pixels[i] = (ws2815_pixel_t){
            .red = (uint8_t)(base * (2.0f + 14.0f * green) + white),
            .green = (uint8_t)(base * (2.0f + 15.0f * violet) + white),
            .blue = (uint8_t)(base * (5.0f + 6.0f * green + 13.0f * violet) + white),
        };
    }
}

void tilted_ring_reset(tilted_ring_effect_t *effect)
{
    *effect = (tilted_ring_effect_t){.phase = 0.45f, .tilt = TUNING(RING_QUIET_TILT) * (TURN / 360.0f)};
    init_coordinates();
}

void tilted_ring_accent(tilted_ring_effect_t *effect, uint8_t strength)
{
    const float impulse = TUNING(RING_BOOST_BASE) + TUNING(RING_BOOST_GAIN) * strength / 64.0f;
    effect->boost = fminf(1.0f, effect->boost + impulse);
}

void tilted_ring_tick(tilted_ring_effect_t *effect, uint8_t sound)
{
    const float target = sound / 255.0f;
    effect->sound += (target - effect->sound) *
                     (target > effect->sound ? TUNING(RING_ATTACK) : TUNING(RING_RELEASE));
    effect->phase += TUNING(RING_IDLE_STEP) + TUNING(RING_SOUND_STEP) * effect->sound +
                     TUNING(RING_BOOST_STEP) * effect->boost;
    if (effect->phase >= TURN) {
        effect->phase -= TURN;
    }
    effect->boost *= TUNING(RING_BOOST_HOLD);
    const float tilt_drive = fmaxf(effect->sound, TUNING(RING_CLAP_TILT) * effect->boost);
    const float quiet_tilt = TUNING(RING_QUIET_TILT);
    const float desired_tilt = (quiet_tilt + (TUNING(RING_SOUND_TILT) - quiet_tilt) * tilt_drive) * (TURN / 360.0f);
    effect->tilt += (desired_tilt - effect->tilt) * TUNING(RING_TILT_RESPONSE);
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
    const float quiet_glow = TUNING(RING_IDLE_GLOW);
    const float ambient = quiet_glow + (1.0f - quiet_glow) * fmaxf(effect->sound, effect->boost);
    const float flash_peak = TUNING(RING_FLASH_PEAK) * effect->boost * effect->boost;
    const float line_width = 1.0f / TUNING(RING_WIDTH);
    const float trail_width = 1.0f / TUNING(RING_TRAIL_WIDTH);
    for (unsigned i = 0; i < count; ++i) {
        const spatial_point_t point = coordinates[ring][i];
        const float line = band(x * point.x + y * point.y + z * point.z, line_width);
        const float trail = (1.0f - line) *
            band(trail_x * point.x + trail_y * point.y + z * point.z, trail_width);
        const float sheen = 0.5f + 0.5f * point.z;
        const float flash = flash_peak * line;
        pixels[i] = (ws2815_pixel_t){
            .red = (uint8_t)(1.0f + ambient * ((48.0f + 28.0f * sheen) * line + 5.0f * trail) + flash),
            .green = (uint8_t)(1.0f + ambient * (18.0f * line + 23.0f * trail) + flash),
            .blue = (uint8_t)(3.0f + ambient * (97.0f * line + 31.0f * trail) + flash),
        };
    }
}
