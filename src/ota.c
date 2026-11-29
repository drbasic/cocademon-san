#include "ota.h"

#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define OTA_SSID "Cocademon-OTA"
#define OTA_PASSWORD "Cocademon-OTA-7F3K9M"

#if __has_include("wifi_credentials.local.h")
#include "wifi_credentials.local.h"
#else
#define STA_SSID ""
#define STA_PASSWORD ""
#endif

static const char *const TAG = "ota";
static esp_netif_t *ota_ap;
static esp_timer_handle_t station_retry;
static unsigned station_attempts;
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

static const char *station_reason(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_NO_AP_FOUND: return "network not found";
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY: return "no AP with compatible security";
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD: return "AP security below threshold";
        case WIFI_REASON_AUTH_FAIL: return "authentication failed";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "key exchange timed out";
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "handshake timed out";
        case WIFI_REASON_BEACON_TIMEOUT: return "beacons lost";
        case WIFI_REASON_ASSOC_FAIL: return "association failed";
        default: return "see Wi-Fi reason code";
    }
}

static void connect_station(void *arg)
{
    (void)arg;
    const esp_err_t result = esp_wifi_connect();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Could not start station connection: %s", esp_err_to_name(result));
    }
}

static void station_event(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    (void)arg;
    if (base == IP_EVENT && event == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ip = data;
        ESP_LOGI(TAG, "Station %s got IP " IPSTR, STA_SSID, IP2STR(&ip->ip_info.ip));
        station_attempts = 0;
    } else if (event == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "Station scanning for %s", STA_SSID);
        const wifi_scan_config_t scan = {.show_hidden = true};
        const esp_err_t result = esp_wifi_scan_start(&scan, false);
        if (result != ESP_OK) {
            ESP_LOGW(TAG, "Station scan could not start: %s", esp_err_to_name(result));
            connect_station(NULL);
        }
    } else if (event == WIFI_EVENT_SCAN_DONE) {
        uint16_t count = 0;
        wifi_ap_record_t best = {0};
        bool found = false;
        const esp_err_t result = esp_wifi_scan_get_ap_num(&count);
        for (uint16_t i = 0; result == ESP_OK && i < count; ++i) {
            wifi_ap_record_t ap;
            if (esp_wifi_scan_get_ap_record(&ap) != ESP_OK) {
                break;
            }
            if (strcmp((const char *)ap.ssid, STA_SSID) == 0 && (!found || ap.rssi > best.rssi)) {
                best = ap;
                found = true;
            }
        }
        esp_wifi_clear_ap_list();
        ESP_LOGI(TAG, "Station scan heard %u APs", count);
        if (found) {
            ESP_LOGI(TAG, "Station found %s on channel %u, RSSI %d dBm, auth %d",
                     STA_SSID, best.primary, best.rssi, best.authmode);
        } else {
            ESP_LOGW(TAG, "Station scan did not find %s (%s)", STA_SSID, esp_err_to_name(result));
        }
        connect_station(NULL);
    } else if (event == WIFI_EVENT_STA_CONNECTED) {
        const wifi_event_sta_connected_t *connected = data;
        ESP_LOGI(TAG, "Station associated with %s on channel %u", STA_SSID, connected->channel);
    } else if (event == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *disconnected = data;
        ESP_LOGW(TAG, "Station %s disconnected: %s (code %u, RSSI %d dBm)", STA_SSID,
                 station_reason(disconnected->reason), disconnected->reason, disconnected->rssi);
        if (++station_attempts < 5) {
            const esp_err_t result = esp_timer_start_once(station_retry, 5000000);
            if (result != ESP_OK) {
                ESP_LOGW(TAG, "Could not schedule station retry: %s", esp_err_to_name(result));
            }
        }
    }
}

static esp_err_t page(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_sendstr(request,
        "<!doctype html><html lang='ru'><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Обновление Cocademon</title><h1>Обновление Cocademon</h1>"
        "<form><label>Файл firmware.bin <input type='file' accept='.bin' required></label> "
        "<button>Загрузить</button></form><p role='status'></p>"
        "<script>const form=document.querySelector('form'), statusLine=document.querySelector('p'),"
        "button=document.querySelector('button');form.onsubmit=async e=>{e.preventDefault();"
        "button.disabled=true;statusLine.textContent='Идёт обновление…';try{"
        "const r=await fetch('/update',{method:'POST',headers:{'Content-Type':'application/octet-stream'},"
        "body:form.querySelector('input').files[0]});statusLine.textContent=await r.text();"
        "if(!r.ok)button.disabled=false;}catch{statusLine.textContent='Соединение прервалось';"
        "button.disabled=false;}};</script></html>");
}

