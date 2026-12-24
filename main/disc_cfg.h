/**
 * @file  disc_cfg.h
 * @brief 设备发现配置（Discovery Mode / Auto Scan）
 *
 * 依据 docs/mdns_device_discovery_development_plan.md §7：
 *   - Discovery Mode: mDNS（默认）/ IP Scan
 *   - Auto Scan:      Enable（默认）/ Disable
 *
 * 配置存在 NVS（namespace "disc"）；内存值由本模块缓存，网络任务与
 * LVGL 任务可以只读访问。改值先在内存生效（disc_cfg_set_*_mem），
 * 再由 UI 侧一次性任务调用 disc_cfg_save() 落盘 —— nvs_commit 的栈
 * 开销不能压在 LVGL 任务上（和语言/亮度持久化同一套做法）。
 */
#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DISC_MODE_MDNS = 0,     /* 以太网 mDNS 查询 _easylink._tcp（默认） */
    DISC_MODE_IP_SCAN = 1,  /* 按本机 Ethernet IP/Netmask 扫描同网段 */
    DISC_MODE_MAX
} disc_mode_t;

/** @brief 从 NVS 读入配置并建内存状态；在 app_main 早期调用（nvs_flash_init 之后） */
void disc_cfg_init(void);

/** @brief 当前发现方式 */
disc_mode_t disc_cfg_mode(void);

/** @brief 是否启用自动周期扫描（恒定 true：设置页开关已去掉，自动扫描常开） */
bool disc_cfg_auto_scan(void);

/** @brief 只改内存值，立即对其他任务可见（不写 NVS） */
void disc_cfg_set_mode_mem(disc_mode_t mode);
void disc_cfg_set_auto_mem(bool on);

/** @brief 把当前内存值写入 NVS；失败只打日志。可在普通任务里调用。 */
esp_err_t disc_cfg_save(void);

/** @brief 模式名（"mDNS" / "IP Scan"），界面与日志共用 */
const char *disc_cfg_mode_str(disc_mode_t mode);

/* ---- IP Scan 目标地址 ----
 * 默认 "192.168.1.100"（未配置时即按该地址所在 /24 扫描）；
 * 用户可在 设置 → 设备发现 → IP Scan 下方修改，存 NVS namespace "disc" 的 key "ip"。 */
#define DISC_IPSCAN_ADDR_DEFAULT "192.168.1.100"

const char *disc_cfg_ipscan_addr(void);

/** @brief 只改内存值（不写 NVS）；传 NULL 或 "" 恢复默认地址，非法地址忽略 */
void disc_cfg_set_ipscan_addr_mem(const char *addr);

/** @brief 解析点分十进制 IPv4，成功返回 true 并写主机序地址（a<<24|b<<16|c<<8|d） */
bool disc_cfg_ipv4_parse(const char *s, uint32_t *out_host);

#ifdef __cplusplus
}
#endif
