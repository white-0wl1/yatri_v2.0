#include "sensors/imu_mpu6050.h"
#include "config/device_config.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>
#include <string.h>

#define MPU6050_ADDR 0x68
#define MPU6050_REG_PWR_MGMT_1 0x6B
#define MPU6050_REG_SMPLRT_DIV 0x19
#define MPU6050_REG_CONFIG 0x1A
#define MPU6050_REG_GYRO_CONFIG 0x1B
#define MPU6050_REG_ACCEL_CONFIG 0x1C
#define MPU6050_REG_ACCEL_XOUT_H 0x3B
#define MPU6050_ACCEL_SCALE_LSB_PER_G 4096.0f
#define MPU6050_GYRO_SCALE_LSB_PER_DPS 65.5f
#define IMU_CALIBRATION_SAMPLES 64
#define IMU_GYRO_DEADBAND_DPS 0.6f
#define IMU_MAX_CONSECUTIVE_READ_FAILURES 3
#define IMU_COMPLEMENTARY_ALPHA 0.96f

static const char *TAG = "imu_mpu6050";
static i2c_master_bus_handle_t i2c_bus;
static i2c_master_dev_handle_t i2c_dev;
static component_status_t imu_status = COMPONENT_STATUS_OFF;
static imu_power_mode_t current_mode = IMU_POWER_SLEEP;
static imu_sample_t latest_good_sample;
static bool has_latest_good_sample;
static float gyro_bias_x;
static float gyro_bias_y;
static float gyro_bias_z;
static float filtered_roll;
static float filtered_pitch;
static float filtered_yaw;
static uint32_t last_filter_ms;
static bool has_filtered_attitude;
static uint8_t consecutive_read_failures;

typedef struct {
    float accel_x;
    float accel_y;
    float accel_z;
    float gyro_x;
    float gyro_y;
    float gyro_z;
} imu_reading_t;

