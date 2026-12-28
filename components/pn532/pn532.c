/*
 * SPDX-License-Identifier: LGPL-3.0-or-later AND BSD-3-Clause
 *
 * PN532 driver for ESP-IDF — supports SPI and I²C transports.
 *
 * Portions of this file derive from the Adafruit_PN532 Arduino library
 * (Copyright (c) 2012, Adafruit Industries; BSD-3-Clause). The full
 * upstream copyright notice and license text are reproduced in
 * NOTICES.md at the repository root.
 *
 * Additions on top of the upstream driver — the I²C transport via the
 * IDF v5.x i2c_master API and the PN532 extended-frame (8-byte header)
 * parser — are licensed under LGPL-3.0-or-later (with a commercial
 * option, see LICENSE / COMMERCIAL.md).
 */

#include "pn532.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"   /* new IDF v5.x master API */
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <string.h>

static const char *const PN532_LOG_TAG = "pn532";

/* Bounds-checked copy. Deliberately a local duplicate of CW_Utils::safe_memcpy:
 * that one is a C++ static member (not callable from C without a wrapper), and
 * its component, cryptnox_utils, requires esp_wifi for the RNG entropy check.
 * secure_channel needs both anyway; a consumer that only reads tags through
 * this driver should not have to link the Wi-Fi stack.
 * Returns true when copied; false (nothing copied) on a NULL pointer, a zero
 * count, or count larger than dst_size.
 * ponytail: no overlap check — every caller copies between distinct local
 * buffers, and comparing pointers to different objects breaks MISRA 18.3/18.4. */
static bool pn532_safe_memcpy(uint8_t *dst, size_t dst_size,
                              const uint8_t *src, size_t count)
{
    bool ret = false;
    if ((dst != NULL) && (src != NULL) && (count > 0U) && (count <= dst_size)) {
        (void)memcpy(dst, src, count);
        ret = true;
    }
    return ret;
}

/******************************************************************
 * PN532 frame constants
 ******************************************************************/

#define PN532_PREAMBLE     (0x00U)
/* cppcheck-suppress misra-c2012-2.5 */
#define PN532_STARTCODE1   (0x00U)
#define PN532_STARTCODE2   (0xFFU)
#define PN532_POSTAMBLE    (0x00U)
#define PN532_HOSTTOPN532  (0xD4U)

/******************************************************************
 * PN532 command codes
 ******************************************************************/

#define PN532_FIRMWAREVERSION      (0x02U)
#define PN532_SAMCONFIGURATION     (0x14U)
#define PN532_INLISTPASSIVETARGET  (0x4AU)
#define PN532_INDATAEXCHANGE       (0x40U)
#define PN532_INRELEASE            (0x52U)
#define PN532_RFCONFIGURATION      (0x32U)

/* RFConfiguration CfgItems (PN532 user manual §7.3.1). */
#define PN532_RFCFG_RF_FIELD        (0x01U)  /**< 1 data byte: RF field on/off. */
#define PN532_RFCFG_MAX_RETRIES     (0x05U)  /**< 3 data bytes: ATR, PSL, passive activation. */

#define PN532_RFCFG_FIELD_ON        (0x01U)  /**< Auto RFCA off, RF field on. */
#define PN532_RFCFG_RETRY_ATR       (0xFFU)  /**< Datasheet default. */
#define PN532_RFCFG_RETRY_PSL       (0x01U)  /**< Datasheet default. */
/* Bound passive activation so InListPassiveTarget returns "0 targets found"
 * promptly instead of retrying forever — an unbounded 0xFF makes an empty
 * antenna indistinguishable from a dead RF field. */
#define PN532_RFCFG_RETRY_PASSIVE   (0x02U)

#define PN532_RFCFG_RESP_LEN        (9U)
#define PN532_RFCFG_RESP_CODE_OFF   (6U)
#define PN532_RFCFG_RESP_CODE       (0x33U)  /* RFCONFIGURATION + 1 */
#define PN532_RFCFG_MAX_DATA        (3U)

static bool pn532_rf_configuration(pn532_t *dev, uint8_t cfg_item,
                                   const uint8_t *data, uint8_t data_len);

/******************************************************************
 * SPI protocol constants
 ******************************************************************/

#define PN532_SPI_STATREAD    (0x02U)
#define PN532_SPI_DATAWRITE   (0x01U)
#define PN532_SPI_DATAREAD    (0x03U)
#define PN532_SPI_READY       (0x01U)
#define PN532_SPI_CLOCK_HZ    (1000000U)
#define PN532_SPI_MODE        (0U)
#define PN532_SPI_NO_PIN      (-1)
#define PN532_SPI_QUEUE_SIZE  (1U)
#define PN532_SPI_BITS        (8U)

/******************************************************************
 * I2C protocol constants
 ******************************************************************/

#define PN532_I2C_TIMEOUT_MS  (100)
/* Max frame bytes the host may send to PN532 (preamble..postamble). */
#define PN532_I2C_TX_MAX      (PN532_MAX_APDU_LEN + 16U)
/* Max read length used anywhere (PASSIVE response is the largest at 64). */
#define PN532_I2C_RX_MAX      (200U)

/******************************************************************
 * Timing constants (milliseconds)
 ******************************************************************/

#define PN532_CS_TOGGLE_DELAY_MS  (2U)
#define PN532_WAKEUP_DELAY_MS     (1000U)
#define PN532_SYNC_DELAY_MS       (100U)
#define PN532_POLL_INTERVAL_MS    (10U)
#define PN532_CMD_TIMEOUT_MS      (1000U)
/* Card ECDSA in getCardCertificate takes up to 3 s; use 5 s margin. */
#define PN532_APDU_TIMEOUT_MS     (5000U)
#define PN532_BYTE_DELAY_MS       (1U)

/******************************************************************
 * GPIO level constants
 ******************************************************************/

#define GPIO_LEVEL_LOW        (0U)    /* drive pin low  */
#define GPIO_LEVEL_HIGH       (1U)    /* drive pin high */
#define GPIO_PIN_BITMASK_BASE (1ULL)  /* base bit for gpio_config_t.pin_bit_mask */

/******************************************************************
 * Wakeup sequence constants
 ******************************************************************/

#define PN532_WAKEUP_BYTE  (0x55U)

/******************************************************************
 * ACK frame
 ******************************************************************/

#define PN532_ACK_LEN  (6U)

/******************************************************************
 * Frame structure constants
 ******************************************************************/

/* HOSTTOPN532 TFI byte added to cmd_len when building a frame. */
#define PN532_FRAME_TFI_OVERHEAD  (1U)

/******************************************************************
 * Firmware version response offsets and lengths
 ******************************************************************/

#define PN532_FIRMWARE_CMD_LEN     (1U)
#define PN532_FIRMWARE_RESP_LEN    (13U)  /* matches Adafruit_PN532::getFirmwareVersion */
#define PN532_FIRMWARE_HDR_LEN     (7U)
#define PN532_FW_IC_OFFSET         (7U)
#define PN532_FW_VER_OFFSET        (8U)
#define PN532_FW_REV_OFFSET        (9U)
#define PN532_FW_SUPPORT_OFFSET    (10U)

