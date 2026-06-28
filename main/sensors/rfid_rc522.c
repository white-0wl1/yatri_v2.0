#include "sensors/rfid_rc522.h"
#include "config/device_config.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>

#define RC522_REG_COMMAND 0x01
#define RC522_REG_COM_IRQ 0x04
#define RC522_REG_ERROR 0x06
#define RC522_REG_FIFO_DATA 0x09
#define RC522_REG_FIFO_LEVEL 0x0A
#define RC522_REG_CONTROL 0x0C
#define RC522_REG_BIT_FRAMING 0x0D
#define RC522_REG_MODE 0x11
#define RC522_REG_TX_CONTROL 0x14
#define RC522_REG_TX_ASK 0x15
#define RC522_REG_T_MODE 0x2A
#define RC522_REG_T_PRESCALER 0x2B
#define RC522_REG_T_RELOAD_H 0x2C
#define RC522_REG_T_RELOAD_L 0x2D

#define RC522_CMD_IDLE 0x00
#define RC522_CMD_TRANSCEIVE 0x0C
#define RC522_CMD_SOFT_RESET 0x0F

#define PICC_REQIDL 0x26
#define PICC_ANTICOLL_CL1 0x93

static const char *TAG = "rfid_rc522";
static spi_device_handle_t rc522_spi;
static component_status_t rfid_status = COMPONENT_STATUS_OFF;
static char last_uid[16];
static uint32_t last_uid_ms;

