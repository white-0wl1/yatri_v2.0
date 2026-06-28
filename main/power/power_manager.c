#include "power/power_manager.h"
#include "network/network_manager.h"
#include "sensors/gps.h"
#include "sensors/imu_mpu6050.h"
#include "sensors/rfid_rc522.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "sdkconfig.h"

static const char *TAG = "power_manager";
static vehicle_status_t active_status = VEHICLE_STATUS_BOOT;
static component_health_t health = {
    .gps = COMPONENT_STATUS_ACTIVE,
    .imu = COMPONENT_STATUS_ACTIVE,
    .rfid = COMPONENT_STATUS_OFF,
    .wifi = COMPONENT_STATUS_DISCONNECTED,
    .mqtt_or_cloud = COMPONENT_STATUS_DISCONNECTED,
};

esp_err_t power_manager_init(void)
{
#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_config = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 80,
        .light_sleep_enable = true,
    };
    esp_err_t err = esp_pm_configure(&pm_config);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure failed: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "Power management enabled: DFS + light sleep");
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is off; enable it in menuconfig for DFS/light sleep");
#endif
    return ESP_OK;
}

void power_manager_apply_vehicle_status(vehicle_status_t status)
{
    if (status == active_status) {
        return;
    }
    active_status = status;

    switch (status) {
    case VEHICLE_STATUS_PARKED:
        gps_set_low_power(false);
        imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
        network_manager_set_low_power(false);
        break;
    case VEHICLE_STATUS_IDLE:
        gps_set_low_power(false);
        imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
        network_manager_set_low_power(false);
        break;
    case VEHICLE_STATUS_EVENT_ACTIVE:
    case VEHICLE_STATUS_MOVING:
        gps_set_low_power(false);
        imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
        network_manager_set_low_power(false);
        break;
    case VEHICLE_STATUS_OFFLINE:
        gps_set_low_power(false);
        imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
        network_manager_set_low_power(false);
        break;
    case VEHICLE_STATUS_GPS_LOST:
        gps_set_low_power(false);
        imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
        network_manager_set_low_power(false);
        break;
    default:
        break;
    }

    network_status_snapshot_t net = network_manager_get_status();
    health.gps = gps_get_component_status();
    health.imu = imu_mpu6050_get_component_status();
    health.rfid = rfid_rc522_get_component_status();
    health.wifi = net.wifi_component;
    health.mqtt_or_cloud = net.mqtt_component;
    ESP_LOGI(TAG, "Power mode applied for vehicle status %s", vehicle_status_to_string(status));
}

component_health_t power_manager_get_component_health(void)
{
    network_status_snapshot_t net = network_manager_get_status();
    health.gps = gps_get_component_status();
    health.imu = imu_mpu6050_get_component_status();
    health.rfid = rfid_rc522_get_component_status();
    health.wifi = net.wifi_component;
    health.mqtt_or_cloud = net.mqtt_component;
    return health;
}
