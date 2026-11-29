#include "ble_ota.h"

#include <stdbool.h>
#include <string.h>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "host/ble_hs.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "mbedtls/platform_util.h"
#include "ota.h"

#if __has_include("ble_ota_key.local.h")
#include "ble_ota_key.local.h"
#else
#define BLE_OTA_KEY_HEX ""
#endif

enum {
    PROTOCOL_VERSION = 1,
    NONCE_SIZE = 12,
    TAG_SIZE = 16,
    START_HEADER_SIZE = 4 + NONCE_SIZE,
    AAD_SIZE = NONCE_SIZE + START_HEADER_SIZE,
    DATA_HEADER_SIZE = 4,
    MAX_CHUNK_SIZE = 480,
    OP_BEGIN = 1,
    OP_DATA = 2,
    OP_FINISH = 3,
    OP_ABORT = 4,
};

static const char *const TAG = "ble_ota";
static const char AUTH_LABEL[] = "Cocademon BLE OTA begin 1";
static const char IMAGE_LABEL[] = "Cocademon BLE OTA image 1";
static uint8_t root_key[32];
static uint8_t challenge[NONCE_SIZE];
static uint16_t challenge_owner;
static bool challenge_valid;
static bool reboot_pending;
static esp_timer_handle_t reboot_timer;

static struct {
    mbedtls_gcm_context crypto;
    const esp_partition_t *target;
    esp_ota_handle_t writer;
    size_t size;
    size_t received;
    size_t written;
    uint16_t owner;
    bool active;
} transfer;

static uint32_t read_u24(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16);
}

static int hex_digit(char value)
{
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    return -1;
}

static int derive_key(const char *label, const uint8_t aad[AAD_SIZE], uint8_t output[32])
{
    uint8_t input[sizeof(IMAGE_LABEL) + AAD_SIZE];
    const size_t label_length = strlen(label);
    memcpy(input, label, label_length);
    memcpy(input + label_length, aad, AAD_SIZE);
    const mbedtls_md_info_t *sha256 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mbedtls_md_hmac(sha256, root_key, sizeof(root_key), input, label_length + AAD_SIZE, output);
}

static void abort_transfer(void)
{
    esp_ota_abort(transfer.writer);
    mbedtls_gcm_free(&transfer.crypto);
    transfer.active = false;
    ota_release();
}

void ble_ota_disconnect(uint16_t connection)
{
    if (challenge_valid && challenge_owner == connection) {
        challenge_valid = false;
    }
    if (transfer.active && transfer.owner == connection) {
        abort_transfer();
        ESP_LOGW(TAG, "Transfer cancelled after BLE disconnected");
    }
}

static int begin_transfer(uint16_t connection, const uint8_t *packet)
{
    if (transfer.active || reboot_pending) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (!challenge_valid || challenge_owner != connection) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }

    uint8_t aad[AAD_SIZE];
    memcpy(aad, challenge, NONCE_SIZE);
    memcpy(aad + NONCE_SIZE, packet, START_HEADER_SIZE);
    challenge_valid = false;
    uint8_t mac[32];
    if (derive_key(AUTH_LABEL, aad, mac) != 0 ||
        mbedtls_ct_memcmp(mac, packet + START_HEADER_SIZE, TAG_SIZE) != 0) {
        ESP_LOGW(TAG, "Update authentication failed");
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }

    const size_t size = read_u24(packet + 1);
    const esp_partition_t *target = esp_ota_get_next_update_partition(NULL);
    if (target == NULL || size == 0 || size > target->size) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    if (!ota_try_claim()) {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    const esp_err_t opened = esp_ota_begin(target, OTA_WITH_SEQUENTIAL_WRITES, &transfer.writer);
    if (opened != ESP_OK) {
        ESP_LOGE(TAG, "Could not open OTA partition: %s", esp_err_to_name(opened));
        ota_release();
        return BLE_ATT_ERR_UNLIKELY;
    }
    transfer.active = true;
    transfer.owner = connection;
    transfer.target = target;
    transfer.received = 0;
    transfer.written = 0;
    transfer.size = size;
    mbedtls_gcm_init(&transfer.crypto);

    uint8_t image_key[32];
    int result = derive_key(IMAGE_LABEL, aad, image_key);
    if (result == 0) {
        result = mbedtls_gcm_setkey(&transfer.crypto, MBEDTLS_CIPHER_ID_AES, image_key, 256);
    }
    mbedtls_platform_zeroize(image_key, sizeof(image_key));
    if (result == 0) {
        result = mbedtls_gcm_starts(&transfer.crypto, MBEDTLS_GCM_DECRYPT, packet + 4, NONCE_SIZE);
    }
    if (result == 0) {
        result = mbedtls_gcm_update_ad(&transfer.crypto, aad, sizeof(aad));
    }
    if (result != 0) {
        ESP_LOGE(TAG, "Could not initialize image encryption: %d", result);
        abort_transfer();
        return BLE_ATT_ERR_UNLIKELY;
    }
    ota_report_progress(0, size);
    ESP_LOGI(TAG, "Receiving %zu encrypted bytes for %s", size, target->label);
    return 0;
}

