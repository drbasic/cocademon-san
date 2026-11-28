#include "fire_effect.h"

#include <string.h>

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
    memset(fire->heat, 0, sizeof(fire->heat));
    fire->random_state = seed == 0 ? 1 : seed;
    for (unsigned column = 0; column < FIRE_COLUMNS; ++column) {
        for (unsigned row = 0; row < 10; ++row) {
            fire->heat[column][row] = (uint8_t)(72 - row * 6 + random_value(fire) % 27);
        }
    }
}

void fire_tick(fire_effect_t *fire, uint8_t sound)
{
    const unsigned cooling = 31 - 20 * (unsigned)sound / 255;
    const unsigned spark_chance = 84 + 154 * (unsigned)sound / 255;
    const unsigned fuel = 58 + 106 * (unsigned)sound / 255;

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
            const unsigned row = random_value(fire) % 6;
            const unsigned spark = 126 + random_value(fire) % 100;
            const unsigned heat = cells[row] + spark;
            cells[row] = heat > 255 ? 255 : (uint8_t)heat;
        }
    }
}

uint8_t fire_sample(const fire_effect_t *fire, uint8_t across, uint8_t height)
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
    return (uint8_t)((bottom * (255 - y_fraction) + top * y_fraction) / 255);
}