/******************************************************************
 * SAMConfiguration constants
 ******************************************************************/

#define PN532_SAM_CMD_LEN           (4U)
#define PN532_SAM_RESP_LEN          (9U)
#define PN532_SAM_RESP_CODE_OFFSET  (6U)
#define PN532_SAM_RESP_CODE         (0x15U)  /* SAMCONFIGURATION + 1 */
#define PN532_SAM_NORMAL_MODE       (0x01U)
#define PN532_SAM_TIMEOUT           (0x14U)  /* 50 ms x 20 = 1 s */
#define PN532_SAM_USE_IRQ           (0x01U)

/******************************************************************
 * InListPassiveTarget constants
 ******************************************************************/

#define PN532_PASSIVE_CMD_LEN             (3U)
#define PN532_PASSIVE_RESP_LEN            (64U)
#define PN532_PASSIVE_MAX_TARGETS         (1U)
#define PN532_PASSIVE_NUM_TARGETS_OFFSET  (7U)
#define PN532_PASSIVE_EXPECTED_TARGETS    (1U)
#define PN532_PASSIVE_UID_LEN_OFFSET      (12U)
#define PN532_PASSIVE_UID_DATA_OFFSET     (13U)
/* UID_LEN comes from the card; never index past the response buffer. */
#define PN532_PASSIVE_UID_MAX_LEN         (PN532_PASSIVE_RESP_LEN - PN532_PASSIVE_UID_DATA_OFFSET)
#define PN532_BYTE_SHIFT_BITS             (8U)

/******************************************************************
 * InDataExchange constants
 ******************************************************************/

#define PN532_EXCHANGE_CMD_OVERHEAD   (2U)
#define PN532_EXCHANGE_TG             (0x01U)
/* Extended frames: up to 8-byte header + 418-byte body (415-byte DataOut) + 2-byte tail = 428; use 440 for margin. */
#define PN532_EXCHANGE_FRAME_MAX      (440U)
#define PN532_EXCHANGE_LEN_OFFSET     (3U)
#define PN532_EXCHANGE_STATUS_OFFSET  (7U)
#define PN532_EXCHANGE_DATA_OFFSET    (8U)    /* frame[8] = first DataOut byte for normal frames */
#define PN532_EXCHANGE_LEN_BIAS       (3U)    /* LEN covers D5 + CMD + ERR; DataOut = LEN - 3 */
#define PN532_EXCHANGE_STATUS_OK      (0x00U)

/* PN532 normal-frame structure: 5-byte header (preamble+start1+start2+LEN+LCS)
 * followed by LEN data bytes, then 2-byte tail (DCS+postamble). */
#define PN532_FRAME_HDR_LEN    (5U)
#define PN532_FRAME_TAIL_LEN   (2U)
#define PN532_FRAME_LCS_OFFSET (4U)

/* PN532 extended-frame indicator and structure.
 * Triggered when frame[3]==0xFF and frame[4]==0xFF.
 * Header is 8 bytes: preamble+start1+start2+FF+FF+LEN_H+LEN_L+LCS.
 * ERR is at offset 10; DataOut starts at offset 11. */
#define PN532_EXT_FRAME_INDICATOR      (0xFFU)
#define PN532_EXT_FRAME_HDR_LEN        (8U)
#define PN532_EXT_FRAME_LENHI_OFFSET   (5U)
#define PN532_EXT_FRAME_LENLO_OFFSET   (6U)
#define PN532_EXT_FRAME_LCS_OFFSET     (7U)
#define PN532_EXT_EXCHANGE_ERR_OFFSET  (10U)
#define PN532_EXT_EXCHANGE_DATA_OFFSET (11U)


/******************************************************************
 * InRelease constants
 ******************************************************************/

#define PN532_INRELEASE_CMD_LEN   (2U)
#define PN532_INRELEASE_RESP_LEN  (10U)

/******************************************************************
 * Module-level static data
 ******************************************************************/

static const uint8_t pn532_ack[PN532_ACK_LEN] = {
    0x00U, 0x00U, 0xFFU, 0x00U, 0xFFU, 0x00U
};

/* cppcheck-suppress misra-c2012-8.9 */
static const uint8_t pn532_response_fw[PN532_FIRMWARE_HDR_LEN] = {
    0x00U, 0x00U, 0xFFU, 0x06U, 0xFAU, 0xD5U, 0x03U
};

/******************************************************************
 * Forward declarations
 ******************************************************************/

static bool pn532_buffer_equal(const uint8_t *lhs, const uint8_t *rhs, uint8_t len);
static bool pn532_frame_checksums_ok(const uint8_t *frame, uint16_t frame_len);
static void pn532_wakeup(pn532_t *dev);
static void pn532_recover(pn532_t *dev);

/* Consecutive failed commands after which the driver re-runs the wake-up
 * sequence. One miss is normal (a card leaving the field mid-APDU); several in
 * a row means the chip or the I2C master is wedged and only a reboot used to
 * bring it back. */
#define PN532_RECOVER_AFTER_FAILS  (3U)

/******************************************************************
 * Low-level SPI helpers
 ******************************************************************/

static void spi_write_byte(pn532_t *dev, uint8_t data)
{
    spi_transaction_t t;
    (void)memset(&t, 0, sizeof(t));
    t.length = PN532_SPI_BITS;
    t.tx_buffer = &data;
    (void)spi_device_transmit(dev->spi, &t);
}

static uint8_t spi_read_byte(pn532_t *dev)
{
    uint8_t rx = 0U;
    uint8_t tx = 0x00U;
    spi_transaction_t t;
    (void)memset(&t, 0, sizeof(t));
    t.length = PN532_SPI_BITS;
    t.rxlength = PN532_SPI_BITS;
    t.tx_buffer = &tx;
    t.rx_buffer = &rx;
    (void)spi_device_transmit(dev->spi, &t);
    return rx;
}

/******************************************************************
 * Low-level I2C helpers
 ******************************************************************/

/* Bus and device config, kept so the bus can be rebuilt.
 * ponytail: one PN532 per firmware; move into pn532_t if a second reader appears. */
static i2c_master_bus_config_t s_bus_cfg;
static i2c_device_config_t s_dev_cfg;

/* After a failed transfer IDF 5.5's I2C master can keep a late interrupt or an
 * extra semaphore give, and the next transfer then runs on corrupted ops and
 * panics in s_i2c_write_command. Deleting the bus frees all of that, so every
 * failure throws the driver state away and starts clean.
 * i2c_del_master_bus() has no NULL check, so a failed rebuild must not be torn
 * down again. The reset first returns a bus left mid-transfer to IDLE, else
 * rm_device refuses, the port stays held and the rebuild cannot get it back. */
