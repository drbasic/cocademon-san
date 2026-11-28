#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t ota_start(void);
bool ota_try_claim(void);
void ota_release(void);
void ota_confirm_running(void);
