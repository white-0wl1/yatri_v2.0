#pragma once

#include "esp_err.h"
#include "telemetry/telemetry_packet.h"

esp_err_t power_manager_init(void);
void power_manager_apply_vehicle_status(vehicle_status_t status);
component_health_t power_manager_get_component_health(void);