static void i2c_reopen(pn532_t *dev)
{
    if (dev->i2c_bus != NULL) {
        (void)i2c_master_bus_reset(dev->i2c_bus);
    }
    if (dev->i2c_dev != NULL) {
        (void)i2c_master_bus_rm_device(dev->i2c_dev);
        dev->i2c_dev = NULL;
    }
    if (dev->i2c_bus != NULL) {
        (void)i2c_del_master_bus(dev->i2c_bus);
        dev->i2c_bus = NULL;
    }
    if (i2c_new_master_bus(&s_bus_cfg, &dev->i2c_bus) != ESP_OK) {
        ESP_LOGE(PN532_LOG_TAG, "I2C bus rebuild failed");
    } else if (i2c_master_bus_add_device(dev->i2c_bus, &s_dev_cfg, &dev->i2c_dev) != ESP_OK) {
        ESP_LOGE(PN532_LOG_TAG, "I2C device rebuild failed");
    } else {
        /* rebuilt */
    }
}

static esp_err_t i2c_rx(pn532_t *dev, uint8_t *buf, size_t len)
{
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (dev->i2c_dev != NULL) {
        ret = i2c_master_receive(dev->i2c_dev, buf, len, PN532_I2C_TIMEOUT_MS);
    }
    if (ret != ESP_OK) {
        i2c_reopen(dev);
    }
    return ret;
}

static esp_err_t i2c_tx(pn532_t *dev, const uint8_t *buf, size_t len)
{
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (dev->i2c_dev != NULL) {
        ret = i2c_master_transmit(dev->i2c_dev, buf, len, PN532_I2C_TIMEOUT_MS);
    }
    if (ret != ESP_OK) {
        i2c_reopen(dev);
    }
    return ret;
}

/* A failed ready poll just means "not ready". It does not rebuild the bus: the
 * poll runs every 10 ms, and a rebuild per poll is hundreds of allocator round
 * trips per command. The command and payload transfers own the recovery. */
static uint8_t i2c_read_ready(pn532_t *dev)
{
    uint8_t rdy = 0U;
    if ((dev->i2c_dev == NULL) ||
        (i2c_master_receive(dev->i2c_dev, &rdy, 1U, PN532_I2C_TIMEOUT_MS) != ESP_OK)) {
        rdy = 0U;
    }
    return rdy;
}

/******************************************************************
 * Transport-agnostic ready / read / write
 ******************************************************************/

static uint8_t read_ready(pn532_t *dev)
{
    uint8_t status;

    if (dev->transport == PN532_TRANSPORT_I2C) {
        status = i2c_read_ready(dev);
    } else {
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_SPI_STATREAD);
        status = spi_read_byte(dev);
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
    }

    return status;
}

static void read_data(pn532_t *dev, uint8_t *buff, uint8_t n)
{
    if (dev->transport == PN532_TRANSPORT_I2C) {
        /* PN532 I2C returns N+1 bytes: byte[0] = RDY (0x01), byte[1..N] = payload. */
        /* static keeps ~200 B off the task stack, so the driver is single-task
         * only. A failed read is zeroed so the leftover of a previous frame is
         * never parsed as a reply. */
        static uint8_t tmp[PN532_I2C_RX_MAX + 1U];
        uint16_t to_read = (uint16_t)n + 1U;
        if (to_read > sizeof(tmp)) {
            to_read = (uint16_t)sizeof(tmp);
        }
        if (i2c_rx(dev, tmp, (size_t)to_read) != ESP_OK) {
            (void)memset(tmp, 0, sizeof(tmp));
        }
        size_t payload_len = (size_t)to_read - 1U;
        (void)pn532_safe_memcpy(buff, (size_t)n, &tmp[1], payload_len);
    } else {
        uint8_t i = 0U;
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_SPI_DATAREAD);
        for (i = 0U; i < n; i++) {
            vTaskDelay(pdMS_TO_TICKS(PN532_BYTE_DELAY_MS));
            buff[i] = spi_read_byte(dev);
        }
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
    }
}

static bool check_ack(pn532_t *dev)
{
    uint8_t ackbuff[PN532_ACK_LEN];
    bool result;
    (void)memset(ackbuff, 0, sizeof(ackbuff));
    read_data(dev, ackbuff, PN532_ACK_LEN);
    result = pn532_buffer_equal(ackbuff, pn532_ack, PN532_ACK_LEN);
    return result;
}

static bool pn532_buffer_equal(const uint8_t *lhs, const uint8_t *rhs, uint8_t len)
{
    bool equal = true;
    uint8_t i = 0U;

    for (i = 0U; i < len; i++) {
        if (lhs[i] != rhs[i]) {
            equal = false;
        }
    }

    return equal;
}

static void write_command(pn532_t *dev, const uint8_t *cmd, uint8_t cmd_len)
{
    uint8_t frame_len = (uint8_t)(cmd_len + PN532_FRAME_TFI_OVERHEAD);
    uint8_t checksum  = (uint8_t)(PN532_PREAMBLE + PN532_PREAMBLE + PN532_STARTCODE2);
    uint8_t i = 0U;

    if (dev->transport == PN532_TRANSPORT_I2C) {
        /* Build the full frame in a buffer and send it in one I2C transaction. */
        uint8_t frame[PN532_I2C_TX_MAX];
        uint16_t pos = 0U;

        frame[pos] = PN532_PREAMBLE;   pos++;
        frame[pos] = PN532_PREAMBLE;   pos++;
        frame[pos] = PN532_STARTCODE2; pos++;
        frame[pos] = frame_len;        pos++;
        frame[pos] = (uint8_t)((uint8_t)(~frame_len) + 1U); pos++;
        frame[pos] = PN532_HOSTTOPN532; pos++;
        checksum = (uint8_t)(checksum + PN532_HOSTTOPN532);

        for (i = 0U; i < cmd_len; i++) {
            frame[pos] = cmd[i]; pos++;
            checksum = (uint8_t)(checksum + cmd[i]);
        }
        frame[pos] = (uint8_t)(~checksum); pos++;
        frame[pos] = PN532_POSTAMBLE;      pos++;

        (void)i2c_tx(dev, frame, (size_t)pos);
    } else {
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_SPI_DATAWRITE);

        spi_write_byte(dev, PN532_PREAMBLE);
        spi_write_byte(dev, PN532_PREAMBLE);
        spi_write_byte(dev, PN532_STARTCODE2);

        spi_write_byte(dev, frame_len);
        spi_write_byte(dev, (uint8_t)((uint8_t)(~frame_len) + 1U));

        spi_write_byte(dev, PN532_HOSTTOPN532);
        checksum = (uint8_t)(checksum + PN532_HOSTTOPN532);

        for (i = 0U; i < cmd_len; i++) {
            spi_write_byte(dev, cmd[i]);
            checksum = (uint8_t)(checksum + cmd[i]);
        }
        spi_write_byte(dev, (uint8_t)(~checksum));
        spi_write_byte(dev, PN532_POSTAMBLE);
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
    }
}

