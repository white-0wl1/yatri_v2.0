#include "network/network_manager.h"
#include "config/device_config.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "driver/gpio.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define WIFI_CONNECTED_BIT BIT0
#define MQTT_CONNECTED_BIT BIT1
#define NETWORK_QUEUE_DEPTH 8
#define CRITICAL_OFFLINE_DEPTH 6
#define WIFI_PROVISION_TIMEOUT_MS 3000U
#define FACTORY_RESET_HOLD_MS 10000U
#define PROVISIONING_AP_SSID "Tracker_Setup"
#define PROVISIONING_AP_PASSWORD "12345678"
#define PROVISIONING_HOSTNAME "wifisetup"
#define PROVISIONING_MAX_BODY 512
#define PROVISIONING_DHCPS_OFFER_DNS 0x02
#define PROVISIONING_DNS_PORT 53
#define PROVISIONING_DNS_STACK_BYTES 3072

static const char *TAG = "network_manager";
static EventGroupHandle_t network_events;
static QueueHandle_t publish_queue;
static esp_mqtt_client_handle_t mqtt_client;
static TaskHandle_t network_task_handle;
static TaskHandle_t wifi_reconnect_task_handle;
static TaskHandle_t factory_reset_task_handle;
static TaskHandle_t provisioning_dns_task_handle;
static httpd_handle_t provisioning_server;
static esp_netif_t *sta_netif;
static esp_netif_t *ap_netif;
static char configured_ssid[33];
static char configured_password[65];
static char configured_mqtt_uri[129] = YATRI_TRANSPORT_URI;
static char configured_mqtt_username[65];
static char configured_mqtt_password[65];
static char configured_device_name[33] = YATRI_DEVICE_ID;
static bool has_runtime_wifi_config;
static bool provisioning_active;
static uint32_t wifi_failure_started_ms;

static network_status_snapshot_t status_snapshot = {
    .wifi_component = COMPONENT_STATUS_DISCONNECTED,
    .mqtt_component = COMPONENT_STATUS_DISCONNECTED,
};
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;

static network_telemetry_message_t latest_normal_offline;
static bool has_latest_normal_offline;
static network_telemetry_message_t critical_offline[CRITICAL_OFFLINE_DEPTH];
static uint8_t critical_head;
static uint8_t critical_count;
static portMUX_TYPE offline_lock = portMUX_INITIALIZER_UNLOCKED;

static void network_manager_set_runtime_wifi_config(const char *ssid, const char *password)
{
    if (ssid != NULL) {
        strncpy(configured_ssid, ssid, sizeof(configured_ssid) - 1);
        configured_ssid[sizeof(configured_ssid) - 1] = '\0';
    }
    if (password != NULL) {
        strncpy(configured_password, password, sizeof(configured_password) - 1);
        configured_password[sizeof(configured_password) - 1] = '\0';
    }
    has_runtime_wifi_config = true;
}

static void network_manager_set_runtime_mqtt_config(const char *uri,
                                                    const char *username,
                                                    const char *password,
                                                    const char *device_name)
{
    if (uri != NULL && uri[0] != '\0') {
        strncpy(configured_mqtt_uri, uri, sizeof(configured_mqtt_uri) - 1);
        configured_mqtt_uri[sizeof(configured_mqtt_uri) - 1] = '\0';
    }
    if (username != NULL) {
        strncpy(configured_mqtt_username, username, sizeof(configured_mqtt_username) - 1);
        configured_mqtt_username[sizeof(configured_mqtt_username) - 1] = '\0';
    }
    if (password != NULL) {
        strncpy(configured_mqtt_password, password, sizeof(configured_mqtt_password) - 1);
        configured_mqtt_password[sizeof(configured_mqtt_password) - 1] = '\0';
    }
    if (device_name != NULL && device_name[0] != '\0') {
        strncpy(configured_device_name, device_name, sizeof(configured_device_name) - 1);
        configured_device_name[sizeof(configured_device_name) - 1] = '\0';
    }
}

static uint32_t network_now_ms(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static esp_err_t network_manager_load_wifi_from_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("yatri", NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
    }

    char ssid[sizeof(configured_ssid)] = {0};
    size_t ssid_len = sizeof(ssid);
    err = nvs_get_str(handle, "wifi_ssid", ssid, &ssid_len);
    if (err == ESP_OK && ssid[0] != '\0') {
        network_manager_set_runtime_wifi_config(ssid, NULL);
    }

    char password[sizeof(configured_password)] = {0};
    size_t password_len = sizeof(password);
    err = nvs_get_str(handle, "wifi_password", password, &password_len);
    if (err == ESP_OK && password[0] != '\0') {
        strncpy(configured_password, password, sizeof(configured_password) - 1);
        configured_password[sizeof(configured_password) - 1] = '\0';
    }

    char mqtt_uri[sizeof(configured_mqtt_uri)] = {0};
    size_t mqtt_uri_len = sizeof(mqtt_uri);
    if (nvs_get_str(handle, "mqtt_uri", mqtt_uri, &mqtt_uri_len) == ESP_OK) {
        network_manager_set_runtime_mqtt_config(mqtt_uri, NULL, NULL, NULL);
    }

    char mqtt_username[sizeof(configured_mqtt_username)] = {0};
    size_t mqtt_username_len = sizeof(mqtt_username);
    if (nvs_get_str(handle, "mqtt_user", mqtt_username, &mqtt_username_len) == ESP_OK) {
        network_manager_set_runtime_mqtt_config(NULL, mqtt_username, NULL, NULL);
    }

    char mqtt_password[sizeof(configured_mqtt_password)] = {0};
    size_t mqtt_password_len = sizeof(mqtt_password);
    if (nvs_get_str(handle, "mqtt_pass", mqtt_password, &mqtt_password_len) == ESP_OK) {
        network_manager_set_runtime_mqtt_config(NULL, NULL, mqtt_password, NULL);
    }

    char device_name[sizeof(configured_device_name)] = {0};
    size_t device_name_len = sizeof(device_name);
    if (nvs_get_str(handle, "device_name", device_name, &device_name_len) == ESP_OK) {
        network_manager_set_runtime_mqtt_config(NULL, NULL, NULL, device_name);
    }

    nvs_close(handle);
    return ESP_OK;
}

