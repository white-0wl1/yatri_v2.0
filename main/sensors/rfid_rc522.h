#pragma once

#include "esp_err.h"
#include "telemetry/telemetry_packet.h"

esp_err_t rfid_rc522_init(void);
esp_err_t rfid_rc522_scan(rfid_sample_t *sample);
component_status_t rfid_rc522_get_component_status(void);