static bool send_command_check_ack(pn532_t *dev, const uint8_t *cmd,
                                   uint8_t cmd_len, uint16_t timeout)
{
    TickType_t start = xTaskGetTickCount();   /* real time: a failed read can take the full I2C timeout */
    bool timed_out = false;
    bool result = false;

    write_command(dev, cmd, cmd_len);

    /* Wait until the PN532 signals it is ready to send the ACK frame. */
    while ((!timed_out) && (read_ready(dev) != PN532_SPI_READY)) {
        if (timeout != 0U) {
            /* elapsed time, not iterations, so the budget holds */
            if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout)) {
                timed_out = true;
            }
        }
        if (!timed_out) {
            vTaskDelay(pdMS_TO_TICKS(PN532_POLL_INTERVAL_MS));
        }
    }

    if (timed_out) {
        ESP_LOGE(PN532_LOG_TAG, "cmd=0x%02X: TIMEOUT waiting for ACK", (unsigned)cmd[0]);
    } else {
        bool ack_ok = check_ack(dev);

        if (ack_ok) {
            start = xTaskGetTickCount();
            timed_out = false;

            /* Wait until the PN532 signals it is ready to send the response. */
            while ((!timed_out) && (read_ready(dev) != PN532_SPI_READY)) {
                if (timeout != 0U) {
                    if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout)) {
                        timed_out = true;
                    }
                }
                if (!timed_out) {
                    vTaskDelay(pdMS_TO_TICKS(PN532_POLL_INTERVAL_MS));
                }
            }

            if (timed_out) {
                ESP_LOGE(PN532_LOG_TAG, "cmd=0x%02X: TIMEOUT waiting for response", (unsigned)cmd[0]);
            }
            result = !timed_out;
        } else {
            ESP_LOGE(PN532_LOG_TAG, "cmd=0x%02X: ACK mismatch", (unsigned)cmd[0]);
        }
    }

    if (result) {
        dev->fail_count = 0U;
    } else {
        if (dev->fail_count < UINT8_MAX) {
            dev->fail_count++;
        }
    }

    return result;
}

/** @brief LEN/LCS and DCS of a received PN532 frame, normal or extended. */
static bool pn532_frame_checksums_ok(const uint8_t *frame, uint16_t frame_len)
{
    bool ok = false;
    const uint16_t tail = (uint16_t)PN532_FRAME_TAIL_LEN;
    const uint16_t min_normal = (uint16_t)PN532_FRAME_HDR_LEN + tail;

    if ((frame != NULL) && (frame_len >= min_normal)) {
        const bool ext = ((frame[PN532_EXCHANGE_LEN_OFFSET] == PN532_EXT_FRAME_INDICATOR) &&
                          (frame[PN532_EXCHANGE_LEN_OFFSET + 1U] == PN532_EXT_FRAME_INDICATOR));
        uint16_t hdr = (uint16_t)PN532_FRAME_HDR_LEN;
        uint16_t body = 0U;
        bool lcs_ok = false;
        bool header_ok = true;

        if (ext) {
            const uint16_t min_ext = (uint16_t)PN532_EXT_FRAME_HDR_LEN + tail;
            if (frame_len < min_ext) {
                header_ok = false;
            } else {
                uint16_t len_hi = (uint16_t)frame[PN532_EXT_FRAME_LENHI_OFFSET];
                uint16_t len_lo = (uint16_t)frame[PN532_EXT_FRAME_LENLO_OFFSET];
                hdr = (uint16_t)PN532_EXT_FRAME_HDR_LEN;
                body = (uint16_t)((len_hi << PN532_BYTE_SHIFT_BITS) | len_lo);
                lcs_ok = ((uint8_t)(frame[PN532_EXT_FRAME_LENHI_OFFSET]
                                    + frame[PN532_EXT_FRAME_LENLO_OFFSET]
                                    + frame[PN532_EXT_FRAME_LCS_OFFSET]) == 0U);
            }
        } else {
            body = (uint16_t)frame[PN532_EXCHANGE_LEN_OFFSET];
            lcs_ok = ((uint8_t)(frame[PN532_EXCHANGE_LEN_OFFSET]
                                + frame[PN532_FRAME_LCS_OFFSET]) == 0U);
        }

        if (header_ok && lcs_ok) {
            uint16_t hdr_tail = hdr + tail;
            if (frame_len >= hdr_tail) {
                uint16_t max_body = frame_len - hdr_tail;
                if (body <= max_body) {
                    uint8_t sum = 0U;
                    uint16_t i = 0U;
                    uint16_t body_end = hdr + body;
                    for (i = hdr; i < body_end; i++) {
                        sum = (uint8_t)(sum + frame[i]);
                    }
                    sum = (uint8_t)(sum + frame[body_end]);  /* DCS */
                    ok = (sum == 0U);
                }
            }
        }
    }

    return ok;
}

/* Read one complete PN532 response frame within a single CS-low window.
 * Handles both normal frames (5-byte header) and extended frames (8-byte header,
 * indicated by frame[3]==0xFF and frame[4]==0xFF).
 * CS is released as soon as the last real frame byte is read, preventing
 * spurious clocks from corrupting the PN532 SPI state machine. */
