#pragma once

#include <stdint.h>

int ble_ota_register(void);
void ble_ota_disconnect(uint16_t connection);
