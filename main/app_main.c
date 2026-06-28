#include "config/device_config.h"
#include "network/network_manager.h"
#include "power/power_manager.h"
#include "sensors/gps.h"
#include "sensors/imu_mpu6050.h"
#include "sensors/rfid_rc522.h"
#include "telemetry/telemetry_packet.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <string.h>
#include <time.h>

static const char *TAG = "yatri_app";
static TaskHandle_t sensor_manager_handle;
static TaskHandle_t diagnostics_handle;
static uint32_t sequence_number;

typedef esp_err_t (*telemetry_json_builder_t)(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);

typedef struct {
    vehicle_status_t status;
    event_type_t event_type;
    bool movement_detected;
    bool gps_lost;
} vehicle_decision_t;

static double degrees_to_radians(double degrees)
{
    return degrees * M_PI / 180.0;
}

static float location_distance_meters(const gps_sample_t *a, const gps_sample_t *b)
{
    if (a == NULL || b == NULL || !a->valid || !b->valid) {
        return 0.0f;
    }

    const double earth_radius_m = 6371000.0;
    double lat1 = degrees_to_radians(a->latitude);
    double lat2 = degrees_to_radians(b->latitude);
    double dlat = degrees_to_radians(b->latitude - a->latitude);
    double dlon = degrees_to_radians(b->longitude - a->longitude);
    double sin_dlat = sin(dlat / 2.0);
    double sin_dlon = sin(dlon / 2.0);
    double h = sin_dlat * sin_dlat + cos(lat1) * cos(lat2) * sin_dlon * sin_dlon;
    return (float)(earth_radius_m * 2.0 * atan2(sqrt(h), sqrt(1.0 - h)));
}

static float accel_magnitude_g(const imu_sample_t *imu)
{
    if (imu == NULL || !imu->valid) {
        return 0.0f;
    }
    return sqrtf(imu->accel_x * imu->accel_x + imu->accel_y * imu->accel_y + imu->accel_z * imu->accel_z);
}

static float gyro_magnitude_dps(const imu_sample_t *imu)
{
    if (imu == NULL || !imu->valid) {
        return 0.0f;
    }
    return sqrtf(imu->gyro_x * imu->gyro_x + imu->gyro_y * imu->gyro_y + imu->gyro_z * imu->gyro_z);
}

static bool gps_has_motion_quality(const gps_sample_t *gps)
{
    return gps != NULL && gps->fix_quality > 0 &&
           gps->satellites >= YATRI_GPS_MIN_MOTION_SATELLITES;
}

static vehicle_decision_t decide_vehicle_status(const gps_sample_t *gps,
                                                const gps_sample_t *last_moving_gps,
                                                const imu_sample_t *imu,
                                                float previous_accel_g,
                                                uint32_t last_motion_ms,
                                                uint32_t now_ms,
                                                network_status_snapshot_t net)
{
    vehicle_decision_t decision = {
        .status = VEHICLE_STATUS_IDLE,
        .event_type = EVENT_NONE,
    };

    bool gps_recent = gps != NULL && gps->valid &&
        (now_ms - gps->last_fix_ms) <= (YATRI_GPS_FIX_TIMEOUT_SECONDS * 1000U);
    bool gps_motion_quality = gps_recent && gps_has_motion_quality(gps);
    float accel_g = accel_magnitude_g(imu);
    float gyro_dps = gyro_magnitude_dps(imu);
    bool imu_motion = imu != NULL && imu->valid &&
        (fabsf(accel_g - 1.0f) > YATRI_IMU_MOTION_THRESHOLD || gyro_dps > YATRI_SHARP_TURN_GYRO_DPS);
    bool gps_speed_motion = gps_motion_quality && gps->speed_kmph > YATRI_MOVING_SPEED_THRESHOLD_KMPH;
    bool location_motion = gps_motion_quality && gps->speed_kmph > YATRI_GPS_STATIONARY_SPEED_KMPH &&
        last_moving_gps != NULL && last_moving_gps->valid &&
        location_distance_meters(gps, last_moving_gps) > YATRI_LOCATION_CHANGE_THRESHOLD_METERS;
    bool offline = !net.wifi_connected && (now_ms - net.last_heartbeat_ms) > (YATRI_GPS_FIX_TIMEOUT_SECONDS * 1000U);

    decision.gps_lost = !gps_recent;
    decision.movement_detected = gps_speed_motion || location_motion || imu_motion;

    if (imu != NULL && imu->valid) {
        float accel_delta = fabsf(accel_g - previous_accel_g);
        if (accel_g > YATRI_CRASH_ACCEL_THRESHOLD_G) {
            decision.event_type = EVENT_CRASH_SUSPECTED;
        } else if (accel_delta > YATRI_HARSH_BRAKE_DELTA_G) {
            decision.event_type = EVENT_HARSH_BRAKE;
        } else if (gyro_dps > YATRI_SHARP_TURN_GYRO_DPS) {
            decision.event_type = EVENT_SHARP_TURN;
        }
    }
    if (gps_recent && gps->speed_kmph > YATRI_OVERSPEED_THRESHOLD_KMPH) {
        decision.event_type = EVENT_OVERSPEED;
    }

    if (decision.event_type != EVENT_NONE) {
        decision.status = VEHICLE_STATUS_EVENT_ACTIVE;
    } else if (offline) {
        decision.status = VEHICLE_STATUS_OFFLINE;
    } else if (decision.gps_lost) {
        decision.status = VEHICLE_STATUS_GPS_LOST;
    } else if (decision.movement_detected) {
        decision.status = VEHICLE_STATUS_MOVING;
    } else if ((now_ms - last_motion_ms) >= (YATRI_PARKED_AFTER_SECONDS * 1000U)) {
        decision.status = VEHICLE_STATUS_PARKED;
    } else {
        decision.status = VEHICLE_STATUS_IDLE;
    }

    return decision;
}