static esp_err_t network_manager_store_settings_to_nvs(const char *ssid,
                                                       const char *password,
                                                       const char *mqtt_uri,
                                                       const char *mqtt_username,
                                                       const char *mqtt_password,
                                                       const char *device_name)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("yatri", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(handle, "wifi_ssid", ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(handle, "wifi_password", password);
    }
    if (err == ESP_OK && mqtt_uri != NULL && mqtt_uri[0] != '\0') {
        err = nvs_set_str(handle, "mqtt_uri", mqtt_uri);
    }
    if (err == ESP_OK && mqtt_username != NULL) {
        err = nvs_set_str(handle, "mqtt_user", mqtt_username);
    }
    if (err == ESP_OK && mqtt_password != NULL) {
        err = nvs_set_str(handle, "mqtt_pass", mqtt_password);
    }
    if (err == ESP_OK && device_name != NULL && device_name[0] != '\0') {
        err = nvs_set_str(handle, "device_name", device_name);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static esp_err_t network_manager_store_wifi_to_nvs(const char *ssid, const char *password)
{
    return network_manager_store_settings_to_nvs(
        ssid,
        password,
        configured_mqtt_uri,
        configured_mqtt_username,
        configured_mqtt_password,
        configured_device_name
    );
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *value)
{
    char *read = value;
    char *write = value;

    while (*read != '\0') {
        if (*read == '+') {
            *write++ = ' ';
            read++;
        } else if (*read == '%' && hex_value(read[1]) >= 0 && hex_value(read[2]) >= 0) {
            *write++ = (char)((hex_value(read[1]) << 4) | hex_value(read[2]));
            read += 3;
        } else {
            *write++ = *read++;
        }
    }
    *write = '\0';
}

static bool form_get_value(const char *body, const char *key, char *out, size_t out_len)
{
    if (body == NULL || key == NULL || out == NULL || out_len == 0) {
        return false;
    }

    size_t key_len = strlen(key);
    const char *cursor = body;
    while (cursor != NULL && *cursor != '\0') {
        if (strncmp(cursor, key, key_len) == 0 && cursor[key_len] == '=') {
            const char *value = cursor + key_len + 1;
            const char *end = strchr(value, '&');
            size_t value_len = end != NULL ? (size_t)(end - value) : strlen(value);
            if (value_len >= out_len) {
                value_len = out_len - 1;
            }
            memcpy(out, value, value_len);
            out[value_len] = '\0';
            url_decode(out);
            return true;
        }
        cursor = strchr(cursor, '&');
        if (cursor != NULL) {
            cursor++;
        }
    }
    return false;
}

static void build_mqtt_uri(const char *broker, const char *port, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }

    if (broker == NULL || broker[0] == '\0') {
        strncpy(out, YATRI_TRANSPORT_URI, out_len - 1);
        out[out_len - 1] = '\0';
        return;
    }

    if (strstr(broker, "://") != NULL) {
        strncpy(out, broker, out_len - 1);
        out[out_len - 1] = '\0';
        return;
    }

    const char *mqtt_port = (port != NULL && port[0] != '\0') ? port : "1883";
    snprintf(out, out_len, "mqtt://%s:%s", broker, mqtt_port);
}

static esp_err_t factory_reset_settings(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("yatri", NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
    }

    err = nvs_erase_all(handle);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void restart_soon_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static int dns_read_u16(const uint8_t *data, int offset)
{
    return ((int)data[offset] << 8) | data[offset + 1];
}

static void dns_write_u16(uint8_t *data, int offset, uint16_t value)
{
    data[offset] = (uint8_t)(value >> 8);
    data[offset + 1] = (uint8_t)(value & 0xff);
}

static int dns_skip_name(const uint8_t *packet, int len, int offset)
{
    while (offset < len) {
        uint8_t label_len = packet[offset++];
        if (label_len == 0) {
            return offset;
        }
        if ((label_len & 0xc0) == 0xc0) {
            return offset < len ? offset + 1 : -1;
        }
        if ((label_len & 0xc0) != 0 || offset + label_len > len) {
            return -1;
        }
        offset += label_len;
    }

    return -1;
}

static void provisioning_dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGW(TAG, "Unable to start provisioning DNS socket");
        provisioning_dns_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in server_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(PROVISIONING_DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };

    if (bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
        ESP_LOGW(TAG, "Unable to bind provisioning DNS socket");
        close(sock);
        provisioning_dns_task_handle = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint8_t packet[512];
    while (1) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int len = recvfrom(sock, packet, sizeof(packet), 0, (struct sockaddr *)&client_addr, &client_len);
        if (len < 12) {
            continue;
        }

        int qdcount = dns_read_u16(packet, 4);
        int question_end = dns_skip_name(packet, len, 12);
        if (qdcount < 1 || question_end < 0 || question_end + 4 > len) {
            continue;
        }

        int qtype = dns_read_u16(packet, question_end);
        int question_len = question_end + 4 - 12;
        bool should_answer = qtype == 1 || qtype == 255;
        int response_len = 12 + question_len;

        packet[2] = 0x81;
        packet[3] = 0x80;
        dns_write_u16(packet, 4, 1);
        dns_write_u16(packet, 6, should_answer ? 1 : 0);
        dns_write_u16(packet, 8, 0);
        dns_write_u16(packet, 10, 0);

        if (should_answer && response_len + 16 <= (int)sizeof(packet)) {
            packet[response_len++] = 0xc0;
            packet[response_len++] = 0x0c;
            dns_write_u16(packet, response_len, 1);
            response_len += 2;
            dns_write_u16(packet, response_len, 1);
            response_len += 2;
            packet[response_len++] = 0x00;
            packet[response_len++] = 0x00;
            packet[response_len++] = 0x00;
            packet[response_len++] = 0x3c;
            dns_write_u16(packet, response_len, 4);
            response_len += 2;
            packet[response_len++] = 192;
            packet[response_len++] = 168;
            packet[response_len++] = 4;
            packet[response_len++] = 1;
        }

        sendto(sock, packet, response_len, 0, (struct sockaddr *)&client_addr, client_len);
    }
}

static esp_err_t start_provisioning_dns(void)
{
    if (provisioning_dns_task_handle != NULL) {
        return ESP_OK;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        provisioning_dns_task,
        "setup_dns",
        PROVISIONING_DNS_STACK_BYTES,
        NULL,
        3,
        &provisioning_dns_task_handle,
        YATRI_NETWORK_TASK_CORE
    );

    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t configure_provisioning_dhcp_dns(void)
{
    if (ap_netif == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_netif_ip_info_t ip_info;
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(ap_netif, &ip_info),
                        TAG, "Unable to read provisioning AP IP");

    esp_err_t dhcp_err = esp_netif_dhcps_stop(ap_netif);
    if (dhcp_err != ESP_OK && dhcp_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        return dhcp_err;
    }

    esp_netif_dns_info_t dns_info = {
        .ip = {
            .type = ESP_IPADDR_TYPE_V4,
            .u_addr = {
                .ip4 = ip_info.ip,
            },
        },
    };
    ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(ap_netif, ESP_NETIF_DNS_MAIN, &dns_info),
                        TAG, "Unable to set provisioning DNS info");

    uint8_t offer_dns = PROVISIONING_DHCPS_OFFER_DNS;
    ESP_RETURN_ON_ERROR(esp_netif_dhcps_option(
        ap_netif,
        ESP_NETIF_OP_SET,
        ESP_NETIF_DOMAIN_NAME_SERVER,
        &offer_dns,
        sizeof(offer_dns)
    ), TAG, "Unable to set provisioning DHCP DNS option");

    dhcp_err = esp_netif_dhcps_start(ap_netif);
    return dhcp_err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED ? ESP_OK : dhcp_err;
}

static void json_append_escaped(char *out, size_t out_len, const char *value)
{
    size_t used = strlen(out);
    for (const unsigned char *cursor = (const unsigned char *)value;
         *cursor != '\0' && used + 1 < out_len;
         cursor++) {
        if ((*cursor == '"' || *cursor == '\\') && used + 2 < out_len) {
            out[used++] = '\\';
            out[used++] = (char)*cursor;
        } else if (*cursor >= 0x20) {
            out[used++] = (char)*cursor;
        }
    }
    out[used] = '\0';
}

static esp_err_t provisioning_scan_handler(httpd_req_t *req)
{
    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true
    };

    esp_err_t err = esp_wifi_scan_start(&scan_config, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "{\"error\":\"Wi-Fi scan is busy. Enter the SSID manually or try again.\"}");
    }

    uint16_t ap_count = 0;
    err = esp_wifi_scan_get_ap_num(&ap_count);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan count failed: %s", esp_err_to_name(err));
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "500 Internal Server Error");
        esp_wifi_scan_stop();
        return httpd_resp_sendstr(req, "{\"error\":\"Could not read scan results.\"}");
    }

    if (ap_count == 0) {
        httpd_resp_set_type(req, "application/json");
        esp_wifi_scan_stop();
        return httpd_resp_sendstr(req, "[]");
    }

    wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
    if (ap_list == NULL) {
        esp_wifi_scan_stop();
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "[]");
    }

    err = esp_wifi_scan_get_ap_records(&ap_count, ap_list);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan records failed: %s", esp_err_to_name(err));
        free(ap_list);
        esp_wifi_scan_stop();
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "{\"error\":\"Could not read scan results.\"}");
    }

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "[");

    for (int i = 0; i < ap_count; i++) {
        if (i > 0) httpd_resp_sendstr(req, ",");

        char escaped_ssid[96] = {0};
        json_append_escaped(escaped_ssid, sizeof(escaped_ssid), (char *)ap_list[i].ssid);

        char json[256];
        snprintf(json, sizeof(json),
            "{\"ssid\":\"%s\",\"rssi\":%d,\"authmode\":%d,\"channel\":%d}",
            escaped_ssid,
            ap_list[i].rssi,
            ap_list[i].authmode,
            ap_list[i].primary
        );
        httpd_resp_sendstr(req, json);
    }

    httpd_resp_sendstr(req, "]");
    free(ap_list);
    esp_wifi_scan_stop();

    return ESP_OK;
}

