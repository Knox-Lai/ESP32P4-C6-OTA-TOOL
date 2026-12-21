/**
 * @file  net_iface.c
 * @brief 局域网发现/升级接口选择：以太网优先，WiFi STA 兜底
 */
#include <string.h>

#include "lwip/sockets.h"   /* struct ifreq */

#include "net_iface.h"
#include "net_eth.h"
#include "net_wifi.h"

static bool info_valid(const esp_netif_ip_info_t *info)
{
    return info->ip.addr != 0 && info->netmask.addr != 0;
}

static bool in_subnet(uint32_t ip_net, const esp_netif_ip_info_t *info)
{
    return ip_net != 0 && info_valid(info) &&
           (ip_net & info->netmask.addr) == (info->ip.addr & info->netmask.addr);
}

bool net_iface_discovery_ready(void)
{
    esp_netif_ip_info_t info;
    return net_eth_ip_ready() || net_wifi_get_ip_info(&info);
}

bool net_iface_ip_in_local_subnet(uint32_t ip_net)
{
    esp_netif_ip_info_t info;
    if (net_eth_get_ip_info(&info) && in_subnet(ip_net, &info)) {
        return true;
    }
    if (net_wifi_get_ip_info(&info) && in_subnet(ip_net, &info)) {
        return true;
    }
    return false;
}

bool net_iface_fill_ifreq_for_ip(uint32_t ip_net, struct ifreq *ifr)
{
    if (ifr == NULL) {
        return false;
    }

    esp_netif_ip_info_t eth, wifi;
    const bool eth_ok  = net_eth_get_ip_info(&eth);
    const bool wifi_ok = net_wifi_get_ip_info(&wifi);

    if (eth_ok && in_subnet(ip_net, &eth) && net_eth_fill_ifreq(ifr)) {
        return true;
    }
    if (wifi_ok && in_subnet(ip_net, &wifi) && net_wifi_fill_ifreq(ifr)) {
        return true;
    }
    if (eth_ok && net_eth_fill_ifreq(ifr)) {
        return true;
    }
    if (wifi_ok && net_wifi_fill_ifreq(ifr)) {
        return true;
    }
    /* IP Scan 静态模式：链路未起时 net_eth_get_ip_info 还拿不到地址，
     * 但后续探测仍应绑在以太网口上。 */
    if (net_eth_ipscan_active() && net_eth_fill_ifreq(ifr)) {
        return true;
    }
    return false;
}
