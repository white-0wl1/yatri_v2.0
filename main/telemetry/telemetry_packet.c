#include "telemetry/telemetry_packet.h"
#include "config/device_config.h"
#include "esp_log.h"
#include <stdio.h>

static const char *TAG = "telemetry_packet";

static esp_err_t check_json_result(int written, size_t buffer_len)
{
    if (written < 0 || (size_t)written >= buffer_len) {
        ESP_LOGW(TAG, "Telemetry JSON truncated; increase NETWORK_PAYLOAD_MAX_BYTES");
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

const char *vehicle_status_to_string(vehicle_status_t status)
{
    switch (status) {
    case VEHICLE_STATUS_BOOT: return "BOOT";
    case VEHICLE_STATUS_MOVING: return "MOVING";
    case VEHICLE_STATUS_PARKED: return "PARKED";
    case VEHICLE_STATUS_IDLE: return "IDLE";
    case VEHICLE_STATUS_OFFLINE: return "OFFLINE";
    case VEHICLE_STATUS_GPS_LOST: return "GPS_LOST";
    case VEHICLE_STATUS_EVENT_ACTIVE: return "EVENT_ACTIVE";
    default: return "UNKNOWN";
    }
}

const char *component_status_to_string(component_status_t status)
{
    switch (status) {
    case COMPONENT_STATUS_ACTIVE: return "ACTIVE";
    case COMPONENT_STATUS_LOW_POWER: return "LOW_POWER";
    case COMPONENT_STATUS_OFF: return "OFF";
    case COMPONENT_STATUS_ERROR: return "ERROR";
    case COMPONENT_STATUS_CONNECTED: return "CONNECTED";
    case COMPONENT_STATUS_SLEEPING: return "SLEEPING";
    case COMPONENT_STATUS_DISCONNECTED: return "DISCONNECTED";
    case COMPONENT_STATUS_RETRYING: return "RETRYING";
    default: return "UNKNOWN";
    }
}

const char *event_type_to_string(event_type_t event_type)
{
    switch (event_type) {
    case EVENT_NONE: return "NONE";
    case EVENT_HARSH_BRAKE: return "HARSH_BRAKE";
    case EVENT_CRASH_SUSPECTED: return "CRASH_SUSPECTED";
    case EVENT_SHARP_TURN: return "SHARP_TURN";
    case EVENT_OVERSPEED: return "OVERSPEED";
    case EVENT_ROUTE_DEVIATION: return "ROUTE_DEVIATION";
    case EVENT_SUDDEN_STOP: return "SUDDEN_STOP";
    default: return "UNKNOWN";
    }
}

esp_err_t telemetry_packet_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    if (packet == NULL || buffer == NULL || buffer_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    int written = snprintf(buffer, buffer_len,
        "{"
        "\"device_id\":\"%s\",\"school_id\":\"%s\",\"bus_id\":\"%s\",\"trip_id\":\"%s\","
        "\"firmware_version\":\"%s\",\"sequence_number\":%lu,\"timestamp\":%lld,"
        "\"vehicle_status\":\"%s\",\"gps_valid\":%s,"
        "\"gps\":{\"lat\":%.6f,\"lon\":%.6f,\"altitude_m\":%.2f,\"speed_kmph\":%.2f,\"heading\":%.1f,"
        "\"satellites\":%u,\"fix_quality\":%u},"
        "\"speed_kmph\":%.2f,\"heading\":%.1f,\"battery_voltage\":%.2f,"
        "\"network_status\":\"%s\","
        "\"component_status\":{\"gps\":\"%s\",\"imu\":\"%s\",\"rfid\":\"%s\",\"wifi\":\"%s\",\"mqtt_or_cloud\":\"%s\"},"
        "\"imu_valid\":%s,"
        "\"imu\":{\"accel\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"gyro\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"mag\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"roll\":%.2f,\"pitch\":%.2f,\"yaw\":%.2f,\"compass_heading\":%.2f,"
        "\"movement\":%s},"
        "\"rfid\":{\"present\":%s,\"uid\":\"%s\",\"known\":%s},"
        "\"event\":{\"active\":%s,\"type\":\"%s\",\"priority\":%s},"
        "\"status\":\"active\""
        "}",
        YATRI_DEVICE_ID, YATRI_SCHOOL_ID, YATRI_BUS_ID, YATRI_TRIP_ID,
        YATRI_FIRMWARE_VERSION, (unsigned long)packet->sequence_number, (long long)packet->timestamp,
        vehicle_status_to_string(packet->vehicle_status), packet->gps_valid ? "true" : "false",
        packet->gps.latitude, packet->gps.longitude, packet->gps.altitude_m, packet->gps.speed_kmph, packet->gps.heading,
        packet->gps.satellites, packet->gps.fix_quality,
        packet->gps.speed_kmph, packet->gps.heading, packet->battery_voltage,
        packet->network_status ? packet->network_status : "UNKNOWN",
        component_status_to_string(packet->components.gps),
        component_status_to_string(packet->components.imu),
        component_status_to_string(packet->components.rfid),
        component_status_to_string(packet->components.wifi),
        component_status_to_string(packet->components.mqtt_or_cloud),
        packet->imu.valid ? "true" : "false",
        packet->imu.accel_x, packet->imu.accel_y, packet->imu.accel_z,
        packet->imu.gyro_x, packet->imu.gyro_y, packet->imu.gyro_z,
        packet->imu.mag_x, packet->imu.mag_y, packet->imu.mag_z,
        packet->imu.roll, packet->imu.pitch, packet->imu.yaw, packet->imu.compass_heading,
        packet->imu.movement_detected ? "true" : "false",
        packet->rfid_present ? "true" : "false",
        packet->rfid.uid,
        packet->rfid.known ? "true" : "false",
        packet->event_type != EVENT_NONE ? "true" : "false",
        event_type_to_string(packet->event_type),
        packet->priority ? "true" : "false");

    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_status_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"device_id\":\"%s\",\"device_name\":\"%s\",\"timestamp\":%lld,"
        "\"status\":\"%s\",\"vehicle_status\":\"%s\",\"network_status\":\"%s\","
        "\"components\":{\"gps\":\"%s\",\"imu\":\"%s\",\"rfid\":\"%s\",\"wifi\":\"%s\",\"mqtt\":\"%s\"}}",
        YATRI_DEVICE_ID, YATRI_DEVICE_ID, (long long)packet->timestamp,
        "online", vehicle_status_to_string(packet->vehicle_status),
        packet->network_status ? packet->network_status : "UNKNOWN",
        component_status_to_string(packet->components.gps),
        component_status_to_string(packet->components.imu),
        component_status_to_string(packet->components.rfid),
        component_status_to_string(packet->components.wifi),
        component_status_to_string(packet->components.mqtt_or_cloud));
    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_gps_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"device_id\":\"%s\",\"bus_id\":\"%s\",\"trip_id\":\"%s\",\"timestamp\":%lld,"
        "\"valid\":%s,\"lat\":%.6f,\"lon\":%.6f,\"altitude_m\":%.2f,"
        "\"speed_kmph\":%.2f,\"heading\":%.1f,\"satellites\":%u,\"fix_quality\":%u}",
        YATRI_DEVICE_ID, YATRI_BUS_ID, YATRI_TRIP_ID, (long long)packet->timestamp,
        packet->gps_valid ? "true" : "false",
        packet->gps.latitude, packet->gps.longitude, packet->gps.altitude_m,
        packet->gps.speed_kmph, packet->gps.heading,
        packet->gps.satellites, packet->gps.fix_quality);
    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_mpu9250_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"device_id\":\"%s\",\"timestamp\":%lld,\"valid\":%s,"
        "\"accel\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"gyro\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"mag\":{\"x\":%.2f,\"y\":%.2f,\"z\":%.2f},"
        "\"roll\":%.2f,\"pitch\":%.2f,\"yaw\":%.2f,\"compass_heading\":%.2f,"
        "\"movement\":%s}",
        YATRI_DEVICE_ID, (long long)packet->timestamp, packet->imu.valid ? "true" : "false",
        packet->imu.accel_x, packet->imu.accel_y, packet->imu.accel_z,
        packet->imu.gyro_x, packet->imu.gyro_y, packet->imu.gyro_z,
        packet->imu.mag_x, packet->imu.mag_y, packet->imu.mag_z,
        packet->imu.roll, packet->imu.pitch, packet->imu.yaw, packet->imu.compass_heading,
        packet->imu.movement_detected ? "true" : "false");
    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_rfid_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"event\":\"%s\",\"device_id\":\"%s\",\"timestamp\":%lld,\"uid\":\"%s\","
        "\"reader\":\"RC522\",\"known\":%s,\"present\":%s}",
        packet->rfid.known ? "known_card" : "new_card",
        YATRI_DEVICE_ID, (long long)packet->timestamp, packet->rfid.uid,
        packet->rfid.known ? "true" : "false",
        packet->rfid_present ? "true" : "false");
    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_attendance_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"device_id\":\"%s\",\"device_name\":\"%s\",\"bus_id\":\"%s\",\"trip_id\":\"%s\","
        "\"timestamp\":%lld,\"uid\":\"%s\",\"lat\":%.6f,\"lon\":%.6f,\"altitude_m\":%.2f}",
        YATRI_DEVICE_ID, YATRI_DEVICE_ID, YATRI_BUS_ID, YATRI_TRIP_ID,
        (long long)packet->timestamp, packet->rfid.uid,
        packet->gps.latitude, packet->gps.longitude, packet->gps.altitude_m);
    return check_json_result(written, buffer_len);
}

esp_err_t telemetry_event_to_json(const telemetry_packet_t *packet, char *buffer, size_t buffer_len)
{
    int written = snprintf(buffer, buffer_len,
        "{\"device_id\":\"%s\",\"bus_id\":\"%s\",\"timestamp\":%lld,\"active\":%s,"
        "\"type\":\"%s\",\"priority\":%s,\"vehicle_status\":\"%s\","
        "\"lat\":%.6f,\"lon\":%.6f,\"speed_kmph\":%.2f}",
        YATRI_DEVICE_ID, YATRI_BUS_ID, (long long)packet->timestamp,
        packet->event_type != EVENT_NONE ? "true" : "false",
        event_type_to_string(packet->event_type),
        packet->priority ? "true" : "false",
        vehicle_status_to_string(packet->vehicle_status),
        packet->gps.latitude, packet->gps.longitude, packet->gps.speed_kmph);
    return check_json_result(written, buffer_len);
}
