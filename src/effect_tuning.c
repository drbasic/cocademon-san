#include "effect_tuning.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

#include "effect_config.h"
#include "ota.h"

enum { TUNING_VERSION = 1, LETTER_CASE_SIZE = 'z' - 'a' + 1, LETTERS = 2 * LETTER_CASE_SIZE };
#define TUNING_INDEX(effect) ((effect) >= 'a' ? (effect) - 'a' : LETTER_CASE_SIZE + (effect) - 'A')
_Static_assert(sizeof(float) == 4, "BLE tuning uses four-byte floats");

typedef struct {
    float initial;
    float minimum;
    float maximum;
} parameter_t;

static const char NAMESPACE[] = "effect_tuning";
static const parameter_t parameters[LETTERS][EFFECT_TUNING_SLOTS] = {
#define TUNE(effect, slot, symbol, name, value, low, high) [TUNING_INDEX(effect)][slot] = {value, low, high},
#include "effect_tuning.def"
#undef TUNE
};

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static float active[LETTERS][EFFECT_TUNING_SLOTS];
static unsigned revisions[LETTERS];
float effect_tuning_frame[EFFECT_TUNING_SLOTS];

static unsigned supported_mask(unsigned index)
{
    unsigned mask = 0;
    for (unsigned slot = 0; slot < EFFECT_TUNING_SLOTS; ++slot) {
        const parameter_t *parameter = &parameters[index][slot];
        if (parameter->minimum < parameter->maximum) {
            mask |= 1u << slot;
        }
    }
    return mask;
}

static bool decode(unsigned index, const uint8_t *data, size_t size, float *values, bool stored)
{
    if (size != EFFECT_TUNING_BYTES || data[0] != TUNING_VERSION) {
        return false;
    }
    const unsigned packet_mask = data[1] | (unsigned)data[2] << 8;
    const unsigned supported = supported_mask(index);
    if (packet_mask == 0 || (!stored && (packet_mask & ~supported))) {
        return false;
    }
    // A stored profile can include slots retired by a later firmware version.
    const unsigned mask = packet_mask & supported;
    for (unsigned slot = 0; slot < EFFECT_TUNING_SLOTS; ++slot) {
        if (mask & (1u << slot)) {
            const parameter_t *parameter = &parameters[index][slot];
            float value;
            memcpy(&value, data + 3 + slot * sizeof(value), sizeof(value));
            if (!isfinite(value) || value < parameter->minimum || value > parameter->maximum) {
                return false;
            }
            values[slot] = value;
        }
    }
    return true;
}

static void encode(unsigned index, const float *values, uint8_t data[EFFECT_TUNING_BYTES])
{
    const unsigned mask = supported_mask(index);
    data[0] = TUNING_VERSION;
    data[1] = mask;
    data[2] = mask >> 8;
    memcpy(data + 3, values, sizeof(active[0]));
}

void effect_tuning_load(void)
{
    nvs_handle_t handle;
    const bool has_storage = nvs_open(NAMESPACE, NVS_READONLY, &handle) == ESP_OK;
    for (const char *effect = EFFECT_CONFIG_COMMANDS; *effect; ++effect) {
        const unsigned index = TUNING_INDEX(*effect);
        for (unsigned slot = 0; slot < EFFECT_TUNING_SLOTS; ++slot) {
            active[index][slot] = parameters[index][slot].initial;
        }
        if (has_storage) {
            uint8_t data[EFFECT_TUNING_BYTES];
            size_t size = sizeof(data);
            char key[] = {*effect, '\0'};
            if (nvs_get_blob(handle, key, data, &size) == ESP_OK) {
                float values[EFFECT_TUNING_SLOTS];
                memcpy(values, active[index], sizeof(values));
                if (decode(index, data, size, values, true)) {
                    memcpy(active[index], values, sizeof(values));
                } else {
                    ESP_LOGW(NAMESPACE, "Invalid stored parameters for %c", *effect);
                }
            }
        }
    }
    if (has_storage) {
        nvs_close(handle);
    }
}

bool effect_tuning_select(char effect)
{
    static char selected;
    static unsigned selected_revision;
    const unsigned index = TUNING_INDEX(effect);
    portENTER_CRITICAL(&lock);
    const bool changed = selected != effect || selected_revision != revisions[index];
    if (changed) {
        memcpy(effect_tuning_frame, active[index], sizeof(effect_tuning_frame));
        selected = effect;
        selected_revision = revisions[index];
    }
    portEXIT_CRITICAL(&lock);
    return changed;
}

void effect_tuning_read(char effect, uint8_t data[EFFECT_TUNING_BYTES])
{
    const unsigned index = TUNING_INDEX(effect);
    portENTER_CRITICAL(&lock);
    encode(index, active[index], data);
    portEXIT_CRITICAL(&lock);
}

static esp_err_t save(char effect, const float *values)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        char key[] = {effect, '\0'};
        uint8_t data[EFFECT_TUNING_BYTES];
        encode(TUNING_INDEX(effect), values, data);
        result = nvs_set_blob(handle, key, data, sizeof(data));
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return result;
}

esp_err_t effect_tuning_write(char effect, const uint8_t *data, size_t size)
{
    if (!ota_try_claim()) {
        return ESP_ERR_INVALID_STATE;
    }
    const unsigned index = TUNING_INDEX(effect);
    float values[EFFECT_TUNING_SLOTS];
    memcpy(values, active[index], sizeof(values));
    esp_err_t result = ESP_OK;
    if (!decode(index, data, size, values, false)) {
        result = ESP_ERR_INVALID_ARG;
    } else if (memcmp(values, active[index], sizeof(values)) != 0) {
        result = save(effect, values);
        if (result == ESP_OK) {
            portENTER_CRITICAL(&lock);
            memcpy(active[index], values, sizeof(values));
            ++revisions[index];
            portEXIT_CRITICAL(&lock);
        }
    }
    ota_release();
    return result;
}