static esp_err_t provisioning_get_handler(httpd_req_t *req)
{
    const char *html =
        "<!DOCTYPE html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>YATRI Tracker Setup</title><style>"
        "* { box-sizing: border-box; margin: 0; padding: 0; } "
        "body { font-family: -apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, 'Helvetica Neue', sans-serif; background: linear-gradient(135deg, #667eea 0%, #764ba2 100%); min-height: 100vh; display: flex; align-items: center; justify-content: center; padding: 16px; } "
        "main { background: white; border-radius: 16px; box-shadow: 0 20px 60px rgba(0,0,0,0.3); max-width: 600px; width: 100%; padding: 32px 24px; } "
        "h1 { font-size: 28px; color: #1a202c; margin-bottom: 8px; } "
        ".subtitle { color: #718096; font-size: 14px; margin-bottom: 24px; } "
        ".step { margin-bottom: 28px; } "
        ".step-title { font-size: 14px; font-weight: 700; color: #667eea; text-transform: uppercase; letter-spacing: 0.5px; margin-bottom: 12px; } "
        ".networks { border: 1px solid #e2e8f0; border-radius: 8px; max-height: 240px; overflow-y: auto; margin-bottom: 12px; background: #f7fafc; } "
        ".network { padding: 12px; border-bottom: 1px solid #edf2f7; cursor: pointer; display: flex; justify-content: space-between; align-items: center; transition: all 0.2s; } "
        ".network:hover { background: #edf2f7; } "
        ".network.selected { background: #e6fffa; border-left: 4px solid #38b2ac; } "
        ".network-info { flex: 1; } "
        ".network-name { font-weight: 600; color: #2d3748; } "
        ".network-signal { font-size: 12px; color: #a0aec0; } "
        ".signal-bars { display: inline-flex; gap: 2px; margin-right: 6px; } "
        ".bar { width: 3px; height: 8px; background: #cbd5e0; border-radius: 1px; } "
        ".bar.active { background: #38b2ac; } "
        ".hint { color: #718096; font-size: 13px; margin: 8px 0 12px; } "
        ".actions { display: flex; gap: 8px; margin-bottom: 12px; } "
        "input, select { width: 100%; padding: 10px 12px; border: 1px solid #cbd5e1; border-radius: 6px; font-size: 14px; font-family: inherit; margin-bottom: 8px; } "
        "input:focus { outline: none; border-color: #667eea; box-shadow: 0 0 0 3px rgba(102, 126, 234, 0.1); } "
        "label { display: block; font-size: 13px; font-weight: 600; color: #2d3748; margin-bottom: 6px; margin-top: 12px; } "
        ".row { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; } "
        ".row.full { grid-template-columns: 1fr; } "
        "button { width: 100%; padding: 12px; background: linear-gradient(135deg, #667eea 0%, #764ba2 100%); color: white; border: none; border-radius: 6px; font-size: 16px; font-weight: 600; cursor: pointer; margin-top: 12px; transition: transform 0.2s, box-shadow 0.2s; } "
        ".actions button { margin-top: 0; } "
        "button.secondary { background: #2d3748; } "
        "button:hover:not(:disabled) { transform: translateY(-2px); box-shadow: 0 10px 20px rgba(102, 126, 234, 0.3); } "
        "button:disabled { opacity: 0.6; cursor: not-allowed; } "
        ".loading { display: inline-block; width: 14px; height: 14px; border: 2px solid #f3f3f3; border-top: 2px solid #667eea; border-radius: 50%; animation: spin 1s linear infinite; margin-right: 6px; vertical-align: middle; } "
        "@keyframes spin { 0% { transform: rotate(0deg); } 100% { transform: rotate(360deg); } } "
        ".message { padding: 12px; border-radius: 6px; font-size: 14px; margin-bottom: 16px; display: none; } "
        ".message.show { display: block; } "
        ".message.error { background: #fed7d7; color: #742a2a; border: 1px solid #fc8181; } "
        ".message.success { background: #c6f6d5; color: #22543d; border: 1px solid #9ae6b4; } "
        ".message.info { background: #bee3f8; color: #2c5282; border: 1px solid #63b3ed; } "
        "</style></head>"
        "<body><main>"
        "<h1>📡 YATRI Tracker</h1>"
        "<p class='subtitle'>Fast setup - open http://wifisetup/ or http://192.168.4.1/</p>"
        "<div id='message' class='message'></div>"
        "<form id='setupForm'>"
        "<div class='step'><div class='step-title'>1. Search or enter WiFi Network</div>"
        "<div class='actions'><button type='button' class='secondary' id='scanBtn'>Search WiFi</button></div>"
        "<div id='networks' class='networks' style='display:flex;align-items:center;justify-content:center;height:120px;'><span class='loading'></span> Scanning networks...</div>"
        "<p class='hint'>If scanning does not show your network, type the SSID exactly as it appears on your router.</p>"
        "<label for='ssid'>WiFi SSID</label><input type='text' id='ssid' name='ssid' placeholder='WiFi SSID' maxlength='32' autocomplete='off' required></div>"
        "<div class='step'><div class='step-title'>2. Enter Password</div>"
        "<input type='password' id='password' name='password' placeholder='WiFi password' minlength='8' maxlength='64' autocomplete='new-password' required></div>"
        "<div class='step'><div class='step-title'>3. MQTT Settings (Optional)</div>"
        "<div class='row'>"
        "<div><label>Broker</label><input type='text' id='mqtt_broker' name='mqtt_broker' placeholder='broker.hivemq.com'></div>"
        "<div><label>Port</label><input type='number' id='mqtt_port' name='mqtt_port' placeholder='1883' value='1883'></div>"
        "</div>"
        "<label>Username</label><input type='text' id='mqtt_user' name='mqtt_user' placeholder='(optional)'>"
        "<label>Password</label><input type='password' id='mqtt_pass' name='mqtt_pass' placeholder='(optional)'>"
        "<label>Device Name</label><input type='text' id='device_name' name='device_name' placeholder='Bus Tracker' maxlength='32'></div>"
        "<button type='submit' id='submitBtn'>💾 Save & Connect</button>"
        "</form>"
        "<script>"
        "let selectedSsid = '';"
        "const ssidInput = document.getElementById('ssid');"
        "function showMessage(text, type = 'info') { const msg = document.getElementById('message'); msg.textContent = text; msg.className = 'message show ' + type; } "
        "function hideMessage() { document.getElementById('message').className = 'message'; } "
        "function formatSignal(rssi) { const percent = Math.min(100, Math.max(0, (rssi + 100) * 2)); const bars = Math.ceil(percent / 25); return bars; } "
        "function setNetworksMessage(text) { const container = document.getElementById('networks'); container.innerHTML = '<div style=\"padding:20px;color:#718096;text-align:center;\">' + text + '</div>'; } "
        "async function scanNetworks() { const btn = document.getElementById('scanBtn'); const container = document.getElementById('networks'); btn.disabled = true; btn.textContent = 'Searching...'; container.innerHTML = '<span class=\"loading\"></span> Scanning networks...'; try { const res = await fetch('/scan', { cache: 'no-store' }); const payload = await res.json(); if (!res.ok) { throw new Error(payload.error || 'scan failed'); } const networks = payload.filter(net => net.ssid); if (!networks.length) { setNetworksMessage('No networks found. Type the SSID below.'); return; } container.innerHTML = ''; networks.sort((a, b) => b.rssi - a.rssi).forEach(net => { const bars = formatSignal(net.rssi); const el = document.createElement('div'); el.className = 'network'; const info = document.createElement('div'); info.className = 'network-info'; const name = document.createElement('div'); name.className = 'network-name'; name.textContent = net.ssid; const signal = document.createElement('div'); signal.className = 'network-signal'; signal.innerHTML = '<span class=\"signal-bars\">' + Array(4).fill(0).map((_, i) => '<div class=\"bar' + (i < bars ? ' active' : '') + '\"></div>').join('') + '</span>' + net.rssi + ' dBm'; info.appendChild(name); info.appendChild(signal); el.appendChild(info); el.addEventListener('click', () => selectNetwork(el, net.ssid)); container.appendChild(el); }); } catch (e) { setNetworksMessage('Scan unavailable. Type the SSID below.'); showMessage('Search failed: ' + e.message, 'error'); } finally { btn.disabled = false; btn.textContent = 'Search WiFi'; } } "
        "function selectNetwork(el, ssid) { document.querySelectorAll('.network').forEach(n => n.classList.remove('selected')); el.classList.add('selected'); selectedSsid = ssid; ssidInput.value = ssid; hideMessage(); } "
        "ssidInput.addEventListener('input', () => { selectedSsid = ssidInput.value.trim(); document.querySelectorAll('.network').forEach(n => n.classList.remove('selected')); });"
        "document.getElementById('scanBtn').addEventListener('click', scanNetworks);"
        "document.getElementById('setupForm').addEventListener('submit', async (e) => { e.preventDefault(); const ssid = ssidInput.value.trim(); const password = document.getElementById('password').value; if (!ssid) { showMessage('Enter a WiFi SSID or pick one from search results', 'error'); return; } if (password.length < 8) { showMessage('WiFi password must be at least 8 characters', 'error'); return; } const btn = document.getElementById('submitBtn'); btn.disabled = true; btn.textContent = 'Saving...'; try { const data = new FormData(document.getElementById('setupForm')); data.set('ssid', ssid); const res = await fetch('/save', { method: 'POST', body: new URLSearchParams(data) }); if (res.ok) { showMessage('Settings saved! Device is rebooting...', 'success'); setTimeout(() => { window.location.href = 'http://wifisetup/'; }, 3000); } else { showMessage('Error: ' + await res.text(), 'error'); btn.disabled = false; btn.textContent = '💾 Save & Connect'; } } catch (e) { showMessage('Error: ' + e.message, 'error'); btn.disabled = false; btn.textContent = '💾 Save & Connect'; } }); "
        "scanNetworks(); setInterval(scanNetworks, 15000);"
        "</script></main></body></html>";

    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t provisioning_redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "");
}

