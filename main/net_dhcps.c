/**
 * @file  net_dhcps.c
 * @brief IP Scan 模式用的以太网 DHCP Server（直接对 lwIP netif 调 dhcpserver）
 *
 * 与 esp_netif 的 dhcps 封装互不干扰：esp_netif 不知道这个服务器，
 * 停止 DHCP Client（esp_netif_dhcpc_stop）→ 设静态 IP → 这里 dhcps_start。
 * 所有 lwIP 调用都经 esp_netif_tcpip_exec 在 TCP/IP 线程里执行。
 */
#include <string.h>

#include "net_dhcps.h"
#include "app_config.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "lwip/netif.h"

#include "dhcpserver/dhcpserver.h"

static const char *TAG = "net_dhcps";

static dhcps_t *s_dhcps = NULL;
static esp_netif_t *s_netif = NULL;
static net_dhcps_lease_cb_t s_lease_cb = NULL;
static volatile bool s_running = false;

static void on_new_lease(void *arg, u8_t client_ip[4], u8_t client_mac[6])
{
    (void)arg;
    uint32_t ip_net = 0;
    memcpy(&ip_net, client_ip, sizeof(ip_net));

    ESP_LOGI(TAG, "新租约 -> %u.%u.%u.%u  %02x:%02x:%02x:%02x:%02x:%02x",
             (unsigned)(ip_net & 0xFF), (unsigned)((ip_net >> 8) & 0xFF),
             (unsigned)((ip_net >> 16) & 0xFF), (unsigned)((ip_net >> 24) & 0xFF),
             client_mac[0], client_mac[1], client_mac[2],
             client_mac[3], client_mac[4], client_mac[5]);

    net_dhcps_lease_cb_t cb = s_lease_cb;
    if (cb != NULL) {
        cb(ip_net, client_mac);
    }
}

typedef struct {
    esp_netif_t *netif;
    uint32_t     ip_host;
} start_ctx_t;

static esp_err_t start_in_tcpip(void *arg)
{
    start_ctx_t *c = (start_ctx_t *)arg;
    struct netif *lw = (struct netif *)esp_netif_get_netif_impl(c->netif);
    if (lw == NULL) {
        ESP_LOGE(TAG, "拿不到 lwIP netif");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_running) {
        return ESP_OK;
    }

    if (s_dhcps == NULL) {
        s_dhcps = dhcps_new();
        if (s_dhcps == NULL) {
            ESP_LOGE(TAG, "dhcps_new 失败（内存不足？）");
            return ESP_ERR_NO_MEM;
        }
    }

    /* 子网掩码 /24；地址池不显式指定，交给 dhcps_poll_set 按服务器地址推导：
     * 192.168.1.100 -> 池 .101~.200（最多 100 个租约，且永远不含服务器自己）。 */
    ip4_addr_t mask;
    IP4_ADDR(&mask, 255, 255, 255, 0);
    (void)dhcps_set_option_info(s_dhcps, ESP_NETIF_SUBNET_MASK, &mask, sizeof(mask));

    dhcps_time_t lease = APP_DHCP_LEASE_SECONDS / DHCPS_LEASE_UNIT;
    if (lease == 0) {
        lease = 1;
    }
    (void)dhcps_set_option_info(s_dhcps, ESP_NETIF_IP_ADDRESS_LEASE_TIME,
                                &lease, sizeof(lease));
    (void)dhcps_set_new_lease_cb(s_dhcps, on_new_lease, NULL);

    ip4_addr_t sip;
    sip.addr = htonl(c->ip_host);
    err_t err = dhcps_start(s_dhcps, lw, sip);
    if (err != ERR_OK) {
        ESP_LOGE(TAG, "dhcps_start 失败: %d", (int)err);
        dhcps_delete(s_dhcps);
        s_dhcps = NULL;
        return ESP_FAIL;
    }

    s_netif = c->netif;
    s_running = true;
    return ESP_OK;
}

esp_err_t net_dhcps_start(esp_netif_t *netif, uint32_t server_ip_host,
                          net_dhcps_lease_cb_t cb)
{
    ESP_RETURN_ON_FALSE(netif != NULL, ESP_ERR_INVALID_ARG, TAG, "netif 为空");
    ESP_RETURN_ON_FALSE(server_ip_host != 0, ESP_ERR_INVALID_ARG, TAG, "服务器 IP 无效");

    s_lease_cb = cb;
    start_ctx_t ctx = { .netif = netif, .ip_host = server_ip_host };
    esp_err_t err = esp_netif_tcpip_exec(start_in_tcpip, &ctx);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "DHCP Server 已启动：%u.%u.%u.%u/24，租约 %d s",
                 (unsigned)(server_ip_host >> 24), (unsigned)((server_ip_host >> 16) & 0xFF),
                 (unsigned)((server_ip_host >> 8) & 0xFF), (unsigned)(server_ip_host & 0xFF),
                 APP_DHCP_LEASE_SECONDS);
    }
    return err;
}

static esp_err_t stop_in_tcpip(void *arg)
{
    (void)arg;
    if (s_dhcps != NULL) {
        struct netif *lw = (s_netif != NULL)
                               ? (struct netif *)esp_netif_get_netif_impl(s_netif)
                               : NULL;
        if (s_running && lw != NULL) {
            (void)dhcps_stop(s_dhcps, lw);
        }
        dhcps_delete(s_dhcps);
        s_dhcps = NULL;
    }
    s_running = false;
    s_netif = NULL;
    return ESP_OK;
}

esp_err_t net_dhcps_stop(void)
{
    if (!s_running && s_dhcps == NULL) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_tcpip_exec(stop_in_tcpip, NULL);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "DHCP Server 已停止");
    }
    return err;
}

bool net_dhcps_running(void)
{
    return s_running;
}
