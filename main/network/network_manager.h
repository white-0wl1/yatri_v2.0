#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "telemetry/telemetry_packet.h"

#define NETWORK_PAYLOAD_MAX_BYTES 896
#define NETWORK_TOPIC_MAX_BYTES 64

typedef struct {
    char topic[NETWORK_TOPIC_MAX_BYTES];
    char payload[NETWORK_PAYLOAD_MAX_BYTES];
    uint8_t qos;
    bool critical;
    uint32_t sequence_number;
} network_telemetry_message_t;

typedef struct {
    bool wifi_connected;
    bool mqtt_connected;
    bool mqtt_retrying;
    uint32_t last_heartbeat_ms;
    uint32_t reconnect_attempts;
    component_status_t wifi_component;
    component_status_t mqtt_component;
} network_status_snapshot_t;

esp_err_t network_manager_init(void);
esp_err_t network_manager_start(void);
esp_err_t network_manager_enqueue(const network_telemetry_message_t *message, TickType_t wait_ticks);
network_status_snapshot_t network_manager_get_status(void);
const char *network_manager_status_string(void);
void network_manager_set_low_power(bool enabled);
