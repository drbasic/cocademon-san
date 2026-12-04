#include "effect_config.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "ota.h"

enum { CONFIG_VERSION = 1, DEFAULT_PERCENT = 100, ORBITS_IDLE_PERCENT = 10, FIRE_IDLE_BRIGHTNESS = 35 };

_Static_assert(sizeof(effect_config_t) == 8, "Config version 1 has eight byte fields");

static const char COMMANDS[] = EFFECT_CONFIG_COMMANDS;
static const char NAMESPACE[] = "effect_config";
static const char KEY[] = "settings";
static portMUX_TYPE config_lock = portMUX_INITIALIZER_UNLOCKED;
static effect_config_t active[EFFECT_CONFIG_COUNT];
static unsigned revision;

static bool valid(char effect, const effect_config_t *config)
{
    const unsigned idle_minimum = effect == 'o' ? 5 : 25;
    return config->idle_brightness <= 200 && config->sound_brightness <= 200 &&
           config->idle_speed >= idle_minimum && config->idle_speed <= 200 &&
           config->sound_speed >= 25 && config->sound_speed <= 200 && config->accent <= 200 &&
           config->red <= 200 && config->green <= 200 && config->blue <= 200;
}

static bool decode(const uint8_t *data, size_t size, effect_config_t *configs)
{
    if (!effect_config_profile_size(size) || data[0] != CONFIG_VERSION) {
        return false;
    }
    const unsigned count = (size - 1) / EFFECT_CONFIG_RECORD_BYTES;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *record = data + 1 + i * EFFECT_CONFIG_RECORD_BYTES;
        memcpy(&configs[i], record + 1, sizeof(configs[i]));
        if (record[0] != COMMANDS[i] || !valid(COMMANDS[i], &configs[i])) {
            return false;
        }
    }
    return true;
}

static void encode(const effect_config_t *configs, uint8_t data[EFFECT_CONFIG_BYTES])
{
    data[0] = CONFIG_VERSION;
    for (unsigned i = 0; i < EFFECT_CONFIG_COUNT; ++i) {
        uint8_t *record = data + 1 + i * EFFECT_CONFIG_RECORD_BYTES;
        record[0] = COMMANDS[i];
        memcpy(record + 1, &configs[i], sizeof(configs[i]));
    }
}

void effect_config_load(void)
{
    memset(active, DEFAULT_PERCENT, sizeof(active));
    active[strchr(COMMANDS, 'o') - COMMANDS].idle_speed = ORBITS_IDLE_PERCENT;
    active[strchr(COMMANDS, 'f') - COMMANDS].idle_brightness = FIRE_IDLE_BRIGHTNESS;
    nvs_handle_t handle;
    esp_err_t result = nvs_open(NAMESPACE, NVS_READONLY, &handle);
    if (result == ESP_OK) {
        uint8_t data[EFFECT_CONFIG_BYTES];
        effect_config_t stored[EFFECT_CONFIG_COUNT];
        size_t size = sizeof(data);
        result = nvs_get_blob(handle, KEY, data, &size);
        nvs_close(handle);
        memcpy(stored, active, sizeof(stored));
        // Old profiles may end with the retired effect. Keep the preceding settings.
        if (result == ESP_OK && size == EFFECT_CONFIG_BYTES && data[size - EFFECT_CONFIG_RECORD_BYTES] == 'K') {
            size -= EFFECT_CONFIG_RECORD_BYTES;
        }
        if (result == ESP_OK && decode(data, size, stored)) {
            memcpy(active, stored, sizeof(active));
            return;
        }
    }
    if (result != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(NAMESPACE, "Settings unavailable or invalid, using defaults (%s)", esp_err_to_name(result));
    }
}

unsigned effect_config_get(unsigned index, effect_config_t *config)
{
    portENTER_CRITICAL(&config_lock);
    *config = active[index];
    const unsigned current_revision = revision;
    portEXIT_CRITICAL(&config_lock);
    return current_revision;
}

void effect_config_read(uint8_t data[EFFECT_CONFIG_BYTES])
{
    portENTER_CRITICAL(&config_lock);
    encode(active, data);
    portEXIT_CRITICAL(&config_lock);
}

static esp_err_t save(const effect_config_t *configs)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(NAMESPACE, NVS_READWRITE, &handle);
    if (result == ESP_OK) {
        uint8_t data[EFFECT_CONFIG_BYTES];
        encode(configs, data);
        result = nvs_set_blob(handle, KEY, data, sizeof(data));
        if (result == ESP_OK) {
            result = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    return result;
}

esp_err_t effect_config_write(const uint8_t *data, size_t size)
{
    // The OTA lock also serializes concurrent writers and avoids NVS writes during updates.
    if (!ota_try_claim()) {
        return ESP_ERR_INVALID_STATE;
    }
    effect_config_t configs[EFFECT_CONFIG_COUNT];
    // A full profile from before the new effect keeps its current settings.
    memcpy(configs, active, sizeof(configs));
    if (size == EFFECT_CONFIG_PATCH_BYTES && data[0] == CONFIG_VERSION && data[1] && data[2]) {
        const char *command = strchr(COMMANDS, data[1]);
        if (command == NULL) {
            ota_release();
            return ESP_ERR_INVALID_ARG;
        }
        uint8_t *fields = (uint8_t *)&configs[command - COMMANDS];
        for (unsigned field = 0; field < sizeof(effect_config_t); ++field) {
            if (data[2] & (1u << field)) {
                fields[field] = data[3 + field];
            }
        }
        if (!valid(*command, &configs[command - COMMANDS])) {
            ota_release();
            return ESP_ERR_INVALID_ARG;
        }
    } else if (!decode(data, size, configs)) {
        ota_release();
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t result = ESP_OK;
    if (memcmp(configs, active, sizeof(configs)) != 0) {
        result = save(configs);
        if (result == ESP_OK) {
            portENTER_CRITICAL(&config_lock);
            memcpy(active, configs, sizeof(active));
            ++revision;
            portEXIT_CRITICAL(&config_lock);
        } else {
            ESP_LOGE(NAMESPACE, "Could not save settings: %s", esp_err_to_name(result));
        }
    }
    ota_release();
    return result;
}