static uint32_t publish_interval_ms(vehicle_status_t status)
{
    switch (status) {
    case VEHICLE_STATUS_EVENT_ACTIVE:
        return 1000;
    case VEHICLE_STATUS_MOVING:
        return YATRI_HEARTBEAT_MOVING_SECONDS * 1000U;
    case VEHICLE_STATUS_GPS_LOST:
        return 5000;
    case VEHICLE_STATUS_IDLE:
        return YATRI_HEARTBEAT_IDLE_SECONDS * 1000U;
    case VEHICLE_STATUS_PARKED:
    case VEHICLE_STATUS_OFFLINE:
        return YATRI_HEARTBEAT_PARKED_SECONDS * 1000U;
    default:
        return 10000;
    }
}

static uint32_t sensor_interval_ms(vehicle_status_t status)
{
    switch (status) {
    case VEHICLE_STATUS_EVENT_ACTIVE:
        return 100;
    case VEHICLE_STATUS_PARKED:
    case VEHICLE_STATUS_OFFLINE:
        return 1000;
    default:
        return 500;
    }
}

static void build_and_enqueue_packet(vehicle_status_t status,
                                     event_type_t event_type,
                                     const gps_sample_t *gps,
                                     const imu_sample_t *imu,
                                     const rfid_sample_t *rfid,
                                     bool priority)
{
    telemetry_packet_t packet;
    memset(&packet, 0, sizeof(packet));
    packet.sequence_number = ++sequence_number;
    packet.timestamp = (int64_t)time(NULL);
    packet.vehicle_status = status;
    packet.gps = gps != NULL ? *gps : (gps_sample_t){0};
    packet.imu = imu != NULL ? *imu : (imu_sample_t){0};
    packet.rfid = rfid != NULL ? *rfid : (rfid_sample_t){0};
    packet.components = power_manager_get_component_health();
    packet.event_type = event_type;
    packet.gps_valid = gps != NULL && gps->valid;
    packet.rfid_present = rfid != NULL && rfid->present;
    packet.priority = priority;
    packet.battery_voltage = 0.0f;
    packet.network_status = network_manager_status_string();

    typedef struct {
        const char *topic;
        uint8_t qos;
        bool critical;
        bool enabled;
        telemetry_json_builder_t builder;
    } topic_publish_t;

    topic_publish_t publishes[] = {
        {YATRI_TELEMETRY_TOPIC, priority ? 1 : 0, priority, true, telemetry_packet_to_json},
        {"tracker/status", 0, false, true, telemetry_status_to_json},
        {"tracker/gps", 0, false, gps != NULL, telemetry_gps_to_json},
        {"tracker/mpu9250", 0, false, imu != NULL, telemetry_mpu9250_to_json},
        {"tracker/events", 1, true, event_type != EVENT_NONE, telemetry_event_to_json},
        {"tracker/rfid", 1, true, rfid != NULL && rfid->present, telemetry_rfid_to_json},
        {"tracker/attendance", 1, true, rfid != NULL && rfid->present, telemetry_attendance_to_json},
    };

    for (size_t i = 0; i < sizeof(publishes) / sizeof(publishes[0]); i++) {
        if (!publishes[i].enabled) {
            continue;
        }

        network_telemetry_message_t message = {
            .qos = publishes[i].qos,
            .critical = publishes[i].critical,
            .sequence_number = packet.sequence_number,
        };
        strncpy(message.topic, publishes[i].topic, sizeof(message.topic) - 1);
        message.topic[sizeof(message.topic) - 1] = '\0';

        if (publishes[i].builder(&packet, message.payload, sizeof(message.payload)) == ESP_OK) {
            network_manager_enqueue(&message, pdMS_TO_TICKS(50));
        }
    }

    ESP_LOGD(TAG, "Queued telemetry seq=%lu status=%s event=%s rfid=%s",
             (unsigned long)packet.sequence_number,
             vehicle_status_to_string(status),
             event_type_to_string(event_type),
             packet.rfid_present ? packet.rfid.uid : "--");
}

