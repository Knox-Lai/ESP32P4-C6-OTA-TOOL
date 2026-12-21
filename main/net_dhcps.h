/**
 * @file  net_dhcps.h
 * @brief IP Scan 模式用的以太网 DHCP Server（直接调 lwIP dhcpserver）
 *
 * 为什么不用 esp_netif_dhcps_*：
 *   以太网 netif 以 ESP_NETIF_DEFAULT_ETH() 创建，flags 是 DHCP_CLIENT，
 *   esp_netif 在创建时只为 DHCP_SERVER 标志的 netif 分配 dhcps 句柄，且
 *   禁止 CLIENT 与 SERVER 标志同时存在（esp_netif_lwip.c 里直接报错）。
 *   本工具平时要当 DHCP Client 接路由器，只有"本机没被分配到 IP、用户打开
 *   IP Scan"时才临时当 DHCP Server，所以这里绕过 esp_netif 的 dhcps 封装，
 *   直接对同一个 lwIP netif 调 lwip/apps/dhcpserver 的 dhcps_new/start/stop。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief 新租约回调：ip_net 为网络字节序 IPv4，mac 为客户端 MAC（lwIP 线程上下文） */
typedef void (*net_dhcps_lease_cb_t)(uint32_t ip_net, const uint8_t mac[6]);

/**
 * @brief 在 netif 上启动 DHCP Server（/24，调用方需先把静态 IP 配好）。
 *        地址池交给 lwIP 自动推导（服务器地址同 /24 的另一半，最多 100 个租约）。
 * @param netif         已配置好 IPv4 的以太网 netif
 * @param server_ip_host 服务器 IPv4（主机序，a<<24|b<<16|c<<8|d）
 * @param cb            新租约回调，可为 NULL
 */
esp_err_t net_dhcps_start(esp_netif_t *netif, uint32_t server_ip_host,
                          net_dhcps_lease_cb_t cb);

/** @brief 停止并释放 DHCP Server（未启动时为空操作） */
esp_err_t net_dhcps_stop(void);

/** @brief DHCP Server 是否正在运行 */
bool net_dhcps_running(void);

#ifdef __cplusplus
}
#endif