static bool write_image_bytes(const uint8_t *bytes, size_t size)
{
    if (size > transfer.size - transfer.written) {
        return false;
    }
    if (size > 0) {
        const esp_err_t result = esp_ota_write(transfer.writer, bytes, size);
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "Could not write OTA image: %s", esp_err_to_name(result));
            return false;
        }
        transfer.written += size;
        ota_report_progress(transfer.written, transfer.size);
    }
    return true;
}

static int receive_data(const uint8_t *packet, size_t length)
{
    const size_t size = length - DATA_HEADER_SIZE;
    if (read_u24(packet + 1) != transfer.received || size > transfer.size - transfer.received) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    uint8_t plain[MAX_CHUNK_SIZE + 16];
    size_t decoded;
    if (mbedtls_gcm_update(&transfer.crypto, packet + DATA_HEADER_SIZE, size,
                           plain, sizeof(plain), &decoded) != 0 || !write_image_bytes(plain, decoded)) {
        abort_transfer();
        return BLE_ATT_ERR_UNLIKELY;
    }
    transfer.received += size;
    return 0;
}

static void reboot(void *arg)
{
    (void)arg;
    esp_restart();
}

static int finish_transfer(const uint8_t *expected_tag)
{
    if (transfer.received != transfer.size) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    uint8_t tag[TAG_SIZE];
    uint8_t plain[16];
    size_t decoded;
    if (mbedtls_gcm_finish(&transfer.crypto, plain, sizeof(plain), &decoded, tag, sizeof(tag)) != 0 ||
        mbedtls_ct_memcmp(tag, expected_tag, TAG_SIZE) != 0 || !write_image_bytes(plain, decoded) ||
        transfer.written != transfer.size) {
        ESP_LOGW(TAG, "Image authentication failed");
        abort_transfer();
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }

    const esp_err_t checked = esp_ota_end(transfer.writer);
    mbedtls_gcm_free(&transfer.crypto);
    transfer.active = false;
    if (checked != ESP_OK) {
        ESP_LOGE(TAG, "Invalid OTA image: %s", esp_err_to_name(checked));
        ota_release();
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    const esp_err_t selected = esp_ota_set_boot_partition(transfer.target);
    if (selected != ESP_OK) {
        ESP_LOGE(TAG, "Could not select OTA partition: %s", esp_err_to_name(selected));
        ota_release();
        return BLE_ATT_ERR_UNLIKELY;
    }
    reboot_pending = true;
    ota_report_complete();
    ESP_LOGI(TAG, "Image verified, booting %s", transfer.target->label);
    if (esp_timer_start_once(reboot_timer, 700000) != ESP_OK) {
        esp_restart();
    }
    return 0;
}

static int read_status(uint16_t connection, struct os_mbuf *output)
{
    if (!challenge_valid || challenge_owner != connection) {
        esp_fill_random(challenge, sizeof(challenge));
        challenge_owner = connection;
        challenge_valid = true;
    }
    const esp_partition_t *running = esp_ota_get_running_partition();
    const uint32_t address = running->address;
    esp_ota_img_states_t state;
    const bool confirmed = esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_VALID;
    uint8_t reply[6 + NONCE_SIZE] = {
        PROTOCOL_VERSION, (uint8_t)address, (uint8_t)(address >> 8),
        (uint8_t)(address >> 16), (uint8_t)(address >> 24), confirmed,
    };
    memcpy(reply + 6, challenge, sizeof(challenge));
    return os_mbuf_append(output, reply, sizeof(reply)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int access_firmware(uint16_t connection, uint16_t attribute,
                           struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)attribute;
    (void)arg;
    if (access->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        return read_status(connection, access->om);
    }
    uint8_t packet[DATA_HEADER_SIZE + MAX_CHUNK_SIZE];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(access->om, packet, sizeof(packet), &length) != 0 || length < 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (packet[0] == OP_BEGIN) {
        if (length != START_HEADER_SIZE + TAG_SIZE) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        return begin_transfer(connection, packet);
    }
    if (!transfer.active || transfer.owner != connection) {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    switch (packet[0]) {
        case OP_DATA:
            return length > DATA_HEADER_SIZE ? receive_data(packet, length) : BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        case OP_FINISH:
            return length == 1 + TAG_SIZE ? finish_transfer(packet + 1) : BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        case OP_ABORT:
            if (length != 1) {
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            abort_transfer();
            return 0;
        default:
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
}

static int access_stream(uint16_t connection, uint16_t attribute,
                         struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)attribute;
    (void)arg;
    if (!transfer.active || transfer.owner != connection) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    if (access->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        const size_t offset = transfer.received;
        const uint8_t reply[] = {(uint8_t)offset, (uint8_t)(offset >> 8), (uint8_t)(offset >> 16)};
        return os_mbuf_append(access->om, reply, sizeof(reply)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    uint8_t packet[DATA_HEADER_SIZE + MAX_CHUNK_SIZE];
    uint16_t length;
    if (ble_hs_mbuf_to_flat(access->om, packet, sizeof(packet), &length) != 0 ||
        length <= DATA_HEADER_SIZE) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (packet[0] != OP_DATA) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    // receive_data only advances over a contiguous prefix. A duplicate or a
    // packet beyond a missing offset leaves the AES and flash state untouched.
    return receive_data(packet, length);
}

static const ble_uuid128_t SERVICE_UUID = BLE_UUID128_INIT(
    0x01, 0x01, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t FIRMWARE_UUID = BLE_UUID128_INIT(
    0x02, 0x01, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t STREAM_UUID = BLE_UUID128_INIT(
    0x03, 0x01, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SERVICE_UUID.u,
        .characteristics = (const struct ble_gatt_chr_def[]) {
            {.uuid = &FIRMWARE_UUID.u, .access_cb = access_firmware, .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE},
            {.uuid = &STREAM_UUID.u, .access_cb = access_stream,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP},
            {0},
        },
    },
    {0},
};

int ble_ota_register(void)
{
    const char *const key = BLE_OTA_KEY_HEX;
    if (strlen(key) == 0) {
        ESP_LOGW(TAG, "BLE firmware upload disabled because no OTA key is configured");
        return 0;
    }
    if (strlen(key) != 2 * sizeof(root_key)) {
        return BLE_HS_EINVAL;
    }
    for (size_t i = 0; i < sizeof(root_key); ++i) {
        const int hi = hex_digit(key[2 * i]);
        const int lo = hex_digit(key[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return BLE_HS_EINVAL;
        }
        root_key[i] = (uint8_t)((hi << 4) | lo);
    }
    const esp_timer_create_args_t timer = {.callback = reboot, .name = "BLE OTA reboot"};
    if (esp_timer_create(&timer, &reboot_timer) != ESP_OK) {
        return BLE_HS_ENOMEM;
    }
    const int result = ble_gatts_count_cfg(SERVICES);
    return result == 0 ? ble_gatts_add_svcs(SERVICES) : result;
}
