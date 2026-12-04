#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

enum { OTA_PROGRESS_IDLE = -1, OTA_PROGRESS_FULL = 1000 };

esp_err_t ota_start(void);
bool ota_try_claim(void);
void ota_release(void);
void ota_confirm_running(void);
int ota_progress(void);
void ota_report_progress(size_t written, size_t total);
void ota_report_complete(void);