static uint16_t read_data_apdu_frame(pn532_t *dev, uint8_t *buff, uint16_t max_len)
{
    uint16_t body_len = 0U;
    uint16_t total_len = 0U;
    bool is_extended = false;

    if (dev->transport == PN532_TRANSPORT_I2C) {
        /* PN532 I²C returns 1 RDY byte + N payload bytes in a single read.
         * Pull the whole maximum response at once, then parse the frame
         * header to figure out the actual length. */
        /* static and zeroed on failure, as in read_data. */
        static uint8_t tmp[PN532_EXCHANGE_FRAME_MAX + 1U];
        uint16_t to_read = max_len + 1U;
        if (to_read > (uint16_t)sizeof(tmp)) {
            to_read = (uint16_t)sizeof(tmp);
        }
        if (i2c_rx(dev, tmp, (size_t)to_read) != ESP_OK) {
            (void)memset(tmp, 0, sizeof(tmp));
        }
        size_t payload_len = (size_t)to_read - (size_t)1U;
        (void)pn532_safe_memcpy(buff, (size_t)max_len, &tmp[1], payload_len);

        is_extended = ((buff[PN532_EXCHANGE_LEN_OFFSET] == PN532_EXT_FRAME_INDICATOR) &&
                       (buff[PN532_EXCHANGE_LEN_OFFSET + 1U] == PN532_EXT_FRAME_INDICATOR));
        if (is_extended) {
            body_len = ((uint16_t)buff[PN532_EXT_FRAME_LENHI_OFFSET] << 8U)
                     | (uint16_t)buff[PN532_EXT_FRAME_LENLO_OFFSET];
            total_len = (uint16_t)PN532_EXT_FRAME_HDR_LEN
                      + body_len
                      + (uint16_t)PN532_FRAME_TAIL_LEN;
        } else {
            body_len = (uint16_t)buff[PN532_EXCHANGE_LEN_OFFSET];
            total_len = (uint16_t)PN532_FRAME_HDR_LEN
                      + body_len
                      + (uint16_t)PN532_FRAME_TAIL_LEN;
        }
        if (total_len > max_len) {
            total_len = max_len;
        }
    } else {
        /* SPI path: byte-by-byte over a single CS-low window. */
        uint16_t i;
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_SPI_DATAREAD);

        for (i = 0U; i < PN532_FRAME_HDR_LEN; i++) {
            vTaskDelay(pdMS_TO_TICKS(PN532_BYTE_DELAY_MS));
            buff[i] = spi_read_byte(dev);
        }

        is_extended = ((buff[PN532_EXCHANGE_LEN_OFFSET] == PN532_EXT_FRAME_INDICATOR) &&
                       (buff[PN532_EXCHANGE_LEN_OFFSET + 1U] == PN532_EXT_FRAME_INDICATOR));

        if (is_extended) {
            /* Read the 3 additional extended-frame header bytes: LEN_H, LEN_L, LCS. */
            for (i = PN532_FRAME_HDR_LEN; i < PN532_EXT_FRAME_HDR_LEN; i++) {
                vTaskDelay(pdMS_TO_TICKS(PN532_BYTE_DELAY_MS));
                buff[i] = spi_read_byte(dev);
            }
            body_len = ((uint16_t)buff[PN532_EXT_FRAME_LENHI_OFFSET] << 8U)
                     | (uint16_t)buff[PN532_EXT_FRAME_LENLO_OFFSET];
            total_len = (uint16_t)PN532_EXT_FRAME_HDR_LEN
                      + body_len
                      + (uint16_t)PN532_FRAME_TAIL_LEN;
        } else {
            body_len = (uint16_t)buff[PN532_EXCHANGE_LEN_OFFSET];
            total_len = (uint16_t)PN532_FRAME_HDR_LEN
                      + body_len
                      + (uint16_t)PN532_FRAME_TAIL_LEN;
        }

        if (total_len > max_len) {
            total_len = max_len;
        }

        i = (uint16_t)(is_extended ? PN532_EXT_FRAME_HDR_LEN : PN532_FRAME_HDR_LEN);
        while (i < total_len) {
            vTaskDelay(pdMS_TO_TICKS(PN532_BYTE_DELAY_MS));
            buff[i] = spi_read_byte(dev);
            i++;
        }

        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
    }

    return total_len;
}

/******************************************************************
 * Transport-specific init helpers
 ******************************************************************/

static esp_err_t pn532_init_spi(pn532_t *dev, const pn532_config_t *config)
{
    gpio_config_t io_conf;
    spi_bus_config_t buscfg;
    spi_device_interface_config_t devcfg;
    esp_err_t ret;

    (void)memset(&io_conf, 0, sizeof(io_conf));
    io_conf.pin_bit_mask = (GPIO_PIN_BITMASK_BASE << (uint32_t)config->pin_cs);
    io_conf.mode = GPIO_MODE_OUTPUT;
    io_conf.pull_up_en = GPIO_PULLUP_DISABLE;
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    (void)gpio_config(&io_conf);
    (void)gpio_set_level(config->pin_cs, GPIO_LEVEL_HIGH);
    dev->pin_cs = config->pin_cs;

    if (config->skip_bus_init) {
        ret = ESP_OK;
    } else {
        (void)memset(&buscfg, 0, sizeof(buscfg));
        buscfg.mosi_io_num = config->pin_mosi;
        buscfg.miso_io_num = config->pin_miso;
        buscfg.sclk_io_num = config->pin_sclk;
        buscfg.quadwp_io_num = PN532_SPI_NO_PIN;
        buscfg.quadhd_io_num = PN532_SPI_NO_PIN;
        buscfg.max_transfer_sz = 0;
        ret = spi_bus_initialize(config->spi_host, &buscfg, SPI_DMA_CH_AUTO);
    }

    if (ret == ESP_OK) {
        (void)memset(&devcfg, 0, sizeof(devcfg));
        devcfg.mode = PN532_SPI_MODE;
        devcfg.clock_speed_hz = (int)PN532_SPI_CLOCK_HZ;
        devcfg.spics_io_num = PN532_SPI_NO_PIN;
        devcfg.queue_size = PN532_SPI_QUEUE_SIZE;
        devcfg.flags = SPI_DEVICE_BIT_LSBFIRST;
        ret = spi_bus_add_device(config->spi_host, &devcfg, &dev->spi);

        if ((ret != ESP_OK) && (!config->skip_bus_init)) {
            (void)spi_bus_free(config->spi_host);
        }
    }

    if (ret == ESP_OK) {
        /* Wake-up sequence: send 0x55 0x55 + 3x preamble while CS is low. */
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_WAKEUP_BYTE);
        spi_write_byte(dev, PN532_WAKEUP_BYTE);
        spi_write_byte(dev, PN532_PREAMBLE);
        spi_write_byte(dev, PN532_PREAMBLE);
        spi_write_byte(dev, PN532_PREAMBLE);
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
        vTaskDelay(pdMS_TO_TICKS(PN532_WAKEUP_DELAY_MS));
    }

    return ret;
}

static esp_err_t pn532_init_i2c(pn532_t *dev, const pn532_config_t *config)
{
    esp_err_t ret;

    /* Optional reset pulse. */
    if (config->pin_rst >= 0) {
        gpio_config_t rst_cfg;
        (void)memset(&rst_cfg, 0, sizeof(rst_cfg));
        rst_cfg.pin_bit_mask = (GPIO_PIN_BITMASK_BASE << (uint32_t)config->pin_rst);
        rst_cfg.mode = GPIO_MODE_OUTPUT;
        (void)gpio_config(&rst_cfg);
        (void)gpio_set_level(config->pin_rst, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(50));
        (void)gpio_set_level(config->pin_rst, GPIO_LEVEL_HIGH);
        vTaskDelay(pdMS_TO_TICKS(100));
        dev->pin_rst = config->pin_rst;
    } else {
        dev->pin_rst = -1;
    }

    /* Optional IRQ input (configured but polling is used). */
    if (config->pin_irq >= 0) {
        gpio_config_t irq_cfg;
        (void)memset(&irq_cfg, 0, sizeof(irq_cfg));
        irq_cfg.pin_bit_mask = (GPIO_PIN_BITMASK_BASE << (uint32_t)config->pin_irq);
        irq_cfg.mode = GPIO_MODE_INPUT;
        irq_cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        (void)gpio_config(&irq_cfg);
        dev->pin_irq = config->pin_irq;
    } else {
        dev->pin_irq = -1;
    }

    /* Create the I2C master bus (new IDF v5.x API). */
    i2c_master_bus_config_t bus_cfg;
    (void)memset(&bus_cfg, 0, sizeof(bus_cfg));
    bus_cfg.i2c_port = config->i2c_port;
    bus_cfg.sda_io_num = config->pin_sda;
    bus_cfg.scl_io_num = config->pin_scl;
    bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_cfg.glitch_ignore_cnt = 7;
    bus_cfg.flags.enable_internal_pullup = true;

    s_bus_cfg = bus_cfg;
    ret = i2c_new_master_bus(&bus_cfg, &dev->i2c_bus);
    if (ret != ESP_OK) {
        ESP_LOGE(PN532_LOG_TAG, "i2c_new_master_bus failed: %d", ret);
    } else {
        /* Attach the PN532 device on the bus. */
        i2c_device_config_t dev_cfg;
        (void)memset(&dev_cfg, 0, sizeof(dev_cfg));
        dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        dev_cfg.device_address  = PN532_I2C_ADDRESS;
        dev_cfg.scl_speed_hz    = (config->i2c_clock_hz != 0U) ? config->i2c_clock_hz : 100000U;

        s_dev_cfg = dev_cfg;
        ret = i2c_master_bus_add_device(dev->i2c_bus, &dev_cfg, &dev->i2c_dev);
        if (ret != ESP_OK) {
            ESP_LOGE(PN532_LOG_TAG, "i2c_master_bus_add_device failed: %d", ret);
            (void)i2c_del_master_bus(dev->i2c_bus);
            dev->i2c_bus = NULL;
        } else {
            /* Adafruit_PN532::begin does a small delay between bus init
             * and the first I2C transaction; mirror it. */
            vTaskDelay(pdMS_TO_TICKS(10));

            ESP_LOGI(PN532_LOG_TAG,
                     "I2C master bus installed on port %d (SDA=%d SCL=%d %lu Hz)",
                     config->i2c_port, (int)config->pin_sda, (int)config->pin_scl,
                     (unsigned long)dev_cfg.scl_speed_hz);
        }
    }

    return ret;
}