static uint32_t now_ms(void)
{
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

static esp_err_t rc522_write_reg(uint8_t reg, uint8_t value)
{
    uint8_t tx[2] = {
        (uint8_t)((reg << 1) & 0x7E),
        value,
    };
    spi_transaction_t transaction = {
        .length = 16,
        .tx_buffer = tx,
    };
    return spi_device_transmit(rc522_spi, &transaction);
}

static esp_err_t rc522_read_reg(uint8_t reg, uint8_t *value)
{
    uint8_t tx[2] = {
        (uint8_t)(((reg << 1) & 0x7E) | 0x80),
        0,
    };
    uint8_t rx[2] = {0};
    spi_transaction_t transaction = {
        .length = 16,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    esp_err_t err = spi_device_transmit(rc522_spi, &transaction);
    if (err == ESP_OK) {
        *value = rx[1];
    }
    return err;
}

static esp_err_t rc522_set_bits(uint8_t reg, uint8_t mask)
{
    uint8_t value = 0;
    ESP_RETURN_ON_ERROR(rc522_read_reg(reg, &value), TAG, "read register failed");
    return rc522_write_reg(reg, value | mask);
}

static esp_err_t rc522_clear_bits(uint8_t reg, uint8_t mask)
{
    uint8_t value = 0;
    ESP_RETURN_ON_ERROR(rc522_read_reg(reg, &value), TAG, "read register failed");
    return rc522_write_reg(reg, value & (uint8_t)(~mask));
}

static esp_err_t rc522_card_transaction(uint8_t command,
                                        const uint8_t *send_data,
                                        uint8_t send_len,
                                        uint8_t *back_data,
                                        uint8_t *back_len,
                                        uint8_t *valid_bits)
{
    uint8_t wait_irq = command == RC522_CMD_TRANSCEIVE ? 0x30 : 0x00;

    ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_COMMAND, RC522_CMD_IDLE), TAG, "idle failed");
    ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_COM_IRQ, 0x7F), TAG, "irq clear failed");
    ESP_RETURN_ON_ERROR(rc522_set_bits(RC522_REG_FIFO_LEVEL, 0x80), TAG, "fifo flush failed");

    for (uint8_t i = 0; i < send_len; i++) {
        ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_FIFO_DATA, send_data[i]), TAG, "fifo write failed");
    }

    ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_COMMAND, command), TAG, "command failed");
    if (command == RC522_CMD_TRANSCEIVE) {
        ESP_RETURN_ON_ERROR(rc522_set_bits(RC522_REG_BIT_FRAMING, 0x80), TAG, "start send failed");
    }

    uint8_t irq = 0;
    for (int i = 0; i < 50; i++) {
        ESP_RETURN_ON_ERROR(rc522_read_reg(RC522_REG_COM_IRQ, &irq), TAG, "irq read failed");
        if (irq & wait_irq) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    ESP_RETURN_ON_ERROR(rc522_clear_bits(RC522_REG_BIT_FRAMING, 0x80), TAG, "stop send failed");

    uint8_t error = 0;
    ESP_RETURN_ON_ERROR(rc522_read_reg(RC522_REG_ERROR, &error), TAG, "error read failed");
    if (error & 0x1B) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    uint8_t fifo_level = 0;
    uint8_t control = 0;
    ESP_RETURN_ON_ERROR(rc522_read_reg(RC522_REG_FIFO_LEVEL, &fifo_level), TAG, "fifo level read failed");
    ESP_RETURN_ON_ERROR(rc522_read_reg(RC522_REG_CONTROL, &control), TAG, "control read failed");

    if (valid_bits != NULL) {
        *valid_bits = control & 0x07;
    }

    uint8_t read_len = fifo_level;
    if (read_len > *back_len) {
        read_len = *back_len;
    }
    for (uint8_t i = 0; i < read_len; i++) {
        ESP_RETURN_ON_ERROR(rc522_read_reg(RC522_REG_FIFO_DATA, &back_data[i]), TAG, "fifo read failed");
    }
    *back_len = read_len;
    return read_len > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t rc522_request(void)
{
    uint8_t request = PICC_REQIDL;
    uint8_t response[2] = {0};
    uint8_t response_len = sizeof(response);
    uint8_t valid_bits = 0;

    ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_BIT_FRAMING, 0x07), TAG, "bit framing failed");
    esp_err_t err = rc522_card_transaction(RC522_CMD_TRANSCEIVE,
                                           &request,
                                           1,
                                           response,
                                           &response_len,
                                           &valid_bits);
    if (err != ESP_OK) {
        return err;
    }
    return response_len == 2 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t rc522_read_uid(char *uid, size_t uid_len)
{
    uint8_t anticoll[] = {PICC_ANTICOLL_CL1, 0x20};
    uint8_t response[5] = {0};
    uint8_t response_len = sizeof(response);
    uint8_t valid_bits = 0;

    ESP_RETURN_ON_ERROR(rc522_write_reg(RC522_REG_BIT_FRAMING, 0x00), TAG, "bit framing failed");
    ESP_RETURN_ON_ERROR(rc522_card_transaction(RC522_CMD_TRANSCEIVE,
                                               anticoll,
                                               sizeof(anticoll),
                                               response,
                                               &response_len,
                                               &valid_bits),
                        TAG, "anticollision failed");
    if (response_len < 5) {
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t bcc = response[0] ^ response[1] ^ response[2] ^ response[3];
    if (bcc != response[4]) {
        return ESP_ERR_INVALID_CRC;
    }

    snprintf(uid, uid_len, "%02X%02X%02X%02X", response[0], response[1], response[2], response[3]);
    return ESP_OK;
}

esp_err_t rfid_rc522_init(void)
{
    if (rc522_spi != NULL) {
        return ESP_OK;
    }

    gpio_config_t rst_config = {
        .pin_bit_mask = 1ULL << YATRI_RFID_RST_PIN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&rst_config), TAG, "RFID reset GPIO config failed");
    gpio_set_level(YATRI_RFID_RST_PIN, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(YATRI_RFID_RST_PIN, 1);
    vTaskDelay(pdMS_TO_TICKS(50));

    spi_bus_config_t bus_config = {
        .mosi_io_num = YATRI_RFID_MOSI_PIN,
        .miso_io_num = YATRI_RFID_MISO_PIN,
        .sclk_io_num = YATRI_RFID_SCK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 32,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus_config, SPI_DMA_DISABLED);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        rfid_status = COMPONENT_STATUS_ERROR;
        return err;
    }

    spi_device_interface_config_t dev_config = {
        .clock_speed_hz = 1000000,
        .mode = 0,
        .spics_io_num = YATRI_RFID_SS_PIN,
        .queue_size = 1,
    };
    err = spi_bus_add_device(SPI2_HOST, &dev_config, &rc522_spi);
    if (err != ESP_OK) {
        rfid_status = COMPONENT_STATUS_ERROR;
        return err;
    }

    rc522_write_reg(RC522_REG_COMMAND, RC522_CMD_SOFT_RESET);
    vTaskDelay(pdMS_TO_TICKS(50));
    rc522_write_reg(RC522_REG_T_MODE, 0x8D);
    rc522_write_reg(RC522_REG_T_PRESCALER, 0x3E);
    rc522_write_reg(RC522_REG_T_RELOAD_L, 30);
    rc522_write_reg(RC522_REG_T_RELOAD_H, 0);
    rc522_write_reg(RC522_REG_TX_ASK, 0x40);
    rc522_write_reg(RC522_REG_MODE, 0x3D);
    rc522_set_bits(RC522_REG_TX_CONTROL, 0x03);

    rfid_status = COMPONENT_STATUS_ACTIVE;
    ESP_LOGI(TAG, "RC522 initialized SS=%d RST=%d SCK=%d MOSI=%d MISO=%d",
             YATRI_RFID_SS_PIN, YATRI_RFID_RST_PIN, YATRI_RFID_SCK_PIN,
             YATRI_RFID_MOSI_PIN, YATRI_RFID_MISO_PIN);
    return ESP_OK;
}

esp_err_t rfid_rc522_scan(rfid_sample_t *sample)
{
    if (sample == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(sample, 0, sizeof(*sample));
    sample->scanned_ms = now_ms();

    if (rc522_spi == NULL) {
        rfid_status = COMPONENT_STATUS_OFF;
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = rc522_request();
    if (err != ESP_OK) {
        rfid_status = COMPONENT_STATUS_ACTIVE;
        return ESP_ERR_NOT_FOUND;
    }

    err = rc522_read_uid(sample->uid, sizeof(sample->uid));
    if (err != ESP_OK) {
        rfid_status = COMPONENT_STATUS_RETRYING;
        return err;
    }

    sample->present = true;
    sample->known = false;
    rfid_status = COMPONENT_STATUS_ACTIVE;

    if (strcmp(last_uid, sample->uid) == 0 && (sample->scanned_ms - last_uid_ms) < 2000) {
        return ESP_ERR_NOT_FINISHED;
    }

    strncpy(last_uid, sample->uid, sizeof(last_uid) - 1);
    last_uid[sizeof(last_uid) - 1] = '\0';
    last_uid_ms = sample->scanned_ms;
    ESP_LOGI(TAG, "RFID card detected uid=%s", sample->uid);
    return ESP_OK;
}

component_status_t rfid_rc522_get_component_status(void)
{
    return rfid_status;
}
