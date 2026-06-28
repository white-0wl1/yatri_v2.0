#pragma once

#include "esp_err.h"
#include "telemetry/telemetry_packet.h"

typedef enum {
    IMU_POWER_NORMAL = 0,
    IMU_POWER_LOW,
    IMU_POWER_SLEEP,
} imu_power_mode_t;

esp_err_t imu_mpu6050_init(void);
esp_err_t imu_mpu6050_read(imu_sample_t *sample);
esp_err_t imu_mpu6050_set_power_mode(imu_power_mode_t mode);
component_status_t imu_mpu6050_get_component_status(void);