static esp_err_t provisioning_save_handler(httpd_req_t *req)
{
    char body[PROVISIONING_MAX_BODY + 1] = {0};
    int remaining = req->content_len;
    int offset = 0;

    while (remaining > 0 && offset < PROVISIONING_MAX_BODY) {
        int received = httpd_req_recv(req, body + offset, PROVISIONING_MAX_BODY - offset);
        if (received <= 0) {
            return ESP_FAIL;
        }
        offset += received;
        remaining -= received;
    }
    body[offset] = '\0';

    char ssid[sizeof(configured_ssid)] = {0};
    char password[sizeof(configured_password)] = {0};
    char broker[96] = {0};
    char port[8] = {0};
    char mqtt_uri[sizeof(configured_mqtt_uri)] = {0};
    char mqtt_username[sizeof(configured_mqtt_username)] = {0};
    char mqtt_password[sizeof(configured_mqtt_password)] = {0};
    char device_name[sizeof(configured_device_name)] = {0};

    form_get_value(body, "ssid", ssid, sizeof(ssid));
    form_get_value(body, "password", password, sizeof(password));
    form_get_value(body, "mqtt_broker", broker, sizeof(broker));
    form_get_value(body, "mqtt_port", port, sizeof(port));
    form_get_value(body, "mqtt_user", mqtt_username, sizeof(mqtt_username));
    form_get_value(body, "mqtt_pass", mqtt_password, sizeof(mqtt_password));
    form_get_value(body, "device_name", device_name, sizeof(device_name));

    if (ssid[0] == '\0' || password[0] == '\0') {
        httpd_resp_set_status(req, "400 Bad Request");
        return httpd_resp_sendstr(req, "SSID and password are required.");
    }

    build_mqtt_uri(broker, port, mqtt_uri, sizeof(mqtt_uri));
    esp_err_t err = network_manager_store_settings_to_nvs(
        ssid,
        password,
        mqtt_uri,
        mqtt_username,
        mqtt_password,
        device_name
    );

    if (err != ESP_OK) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_sendstr(req, "Could not save settings.");
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, "<!doctype html><html><body><h1>Saved</h1><p>Tracker is rebooting.</p></body></html>");
    xTaskCreatePinnedToCore(restart_soon_task, "restart_soon", 2048, NULL, 3, NULL, YATRI_NETWORK_TASK_CORE);
    return ESP_OK;
}

