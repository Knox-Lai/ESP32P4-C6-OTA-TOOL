/**
 * @file  bsp_rtc.c
 * @brief EPSON RX-8025(T) 驱动
 *
 * 寄存器映射（datasheet 与实测通用实现一致）：
 *   0x00 SEC   bit7=VL(掉电/停振)  bit6~4=十位秒  bit3~0=个位秒
 *   0x01 MIN   bit7=0             bit6~4=十分     bit3~0=个分
 *   0x02 HOUR  bit7=0  bit6=12/24(0=24h) bit5=AM/PM(12h)  bit4~0=时
 *   0x03 WDAY  bit2~0=星期(0=周日)
 *   0x04 DAY   bit5~0=日
 *   0x05 MONTH bit4~0=月
 *   0x06 YEAR  年（00~99）
 *
 * 没有纽扣电池时，每次断电 VL 都会置 1；开机 SNTP 对时后写回即清 VL。
 * 写 0x00 时直接写 sec 的 0~59（bit7=0），即完成清 VL。
 */
#include "bsp_rtc.h"

#include <string.h>

#include "esp_log.h"
#include "driver/i2c_master.h"

#include "bsp_display.h"

static const char *TAG = "rtc";

#define RTC_I2C_ADDR      0x32
#define RTC_SCL_HZ        400000
#define RTC_XFER_MS       100

static i2c_master_dev_handle_t s_dev = NULL;

static uint8_t bcd2dec(uint8_t b) { return (uint8_t)((b >> 4) * 10 + (b & 0x0F)); }
static uint8_t dec2bcd(int d)     { return (uint8_t)(((d / 10) << 4) | (d % 10)); }

esp_err_t bsp_rtc_init(void)
{
    if (s_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_bus_init();
    if (bus == NULL) {
        ESP_LOGW(TAG, "I2C 总线不可用，RTC 跳过");
        return ESP_ERR_INVALID_STATE;
    }

    /* 先探一下地址，没焊芯片/没电时不要反复读写打扰总线 */
    if (i2c_master_probe(bus, RTC_I2C_ADDR, RTC_XFER_MS) != ESP_OK) {
        ESP_LOGW(TAG, "I2C 总线上没有 0x%02X（RTC 未焊或未供电）", RTC_I2C_ADDR);
        return ESP_ERR_NOT_FOUND;
    }

    const i2c_device_config_t cfg = {
        .dev_addr_length    = I2C_ADDR_BIT_LEN_7,
        .device_address     = RTC_I2C_ADDR,
        .scl_speed_hz       = RTC_SCL_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(bus, &cfg, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "挂载 RTC 设备失败：%s", esp_err_to_name(err));
        s_dev = NULL;
        return err;
    }

    ESP_LOGI(TAG, "RX8025 就绪（I2C0 0x%02X，与 GT911 共用总线）", RTC_I2C_ADDR);
    return ESP_OK;
}

bool bsp_rtc_present(void)
{
    return s_dev != NULL;
}

esp_err_t bsp_rtc_read(bsp_rtc_time_t *out)
{
    if (s_dev == NULL || out == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const uint8_t reg = 0x00;
    uint8_t b[7];
    esp_err_t err = i2c_master_transmit_receive(s_dev, &reg, 1, b, sizeof(b), RTC_XFER_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "读时间失败：%s", esp_err_to_name(err));
        return err;
    }

    const bool vl = (b[0] & 0x80) != 0;

    out->sec  = bcd2dec(b[0] & 0x7F);
    out->min  = bcd2dec(b[1] & 0x7F);
    out->hour = bcd2dec(b[2] & 0x3F);        /* 屏蔽 12/24 与 AM/PM 位 */
    out->wday = b[3] & 0x07;
    out->day  = bcd2dec(b[4] & 0x3F);
    out->mon  = bcd2dec(b[5] & 0x1F);
    out->year = 2000 + bcd2dec(b[6]);

    if (vl) {
        ESP_LOGW(TAG, "RTC 时间无效：VL=1（掉电/停振，等待 SNTP 对时）");
        return ESP_ERR_INVALID_STATE;
    }
    if (out->year < 2020 || out->year > 2099 || out->mon < 1 || out->mon > 12 ||
        out->day < 1 || out->day > 31 || out->hour > 23 || out->min > 59 || out->sec > 59) {
        ESP_LOGW(TAG, "RTC 时间越界：%04d-%02d-%02d %02d:%02d:%02d",
                 out->year, out->mon, out->day, out->hour, out->min, out->sec);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t bsp_rtc_write(const bsp_rtc_time_t *t)
{
    if (s_dev == NULL || t == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (t->year < 2000 || t->year > 2099 || t->mon < 1 || t->mon > 12 ||
        t->day < 1 || t->day > 31 || t->hour < 0 || t->hour > 23 ||
        t->min < 0 || t->min > 59 || t->sec < 0 || t->sec > 59) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 首字节是寄存器地址 0x00，后面 7 字节是 SEC..YEAR */
    uint8_t buf[8];
    buf[0] = 0x00;
    buf[1] = dec2bcd(t->sec);                 /* bit7 写 0 = 清 VL */
    buf[2] = dec2bcd(t->min);
    buf[3] = dec2bcd(t->hour);                /* bit6=0 → 24 小时制 */
    buf[4] = (uint8_t)(t->wday & 0x07);
    buf[5] = dec2bcd(t->day);
    buf[6] = dec2bcd(t->mon);
    buf[7] = dec2bcd(t->year - 2000);

    esp_err_t err = i2c_master_transmit(s_dev, buf, sizeof(buf), RTC_XFER_MS);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "已写回 RTC：%04d-%02d-%02d %02d:%02d:%02d（VL 已清）",
                 t->year, t->mon, t->day, t->hour, t->min, t->sec);
    } else {
        ESP_LOGW(TAG, "写 RTC 失败：%s", esp_err_to_name(err));
    }
    return err;
}
