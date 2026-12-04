#include "ota.h"

#include <stdatomic.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *const TAG = "ota";
static SemaphoreHandle_t update_lock;
static atomic_int progress = OTA_PROGRESS_IDLE;

bool ota_try_claim(void)
{
    return xSemaphoreTake(update_lock, 0) == pdTRUE;
}

void ota_release(void)
{
    atomic_store(&progress, OTA_PROGRESS_IDLE);
    xSemaphoreGive(update_lock);
}

int ota_progress(void)
{
    return atomic_load(&progress);
}

void ota_report_progress(size_t written, size_t total)
{
    const unsigned amount = (uint64_t)written * OTA_PROGRESS_FULL / total;
    atomic_store(&progress, amount < OTA_PROGRESS_FULL ? amount : OTA_PROGRESS_FULL - 1);
}

void ota_report_complete(void)
{
    atomic_store(&progress, OTA_PROGRESS_FULL);
}

void ota_confirm_running(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        const esp_err_t result = esp_ota_mark_app_valid_cancel_rollback();
        if (result == ESP_OK) {
            ESP_LOGI(TAG, "Running OTA image confirmed");
        } else {
            ESP_LOGE(TAG, "Could not confirm running OTA image: %s", esp_err_to_name(result));
        }
    }
}

esp_err_t ota_start(void)
{
    update_lock = xSemaphoreCreateBinary();
    if (update_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ota_release();
    return ESP_OK;
}