static esp_err_t start_provisioning_portal(void)
{
    if (provisioning_active) {
        return ESP_OK;
    }

    wifi_config_t ap_config = {0};
    strncpy((char *)ap_config.ap.ssid, PROVISIONING_AP_SSID, sizeof(ap_config.ap.ssid) - 1);
    strncpy((char *)ap_config.ap.password, PROVISIONING_AP_PASSWORD, sizeof(ap_config.ap.password) - 1);
    ap_config.ap.ssid_len = strlen(PROVISIONING_AP_SSID);
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 4;
    ap_config.ap.authmode = WIFI_AUTH_WPA_WPA2_PSK;
    ap_config.ap.pmf_cfg.required = false;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA),
                        TAG, "Unable to enable provisioning Wi-Fi mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config),
                        TAG, "Unable to configure provisioning AP");
    ESP_RETURN_ON_ERROR(configure_provisioning_dhcp_dns(),
                        TAG, "Unable to configure provisioning DHCP DNS");
    ESP_RETURN_ON_ERROR(start_provisioning_dns(), TAG, "Unable to start provisioning DNS");

    if (provisioning_server == NULL) {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = 80;
        config.lru_purge_enable = true;
        config.uri_match_fn = httpd_uri_match_wildcard;
        ESP_RETURN_ON_ERROR(httpd_start(&provisioning_server, &config),
                            TAG, "Unable to start provisioning HTTP server");

        httpd_uri_t root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = provisioning_get_handler,
        };
        httpd_uri_t scan = {
            .uri = "/scan",
            .method = HTTP_GET,
            .handler = provisioning_scan_handler,
        };
        httpd_uri_t save = {
            .uri = "/save",
            .method = HTTP_POST,
            .handler = provisioning_save_handler,
        };
        httpd_uri_t portal_redirect = {
            .uri = "/*",
            .method = HTTP_GET,
            .handler = provisioning_redirect_handler,
        };
        httpd_register_uri_handler(provisioning_server, &root);
        httpd_register_uri_handler(provisioning_server, &scan);
        httpd_register_uri_handler(provisioning_server, &save);
        httpd_register_uri_handler(provisioning_server, &portal_redirect);
    }

    provisioning_active = true;
    ESP_LOGW(TAG, "Provisioning portal active. Connect to SSID=%s password=%s and open http://%s/ or http://192.168.4.1",
             PROVISIONING_AP_SSID, PROVISIONING_AP_PASSWORD, PROVISIONING_HOSTNAME);
    return ESP_OK;
}

