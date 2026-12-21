/**
 * @file  net_eth.h
 * @brief 以太网底层：EMAC + IP101 PHY + esp_netif（DHCP Client 模式）
 *
 * 依据 docs/mdns_device_discovery_development_plan.md：工具与设备都是
 * 路由器下的 DHCP Client；netif 使用 IDF 默认 ETH 配置（if_key = ETH_DEF，
 * DHCP Client），由 esp_eth netif glue 在链路 connected 时自动拉起 DHCP。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_netif.h"
#include "esp_eth.h"

#ifdef __cplusplus
extern "C" {
#endif

struct ifreq;

/**
 * @brief 创建 PHY/MAC 驱动、DHCP Client netif（if_key = ETH_DEF）并挂载 glue。
 *        本函数不启动 EMAC，需要再调 net_eth_start()。
 */
esp_err_t net_eth_init(void);

/** @brief 启动以太网驱动（链路 up 后 glue 自动启动 DHCP Client） */
esp_err_t net_eth_start(void);

/** @brief 取 netif 句柄 */
esp_netif_t *net_eth_netif(void);

/** @brief 取驱动句柄（读 PHY 寄存器、取链路状态时用） */
esp_eth_handle_t net_eth_handle(void);

/** @brief 读 PHY ID（寄存器 0x02/0x03），用于确认贴片型号是 IP101 */
esp_err_t net_eth_read_phy_id(uint32_t *phy_id);

/** @brief 当前链路是否 up（由 ETH 事件维护） */
bool net_eth_link_up(void);

/** @brief 是否已经通过 DHCP 拿到有效 IPv4 地址 */
bool net_eth_ip_ready(void);

/**
 * @brief 拷贝当前以太网 IPv4 配置（IP / Netmask / Gateway）
 * @return true = 已拿到有效地址并写入 out；false = 还没拿到
 */
bool net_eth_get_ip_info(esp_netif_ip_info_t *out);

/**
 * @brief 填 lwIP 接口名到 ifreq（例如 "et0"），给
 *        esp_http_client_config_t.if_name / SO_BINDTODEVICE 用。
 *
 * 多网卡（Ethernet + WiFi STA）可能在同一网段：不绑定的话 Wi-Fi 的
 * interface 优先级更高，HTTP 会从 WiFi 出去；绑定后 REST/OTA 固定走以太网。
 */
bool net_eth_fill_ifreq(struct ifreq *ifr);

/** @brief 读当前速率/双工，仅链路 up 时有效 */
esp_err_t net_eth_get_link(eth_speed_t *speed, eth_duplex_t *duplex);

/* ---- IP Scan 模式（两种形态，任何时候都可选） ----
 *   - 本机已从路由器 DHCP 拿到地址：保持 DHCP Client 不变，按本机 DHCP
 *     网段做 TCP/REST 扫描（不启 DHCP Server、不改 IP，不影响路由器网络）；
 *   - 本机没有 DHCP 地址（直连设备）：停掉 DHCP Client，自配静态 IP
 *     （/24，来自设置里的 IP Scan 地址），并在同一以太网 netif 上启动
 *     DHCP Server 给直连设备分配地址；退出时停 DHCP Server 并恢复 DHCP Client。 */
bool net_eth_has_dhcp_ip(void);
/** @brief IP Scan 是否可选（现在任何时候都可选，恒为 true，保留接口给 UI/诊断） */
bool net_eth_ipscan_allowed(void);
bool net_eth_ipscan_active(void);

/** @brief 进入 IP Scan（ip_host 主机序 a<<24|b<<16|c<<8|d）；链路未起时等链路 up 再起 Server */
esp_err_t net_eth_ipscan_enter(uint32_t ip_host);

/** @brief 退出 IP Scan：停 DHCP Server，恢复 DHCP Client 重新向路由器要地址 */
esp_err_t net_eth_ipscan_leave(void);

/** @brief IP Scan 下 DHCP Server 分配新租约的回调（在 lwIP 线程上下文调用） */
typedef void (*net_eth_lease_cb_t)(uint32_t ip_net, const uint8_t mac[6]);
void net_eth_set_lease_cb(net_eth_lease_cb_t cb);

/**
 * @brief 链路状态变化回调：插上 = true，拔掉 / EMAC 停止 = false。
 * @note  在 ETH 事件任务上下文被调用，回调里不要做阻塞操作（清表、置标志可以）。
 *        本模块刻意不直接依赖 dev_table：谁关心链路谁自己注册。
 */
typedef void (*net_eth_link_cb_t)(bool up);

/** @brief 注册链路变化回调（只保留一个，传 NULL 取消） */
void net_eth_set_link_cb(net_eth_link_cb_t cb);

#ifdef __cplusplus
}
#endif
