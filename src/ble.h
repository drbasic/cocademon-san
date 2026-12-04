#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

enum { BLE_POINT_MAP_BYTES = 75 };

typedef struct {
    char code;
    uint8_t ring;
    uint8_t pixel;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
} ble_command_t;

esp_err_t ble_start(uint8_t ring_count, uint8_t pixels_per_ring);
void ble_restart(void);
bool ble_take_flash_notice(void);
bool ble_read_command(ble_command_t *command);
void ble_report_point(uint8_t ring, uint8_t pixel, bool movable);
void ble_report_point_map(const uint8_t points[BLE_POINT_MAP_BYTES]);
void ble_report_microphone(uint16_t rms, uint16_t background, uint16_t clap_threshold,
                           bool calibrating, uint8_t clap_count);
void ble_report_sensitivity(uint8_t level, uint8_t levels);
void ble_report_voice(uint16_t raw, uint16_t edge, uint16_t edge_gate, uint8_t spectral_peak,
                      uint8_t level, uint8_t count);
void ble_report_frame(bool overlapped, uint32_t preparation_us, uint32_t transmit_us);
void ble_report_render(bool overlapped, uint32_t render_us);
