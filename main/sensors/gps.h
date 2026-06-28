#pragma once

#include "esp_err.h"
#include "telemetry/telemetry_packet.h"

esp_err_t gps_init(void);
esp_err_t gps_start_task(void);
bool gps_get_latest(gps_sample_t *sample);
component_status_t gps_get_component_status(void);
void gps_set_low_power(bool enabled);
