#include "ws2815.h"

#include <string.h>

#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"

enum {
    SPI_CLOCK_HZ = 3200000,
    BYTES_PER_COLOR = 4,
    BYTES_PER_PIXEL = 3 * BYTES_PER_COLOR,
    LEADING_BYTES = 4,
    RESET_BYTES = 128,
};

static spi_device_handle_t spi;
static uint8_t *frame;

esp_err_t ws2815_init(const gpio_num_t *pins, size_t pin_count, size_t max_pixels)
{
    uint64_t pin_mask = 0;
    for (size_t i = 0; i < pin_count; ++i) {
        pin_mask |= 1ULL << pins[i];
    }
    const gpio_config_t outputs = {
        .pin_bit_mask = pin_mask,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&outputs));
    for (size_t i = 0; i < pin_count; ++i) {
        ESP_ERROR_CHECK(gpio_set_level(pins[i], 0));
    }

    const size_t frame_bytes = LEADING_BYTES + max_pixels * BYTES_PER_PIXEL + RESET_BYTES;
    frame = heap_caps_calloc(1, frame_bytes, MALLOC_CAP_DMA);
    if (frame == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const spi_bus_config_t bus = {
        .mosi_io_num = pins[0],
        .miso_io_num = -1,
        .sclk_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .data_io_default_level = 0,
        .max_transfer_sz = frame_bytes,
        .flags = SPICOMMON_BUSFLAG_GPIO_PINS | SPICOMMON_BUSFLAG_MOSI,
    };
    const spi_device_interface_config_t device = {
        .clock_speed_hz = SPI_CLOCK_HZ,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    // Leave all strips driven low until their individual transfers.
    esp_rom_gpio_connect_out_signal(pins[0], SIG_GPIO_OUT_IDX, false, false);
    ESP_ERROR_CHECK(spi_bus_add_device(SPI2_HOST, &device, &spi));
    int actual_clock_khz;
    ESP_ERROR_CHECK(spi_device_get_actual_freq(spi, &actual_clock_khz));
    return actual_clock_khz == SPI_CLOCK_HZ / 1000 ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
}

static void encode_color(uint8_t *output, uint8_t color)
{
    // At 3.2 MHz, 1000 and 1110 give 312.5 ns and 937.5 ns high times.
    for (size_t i = 0; i < BYTES_PER_COLOR; ++i) {
        uint8_t high = (color & 0x80) ? 0xe0 : 0x80;
        uint8_t low = (color & 0x40) ? 0x0e : 0x08;
        output[i] = high | low;
        color <<= 2;
    }
}

esp_err_t ws2815_show(gpio_num_t pin, const ws2815_pixel_t *pixels, size_t count)
{
    uint8_t *output = frame + LEADING_BYTES;
    for (size_t i = 0; i < count; ++i) {
        encode_color(output, pixels[i].green);
        encode_color(output + BYTES_PER_COLOR, pixels[i].red);
        encode_color(output + 2 * BYTES_PER_COLOR, pixels[i].blue);
        output += BYTES_PER_PIXEL;
    }
    // Send a 320 us low pulse to latch the frame before moving MOSI.
    memset(output, 0, RESET_BYTES);
    spi_transaction_t transaction = {
        .length = (LEADING_BYTES + count * BYTES_PER_PIXEL + RESET_BYTES) * 8,
        .tx_buffer = frame,
    };

    esp_rom_gpio_connect_out_signal(pin, FSPID_OUT_IDX, false, false);
    esp_err_t result = spi_device_transmit(spi, &transaction);
    esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
    return result;
}