static void sensor_manager_task(void *arg)
{
    gps_sample_t gps = {0};
    gps_sample_t last_moving_gps = {0};
    imu_sample_t imu = {0};
    rfid_sample_t rfid = {0};
    rfid_sample_t publish_rfid = {0};
    vehicle_status_t current_status = VEHICLE_STATUS_BOOT;
    uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    uint32_t last_motion_ms = now_ms;
    uint32_t last_publish_ms = 0;
    uint32_t last_priority_publish_ms = 0;
    uint32_t event_capture_until_ms = 0;
    float previous_accel_g = 1.0f;

    power_manager_apply_vehicle_status(VEHICLE_STATUS_IDLE);

    while (1) {
        now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
        gps_get_latest(&gps);
        imu_mpu6050_read(&imu);
        bool has_rfid_scan = rfid_rc522_scan(&rfid) == ESP_OK;
        if (has_rfid_scan) {
            publish_rfid = rfid;
        } else {
            memset(&publish_rfid, 0, sizeof(publish_rfid));
        }

        network_status_snapshot_t net = network_manager_get_status();
        vehicle_decision_t decision = decide_vehicle_status(&gps, &last_moving_gps, &imu,
                                                            previous_accel_g, last_motion_ms,
                                                            now_ms, net);
        if (imu.valid) {
            previous_accel_g = accel_magnitude_g(&imu);
        }

        if (decision.movement_detected) {
            last_motion_ms = now_ms;
            if (gps.valid) {
                last_moving_gps = gps;
            }
        }

        if (decision.status == VEHICLE_STATUS_EVENT_ACTIVE) {
            event_capture_until_ms = now_ms + 5000;
        } else if (now_ms < event_capture_until_ms) {
            decision.status = VEHICLE_STATUS_EVENT_ACTIVE;
        }

        if (decision.status != current_status) {
            current_status = decision.status;
            power_manager_apply_vehicle_status(current_status);
        }

        bool due = (now_ms - last_publish_ms) >= publish_interval_ms(current_status);
        bool priority = decision.event_type != EVENT_NONE &&
            (now_ms - last_priority_publish_ms) >= publish_interval_ms(VEHICLE_STATUS_EVENT_ACTIVE);
        if (due || priority || has_rfid_scan) {
            build_and_enqueue_packet(current_status, decision.event_type, &gps, &imu,
                                     has_rfid_scan ? &publish_rfid : NULL,
                                     priority || has_rfid_scan);
            last_publish_ms = now_ms;
            if (priority) {
                last_priority_publish_ms = now_ms;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(sensor_interval_ms(current_status)));
    }
}

static void diagnostics_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(60000));
        network_status_snapshot_t net = network_manager_get_status();
        ESP_LOGI(TAG, "diag heap=%lu min_heap=%lu sensor_stack=%u diag_stack=%u wifi=%s mqtt=%s attempts=%lu",
                 (unsigned long)esp_get_free_heap_size(),
                 (unsigned long)esp_get_minimum_free_heap_size(),
                 sensor_manager_handle ? (unsigned)uxTaskGetStackHighWaterMark(sensor_manager_handle) : 0,
                 diagnostics_handle ? (unsigned)uxTaskGetStackHighWaterMark(diagnostics_handle) : 0,
                 component_status_to_string(net.wifi_component),
                 component_status_to_string(net.mqtt_component),
                 (unsigned long)net.reconnect_attempts);
    }
}

static bool log_optional_init(const char *name, esp_err_t err)
{
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "%s ready", name);
        return true;
    }

    ESP_LOGW(TAG, "%s unavailable: %s. Continuing without reboot.", name, esp_err_to_name(err));
    return false;
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    ESP_ERROR_CHECK(power_manager_init());

    bool network_ready = log_optional_init("Network manager", network_manager_init());
    bool gps_ready = log_optional_init("GPS", gps_init());
    log_optional_init("IMU", imu_mpu6050_init());
    log_optional_init("RFID RC522", rfid_rc522_init());

    if (gps_ready) {
        log_optional_init("GPS task", gps_start_task());
    }

    if (network_ready) {
        log_optional_init("Network task", network_manager_start());
    }

    xTaskCreatePinnedToCore(
        sensor_manager_task,
        "sensor_manager",
        6144,
        NULL,
        6,
        &sensor_manager_handle,
        YATRI_SENSOR_TASK_CORE
    );
    xTaskCreatePinnedToCore(
        diagnostics_task,
        "diagnostics",
        3072,
        NULL,
        2,
        &diagnostics_handle,
        YATRI_SENSOR_TASK_CORE
    );
}
