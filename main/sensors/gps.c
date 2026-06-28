#include "sensors/gps.h"
#include "config/device_config.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "gps";
static SemaphoreHandle_t gps_mutex;
static gps_sample_t latest_gps;
static TaskHandle_t gps_task_handle;
static component_status_t gps_status = COMPONENT_STATUS_OFF;
static uint32_t last_uart_rx_ms;
static uint32_t last_nmea_sentence_ms;
static uint32_t last_status_log_ms;
static uint32_t nmea_sentence_count;
static float filtered_speed_kmph;

#define GPS_SPEED_FILTER_ALPHA 0.35f

static uint32_t now_ms(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static void gps_note_uart_rx(void)
{
    if (gps_mutex == NULL) {
        return;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    last_uart_rx_ms = now_ms();
    if (gps_status == COMPONENT_STATUS_OFF || gps_status == COMPONENT_STATUS_ERROR) {
        gps_status = COMPONENT_STATUS_RETRYING;
    }
    xSemaphoreGive(gps_mutex);
}

static void gps_note_sentence(bool valid_fix)
{
    if (gps_mutex == NULL) {
        return;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    last_nmea_sentence_ms = now_ms();
    gps_status = valid_fix ? COMPONENT_STATUS_ACTIVE : COMPONENT_STATUS_RETRYING;
    xSemaphoreGive(gps_mutex);
}

static float nmea_to_degrees(const char *nmea_coord, char hemisphere)
{
    if (nmea_coord == NULL || nmea_coord[0] == '\0') {
        return 0.0f;
    }

    double value = atof(nmea_coord);
    double degrees = floor(value / 100.0);
    double minutes = value - (degrees * 100.0);
    double decimal = degrees + (minutes / 60.0);

    if (hemisphere == 'S' || hemisphere == 'W') {
        decimal = -decimal;
    }
    return (float)decimal;
}

static bool gps_coordinates_are_valid(float latitude, float longitude)
{
    return isfinite(latitude) && isfinite(longitude) &&
           latitude >= -90.0f && latitude <= 90.0f &&
           longitude >= -180.0f && longitude <= 180.0f &&
           !(latitude == 0.0f && longitude == 0.0f);
}

static float gps_filter_speed(float speed_kmph)
{
    if (!isfinite(speed_kmph) || speed_kmph < YATRI_GPS_STATIONARY_SPEED_KMPH) {
        speed_kmph = 0.0f;
    }

    filtered_speed_kmph += GPS_SPEED_FILTER_ALPHA * (speed_kmph - filtered_speed_kmph);
    if (filtered_speed_kmph < YATRI_GPS_STATIONARY_SPEED_KMPH) {
        filtered_speed_kmph = 0.0f;
    }
    return filtered_speed_kmph;
}

static bool nmea_is_type(const char *sentence, const char *type)
{
    if (sentence == NULL || type == NULL || sentence[0] != '$' || strlen(sentence) < 6) {
        return false;
    }

    return toupper((unsigned char)sentence[3]) == type[0] &&
           toupper((unsigned char)sentence[4]) == type[1] &&
           toupper((unsigned char)sentence[5]) == type[2];
}

static int nmea_split_fields(char *sentence, char **fields, size_t max_fields)
{
    int count = 0;
    char *field_start = sentence;

    if (sentence == NULL || fields == NULL || max_fields == 0) {
        return 0;
    }

    for (char *p = sentence; ; p++) {
        if (*p == ',' || *p == '*' || *p == '\r' || *p == '\n' || *p == '\0') {
            char delimiter = *p;
            *p = '\0';

            if (count < (int)max_fields) {
                fields[count++] = field_start;
            }

            if (delimiter == ',' && count < (int)max_fields) {
                field_start = p + 1;
                continue;
            }

            break;
        }
    }

    return count;
}

static void gps_store_sample(const gps_sample_t *sample)
{
    if (gps_mutex == NULL || sample == NULL) {
        return;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    latest_gps = *sample;
    gps_status = sample->valid ? COMPONENT_STATUS_ACTIVE : COMPONENT_STATUS_RETRYING;
    xSemaphoreGive(gps_mutex);
}

static bool gps_sample_has_fresh_fix(const gps_sample_t *sample, uint32_t current_ms)
{
    return sample != NULL && sample->valid &&
           (current_ms - sample->last_fix_ms) <= (YATRI_GPS_FIX_TIMEOUT_SECONDS * 1000U);
}

static void gps_store_waiting_sample(const gps_sample_t *sample)
{
    if (gps_mutex == NULL || sample == NULL) {
        return;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    latest_gps = *sample;
    gps_status = gps_sample_has_fresh_fix(&latest_gps, now_ms()) ?
        COMPONENT_STATUS_ACTIVE : COMPONENT_STATUS_RETRYING;
    xSemaphoreGive(gps_mutex);
}

static void gps_note_parsed_sentence(const char *sentence)
{
    nmea_sentence_count++;
    if (nmea_sentence_count <= 5 || (nmea_sentence_count % 30U) == 0U) {
        ESP_LOGI(TAG, "GPS NMEA sample: %s", sentence);
    }
}

static void gps_log_status_if_due(void)
{
    uint32_t current_ms = now_ms();
    uint32_t rx_ms;
    uint32_t sentence_ms;
    bool has_fix;

    if (gps_mutex == NULL) {
        return;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    if ((current_ms - last_status_log_ms) < 5000) {
        xSemaphoreGive(gps_mutex);
        return;
    }
    last_status_log_ms = current_ms;
    rx_ms = last_uart_rx_ms;
    sentence_ms = last_nmea_sentence_ms;
    has_fix = latest_gps.valid;
    xSemaphoreGive(gps_mutex);

    if (rx_ms == 0 || (current_ms - rx_ms) > 10000) {
        ESP_LOGW(TAG,
                 "No GPS UART data on UART%d RX=%d TX=%d baud=%d. Check GPS TX -> ESP32 RX%d, GND, and VCC.",
                 YATRI_GPS_UART_NUM,
                 YATRI_GPS_UART_RX_PIN,
                 YATRI_GPS_UART_TX_PIN,
                 YATRI_GPS_UART_BAUD_RATE,
                 YATRI_GPS_UART_RX_PIN);
        return;
    }

    if (sentence_ms == 0 || (current_ms - sentence_ms) > 10000) {
        ESP_LOGW(TAG,
                 "GPS UART bytes are arriving, but no RMC/GGA NMEA sentence was parsed. Check GPS baud/protocol.");
        return;
    }

    if (!has_fix) {
        ESP_LOGI(TAG, "GPS NMEA is arriving, waiting for satellite fix. Move antenna outdoors with sky view.");
    }
}

static void parse_nmea_sentence(const char *sentence)
{
    if (sentence == NULL) {
        return;
    }

    bool is_rmc = nmea_is_type(sentence, "RMC");
    bool is_gga = nmea_is_type(sentence, "GGA");
    if (!is_rmc && !is_gga) {
        return;
    }

    gps_note_sentence(false);
    gps_note_parsed_sentence(sentence);

    char buffer[128];
    strncpy(buffer, sentence, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';

    char *fields[16] = {0};
    int field_count = nmea_split_fields(buffer, fields, sizeof(fields) / sizeof(fields[0]));

    gps_sample_t sample = {0};
    gps_get_latest(&sample);

    if (is_rmc && field_count > 8) {
        bool valid_fix = fields[2] != NULL && toupper((unsigned char)fields[2][0]) == 'A';
        const char *lat_text = fields[3];
        const char *lon_text = fields[5];

        if (valid_fix && lat_text != NULL && lon_text != NULL &&
            lat_text[0] != '\0' && lon_text[0] != '\0') {
            float latitude = nmea_to_degrees(lat_text, fields[4] != NULL ? fields[4][0] : 'N');
            float longitude = nmea_to_degrees(lon_text, fields[6] != NULL ? fields[6][0] : 'E');
            if (!gps_coordinates_are_valid(latitude, longitude)) {
                gps_store_waiting_sample(&sample);
                ESP_LOGW(TAG, "Rejected invalid GPS RMC coordinate lat=%.6f lon=%.6f", latitude, longitude);
                return;
            }
            sample.latitude = latitude;
            sample.longitude = longitude;
            sample.speed_kmph = gps_filter_speed(fields[7] != NULL ? (float)(atof(fields[7]) * 1.852) : 0.0f);
            sample.heading = fields[8] != NULL ? atof(fields[8]) : sample.heading;
            sample.valid = true;
            sample.last_fix_ms = now_ms();
            gps_store_sample(&sample);
            ESP_LOGI(TAG, "GPS RMC fix lat=%.6f lon=%.6f speed=%.2f",
                     sample.latitude, sample.longitude, sample.speed_kmph);
        } else {
            gps_store_waiting_sample(&sample);
            ESP_LOGI(TAG, "GPS RMC received without valid fix");
        }
    } else if (is_gga && field_count > 7) {
        int fix_quality = fields[6] != NULL ? atoi(fields[6]) : 0;
        const char *lat_text = fields[2];
        const char *lon_text = fields[4];
        sample.fix_quality = (uint8_t)fix_quality;
        sample.satellites = fields[7] != NULL ? (uint8_t)atoi(fields[7]) : sample.satellites;
        sample.altitude_m = fields[9] != NULL ? atof(fields[9]) : sample.altitude_m;

        if (fix_quality > 0 && lat_text != NULL && lon_text != NULL &&
            lat_text[0] != '\0' && lon_text[0] != '\0') {
            float latitude = nmea_to_degrees(lat_text, fields[3] != NULL ? fields[3][0] : 'N');
            float longitude = nmea_to_degrees(lon_text, fields[5] != NULL ? fields[5][0] : 'E');
            if (!gps_coordinates_are_valid(latitude, longitude)) {
                gps_store_waiting_sample(&sample);
                ESP_LOGW(TAG, "Rejected invalid GPS GGA coordinate lat=%.6f lon=%.6f", latitude, longitude);
                return;
            }
            sample.latitude = latitude;
            sample.longitude = longitude;
            sample.valid = true;
            sample.last_fix_ms = now_ms();
            gps_store_sample(&sample);
            ESP_LOGI(TAG, "GPS GGA fix lat=%.6f lon=%.6f sats=%u",
                     sample.latitude, sample.longitude, sample.satellites);
        } else {
            gps_store_waiting_sample(&sample);
            ESP_LOGI(TAG, "GPS GGA received without valid fix, quality=%d sats=%u",
                     fix_quality, sample.satellites);
        }
    }
}

static void gps_task(void *arg)
{
    uint8_t data[96];
    char nmea_line[128];
    int line_len = 0;

    while (1) {
        int len = uart_read_bytes(YATRI_GPS_UART_NUM, data, sizeof(data), pdMS_TO_TICKS(500));
        if (len <= 0) {
            gps_log_status_if_due();
            continue;
        }

        gps_note_uart_rx();
        for (int i = 0; i < len; i++) {
            char c = (char)data[i];
            if (c == '$') {
                line_len = 0;
            }
            if (c == '\r') {
                continue;
            }
            if (line_len < (int)sizeof(nmea_line) - 1) {
                nmea_line[line_len++] = c;
            }
            if (c == '\n') {
                nmea_line[line_len] = '\0';
                parse_nmea_sentence(nmea_line);
                line_len = 0;
            } else if (line_len >= (int)sizeof(nmea_line) - 1) {
                line_len = 0;
            }
        }

        gps_log_status_if_due();
    }
}

esp_err_t gps_init(void)
{
    if (gps_mutex == NULL) {
        gps_mutex = xSemaphoreCreateMutex();
    }

    const uart_config_t uart_config = {
        .baud_rate = YATRI_GPS_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_APB,
    };

    esp_err_t err = uart_driver_install(YATRI_GPS_UART_NUM, YATRI_GPS_UART_BUF_SIZE * 2, 0, 0, NULL, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        gps_status = COMPONENT_STATUS_ERROR;
        return err;
    }

    err = uart_param_config(YATRI_GPS_UART_NUM, &uart_config);
    if (err != ESP_OK) {
        gps_status = COMPONENT_STATUS_ERROR;
        return err;
    }

    err = uart_set_pin(YATRI_GPS_UART_NUM, YATRI_GPS_UART_TX_PIN, YATRI_GPS_UART_RX_PIN,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    gps_status = err == ESP_OK ? COMPONENT_STATUS_RETRYING : COMPONENT_STATUS_ERROR;
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "GPS UART%d configured: ESP32 RX=%d TX=%d baud=%d",
                 YATRI_GPS_UART_NUM,
                 YATRI_GPS_UART_RX_PIN,
                 YATRI_GPS_UART_TX_PIN,
                 YATRI_GPS_UART_BAUD_RATE);
    }
    return err;
}

esp_err_t gps_start_task(void)
{
    if (gps_task_handle != NULL) {
        return ESP_OK;
    }

    BaseType_t ok = xTaskCreatePinnedToCore(
        gps_task,
        "gps_task",
        3072,
        NULL,
        5,
        &gps_task_handle,
        YATRI_SENSOR_TASK_CORE
    );
    return ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

bool gps_get_latest(gps_sample_t *sample)
{
    if (gps_mutex == NULL || sample == NULL) {
        return false;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    *sample = latest_gps;
    if (!gps_sample_has_fresh_fix(sample, now_ms())) {
        sample->valid = false;
    }
    xSemaphoreGive(gps_mutex);
    return sample->valid;
}

component_status_t gps_get_component_status(void)
{
    component_status_t status;
    uint32_t current_ms = now_ms();

    if (gps_mutex == NULL) {
        return gps_status;
    }

    xSemaphoreTake(gps_mutex, portMAX_DELAY);
    status = gps_status;
    if (last_uart_rx_ms == 0 || (current_ms - last_uart_rx_ms) > 10000) {
        status = COMPONENT_STATUS_ERROR;
    } else if (!gps_sample_has_fresh_fix(&latest_gps, current_ms)) {
        status = COMPONENT_STATUS_RETRYING;
    }
    xSemaphoreGive(gps_mutex);

    return status;
}

void gps_set_low_power(bool enabled)
{
    gps_status = enabled ? COMPONENT_STATUS_LOW_POWER : COMPONENT_STATUS_ACTIVE;
    /*
     * NEO-6M power saving normally needs UBX commands or a board-level MOSFET/GPIO.
     * This hook records the desired mode now and keeps the hardware integration point
     * isolated for a later PCB revision.
     */
}