static esp_err_t write_byte(uint8_t reg, uint8_t data)
{
    if (i2c_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t write_buf[2] = {reg, data};
    return i2c_master_transmit(i2c_dev, write_buf, sizeof(write_buf), pdMS_TO_TICKS(200));
}

static esp_err_t read_bytes(uint8_t reg, uint8_t *buf, size_t len)
{
    if (i2c_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    return i2c_master_transmit_receive(i2c_dev, &reg, 1, buf, len, pdMS_TO_TICKS(200));
}

static float apply_deadband(float value, float deadband)
{
    return fabsf(value) < deadband ? 0.0f : value;
}

static esp_err_t read_raw_imu(imu_reading_t *reading)
{
    if (reading == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t raw[14];
    esp_err_t err = read_bytes(MPU6050_REG_ACCEL_XOUT_H, raw, sizeof(raw));
    if (err != ESP_OK) {
        return err;
    }

    int16_t ax = (int16_t)((raw[0] << 8) | raw[1]);
    int16_t ay = (int16_t)((raw[2] << 8) | raw[3]);
    int16_t az = (int16_t)((raw[4] << 8) | raw[5]);
    int16_t gx = (int16_t)((raw[8] << 8) | raw[9]);
    int16_t gy = (int16_t)((raw[10] << 8) | raw[11]);
    int16_t gz = (int16_t)((raw[12] << 8) | raw[13]);

    if ((ax == 0 && ay == 0 && az == 0 && gx == 0 && gy == 0 && gz == 0) ||
        (ax == -1 && ay == -1 && az == -1 && gx == -1 && gy == -1 && gz == -1)) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    reading->accel_x = ax / MPU6050_ACCEL_SCALE_LSB_PER_G;
    reading->accel_y = ay / MPU6050_ACCEL_SCALE_LSB_PER_G;
    reading->accel_z = az / MPU6050_ACCEL_SCALE_LSB_PER_G;
    reading->gyro_x = (gx / MPU6050_GYRO_SCALE_LSB_PER_DPS) - gyro_bias_x;
    reading->gyro_y = (gy / MPU6050_GYRO_SCALE_LSB_PER_DPS) - gyro_bias_y;
    reading->gyro_z = (gz / MPU6050_GYRO_SCALE_LSB_PER_DPS) - gyro_bias_z;
    return ESP_OK;
}

static void store_sample_from_reading(const imu_reading_t *reading, imu_sample_t *sample)
{
    uint32_t sampled_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;

    sample->accel_x = reading->accel_x;
    sample->accel_y = reading->accel_y;
    sample->accel_z = reading->accel_z;
    sample->gyro_x = apply_deadband(reading->gyro_x, IMU_GYRO_DEADBAND_DPS);
    sample->gyro_y = apply_deadband(reading->gyro_y, IMU_GYRO_DEADBAND_DPS);
    sample->gyro_z = apply_deadband(reading->gyro_z, IMU_GYRO_DEADBAND_DPS);
    const float accel_roll = atan2f(sample->accel_y, sample->accel_z) * 57.2957795f;
    const float accel_pitch = atan2f(-sample->accel_x,
                                     sqrtf(sample->accel_y * sample->accel_y + sample->accel_z * sample->accel_z)) * 57.2957795f;
    float dt = 0.0f;
    if (has_filtered_attitude && sampled_ms > last_filter_ms) {
        dt = (sampled_ms - last_filter_ms) / 1000.0f;
    }

    if (!has_filtered_attitude || dt <= 0.0f || dt > 1.0f) {
        filtered_roll = accel_roll;
        filtered_pitch = accel_pitch;
        filtered_yaw = 0.0f;
        has_filtered_attitude = true;
    } else {
        filtered_roll = IMU_COMPLEMENTARY_ALPHA * (filtered_roll + sample->gyro_x * dt) +
                        (1.0f - IMU_COMPLEMENTARY_ALPHA) * accel_roll;
        filtered_pitch = IMU_COMPLEMENTARY_ALPHA * (filtered_pitch + sample->gyro_y * dt) +
                         (1.0f - IMU_COMPLEMENTARY_ALPHA) * accel_pitch;
        filtered_yaw += sample->gyro_z * dt;
    }
    last_filter_ms = sampled_ms;

    sample->roll = filtered_roll;
    sample->pitch = filtered_pitch;
    sample->yaw = filtered_yaw;
    sample->compass_heading = 0.0f;
    sample->movement_detected = fabsf(sqrtf(sample->accel_x * sample->accel_x +
                                            sample->accel_y * sample->accel_y +
                                            sample->accel_z * sample->accel_z) - 1.0f) > YATRI_IMU_MOTION_THRESHOLD ||
                                sqrtf(sample->gyro_x * sample->gyro_x +
                                      sample->gyro_y * sample->gyro_y +
                                      sample->gyro_z * sample->gyro_z) > YATRI_SHARP_TURN_GYRO_DPS;
    sample->sampled_ms = sampled_ms;
    sample->valid = true;

    latest_good_sample = *sample;
    has_latest_good_sample = true;
}

static esp_err_t configure_mpu6050_filters(void)
{
    esp_err_t err = write_byte(MPU6050_REG_CONFIG, 0x03);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to configure MPU6050 DLPF: %s", esp_err_to_name(err));
        return err;
    }

    err = write_byte(MPU6050_REG_ACCEL_CONFIG, 0x10);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to configure MPU6050 accel range: %s", esp_err_to_name(err));
        return err;
    }

    err = write_byte(MPU6050_REG_GYRO_CONFIG, 0x08);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to configure MPU6050 gyro range: %s", esp_err_to_name(err));
        return err;
    }

    return write_byte(MPU6050_REG_SMPLRT_DIV, 0x07);
}