/******************************************************************
 * Wake-up and recovery
 ******************************************************************/

/* Bring a freshly powered (or wedged) PN532 to a ready state: the same
 * sequence pn532_init runs, reused by pn532_recover. */
static void pn532_wakeup(pn532_t *dev)
{
    /* Transport-specific post-wakeup sequencing.
     *
     * I2C — Soft-Power-Down recovery:
     *   When the host soft-reboots with the PN532 still powered the chip
     *   enters Soft-Power-Down.  The main I2C peripheral is OFF; a
     *   dedicated wake-up watcher listens on the bus.  The first
     *   transaction that matches the slave address triggers the watcher,
     *   but the firmware must then disable the watcher and re-enable the
     *   main I2C peripheral — a process that takes up to 500 ms and
     *   DISCARDS the triggering frame.  We therefore send a sacrificial
     *   SAMConfig first, wait 500 ms, then send the real SAMConfig.
     *
     * SPI — post-power-on synchronisation:
     *   The Adafruit_PN532 library always issues SAMConfig as the very
     *   first functional command after wakeup.  On some PN532 modules the
     *   chip's internal power-on sequencing is not complete until roughly
     *   2 s after VCC is applied; a SAMConfig sent before that point is
     *   silently ignored (no ACK — 1 s command timeout).  By issuing a
     *   sacrificial SAMConfig here we absorb that 1 s stall inside
     *   pn532_init so that the application-level SAMConfig issued by
     *   wallet.begin() arrives after the chip is fully ready. */
    if (dev->transport == PN532_TRANSPORT_I2C) {
        ESP_LOGI(PN532_LOG_TAG, "I2C wake-up trigger (sacrificial SAMConfig)");
        (void)pn532_sam_config(dev);
        vTaskDelay(pdMS_TO_TICKS(500));
        ESP_LOGI(PN532_LOG_TAG, "Real SAMConfig after wake-up");
        (void)pn532_sam_config(dev);
        vTaskDelay(pdMS_TO_TICKS(PN532_SYNC_DELAY_MS));
    } else {
        ESP_LOGI(PN532_LOG_TAG, "SPI post-power-on SAMConfig (sacrificial)");
        (void)pn532_sam_config(dev);
        vTaskDelay(pdMS_TO_TICKS(PN532_SYNC_DELAY_MS));
    }

    /* Read the firmware version to confirm the chip is alive and to drain
     * any stale response bytes from the PN532's output FIFO before the
     * application-level SAMConfig is issued. */
    (void)pn532_get_firmware_version(dev);
    vTaskDelay(pdMS_TO_TICKS(PN532_SYNC_DELAY_MS));

    /* Explicitly energise the antenna and bound the passive-activation
     * retries. Without this the chip keeps its post-SAMConfig default of
     * unbounded retries, so InListPassiveTarget never reports "0 targets"
     * and an empty antenna looks exactly like a dead RF field. */
    const uint8_t field_on = PN532_RFCFG_FIELD_ON;
    ESP_LOGI(PN532_LOG_TAG, "RF field on: %s",
             pn532_rf_configuration(dev, PN532_RFCFG_RF_FIELD,
                                    &field_on, 1U) ? "OK" : "FAILED");

    const uint8_t retries[PN532_RFCFG_MAX_DATA] = {
        PN532_RFCFG_RETRY_ATR, PN532_RFCFG_RETRY_PSL, PN532_RFCFG_RETRY_PASSIVE
    };
    ESP_LOGI(PN532_LOG_TAG, "MaxRetries (passive=%u): %s",
             (unsigned)PN532_RFCFG_RETRY_PASSIVE,
             pn532_rf_configuration(dev, PN532_RFCFG_MAX_RETRIES,
                                    retries, PN532_RFCFG_MAX_DATA) ? "OK" : "FAILED");
    vTaskDelay(pdMS_TO_TICKS(PN532_SYNC_DELAY_MS));
}

/* Abort whatever the PN532 is doing, unstick the I2C master and re-run the
 * wake-up sequence, so a reader that stopped answering comes back without a
 * reboot. Called from the card poll, never from send_command_check_ack: the
 * wake-up sequence sends commands itself, and MISRA 17.2 forbids the cycle. */
static void pn532_recover(pn532_t *dev)
{
    ESP_LOGW(PN532_LOG_TAG, "%u commands failed in a row - re-initialising the reader",
             (unsigned)dev->fail_count);
    /* An ACK frame from the host aborts the command in progress and drops any
     * response still queued, which otherwise gets read as the next ACK. */
    if (dev->transport == PN532_TRANSPORT_I2C) {
        i2c_reopen(dev);
        (void)i2c_tx(dev, pn532_ack, PN532_ACK_LEN);
    } else {
        uint8_t i = 0U;
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_LOW);
        vTaskDelay(pdMS_TO_TICKS(PN532_CS_TOGGLE_DELAY_MS));
        spi_write_byte(dev, PN532_SPI_DATAWRITE);
        for (i = 0U; i < PN532_ACK_LEN; i++) {
            spi_write_byte(dev, pn532_ack[i]);
        }
        (void)gpio_set_level(dev->pin_cs, GPIO_LEVEL_HIGH);
    }
    vTaskDelay(pdMS_TO_TICKS(PN532_SYNC_DELAY_MS));

    pn532_wakeup(dev);

    dev->fail_count = 0U;
}

/******************************************************************
 * Public API
 ******************************************************************/

