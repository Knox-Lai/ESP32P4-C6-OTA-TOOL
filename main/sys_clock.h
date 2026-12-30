/**
 * @file sys_clock.h
 * @brief 系统时钟：状态栏时间 / 日期、RTC、SNTP 对时、可配置时区
 *
 * 时间源优先级：开机先读板载 RX8025 RTC；RTC 无效（没装纽扣电池、
 * VL=1）时退回固件编译时间；随后开机首次连上 WiFi 做一次 SNTP 对时，
 * 之后每次切换网络重新连上再对一次（不做周期重试），成功后把权威时间
 * 写回 RTC（清 VL），断网也能靠 RTC 走时。
 *
 * 时区在设置页选，存 NVS（namespace "ui"，key "tz"），默认 UTC+8。
 * POSIX TZ 的偏移方向与日常写法相反（UTC+8 要写 "UTC-8"），
 * 细节全部封装在 sys_clock.c 的时区表里，其它模块只用偏移分钟数。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 初始化：读 NVS 时区、设 TZ、读 RTC/编译时间做初值，并起后台 SNTP 对时任务。
 *          需在 UI 启动前调用；调用前须先 bsp_i2c_bus_init() 与 nvs_flash_init()。 */
void sys_clock_init(void);

/** @brief 请求一次 SNTP 对时（非阻塞，由 net_wifi 在连上/切换网络时调用）。
 *          内部有最小间隔防抖；对时成功会更新系统时钟并写回 RTC。 */
void sys_clock_sntp_kick(void);

/**
 * @brief 手动设置时间（本地时间，按当前所选时区折算成 UTC）
 * @return true 成功
 */
bool sys_clock_set(int year, int mon, int day, int hour, int min, int sec);

/** @brief "16:22" */
void sys_clock_time_str(char *buf, size_t n);

/** @brief "11-05 Thu" */
void sys_clock_date_str(char *buf, size_t n);

/** @brief "16:22:05"（串口打印用） */
void sys_clock_full_str(char *buf, size_t n);

/** @brief 自 1970 起的秒数（UTC） */
int64_t sys_clock_epoch(void);

/* ---------------- 时区 ---------------- */

/** @brief 可选时区数量 */
int sys_tz_count(void);

/** @brief 当前时区在表中的索引 */
int sys_tz_get(void);

/** @brief 第 idx 个时区的显示名，如 "UTC+8" / "UTC+5:30"；越界返回 "UTC+0" */
const char *sys_tz_label(int idx);

/** @brief 第 idx 个时区相对 UTC 的偏移分钟数（东为正） */
int sys_tz_offset_min(int idx);

/** @brief 第 idx 个时区的中文地区标注（含夏令时手动切换提示），无标注返回 NULL */
const char *sys_tz_region(int idx);

/** @brief 第 idx 个时区的英文地区标注（ASCII），无标注返回 NULL */
const char *sys_tz_region_en(int idx);

/** @brief 第 idx 个时区的 IANA 名（如 "Asia/Shanghai"），无标注返回 NULL */
const char *sys_tz_iana(int idx);

/** @brief 默认时区（UTC+8）的索引 */
int sys_tz_default(void);

/**
 * @brief 切换时区：即时生效（setenv TZ + tzset）、按新时区重写 RTC、
 *        并在后台任务里把索引存进 NVS（掉电保持）。
 * @return true 成功；false 表示 idx 越界
 */
bool sys_tz_set(int idx);

#ifdef __cplusplus
}
#endif
