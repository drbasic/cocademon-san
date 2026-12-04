#include "ble.h"
#include "ble_ota.h"
#include "effect_config.h"
#include "effect_tuning.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "nvs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "ota.h"
#include "log_history.h"

static const char *const TAG = "ble";
static const char DEVICE_NAME[] = "Cocademon-BLE";
static uint32_t pairing_pin;
static atomic_bool flash_notice;
static atomic_bool restart_pending;
static struct ble_npl_event restart_event;
static struct ble_npl_callout health_timer;
static uint16_t active_connection = BLE_HS_CONN_HANDLE_NONE;
static unsigned missing_advertising_checks;

enum { BLE_HEALTH_INTERVAL_MS = 1000, BLE_MISSING_ADVERTISING_LIMIT = 3 };
void ble_store_config_init(void);

#if __has_include("ble_pin.local.h")
#include "ble_pin.local.h"
_Static_assert(COCADEMON_BLE_PIN >= 0 && COCADEMON_BLE_PIN <= 999999, "BLE PIN must fit six decimal digits");
#endif

static esp_err_t load_pairing_pin(void)
{
#ifdef COCADEMON_BLE_PIN
    pairing_pin = COCADEMON_BLE_PIN;
    return ESP_OK;
#else
    nvs_handle_t storage;
    esp_err_t result = nvs_open("ble_pairing", NVS_READWRITE, &storage);
    if (result != ESP_OK) {
        return result;
    }
    result = nvs_get_u32(storage, "pin", &pairing_pin);
    if (result == ESP_ERR_NVS_NOT_FOUND) {
        pairing_pin = esp_random() % 1000000;
        result = nvs_set_u32(storage, "pin", pairing_pin);
        if (result == ESP_OK) {
            result = nvs_commit(storage);
        }
    }
    nvs_close(storage);
    return result;
#endif
}
static QueueHandle_t commands;
static QueueHandle_t point_map;
static uint8_t max_ring;
static uint8_t ring_size;
static atomic_uint point_status;
static atomic_uint sensitivity_status;
static portMUX_TYPE microphone_lock = portMUX_INITIALIZER_UNLOCKED;
static uint8_t microphone_status[8];
static uint8_t voice_status[9];
static portMUX_TYPE frame_stats_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t completed_frames;
static uint32_t overlapped_frames;
static uint32_t total_preparation_us;
static uint32_t total_transmit_us;
static uint32_t rendered_samples;
static uint32_t total_render_us;
static uint32_t overlapped_samples;

void ble_report_point(uint8_t ring, uint8_t pixel, bool movable)
{
    atomic_store(&point_status, ((unsigned)ring << 16) | ((unsigned)pixel << 8) | movable);
}

_Static_assert(sizeof(ble_command_t) == 6, "BLE LED command must be six bytes");