static bool request_arrived_on_ap(httpd_req_t *request)
{
    struct sockaddr_storage local_address;
    socklen_t local_size = sizeof(local_address);
    esp_netif_ip_info_t ap_ip;
    if (getsockname(httpd_req_to_sockfd(request), (struct sockaddr *)&local_address, &local_size) != 0 ||
        esp_netif_get_ip_info(ota_ap, &ap_ip) != ESP_OK) {
        return false;
    }
    if (local_address.ss_family == AF_INET) {
        const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)&local_address;
        return ipv4->sin_addr.s_addr == ap_ip.ip.addr;
    }
#if CONFIG_LWIP_IPV6
    if (local_address.ss_family == AF_INET6) {
        const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)&local_address;
        return IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr) &&
               memcmp(&ipv6->sin6_addr.s6_addr[12], &ap_ip.ip.addr, sizeof(ap_ip.ip.addr)) == 0;
    }
#endif
    return false;
}

static esp_err_t upload(httpd_req_t *request)
{
    // The station joins a shared network. Firmware writes require the OTA access point.
    if (!request_arrived_on_ap(request)) {
        httpd_resp_set_status(request, "403 Forbidden");
        httpd_resp_sendstr(request, "Connect to Cocademon-OTA to upload firmware");
        return ESP_FAIL;
    }
    char content_type[32];
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/octet-stream") != 0) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Ожидается файл firmware.bin");
    }
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    if (next == NULL || request->content_len == 0 || request->content_len > next->size) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Недопустимый размер прошивки");
    }
    if (!ota_try_claim()) {
        httpd_resp_set_status(request, "409 Conflict");
        httpd_resp_sendstr(request, "Another firmware update is in progress");
        return ESP_FAIL;
    }

    esp_ota_handle_t handle;
    esp_err_t result = esp_ota_begin(next, request->content_len, &handle);
    if (result != ESP_OK) {
        ota_release();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Не удалось начать запись");
    }

    ota_report_progress(0, request->content_len);
    char buffer[1024];
    size_t remaining = request->content_len;
    while (remaining > 0) {
        const size_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
        const int received = httpd_req_recv(request, buffer, chunk);
        if (received <= 0 || esp_ota_write(handle, buffer, received) != ESP_OK) {
            esp_ota_abort(handle);
            ota_release();
            httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Запись прервана");
            return ESP_FAIL;
        }
        remaining -= received;
        ota_report_progress(request->content_len - remaining, request->content_len);
    }

    result = esp_ota_end(handle);
    if (result != ESP_OK) {
        ota_release();
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Образ прошивки не прошёл проверку");
    }
    if (esp_ota_set_boot_partition(next) != ESP_OK) {
        ota_release();
        return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Не удалось выбрать новый образ");
    }

    ota_report_complete();
    httpd_resp_set_type(request, "text/plain; charset=utf-8");
    httpd_resp_sendstr(request, "Прошивка записана. Плата перезапускается.");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

esp_err_t ota_start(void)
{
    update_lock = xSemaphoreCreateBinary();
    if (update_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    ota_release();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    ota_ap = esp_netif_create_default_wifi_ap();
    const bool join_station = sizeof(STA_SSID) > 1;
    if (join_station) {
        esp_netif_create_default_wifi_sta();
        const esp_timer_create_args_t retry = {.callback = connect_station, .name = "station retry"};
        ESP_ERROR_CHECK(esp_timer_create(&retry, &station_retry));
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, station_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, station_event, NULL));
    }
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(join_station ? WIFI_MODE_APSTA : WIFI_MODE_AP));
    wifi_config_t config = {.ap = {
        .ssid = OTA_SSID,
        .ssid_len = sizeof(OTA_SSID) - 1,
        .password = OTA_PASSWORD,
        .channel = 6,
        .beacon_interval = 100,
        .max_connection = 1,
        .authmode = WIFI_AUTH_WPA2_PSK,
    }};
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    if (join_station) {
        const wifi_config_t station = {.sta = {
            .ssid = STA_SSID,
            .password = STA_PASSWORD,
            .scan_method = WIFI_ALL_CHANNEL_SCAN,
        }};
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station));
    }
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_handle_t server;
    const httpd_config_t http = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&server, &http));
    const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = page};
    const httpd_uri_t update = {.uri = "/update", .method = HTTP_POST, .handler = upload};
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &root));
    ESP_ERROR_CHECK(httpd_register_uri_handler(server, &update));
    ESP_LOGI(TAG, "Wi-Fi %s, update at http://192.168.4.1/", OTA_SSID);
    return ESP_OK;
}
