/**
 * @file  net_iface.h
 * @brief 局域网发现/升级接口选择：以太网优先，WiFi STA 兜底
 *
 * 现场两种接法都要能用：
 *   1) 工具以太网口接路由器 / 直连设备：走 ETH_DEF（DHCP 或 IP Scan 静态）；
 *   2) 工具不插网线、只连路由器 WiFi，设备也挂在路由器上：走 WiFi STA。
 * 之前发现链路只认 net_eth_ip_ready()，且 HTTP / TCP 探测固定绑 ETH 接口，
 * 导致上面第 2 种接法 mDNS 查询直接跳过、请求也发不出去。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

struct ifreq;

/** @brief 是否有可用的局域网接口（ETH 有 IP，或 WiFi STA 已连接且有 IP） */
bool net_iface_discovery_ready(void);

/** @brief 目标 IP 是否落在本机任一接口（ETH / WiFi STA）的网段内 */
bool net_iface_ip_in_local_subnet(uint32_t ip_net);

/**
 * @brief 为访问 ip_net 选择出口接口并填 ifreq。
 *
 * 选择顺序：
 *   1) 目标落在 ETH 网段且 ETH 有 IP -> ETH；
 *   2) 目标落在 WiFi STA 网段且 WiFi 已连 -> WiFi STA；
 *   3) 都不匹配 -> 优先有 IP 的 ETH，其次有 IP 的 WiFi STA；
 *   4) IP Scan 静态模式（ETH 还没 ready）保留旧行为，绑 ETH。
 * @return false = 没有可用接口（调用方不绑接口，走系统路由）
 */
bool net_iface_fill_ifreq_for_ip(uint32_t ip_net, struct ifreq *ifr);

#ifdef __cplusplus
}
#endif
