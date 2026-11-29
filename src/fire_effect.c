#include "fire_effect.h"

#include <math.h>

#include "effect_tuning.h"

static uint32_t random_value(fire_effect_t *fire)
{
    uint32_t value = fire->random_state;
    value ^= value << 13;
    value ^= value >> 17;
    value ^= value << 5;
    fire->random_state = value;
    return value;
}

void fire_reset(fire_effect_t *fire, uint32_t seed)
{
    *fire = (fire_effect_t){.random_state = seed == 0 ? 1 : seed};
    for (unsigned column = 0; column < FIRE_COLUMNS; ++column) {
        for (unsigned row = 0; row < 10; ++row) {
            fire->heat[column][row] = (uint8_t)(72 - row * 6 + random_value(fire) % 27);
        }
    }
}

void fire_accent(fire_effect_t *fire, uint8_t strength)
{
    fire->burst = fmaxf(fire->burst, strength / 64.0f);
}

uint8_t fire_activity(const fire_effect_t *fire)
{
    return (uint8_t)(255.0f * fire->sound + 0.5f);
}

static unsigned interpolate(int quiet, int loud, uint8_t sound)
{
    return quiet + (loud - quiet) * sound / 255;
}

void fire_tick(fire_effect_t *fire, uint8_t sound)
{
    const float level = fmaxf(0.0f, (sound / 255.0f - 0.04f) / 0.96f);
    const float target = fminf(1.0f, fmaxf(level, fire->burst) * TUNING(FIRE_SOUND_GAIN));
    fire->burst *= 0.68f;
    fire->sound = target + 0.83f * fmaxf(0.0f, fire->sound - target);
    if (fire->sound < 0.01f) {
        fire->sound = 0.0f;
    }
    const uint8_t activity = fire_activity(fire);
    const unsigned cooling = interpolate(TUNING(FIRE_IDLE_COOLING), TUNING(FIRE_SOUND_COOLING), activity);
    const unsigned spark_chance = interpolate(TUNING(FIRE_IDLE_SPARKS), TUNING(FIRE_SOUND_SPARKS), activity);
    const unsigned fuel = interpolate(TUNING(FIRE_IDLE_FUEL), TUNING(FIRE_SOUND_FUEL), activity);
    const unsigned spark_height = TUNING(FIRE_SPARK_HEIGHT);
    const unsigned spark_variation = TUNING(FIRE_SPARK_VARIATION);
    const unsigned spark_heat = TUNING(FIRE_SPARK_HEAT);

    for (unsigned column = 0; column < FIRE_COLUMNS; ++column) {
        uint8_t *cells = fire->heat[column];
        for (unsigned row = 0; row < FIRE_ROWS; ++row) {
            const unsigned loss = random_value(fire) % cooling;
            cells[row] = cells[row] > loss ? cells[row] - loss : 0;
        }

        // Read lower cells before replacing them, so heat moves upward one frame at a time.
        for (unsigned row = FIRE_ROWS - 1; row >= 2; --row) {
            cells[row] = (uint8_t)((cells[row] + cells[row - 1] + 2 * cells[row - 2]) / 4);
        }
        if (cells[0] < fuel) {
            cells[0] = (uint8_t)fuel;
        }
        if (cells[1] < fuel / 2) {
            cells[1] = (uint8_t)(fuel / 2);
        }
        if (random_value(fire) % 256 < spark_chance) {
            const unsigned row = random_value(fire) % spark_height;
            const unsigned spark = spark_heat + random_value(fire) % spark_variation;
            const unsigned heat = cells[row] + spark;
            cells[row] = heat > 255 ? 255 : (uint8_t)heat;
        }
    }
}

static unsigned sample_heat(const fire_effect_t *fire, uint8_t across, unsigned height)
{
    const unsigned x = (unsigned)across * FIRE_COLUMNS;
    const unsigned column = x / 256;
    const unsigned next_column = (column + 1) % FIRE_COLUMNS;
    const unsigned x_fraction = x % 256;
    const unsigned y = (unsigned)height * (FIRE_ROWS - 1);
    const unsigned row = y / 255;
    const unsigned next_row = row < FIRE_ROWS - 1 ? row + 1 : row;
    const unsigned y_fraction = y % 255;

    const unsigned bottom = (fire->heat[column][row] * (256 - x_fraction) +
                             fire->heat[next_column][row] * x_fraction) / 256;
    const unsigned top = (fire->heat[column][next_row] * (256 - x_fraction) +
                          fire->heat[next_column][next_row] * x_fraction) / 256;
    return (bottom * (255 - y_fraction) + top * y_fraction) / 255;
}

uint8_t fire_sample(const fire_effect_t *fire, uint8_t across, uint8_t height)
{
    const float idle_height = TUNING(FIRE_IDLE_HEIGHT);
    const float ceiling = 2.55f * (idle_height + (TUNING(FIRE_SOUND_HEIGHT) - idle_height) * fire->sound);
    if (ceiling <= 0.0f || height > ceiling) {
        return 0;
    }
    const float relative_height = height / ceiling;
    const unsigned sample_height = fminf(255.0f, relative_height * 96.0f / TUNING(FIRE_HEIGHT_SCALE));
    const float texture = sample_heat(fire, across, sample_height) * (1.0f - 0.72f * relative_height * relative_height);
    // Stretch a warm core with the envelope so that even a short burst reaches the tip.
    const float core = TUNING(FIRE_SOUND_FUEL) * fire->sound * (1.0f - 0.62f * relative_height);
    return (uint8_t)fminf(255.0f, texture + core);
}