esp_err_t pn532_init(pn532_t *dev, const pn532_config_t *config)
{
    esp_err_t ret;

    (void)memset(dev, 0, sizeof(*dev));
    dev->transport = config->transport;

    if (config->transport == PN532_TRANSPORT_I2C) {
        ret = pn532_init_i2c(dev, config);
    } else {
        ret = pn532_init_spi(dev, config);
    }

    if (ret == ESP_OK) {
        pn532_wakeup(dev);

        ESP_LOGI(PN532_LOG_TAG, "PN532 initialized (%s)",
                 (config->transport == PN532_TRANSPORT_I2C) ? "I2C" : "SPI");
    }

    return ret;
}

uint32_t pn532_get_firmware_version(pn532_t *dev)
{
    uint8_t pn532_packetbuffer[PN532_FIRMWARE_RESP_LEN];
    uint32_t response = 0U;
    bool ack_received = false;

    (void)memset(pn532_packetbuffer, 0, sizeof(pn532_packetbuffer));
    pn532_packetbuffer[0] = PN532_FIRMWAREVERSION;
    ack_received = send_command_check_ack(dev, pn532_packetbuffer,
                                          PN532_FIRMWARE_CMD_LEN, PN532_CMD_TIMEOUT_MS);

    if (!ack_received) {
        ESP_LOGE(PN532_LOG_TAG, "No ACK from PN532");
    } else {
        read_data(dev, pn532_packetbuffer, PN532_FIRMWARE_RESP_LEN);
        ESP_LOG_BUFFER_HEX_LEVEL(PN532_LOG_TAG, pn532_packetbuffer,
                                 PN532_FIRMWARE_RESP_LEN, ESP_LOG_INFO);

        if (!pn532_frame_checksums_ok(pn532_packetbuffer, (uint16_t)PN532_FIRMWARE_RESP_LEN)) {
            ESP_LOGE(PN532_LOG_TAG, "Firmware frame checksum mismatch");
        } else if (!pn532_buffer_equal(pn532_packetbuffer, pn532_response_fw, PN532_FIRMWARE_HDR_LEN)) {
            ESP_LOGE(PN532_LOG_TAG, "Unexpected firmware response");
        } else {
            response = (uint32_t)pn532_packetbuffer[PN532_FW_IC_OFFSET];
            response <<= PN532_BYTE_SHIFT_BITS;
            response |= (uint32_t)pn532_packetbuffer[PN532_FW_VER_OFFSET];
            response <<= PN532_BYTE_SHIFT_BITS;
            response |= (uint32_t)pn532_packetbuffer[PN532_FW_REV_OFFSET];
            response <<= PN532_BYTE_SHIFT_BITS;
            response |= (uint32_t)pn532_packetbuffer[PN532_FW_SUPPORT_OFFSET];
        }
    }

    return response;
}

/**
 * @brief Send an RFConfiguration command (0x32) for one CfgItem.
 *
 * @param dev      Driver instance.
 * @param cfg_item CfgItem selector (@c PN532_RFCFG_*).
 * @param data     Configuration bytes for that item.
 * @param data_len Number of configuration bytes (≤ @c PN532_RFCFG_MAX_DATA).
 * @return true when the PN532 acknowledged and echoed 0x33.
 */
static bool pn532_rf_configuration(pn532_t *dev, uint8_t cfg_item,
                                   const uint8_t *data, uint8_t data_len)
{
    uint8_t pn532_packetbuffer[PN532_RFCFG_RESP_LEN];
    bool result = false;

    if (data_len <= PN532_RFCFG_MAX_DATA) {
        (void)memset(pn532_packetbuffer, 0, sizeof(pn532_packetbuffer));
        pn532_packetbuffer[0] = PN532_RFCONFIGURATION;
        pn532_packetbuffer[1] = cfg_item;
        (void)pn532_safe_memcpy(&pn532_packetbuffer[2], sizeof(pn532_packetbuffer) - 2U,
                                data, data_len);

        if (send_command_check_ack(dev, pn532_packetbuffer,
                                   (uint8_t)(2U + data_len), PN532_CMD_TIMEOUT_MS)) {
            read_data(dev, pn532_packetbuffer, PN532_RFCFG_RESP_LEN);
            result = (pn532_frame_checksums_ok(pn532_packetbuffer, (uint16_t)PN532_RFCFG_RESP_LEN) &&
                      (pn532_packetbuffer[PN532_RFCFG_RESP_CODE_OFF] == PN532_RFCFG_RESP_CODE));
        }
    }

    return result;
}

bool pn532_sam_config(pn532_t *dev)
{
    uint8_t pn532_packetbuffer[PN532_SAM_RESP_LEN];
    bool ack_received = false;
    bool result = false;

    (void)memset(pn532_packetbuffer, 0, sizeof(pn532_packetbuffer));
    pn532_packetbuffer[0] = PN532_SAMCONFIGURATION;
    pn532_packetbuffer[1] = PN532_SAM_NORMAL_MODE;
    pn532_packetbuffer[2] = PN532_SAM_TIMEOUT;
    pn532_packetbuffer[3] = PN532_SAM_USE_IRQ;

    ack_received = send_command_check_ack(dev, pn532_packetbuffer,
                                          PN532_SAM_CMD_LEN, PN532_CMD_TIMEOUT_MS);

    if (ack_received) {
        read_data(dev, pn532_packetbuffer, PN532_SAM_RESP_LEN);
        result = (pn532_frame_checksums_ok(pn532_packetbuffer, (uint16_t)PN532_SAM_RESP_LEN) &&
                  (pn532_packetbuffer[PN532_SAM_RESP_CODE_OFFSET] == PN532_SAM_RESP_CODE));
    }

    return result;
}

uint32_t pn532_read_passive_target_id(pn532_t *dev, uint8_t cardbaudrate)
{
    uint8_t pn532_packetbuffer[PN532_PASSIVE_RESP_LEN];
    uint32_t cid = 0U;
    bool ack_received = false;

    /* The poll is where a wedged reader shows: the host keeps asking for a card
     * and every command fails. */
    if (dev->fail_count >= PN532_RECOVER_AFTER_FAILS) {
        pn532_recover(dev);
    }

    (void)memset(pn532_packetbuffer, 0, sizeof(pn532_packetbuffer));
    pn532_packetbuffer[0] = PN532_INLISTPASSIVETARGET;
    pn532_packetbuffer[1] = PN532_PASSIVE_MAX_TARGETS;
    pn532_packetbuffer[2] = cardbaudrate;

    ack_received = send_command_check_ack(dev, pn532_packetbuffer,
                                          PN532_PASSIVE_CMD_LEN, PN532_CMD_TIMEOUT_MS);

    if (ack_received) {
        read_data(dev, pn532_packetbuffer, PN532_PASSIVE_RESP_LEN);

        if (pn532_frame_checksums_ok(pn532_packetbuffer, (uint16_t)PN532_PASSIVE_RESP_LEN) &&
            (pn532_packetbuffer[PN532_PASSIVE_NUM_TARGETS_OFFSET] == PN532_PASSIVE_EXPECTED_TARGETS)) {
            uint8_t uid_len = pn532_packetbuffer[PN532_PASSIVE_UID_LEN_OFFSET];
            uint8_t i = 0U;
            if (uid_len > (uint8_t)PN532_PASSIVE_UID_MAX_LEN) {
                uid_len = (uint8_t)PN532_PASSIVE_UID_MAX_LEN;
            }
            /* cid is 32 bits: a 7- or 10-byte UID keeps only its last 4 bytes.
             * Good enough to tell "a card is present" from "no card". */
            for (i = 0U; i < uid_len; i++) {
                cid <<= PN532_BYTE_SHIFT_BITS;
                cid |= (uint32_t)pn532_packetbuffer[PN532_PASSIVE_UID_DATA_OFFSET + i];
            }
        }
    }

    return cid;
}