static void calibrate_gyro_bias(void)
{
    float sum_x = 0.0f;
    float sum_y = 0.0f;
    float sum_z = 0.0f;
    int valid_samples = 0;

    gyro_bias_x = 0.0f;
    gyro_bias_y = 0.0f;
    gyro_bias_z = 0.0f;

    for (int i = 0; i < IMU_CALIBRATION_SAMPLES; i++) {
        imu_reading_t reading = {0};
        if (read_raw_imu(&reading) == ESP_OK) {
            sum_x += reading.gyro_x;
            sum_y += reading.gyro_y;
            sum_z += reading.gyro_z;
            valid_samples++;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    if (valid_samples > 0) {
        gyro_bias_x = sum_x / valid_samples;
        gyro_bias_y = sum_y / valid_samples;
        gyro_bias_z = sum_z / valid_samples;
        ESP_LOGI(TAG, "Gyro bias calibrated x=%.2f y=%.2f z=%.2f dps",
                 gyro_bias_x, gyro_bias_y, gyro_bias_z);
    } else {
        ESP_LOGW(TAG, "Gyro bias calibration skipped: no valid samples");
    }

    has_latest_good_sample = false;
    has_filtered_attitude = false;
    last_filter_ms = 0;
    filtered_roll = 0.0f;
    filtered_pitch = 0.0f;
    filtered_yaw = 0.0f;
    memset(&latest_good_sample, 0, sizeof(latest_good_sample));
}

esp_err_t imu_mpu6050_init(void)
{
    if (i2c_bus != NULL && i2c_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = YATRI_I2C_PORT,
        .sda_io_num = YATRI_I2C_SDA_IO,
        .scl_io_num = YATRI_I2C_SCL_IO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 1,
        .trans_queue_depth = 0,
        .flags = {
            .enable_internal_pullup = 1,
            .allow_pd = 0,
        },
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &i2c_bus);
    if (err != ESP_OK) {
        imu_status = COMPONENT_STATUS_ERROR;
        return err;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = MPU6050_ADDR,
        .scl_speed_hz = YATRI_I2C_FREQ_HZ,
        .scl_wait_us = 0,
        .flags = {
            .disable_ack_check = 0,
        },
    };

    err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &i2c_dev);
    if (err != ESP_OK) {
        imu_status = COMPONENT_STATUS_ERROR;
        i2c_del_master_bus(i2c_bus);
        i2c_bus = NULL;
        return err;
    }

    err = imu_mpu6050_set_power_mode(IMU_POWER_NORMAL);
    if (err == ESP_OK) {
        calibrate_gyro_bias();
    }
    ESP_LOGI(TAG, "MPU6050 initialized on SCL=%d SDA=%d with DLPF and software filtering",
             YATRI_I2C_SCL_IO, YATRI_I2C_SDA_IO);
    return err;
}

esp_err_t imu_mpu6050_read(imu_sample_t *sample)
{
    if (sample == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (current_mode == IMU_POWER_SLEEP) {
        sample->valid = false;
        return ESP_ERR_INVALID_STATE;
    }

    imu_reading_t reading = {0};
    esp_err_t err = read_raw_imu(&reading);
    if (err != ESP_OK) {
        if (consecutive_read_failures < UINT8_MAX) {
            consecutive_read_failures++;
        }
        if (consecutive_read_failures >= IMU_MAX_CONSECUTIVE_READ_FAILURES) {
            imu_status = COMPONENT_STATUS_RETRYING;
        }
        *sample = latest_good_sample;
        sample->valid = has_latest_good_sample;
        return err;
    }

    consecutive_read_failures = 0;
    store_sample_from_reading(&reading, sample);
    imu_status = COMPONENT_STATUS_ACTIVE;
    return ESP_OK;
}

esp_err_t imu_mpu6050_set_power_mode(imu_power_mode_t mode)
{
    if (i2c_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    switch (mode) {
    case IMU_POWER_NORMAL:
        err = write_byte(MPU6050_REG_PWR_MGMT_1, 0x00);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100));
            err = configure_mpu6050_filters();
        }
        imu_status = err == ESP_OK ? COMPONENT_STATUS_ACTIVE : COMPONENT_STATUS_ERROR;
        break;
    case IMU_POWER_LOW:
        /* Debug-safe low power: keep IMU fully awake so telemetry never disappears. */
        err = write_byte(MPU6050_REG_PWR_MGMT_1, 0x00);
        if (err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(100));
            err = configure_mpu6050_filters();
        }
        imu_status = err == ESP_OK ? COMPONENT_STATUS_ACTIVE : COMPONENT_STATUS_ERROR;
        break;
    case IMU_POWER_SLEEP:
        err = write_byte(MPU6050_REG_PWR_MGMT_1, 0x40);
        imu_status = err == ESP_OK ? COMPONENT_STATUS_OFF : COMPONENT_STATUS_ERROR;
        break;
    default:
        return ESP_ERR_INVALID_ARG;
    }

    if (err == ESP_OK) {
        current_mode = mode;
    }
    return err;
}

component_status_t imu_mpu6050_get_component_status(void)
{
    return imu_status;
}