static bool extract_json_string(const char *payload, size_t len, const char *key, char *out, size_t out_len)
{
    char needle[48];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *loc = strstr(payload, needle);
    if (loc == NULL) {
        return false;
    }

    loc = strchr(loc + strlen(needle), ':');
    if (loc == NULL) {
        return false;
    }

    while (*loc == ' ' || *loc == '\t' || *loc == '\r' || *loc == '\n') {
        loc++;
    }

    if (*loc != '"') {
        return false;
    }

    loc++;
    const char *end = loc;
    while (*end != '\0' && *end != '"') {
        if (*end == '\\' && end[1] != '\0') {
            end += 2;
        } else {
            end++;
        }
    }

    if (*end != '"') {
        return false;
    }

    size_t value_len = (size_t)(end - loc);
    if (value_len >= out_len) {
        value_len = out_len - 1;
    }
    memcpy(out, loc, value_len);
    out[value_len] = '\0';
    return true;
}

static bool extract_json_bool(const char *payload, size_t len, const char *key, bool *out)
{
    char needle[48];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *loc = strstr(payload, needle);
    if (loc == NULL) {
        return false;
    }

    loc = strchr(loc + strlen(needle), ':');
    if (loc == NULL) {
        return false;
    }

    while (*loc == ' ' || *loc == '\t' || *loc == '\r' || *loc == '\n') {
        loc++;
    }

    if (strncmp(loc, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(loc, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

static esp_err_t network_manager_apply_wifi_command(const char *payload, size_t len)
{
    char type[24] = {0};
    char ssid[sizeof(configured_ssid)] = {0};
    char password[sizeof(configured_password)] = {0};
    bool save = false;
    bool restart = false;

    if (!extract_json_string(payload, len, "type", type, sizeof(type))) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strcmp(type, "wifi_config") != 0) {
        return ESP_ERR_INVALID_ARG;
    }

    extract_json_string(payload, len, "ssid", ssid, sizeof(ssid));
    extract_json_string(payload, len, "password", password, sizeof(password));
    extract_json_bool(payload, len, "save", &save);
    extract_json_bool(payload, len, "restart", &restart);

    if (ssid[0] == '\0' || password[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    network_manager_set_runtime_wifi_config(ssid, password);
    if (save) {
        esp_err_t err = network_manager_store_wifi_to_nvs(ssid, password);
        if (err != ESP_OK) {
            return err;
        }
    }

    ESP_LOGI(TAG, "Wi-Fi command accepted for SSID=%s", ssid);
    if (restart) {
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_restart();
    }

    return ESP_OK;
}

static network_status_snapshot_t status_get_snapshot(void)
{
    network_status_snapshot_t snapshot;

    portENTER_CRITICAL(&status_lock);
    snapshot = status_snapshot;
    portEXIT_CRITICAL(&status_lock);

    return snapshot;
}

static void status_set_mqtt_connected(void)
{
    portENTER_CRITICAL(&status_lock);
    status_snapshot.mqtt_connected = true;
    status_snapshot.mqtt_retrying = false;
    status_snapshot.mqtt_component = COMPONENT_STATUS_CONNECTED;
    status_snapshot.last_heartbeat_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    portEXIT_CRITICAL(&status_lock);
}

static void status_set_mqtt_disconnected(void)
{
    portENTER_CRITICAL(&status_lock);
    status_snapshot.mqtt_connected = false;
    status_snapshot.mqtt_retrying = true;
    status_snapshot.mqtt_component = COMPONENT_STATUS_RETRYING;
    portEXIT_CRITICAL(&status_lock);
}

static uint32_t status_note_wifi_disconnected(void)
{
    uint32_t attempts;

    portENTER_CRITICAL(&status_lock);
    status_snapshot.wifi_connected = false;
    status_snapshot.wifi_component = COMPONENT_STATUS_DISCONNECTED;
    status_snapshot.mqtt_connected = false;
    status_snapshot.mqtt_component = COMPONENT_STATUS_DISCONNECTED;
    status_snapshot.reconnect_attempts++;
    attempts = status_snapshot.reconnect_attempts;
    portEXIT_CRITICAL(&status_lock);

    return attempts;
}

static void status_set_wifi_connected(void)
{
    portENTER_CRITICAL(&status_lock);
    status_snapshot.wifi_connected = true;
    status_snapshot.wifi_component = COMPONENT_STATUS_CONNECTED;
    status_snapshot.reconnect_attempts = 0;
    portEXIT_CRITICAL(&status_lock);
}

static void status_note_heartbeat(void)
{
    portENTER_CRITICAL(&status_lock);
    status_snapshot.last_heartbeat_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    portEXIT_CRITICAL(&status_lock);
}

static void store_offline_message(const network_telemetry_message_t *message)
{
    if (message == NULL) return;

    portENTER_CRITICAL(&offline_lock);

    if (!message->critical) {
        latest_normal_offline = *message;
        has_latest_normal_offline = true;
        portEXIT_CRITICAL(&offline_lock);
        return;
    }

    critical_offline[critical_head] = *message;
    critical_head = (critical_head + 1) % CRITICAL_OFFLINE_DEPTH;

    if (critical_count < CRITICAL_OFFLINE_DEPTH) {
        critical_count++;
    }

    portEXIT_CRITICAL(&offline_lock);
}

static bool take_latest_normal_offline(network_telemetry_message_t *message)
{
    bool has_message;

    portENTER_CRITICAL(&offline_lock);
    has_message = has_latest_normal_offline;
    if (has_message) {
        *message = latest_normal_offline;
        has_latest_normal_offline = false;
    }
    portEXIT_CRITICAL(&offline_lock);

    return has_message;
}

static bool take_next_critical_offline(network_telemetry_message_t *message)
{
    bool has_message;

    portENTER_CRITICAL(&offline_lock);
    has_message = critical_count > 0;
    if (has_message) {
        uint8_t index = (critical_head + CRITICAL_OFFLINE_DEPTH - critical_count) % CRITICAL_OFFLINE_DEPTH;
        *message = critical_offline[index];
        critical_count--;
    }
    portEXIT_CRITICAL(&offline_lock);

    return has_message;
}

static void flush_offline_messages(void)
{
    network_telemetry_message_t message;
    network_status_snapshot_t snapshot = status_get_snapshot();

    if (!mqtt_client || !snapshot.mqtt_connected) return;

    if (take_latest_normal_offline(&message)) {
        esp_mqtt_client_publish(
            mqtt_client,
            message.topic[0] != '\0' ? message.topic : YATRI_TELEMETRY_TOPIC,
            message.payload,
            0,
            message.qos,
            0
        );
    }

    while (take_next_critical_offline(&message)) {
        esp_mqtt_client_publish(
            mqtt_client,
            message.topic[0] != '\0' ? message.topic : YATRI_TELEMETRY_TOPIC,
            message.payload,
            0,
            message.qos,
            0
        );
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data);

static void mqtt_app_start(void)
{
    if (mqtt_client != NULL) return;

    static char lwt_payload[128];
    snprintf(lwt_payload, sizeof(lwt_payload),
             "{\"device_id\":\"%s\",\"device_name\":\"%s\",\"status\":\"offline\"}",
             YATRI_DEVICE_ID, configured_device_name);

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = configured_mqtt_uri,
        .credentials = {
            .username = configured_mqtt_username[0] != '\0' ? configured_mqtt_username : NULL,
            .client_id = YATRI_DEVICE_ID,
            .authentication = {
                .password = configured_mqtt_password[0] != '\0' ? configured_mqtt_password : NULL,
            },
        },
        .session = {
            .last_will = {
                .topic = "tracker/status",
                .msg = lwt_payload,
                .qos = 1,
                .retain = 1,
            },
            .disable_clean_session = false,
            .keepalive = 30,
        },
        .network.disable_auto_reconnect = false,
    };

    mqtt_client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}

static const char *wifi_disconnect_hint(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_FAIL:
        return "auth failed; check Wi-Fi password";
    case WIFI_REASON_NO_AP_FOUND:
        return "SSID not found; check 2.4 GHz Wi-Fi";
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
        return "association/handshake failed";
    case WIFI_REASON_BEACON_TIMEOUT:
        return "beacon timeout";
    default:
        return "ESP-IDF reason code";
    }
}

static esp_err_t validate_wifi_config(void)
{
    if (!has_runtime_wifi_config || configured_ssid[0] == '\0') {
        ESP_LOGW(TAG, "Wi-Fi is not configured; provisioning portal will start.");
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(configured_ssid, "YOUR_SSID") == 0 || strcmp(configured_password, "YOUR_PASSWORD") == 0) {
        ESP_LOGE(TAG, "Wi-Fi credentials are still placeholders.");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

static void factory_reset_task(void *arg)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << YATRI_FACTORY_RESET_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    uint32_t pressed_since_ms = 0;
    while (1) {
        bool pressed = gpio_get_level(YATRI_FACTORY_RESET_GPIO) == 0;
        uint32_t now = network_now_ms();
        if (pressed) {
            if (pressed_since_ms == 0) {
                pressed_since_ms = now;
            } else if ((now - pressed_since_ms) >= FACTORY_RESET_HOLD_MS) {
                ESP_LOGW(TAG, "Factory reset requested; clearing saved settings");
                factory_reset_settings();
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
        } else {
            pressed_since_ms = 0;
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch (event->event_id) {
    case MQTT_EVENT_CONNECTED:
        status_set_mqtt_connected();

        xEventGroupSetBits(network_events, MQTT_CONNECTED_BIT);

        esp_mqtt_client_subscribe(mqtt_client, YATRI_COMMAND_TOPIC, 0);
        esp_mqtt_client_publish(mqtt_client, "tracker/status",
                                "{\"status\":\"online\"}", 0, 1, 1);
        flush_offline_messages();

        ESP_LOGI(TAG, "MQTT/cloud connected");
        break;

    case MQTT_EVENT_DISCONNECTED:
        status_set_mqtt_disconnected();

        xEventGroupClearBits(network_events, MQTT_CONNECTED_BIT);

        ESP_LOGW(TAG, "MQTT/cloud disconnected");
        break;

    case MQTT_EVENT_DATA:
        ESP_LOGI(
            TAG,
            "Command topic=%.*s data=%.*s",
            event->topic_len,
            event->topic,
            event->data_len,
            event->data
        );
        if (event->data_len > 0 && event->data != NULL) {
            network_manager_apply_wifi_command(event->data, event->data_len);
        }
        break;

    default:
        break;
    }
}

static void wifi_reconnect_task(void *arg)
{
    network_status_snapshot_t snapshot = status_get_snapshot();
    uint32_t attempt = snapshot.reconnect_attempts;
    uint32_t backoff_ms = 1000U << (attempt > 5 ? 5 : attempt);

    vTaskDelay(pdMS_TO_TICKS(backoff_ms));

    ESP_LOGI(TAG, "Retrying Wi-Fi connection...");
    esp_wifi_connect();

    wifi_reconnect_task_handle = NULL;
    vTaskDelete(NULL);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (configured_ssid[0] != '\0') {
            ESP_LOGI(TAG, "Wi-Fi started, connecting to SSID: %s", configured_ssid);
            esp_wifi_connect();
        } else {
            ESP_LOGI(TAG, "Wi-Fi STA started for provisioning scans");
        }

    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconnected = event_data;
        uint32_t attempts = status_note_wifi_disconnected();
        uint32_t now = network_now_ms();

        if (wifi_failure_started_ms == 0) {
            wifi_failure_started_ms = now;
        }

        xEventGroupClearBits(network_events, WIFI_CONNECTED_BIT | MQTT_CONNECTED_BIT);

        ESP_LOGW(
            TAG,
            "Wi-Fi disconnected reason=%u (%s), attempt=%lu",
            disconnected->reason,
            wifi_disconnect_hint(disconnected->reason),
            (unsigned long)attempts
        );

        if (wifi_reconnect_task_handle == NULL) {
            xTaskCreatePinnedToCore(
                wifi_reconnect_task,
                "wifi_retry",
                2048,
                NULL,
                4,
                &wifi_reconnect_task_handle,
                YATRI_NETWORK_TASK_CORE
            );
        }

        if (!provisioning_active &&
            (attempts == 1 || (now - wifi_failure_started_ms) >= WIFI_PROVISION_TIMEOUT_MS)) {
            esp_err_t portal_err = start_provisioning_portal();
            if (portal_err != ESP_OK) {
                ESP_LOGW(TAG, "Unable to start Wi-Fi setup portal: %s", esp_err_to_name(portal_err));
            }
        }

    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event_ip = event_data;

        status_set_wifi_connected();
        wifi_failure_started_ms = 0;

        xEventGroupSetBits(network_events, WIFI_CONNECTED_BIT);

        ESP_LOGI(TAG, "Wi-Fi connected. Got IP: " IPSTR, IP2STR(&event_ip->ip_info.ip));

        mqtt_app_start();
    }
}

static void network_task(void *arg)
{
    network_telemetry_message_t message;

    while (1) {
        if (xQueueReceive(publish_queue, &message, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        network_status_snapshot_t snapshot = status_get_snapshot();
        if (!snapshot.mqtt_connected || mqtt_client == NULL) {
            store_offline_message(&message);
            continue;
        }

        int msg_id = esp_mqtt_client_publish(
            mqtt_client,
            message.topic[0] != '\0' ? message.topic : YATRI_TELEMETRY_TOPIC,
            message.payload,
            0,
            message.qos,
            0
        );

        status_note_heartbeat();

        ESP_LOGD(
            TAG,
            "Published telemetry seq=%lu msg_id=%d qos=%u",
            (unsigned long)message.sequence_number,
            msg_id,
            message.qos
        );
    }
}

esp_err_t network_manager_init(void)
{
    if (YATRI_WIFI_SSID[0] != '\0') {
        network_manager_set_runtime_wifi_config(YATRI_WIFI_SSID, YATRI_WIFI_PASS);
    }
    ESP_RETURN_ON_ERROR(network_manager_load_wifi_from_nvs(), TAG, "Unable to load Wi-Fi settings");
    validate_wifi_config();

    if (network_events == NULL) {
        network_events = xEventGroupCreate();
    }

    if (publish_queue == NULL) {
        publish_queue = xQueueCreate(NETWORK_QUEUE_DEPTH, sizeof(network_telemetry_message_t));
    }

    if (network_events == NULL || publish_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());

    esp_err_t event_loop_err = esp_event_loop_create_default();
    if (event_loop_err != ESP_OK && event_loop_err != ESP_ERR_INVALID_STATE) {
        return event_loop_err;
    }

    if (sta_netif == NULL) {
        sta_netif = esp_netif_create_default_wifi_sta();
    }
    if (ap_netif == NULL) {
        ap_netif = esp_netif_create_default_wifi_ap();
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            WIFI_EVENT,
            ESP_EVENT_ANY_ID,
            &wifi_event_handler,
            NULL,
            NULL
        )
    );

    ESP_ERROR_CHECK(
        esp_event_handler_instance_register(
            IP_EVENT,
            IP_EVENT_STA_GOT_IP,
            &wifi_event_handler,
            NULL,
            NULL
        )
    );

    if (factory_reset_task_handle == NULL) {
        xTaskCreatePinnedToCore(
            factory_reset_task,
            "factory_reset",
            2048,
            NULL,
            3,
            &factory_reset_task_handle,
            YATRI_NETWORK_TASK_CORE
        );
    }

    if (has_runtime_wifi_config) {
        wifi_config_t wifi_config = {0};

        strncpy((char *)wifi_config.sta.ssid, configured_ssid, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, configured_password, sizeof(wifi_config.sta.password) - 1);

        /*
         * Use WIFI_AUTH_WPA_PSK for better compatibility with WPA/WPA2 mixed routers.
         * You can change this to WIFI_AUTH_WPA2_PSK if your router is strictly WPA2.
         */
        wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;

        wifi_config.sta.pmf_cfg.capable = true;
        wifi_config.sta.pmf_cfg.required = false;

        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    } else {
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    }

    /*
     * Disable power saving during connection testing.
     * After stable connection, you can change this back to WIFI_PS_MIN_MODEM.
     */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_LOGI(TAG, "Network manager initialized for %s",
             has_runtime_wifi_config ? configured_ssid : "provisioning mode");

    return ESP_OK;
}

esp_err_t network_manager_start(void)
{
    if (network_task_handle == NULL) {
        BaseType_t ok = xTaskCreatePinnedToCore(
            network_task,
            "network_task",
            4096,
            NULL,
            5,
            &network_task_handle,
            YATRI_NETWORK_TASK_CORE
        );

        if (ok != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (!has_runtime_wifi_config) {
        ESP_RETURN_ON_ERROR(start_provisioning_portal(), TAG, "Unable to start provisioning portal");
    }

    return esp_wifi_start();
}

esp_err_t network_manager_enqueue(const network_telemetry_message_t *message, TickType_t wait_ticks)
{
    if (publish_queue == NULL || message == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xQueueSend(publish_queue, message, wait_ticks) != pdTRUE) {
        if (message->critical) {
            store_offline_message(message);
        }

        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

network_status_snapshot_t network_manager_get_status(void)
{
    return status_get_snapshot();
}

const char *network_manager_status_string(void)
{
    network_status_snapshot_t snapshot = status_get_snapshot();

    if (snapshot.mqtt_connected) {
        return "CONNECTED";
    }

    if (snapshot.wifi_connected || snapshot.mqtt_retrying) {
        return "RETRYING";
    }

    return "DISCONNECTED";
}

void network_manager_set_low_power(bool enabled)
{
    esp_wifi_set_ps(enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE);

    portENTER_CRITICAL(&status_lock);
    status_snapshot.wifi_component = status_snapshot.wifi_connected
        ? COMPONENT_STATUS_CONNECTED
        : COMPONENT_STATUS_DISCONNECTED;
    portEXIT_CRITICAL(&status_lock);
}
