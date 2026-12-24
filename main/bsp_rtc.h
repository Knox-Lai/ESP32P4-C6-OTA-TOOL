/**
 * @file  bsp_rtc.h
 * @brief EPSON RX-8025(T) RTC，挂在 I2C0（GPIO7 SDA / GPIO8 SCL）上
 *
 * 硬件事实：
 *   - 7-bit 地址 0x32，400 kHz，和 GT911 触摸共用一条 I2C 总线
 *   - 时间寄存器 0x00~0x06 连续：SEC/MIN/HOUR/WDAY/DAY/MONTH/YEAR，全部 BCD
 *   - SEC 的 bit7 = VL（Voltage Low）：掉电/振荡停止后置 1，读时间时要屏蔽
 *   - 板上目前没装纽扣电池 —— 断电后芯片时间不可信，靠开机 SNTP 对时写回
 *
 * 有效性：read() 返回 ESP_OK 表示 VL=0 且各字段都在合理范围；
 * 返回 ESP_ERR_INVALID_STATE 表示芯片在跑但时间被判无效（无电池后首次上电）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 可读的日历时间（年 / 月 / 日 / 时 / 分 / 秒 / 星期） */
typedef struct {
    int year;   /* 2020~2099 */
    int mon;    /* 1~12 */
    int day;    /* 1~31 */
    int hour;   /* 0~23 */
    int min;    /* 0~59 */
    int sec;    /* 0~59 */
    int wday;   /* 0=周日 ... 6=周六 */
} bsp_rtc_time_t;

/**
 * @brief 探测并挂载 RTC 设备（幂等）。必须先调 bsp_i2c_bus_init()。
 * @return ESP_OK 芯片在线；ESP_ERR_NOT_FOUND 总线上没有 0x32
 */
esp_err_t bsp_rtc_init(void);

/** @brief 芯片是否在线（init 成功过就一直是 true） */
bool bsp_rtc_present(void);

/**
 * @brief 读当前时间。VL=0 且字段合法才返回 ESP_OK；
 *        VL=1 或字段越界返回 ESP_ERR_INVALID_STATE（out 里仍填读到值供排障）。
 */
esp_err_t bsp_rtc_read(bsp_rtc_time_t *out);

/** @brief 写时间（BCD 写 0x00~0x06），同时清 VL 标志 */
esp_err_t bsp_rtc_write(const bsp_rtc_time_t *t);

#ifdef __cplusplus
}
#endif
