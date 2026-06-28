#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    VEHICLE_STATUS_BOOT = 0,
    VEHICLE_STATUS_MOVING,
    VEHICLE_STATUS_PARKED,
    VEHICLE_STATUS_IDLE,
    VEHICLE_STATUS_OFFLINE,
    VEHICLE_STATUS_GPS_LOST,
    VEHICLE_STATUS_EVENT_ACTIVE,
} vehicle_status_t;

typedef enum {
    COMPONENT_STATUS_ACTIVE = 0,
    COMPONENT_STATUS_LOW_POWER,
    COMPONENT_STATUS_OFF,
    COMPONENT_STATUS_ERROR,
    COMPONENT_STATUS_CONNECTED,
    COMPONENT_STATUS_SLEEPING,
    COMPONENT_STATUS_DISCONNECTED,
    COMPONENT_STATUS_RETRYING,
} component_status_t;

typedef enum {
    EVENT_NONE = 0,
    EVENT_HARSH_BRAKE,
    EVENT_CRASH_SUSPECTED,
    EVENT_SHARP_TURN,
    EVENT_OVERSPEED,
    EVENT_ROUTE_DEVIATION,
    EVENT_SUDDEN_STOP,
} event_type_t;

typedef struct {
    float latitude;
    float longitude;
    float altitude_m;
    float speed_kmph;
    float heading;
    uint8_t satellites;
    uint8_t fix_quality;
    bool valid;
    uint32_t last_fix_ms;
} gps_sample_t;

typedef struct {
    float accel_x;
    float accel_y;
    float accel_z;
    float gyro_x;
    float gyro_y;
    float gyro_z;
    float mag_x;
    float mag_y;
    float mag_z;
    float roll;
    float pitch;
    float yaw;
    float compass_heading;
    bool movement_detected;
    bool valid;
    uint32_t sampled_ms;
} imu_sample_t;

typedef struct {
    char uid[16];
    bool present;
    bool known;
    uint32_t scanned_ms;
} rfid_sample_t;

typedef struct {
    component_status_t gps;
    component_status_t imu;
    component_status_t rfid;
    component_status_t wifi;
    component_status_t mqtt_or_cloud;
} component_health_t;

typedef struct {
    uint32_t sequence_number;
    int64_t timestamp;
    vehicle_status_t vehicle_status;
    gps_sample_t gps;
    imu_sample_t imu;
    rfid_sample_t rfid;
    component_health_t components;
    event_type_t event_type;
    bool gps_valid;
    bool rfid_present;
    bool priority;
    float battery_voltage;
    const char *network_status;
} telemetry_packet_t;

const char *vehicle_status_to_string(vehicle_status_t status);
const char *component_status_to_string(component_status_t status);
const char *event_type_to_string(event_type_t event_type);
esp_err_t telemetry_packet_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_status_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_gps_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_mpu9250_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_rfid_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_attendance_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
esp_err_t telemetry_event_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len);