static const ble_uuid128_t service_uuid = BLE_UUID128_INIT(
    0x01, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t command_uuid = BLE_UUID128_INIT(
    0x02, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t point_map_uuid = BLE_UUID128_INIT(
    0x03, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t microphone_uuid = BLE_UUID128_INIT(
    0x04, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t sensitivity_uuid = BLE_UUID128_INIT(
    0x05, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t voice_uuid = BLE_UUID128_INIT(
    0x06, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t effect_config_uuid = BLE_UUID128_INIT(
    0x07, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t effect_config_service_uuid = BLE_UUID128_INIT(
    0x08, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t frame_stats_uuid = BLE_UUID128_INIT(
    0x21, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);
static const ble_uuid128_t log_history_uuid = BLE_UUID128_INIT(
    0x41, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe);

static int read_log_history(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    static char snapshot[LOG_HISTORY_BYTES];
    static size_t length;
    if (access->offset == 0) {
        length = log_history_read(snapshot);
    }
    return os_mbuf_append(access->om, snapshot, length) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void ble_report_frame(bool overlapped, uint32_t preparation_us, uint32_t transmit_us)
{
    portENTER_CRITICAL(&frame_stats_lock);
    ++completed_frames;
    overlapped_frames += overlapped;
    total_preparation_us += preparation_us;
    total_transmit_us += transmit_us;
    portEXIT_CRITICAL(&frame_stats_lock);
}

void ble_report_render(bool overlapped, uint32_t render_us)
{
    portENTER_CRITICAL(&frame_stats_lock);
    ++rendered_samples;
    total_render_us += render_us;
    overlapped_samples += overlapped;
    portEXIT_CRITICAL(&frame_stats_lock);
}

static int read_frame_stats(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    portENTER_CRITICAL(&frame_stats_lock);
    const uint32_t stats[] = {(uint32_t)esp_timer_get_time(), completed_frames, overlapped_frames,
                              total_preparation_us, total_transmit_us,
                              rendered_samples, total_render_us, overlapped_samples};
    portEXIT_CRITICAL(&frame_stats_lock);
    return os_mbuf_append(access->om, stats, sizeof(stats)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void ble_report_voice(uint16_t raw, uint16_t edge, uint16_t edge_gate, uint8_t spectral_peak,
                      uint8_t level, uint8_t count)
{
    const uint8_t status[] = {raw, raw >> 8, edge, edge >> 8, edge_gate, edge_gate >> 8,
                             spectral_peak, level, count};
    portENTER_CRITICAL(&microphone_lock);
    memcpy(voice_status, status, sizeof(status));
    portEXIT_CRITICAL(&microphone_lock);
}

static int read_voice(uint16_t conn_handle, uint16_t attr_handle,
                      struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint8_t status[sizeof(voice_status)];
    portENTER_CRITICAL(&microphone_lock);
    memcpy(status, voice_status, sizeof(status));
    portEXIT_CRITICAL(&microphone_lock);
    return os_mbuf_append(access->om, status, sizeof(status)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void ble_report_sensitivity(uint8_t level, uint8_t levels)
{
    atomic_store(&sensitivity_status, ((unsigned)levels << 8) | level);
}

static int read_sensitivity(uint16_t conn_handle, uint16_t attr_handle,
                            struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    const unsigned status = atomic_load(&sensitivity_status);
    const uint8_t bytes[] = {status, status >> 8};
    return os_mbuf_append(access->om, bytes, sizeof(bytes)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void ble_report_microphone(uint16_t rms, uint16_t background, uint16_t clap_threshold,
                           bool calibrating, uint8_t clap_count)
{
    portENTER_CRITICAL(&microphone_lock);
    microphone_status[0] = rms;
    microphone_status[1] = rms >> 8;
    microphone_status[2] = background;
    microphone_status[3] = background >> 8;
    microphone_status[4] = clap_threshold;
    microphone_status[5] = clap_threshold >> 8;
    microphone_status[6] = calibrating;
    microphone_status[7] = clap_count;
    portEXIT_CRITICAL(&microphone_lock);
}

static int read_microphone(uint16_t conn_handle, uint16_t attr_handle,
                           struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint8_t status[sizeof(microphone_status)];
    portENTER_CRITICAL(&microphone_lock);
    memcpy(status, microphone_status, sizeof(status));
    portEXIT_CRITICAL(&microphone_lock);
    return os_mbuf_append(access->om, status, sizeof(status)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

void ble_report_point_map(const uint8_t points[BLE_POINT_MAP_BYTES])
{
    xQueueOverwrite(point_map, points);
}

static int read_point_map(uint16_t conn_handle, uint16_t attr_handle,
                          struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint8_t points[BLE_POINT_MAP_BYTES] = {0};
    xQueuePeek(point_map, points, 0);
    return os_mbuf_append(access->om, points, sizeof(points)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int write_command(uint16_t conn_handle, uint16_t attr_handle,
                         struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    if (access->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        const unsigned status = atomic_load(&point_status);
        const uint8_t bytes[] = {status >> 16, status >> 8, status};
        return os_mbuf_append(access->om, bytes, sizeof(bytes)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    ble_command_t command = {0};
    uint16_t length;
    if (ble_hs_mbuf_to_flat(access->om, &command, sizeof(command), &length) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (command.code == 'l') {
        if (length != sizeof(command)) {
            return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
        }
        if (command.ring == 0 || command.ring > max_ring || command.pixel >= ring_size) {
            return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
        }
    } else if (length != 1) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    } else if (command.code == '\0' || strchr("cwvhmpxbk+-?" EFFECT_CONFIG_COMMANDS, command.code) == NULL) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    return xQueueSend(commands, &command, 0) == pdTRUE ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int access_effect_config(uint16_t conn_handle, uint16_t attr_handle,
                                struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    (void)arg;
    uint8_t data[EFFECT_CONFIG_BYTES];
    if (access->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        effect_config_read(data);
        return os_mbuf_append(access->om, data, sizeof(data)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    uint16_t length;
    if (ble_hs_mbuf_to_flat(access->om, data, sizeof(data), &length) != 0 ||
        (length != EFFECT_CONFIG_PATCH_BYTES && !effect_config_profile_size(length))) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const esp_err_t result = effect_config_write(data, length);
    if (result == ESP_ERR_INVALID_ARG) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    return result == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &service_uuid.u,
        .characteristics = (const struct ble_gatt_chr_def[]) {
            {.uuid = &command_uuid.u, .access_cb = write_command,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_AUTHEN},
            {.uuid = &point_map_uuid.u, .access_cb = read_point_map, .flags = BLE_GATT_CHR_F_READ},
            {.uuid = &microphone_uuid.u, .access_cb = read_microphone, .flags = BLE_GATT_CHR_F_READ},
            {.uuid = &sensitivity_uuid.u, .access_cb = read_sensitivity,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_AUTHEN},
            {.uuid = &voice_uuid.u, .access_cb = read_voice, .flags = BLE_GATT_CHR_F_READ},
            {0},
        },
    },
    {0},
};

static int access_effect_tuning(uint16_t conn_handle, uint16_t attr_handle,
                                struct ble_gatt_access_ctxt *access, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const char effect = *(const char *)arg;
    uint8_t data[EFFECT_TUNING_BYTES];
    if (access->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        effect_tuning_read(effect, data);
        return os_mbuf_append(access->om, data, sizeof(data)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    uint16_t length;
    if (ble_hs_mbuf_to_flat(access->om, data, sizeof(data), &length) != 0 || length != sizeof(data)) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const esp_err_t result = effect_tuning_write(effect, data, length);
    if (result == ESP_ERR_INVALID_ARG) {
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
    return result == ESP_OK ? 0 : BLE_ATT_ERR_UNLIKELY;
}

#define TUNING_CHARACTERISTIC(effect, octet) \
    {.uuid = &((const ble_uuid128_t) BLE_UUID128_INIT( \
        octet, 0x00, 0x7f, 0x81, 0x58, 0x64, 0x8a, 0xb3, 0xf3, 0x4a, 0x8d, 0x9a, 0x81, 0x5a, 0x23, 0xbe)).u, \
     .access_cb = access_effect_tuning, .arg = #effect, \
     .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_AUTHEN}

// Register after OTA so existing Bluetooth clients can keep their characteristic handles.
static const struct ble_gatt_svc_def effect_config_service[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &effect_config_service_uuid.u,
        .characteristics = (const struct ble_gatt_chr_def[]) {
            {.uuid = &effect_config_uuid.u, .access_cb = access_effect_config,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_AUTHEN},
            TUNING_CHARACTERISTIC(a, 0x10),
            TUNING_CHARACTERISTIC(r, 0x11),
            TUNING_CHARACTERISTIC(o, 0x12),
            TUNING_CHARACTERISTIC(f, 0x13),
            TUNING_CHARACTERISTIC(e, 0x14),
            TUNING_CHARACTERISTIC(g, 0x15),
            TUNING_CHARACTERISTIC(d, 0x16),
            TUNING_CHARACTERISTIC(u, 0x17),
            TUNING_CHARACTERISTIC(s, 0x18),
            TUNING_CHARACTERISTIC(t, 0x19),
            TUNING_CHARACTERISTIC(z, 0x1a),
            TUNING_CHARACTERISTIC(n, 0x1b),
            TUNING_CHARACTERISTIC(j, 0x1c),
            TUNING_CHARACTERISTIC(i, 0x1d),
            TUNING_CHARACTERISTIC(y, 0x1e),
            TUNING_CHARACTERISTIC(q, 0x1f),
            TUNING_CHARACTERISTIC(S, 0x20),
            {.uuid = &frame_stats_uuid.u, .access_cb = read_frame_stats, .flags = BLE_GATT_CHR_F_READ},
            TUNING_CHARACTERISTIC(H, 0x22),
            {.uuid = &log_history_uuid.u, .access_cb = read_log_history,
             .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN},
            TUNING_CHARACTERISTIC(L, 0x23),
            TUNING_CHARACTERISTIC(B, 0x24),
            TUNING_CHARACTERISTIC(P, 0x25),
            TUNING_CHARACTERISTIC(W, 0x26),
            TUNING_CHARACTERISTIC(D, 0x27),
            TUNING_CHARACTERISTIC(R, 0x28),
            TUNING_CHARACTERISTIC(V, 0x29),
            {0},
        },
    },
    {0},
};

#undef TUNING_CHARACTERISTIC

static void advertise(void);

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_GAP_EVENT_PASSKEY_ACTION &&
        event->passkey.params.action == BLE_SM_IOACT_DISP) {
        struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP, .passkey = pairing_pin};
        printf("BLE pairing PIN: %06lu\n", (unsigned long)pairing_pin);
        return ble_sm_inject_io(event->passkey.conn_handle, &io);
    }
    if (event->type == BLE_GAP_EVENT_DISCONNECT) {
        active_connection = BLE_HS_CONN_HANDLE_NONE;
        ble_ota_disconnect(event->disconnect.conn.conn_handle);
        ESP_LOGI(TAG, "BLE client disconnected, reason %d", event->disconnect.reason);
        if (ble_hs_synced()) {
            advertise();
        }
    } else if (event->type == BLE_GAP_EVENT_CONNECT) {
        if (event->connect.status == 0) {
            active_connection = event->connect.conn_handle;
            ESP_LOGI(TAG, "BLE client connected");
            atomic_store(&flash_notice, true);
        } else {
            advertise();
        }
    }
    return 0;
}

static void advertise(void)
{
    uint8_t address_type;
    int result = ble_hs_id_infer_auto(0, &address_type);
    if (result != 0) {
        ESP_LOGE(TAG, "Address selection failed: %d", result);
        return;
    }

    const struct ble_hs_adv_fields fields = {
        .flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP,
        .name = (const uint8_t *)DEVICE_NAME,
        .name_len = sizeof(DEVICE_NAME) - 1,
        .name_is_complete = 1,
    };
    const struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    result = ble_gap_adv_set_fields(&fields);
    if (result == 0) {
        result = ble_gap_adv_start(address_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (result != 0) {
        ESP_LOGE(TAG, "Advertising failed: %d", result);
        return;
    }
    ota_confirm_running();

    uint8_t address[6];
    result = ble_hs_id_copy_addr(address_type, address, NULL);
    if (result == 0) {
        ESP_LOGI(TAG, "Advertising %s as %02X:%02X:%02X:%02X:%02X:%02X", DEVICE_NAME,
                 address[5], address[4], address[3], address[2], address[1], address[0]);
    } else {
        ESP_LOGI(TAG, "Advertising %s", DEVICE_NAME);
    }
}

static void synchronized(void)
{
    missing_advertising_checks = 0;
    atomic_store(&restart_pending, false);
    advertise();
}

static void restart_host(struct ble_npl_event *event)
{
    (void)event;
    ESP_LOGI(TAG, "Restarting BLE");
    if (ble_hs_synced()) {
        ble_hs_sched_reset(BLE_HS_EAPP);
    } else {
        atomic_store(&restart_pending, false);
    }
}

void ble_restart(void)
{
    if (!atomic_exchange(&restart_pending, true)) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &restart_event);
    }
}

bool ble_take_flash_notice(void)
{
    return atomic_exchange(&flash_notice, false);
}

static void check_ble_health(struct ble_npl_event *event)
{
    (void)event;
    if (ble_hs_synced() && !atomic_load(&restart_pending)) {
        struct ble_gap_conn_desc connection;
        const bool connected = active_connection != BLE_HS_CONN_HANDLE_NONE &&
                               ble_gap_conn_find(active_connection, &connection) == 0;
        if (connected || ble_gap_adv_active()) {
            missing_advertising_checks = 0;
        } else if (++missing_advertising_checks >= BLE_MISSING_ADVERTISING_LIMIT) {
            missing_advertising_checks = 0;
            ESP_LOGW(TAG, "BLE watchdog: no client and advertising stopped");
            atomic_store(&flash_notice, true);
            ble_restart();
        }
    } else {
        missing_advertising_checks = 0;
    }
    ble_npl_callout_reset(&health_timer, ble_npl_time_ms_to_ticks32(BLE_HEALTH_INTERVAL_MS));
}

static void host_task(void *argument)
{
    (void)argument;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_start(uint8_t ring_count, uint8_t pixels_per_ring)
{
    max_ring = ring_count;
    ring_size = pixels_per_ring;
    commands = xQueueCreate(8, sizeof(ble_command_t));
    point_map = xQueueCreate(1, BLE_POINT_MAP_BYTES);
    if (commands == NULL || point_map == NULL) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = load_pairing_pin();
    if (result != ESP_OK) {
        return result;
    }
    result = nimble_port_init();
    if (result != ESP_OK) {
        return result;
    }
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_svc_gap_device_name_set(DEVICE_NAME) != 0 ||
        ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0 || ble_ota_register() != 0 ||
        ble_gatts_count_cfg(effect_config_service) != 0 || ble_gatts_add_svcs(effect_config_service) != 0) {
        return ESP_FAIL;
    }
    ble_npl_event_init(&restart_event, restart_host, NULL);
    if (ble_npl_callout_init(&health_timer, nimble_port_get_dflt_eventq(), check_ble_health, NULL) != 0) {
        return ESP_ERR_NO_MEM;
    }
    ble_hs_cfg.sync_cb = synchronized;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    ble_npl_callout_reset(&health_timer, ble_npl_time_ms_to_ticks32(BLE_HEALTH_INTERVAL_MS));
    return ESP_OK;
}

bool ble_read_command(ble_command_t *command)
{
    return xQueueReceive(commands, command, 0) == pdTRUE;
}