bool pn532_send_apdu(pn532_t *dev, const uint8_t *apdu, uint8_t apdu_len,
                     uint8_t *response, uint16_t *response_len)
{
    uint8_t cmd[PN532_MAX_APDU_LEN + PN532_EXCHANGE_CMD_OVERHEAD];
    uint8_t frame[PN532_EXCHANGE_FRAME_MAX];
    bool result = false;

    (void)memset(cmd, 0, sizeof(cmd));
    (void)memset(frame, 0, sizeof(frame));

    if (apdu_len <= PN532_MAX_APDU_LEN) {
        uint8_t cmd_total_len = 0U;
        bool ack_received = false;

        cmd[0] = PN532_INDATAEXCHANGE;
        cmd[1] = PN532_EXCHANGE_TG;
        (void)pn532_safe_memcpy(&cmd[PN532_EXCHANGE_CMD_OVERHEAD],
                                sizeof(cmd) - PN532_EXCHANGE_CMD_OVERHEAD, apdu, apdu_len);
        cmd_total_len = (uint8_t)(apdu_len + PN532_EXCHANGE_CMD_OVERHEAD);

        ack_received = send_command_check_ack(dev, cmd, cmd_total_len, PN532_APDU_TIMEOUT_MS);

        if (ack_received) {
            uint16_t frame_len = read_data_apdu_frame(dev, frame, (uint16_t)PN532_EXCHANGE_FRAME_MAX);

            if (!pn532_frame_checksums_ok(frame, frame_len)) {
                ESP_LOGE(PN532_LOG_TAG, "APDU INS=0x%02X: frame checksum mismatch",
                         (unsigned)apdu[1]);
            } else {
                bool is_extended = ((frame[PN532_EXCHANGE_LEN_OFFSET] == PN532_EXT_FRAME_INDICATOR) &&
                                    (frame[PN532_EXCHANGE_LEN_OFFSET + 1U] == PN532_EXT_FRAME_INDICATOR));

                uint8_t err_byte = 0U;
                uint16_t data_offset = 0U;
                uint16_t data_len = 0U;

                if (is_extended) {
                    uint16_t body_len = ((uint16_t)frame[PN532_EXT_FRAME_LENHI_OFFSET] << 8U)
                                      | (uint16_t)frame[PN532_EXT_FRAME_LENLO_OFFSET];
                    err_byte    = frame[PN532_EXT_EXCHANGE_ERR_OFFSET];
                    data_offset = (uint16_t)PN532_EXT_EXCHANGE_DATA_OFFSET;
                    data_len    = (body_len >= (uint16_t)PN532_EXCHANGE_LEN_BIAS)
                                ? (body_len - (uint16_t)PN532_EXCHANGE_LEN_BIAS)
                                : 0U;
                } else {
                    uint8_t len_field = frame[PN532_EXCHANGE_LEN_OFFSET];
                    err_byte    = frame[PN532_EXCHANGE_STATUS_OFFSET];
                    data_offset = (uint16_t)PN532_EXCHANGE_DATA_OFFSET;
                    if (len_field >= (uint8_t)PN532_EXCHANGE_LEN_BIAS) {
                        uint8_t raw_data_len = (uint8_t)(len_field - (uint8_t)PN532_EXCHANGE_LEN_BIAS);
                        data_len = (uint16_t)raw_data_len;
                    } else {
                        data_len = 0U;
                    }
                }

                /* LEN comes from the card: the DataOut it announces must actually
                 * be inside the bytes we read, otherwise the frame is truncated. */
                bool frame_complete = ((uint32_t)data_offset + (uint32_t)data_len
                                       + (uint32_t)PN532_FRAME_TAIL_LEN) <= (uint32_t)frame_len;

                if (!frame_complete) {
                    ESP_LOGE(PN532_LOG_TAG, "APDU INS=0x%02X: oversized frame (%u read, %u announced)",
                             (unsigned)apdu[1], (unsigned)frame_len,
                             (unsigned)((uint32_t)data_offset + (uint32_t)data_len
                                        + (uint32_t)PN532_FRAME_TAIL_LEN));
                } else if (err_byte == PN532_EXCHANGE_STATUS_OK) {
                    /* CW_NfcTransport contract: a response that does not fit fails,
                     * it is never truncated and reported as complete. */
                    if (pn532_safe_memcpy(response, (size_t)*response_len, &frame[data_offset],
                                          (size_t)data_len) || (data_len == 0U)) {
                        *response_len = data_len;
                        result = true;
                    } else {
                        ESP_LOGE(PN532_LOG_TAG, "APDU INS=0x%02X: response %u B exceeds capacity %u B",
                                 (unsigned)apdu[1], (unsigned)data_len, (unsigned)*response_len);
                    }
                } else {
                    ESP_LOGE(PN532_LOG_TAG, "APDU INS=0x%02X: ERR=0x%02X",
                             (unsigned)apdu[1], (unsigned)err_byte);
                }
            }
        } else {
            ESP_LOGE(PN532_LOG_TAG, "APDU INS=0x%02X: no ACK", (unsigned)apdu[1]);
        }
    }

    if (!result) {
        *response_len = 0U;
    }

    return result;
}

bool pn532_release_target(pn532_t *dev)
{
    uint8_t cmd[PN532_INRELEASE_CMD_LEN];
    uint8_t resp[PN532_INRELEASE_RESP_LEN];
    bool ack_received = false;
    bool result = false;

    (void)memset(cmd, 0, sizeof(cmd));
    (void)memset(resp, 0, sizeof(resp));

    cmd[0] = PN532_INRELEASE;
    cmd[1] = PN532_EXCHANGE_TG;

    ack_received = send_command_check_ack(dev, cmd, PN532_INRELEASE_CMD_LEN, PN532_CMD_TIMEOUT_MS);

    if (ack_received) {
        read_data(dev, resp, PN532_INRELEASE_RESP_LEN);
        result = (pn532_frame_checksums_ok(resp, (uint16_t)PN532_INRELEASE_RESP_LEN) &&
                  (resp[PN532_EXCHANGE_STATUS_OFFSET] == PN532_EXCHANGE_STATUS_OK));
    }

    return result;
}
