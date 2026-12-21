/**
 * @file  net_eth.c
 * @brief 以太网底层：EMAC(RMII) + IP101 PHY + esp_netif 装配（DHCP Client）
 *
 * 依据 docs/mdns_device_discovery_development_plan.md §1/§3/§9.2：
 *   1. 现场由路由器作为 DHCP Server，工具与设备都是 DHCP Client；
 *   2. netif 直接用 IDF 默认 ETH 配置（if_key = "ETH_DEF"，flags 带
 *      ESP_NETIF_DHCP_CLIENT），espressif/mdns 的预定义 ETH 接口按 key
 *      "ETH_DEF" 找到它并随 ETH/IP 事件自动启停组播；
 *   3. 链路 connected 时 esp_eth netif glue 自动调用
 *      esp_netif_action_connected()，由后者拉起 DHCP Client，不需要手工
 *      dhcpc_start；
 *   4. 断链/失去 IP 时清 IP 状态，上层据此暂停 mDNS / IP Scan 并清理设备表。
 */
#include <string.h>

#include "net_eth.h"
#include "net_dhcps.h"
#include "net_wifi.h"       /* net_wifi_dns_restore() */
#include "app_config.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_eth_mac_esp.h"
#include "esp_eth_phy_ip101.h"

#include "lwip/sockets.h"

static const char *TAG = "net_eth";

static esp_netif_t *s_netif = NULL;
static esp_eth_handle_t s_eth = NULL;
static esp_eth_netif_glue_handle_t s_glue = NULL;
static volatile bool s_link_up = false;
static volatile bool s_ip_ready = false;
static esp_netif_ip_info_t s_ip_info;
static net_eth_link_cb_t s_link_cb = NULL;   /* 指针宽度读写，单次赋值天然原子 */

/* IP Scan 状态：s_has_dhcp_ip 只表示"从路由器 DHCP 拿到过地址" */
static volatile bool s_has_dhcp_ip = false;
static volatile bool s_ipscan_on = false;
static uint32_t s_ipscan_ip_host = 0;
static esp_netif_ip_info_t s_static_info;
static net_eth_lease_cb_t s_lease_cb = NULL;

/* ---- 全局 DNS 备份/恢复 ----
 * CONFIG_ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF 关闭时（本工程默认），DNS 服务器
 * 存在 lwIP 全局表里。esp_netif_set_ip_info() 和 esp_netif_dhcpc_start()
 * 内部都会调 dns_clear_servers() 清空这张全局表 —— 连已连 WiFi 从 DHCP
 * 拿到的 DNS 也一起清掉。IP Scan 进入（设静态 IP）与退出（重启 DHCP Client）
 * 都会触发，现象就是 WiFi 显示已连接但域名解析直接 EAI_FAIL（固件更新失败）。
 * 所以在这两个调用前后备份并写回。 */
static esp_netif_dns_info_t s_dns_main;
static esp_netif_dns_info_t s_dns_bk;
static bool s_dns_main_ok = false;
static bool s_dns_bk_ok = false;

static bool dns_addr_valid(const esp_netif_dns_info_t *d)
{
    return d != NULL && d->ip.type == ESP_IPADDR_TYPE_V4 &&
           d->ip.u_addr.ip4.addr != 0;
}

static void dns_save(void)
{
    memset(&s_dns_main, 0, sizeof(s_dns_main));
    memset(&s_dns_bk, 0, sizeof(s_dns_bk));
    s_dns_main_ok = false;
    s_dns_bk_ok = false;
    if (s_netif == NULL) {
        return;
    }
    if (esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &s_dns_main) == ESP_OK) {
        s_dns_main_ok = dns_addr_valid(&s_dns_main);
    }
    if (esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_BACKUP, &s_dns_bk) == ESP_OK) {
        s_dns_bk_ok = dns_addr_valid(&s_dns_bk);
    }
}

static void dns_restore(void)
{
    if (s_dns_main_ok && s_netif != NULL) {
        (void)esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &s_dns_main);
    }
    if (s_dns_bk_ok && s_netif != NULL) {
        (void)esp_netif_set_dns_info(s_netif, ESP_NETIF_DNS_BACKUP, &s_dns_bk);
    }
}

/* 以太网动作（link up 自动 dhcpc_start、set_ip_info、dhcpc_start）会清空全局
 * DNS；先本地备份，再让 WiFi 缓存的 DNS 兜底（本地备份为空时也能恢复）。 */
static void dns_guard_save(void)
{
    net_wifi_dns_restore();
    dns_save();
}

static void dns_guard_restore(void)
{
    dns_restore();
    net_wifi_dns_restore();
}

static void on_dhcps_lease(uint32_t ip_net, const uint8_t mac[6])
{
    net_eth_lease_cb_t cb = s_lease_cb;
    if (cb != NULL) {
        cb(ip_net, mac);
    }
}

static esp_err_t ipscan_start_dhcps(void)
{
    if (!s_ipscan_on || s_ipscan_ip_host == 0 || s_netif == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return net_dhcps_start(s_netif, s_ipscan_ip_host, on_dhcps_lease);
}

static void ipscap_log_static(const char *why)
{
    ESP_LOGI(TAG, "IP Scan 静态地址（%s）：%u.%u.%u.%u/24",
             why,
             (unsigned)(s_ipscan_ip_host >> 24) & 0xFF,
             (unsigned)(s_ipscan_ip_host >> 16) & 0xFF,
             (unsigned)(s_ipscan_ip_host >> 8) & 0xFF,
             (unsigned)s_ipscan_ip_host & 0xFF);
}

static const char *speed_str(eth_speed_t s)
{
    switch (s) {
    case ETH_SPEED_10M:   return "10M";
    case ETH_SPEED_100M:  return "100M";
    default:              return "?";
    }
}

static const char *duplex_str(eth_duplex_t d)
{
    return (d == ETH_DUPLEX_HALF) ? "half" : "full";
}

/* ---------------- 事件 ---------------- */

/* 只在状态"真的变了"时通知上层：拔网线往往先 DISCONNECTED 再 STOP，
 * 不判重复会把同一个断链事件上报两次。 */
static void notify_link(bool up)
{
    bool was = s_link_up;
    s_link_up = up;
    if (was == up) {
        return;
    }

    net_eth_link_cb_t cb = s_link_cb;
    if (cb != NULL) {
        cb(up);
    }
}

static void eth_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    switch (event_id) {
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "EMAC 已启动");
        net_wifi_dns_restore();
        break;

    case ETHERNET_EVENT_STOP:
        notify_link(false);
        ESP_LOGW(TAG, "EMAC 已停止");
        break;

    case ETHERNET_EVENT_CONNECTED: {
        notify_link(true);
        eth_speed_t speed = ETH_SPEED_10M;
        eth_duplex_t duplex = ETH_DUPLEX_HALF;
        net_eth_get_link(&speed, &duplex);
        if (s_ipscan_on) {
            /* glue 的 action_connected 在 netif 起来时会按 esp_netif 里存着的
             * 静态地址恢复 netif，这里只要把状态同步好并拉起 DHCP Server。 */
            s_ip_info = s_static_info;
            s_ip_ready = (s_static_info.ip.addr != 0);
            ipscap_log_static("链路 UP");
            (void)ipscan_start_dhcps();
        } else {
            ESP_LOGI(TAG, "链路 UP：%s %s，等待 DHCP Client 获取地址", speed_str(speed), duplex_str(duplex));
            /* glue 的 action_connected 已先跑过：它会 dhcpc_start(ETH)，
             * 内部把全局 DNS 表清了（连已连 WiFi 的 DNS 一起没了）。
             * 这里补回 WiFi 缓存的那份，否则直连设备时 WiFi 能上网但解析全挂。 */
            net_wifi_dns_restore();
        }
        break;
    }

    case ETHERNET_EVENT_DISCONNECTED:
        if (s_ipscan_on) {
            (void)net_dhcps_stop();
        }
        s_ip_ready = false;
        s_has_dhcp_ip = false;
        memset(&s_ip_info, 0, sizeof(s_ip_info));
        notify_link(false);
        ESP_LOGW(TAG, "链路 DOWN（网线被拔或对端掉电）");
        break;

    default:
        break;
    }
}

/* DHCP Client 拿到 / 丢失地址 */
static void ip_event_handler(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)arg;
    (void)base;

    switch (event_id) {
    case IP_EVENT_ETH_GOT_IP: {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)event_data;
        if (s_ipscan_on) {
            /* IP Scan 静态模式下 action_connected 会用静态地址补发一次 GOT_IP，
             * 这不是路由器分配的地址，不能置 s_has_dhcp_ip。 */
            s_ip_info = s_static_info;
            s_ip_ready = (s_static_info.ip.addr != 0);
            break;
        }
        s_ip_info = e->ip_info;
        s_ip_ready = true;
        s_has_dhcp_ip = true;
        ESP_LOGI(TAG, "DHCP 地址就绪：" IPSTR "/" IPSTR " gw=" IPSTR,
                 IP2STR(&s_ip_info.ip), IP2STR(&s_ip_info.netmask), IP2STR(&s_ip_info.gw));
        net_wifi_dns_restore();     /* 路由没给 DNS 选项时用 WiFi 的兜底 */
        break;
    }
    case IP_EVENT_ETH_LOST_IP:
        if (s_ipscan_on) {
            break;      /* IP Scan 自己配的静态地址，忽略 Client 的丢地址事件 */
        }
        s_ip_ready = false;
        s_has_dhcp_ip = false;
        memset(&s_ip_info, 0, sizeof(s_ip_info));
        ESP_LOGW(TAG, "DHCP 地址丢失，暂停设备发现");
        break;
    default:
        break;
    }
}

/* ---------------- 对外接口 ---------------- */

esp_netif_t *net_eth_netif(void)
{
    return s_netif;
}

esp_eth_handle_t net_eth_handle(void)
{
    return s_eth;
}

bool net_eth_link_up(void)
{
    return s_link_up;
}

bool net_eth_ip_ready(void)
{
    if (s_ip_ready && s_ip_info.ip.addr != 0) {
        return true;
    }
    esp_netif_ip_info_t live;
    return net_eth_get_ip_info(&live);
}

bool net_eth_get_ip_info(esp_netif_ip_info_t *out)
{
    if (out == NULL) {
        return false;
    }
    if (s_ip_ready && s_ip_info.ip.addr != 0) {
        *out = s_ip_info;
        return true;
    }
    /* 事件缓存没刷新（或某个 GOT_IP 漏收）时直接问 esp_netif 要一次当前地址：
     * 运行中切 mDNS → IP Scan 若因为陈旧标志误判"本机没有地址"，会落到
     * 静态地址 + DHCP Server 分支，现场表现就是切完搜不到设备、重启才好。
     * 只在链路 up 时兜底，避免链路未起时 esp_netif 里残留的旧静态地址被当真。 */
    if (s_link_up && s_netif != NULL) {
        esp_netif_ip_info_t live;
        if (esp_netif_get_ip_info(s_netif, &live) == ESP_OK &&
            live.ip.addr != 0 && live.netmask.addr != 0) {
            s_ip_info = live;
            s_ip_ready = true;
            *out = live;
            return true;
        }
    }
    return false;
}

bool net_eth_fill_ifreq(struct ifreq *ifr)
{
    if (ifr == NULL || s_netif == NULL) {
        return false;
    }
    memset(ifr, 0, sizeof(*ifr));
    return esp_netif_get_netif_impl_name(s_netif, ifr->ifr_name) == ESP_OK &&
           ifr->ifr_name[0] != '\0';
}

void net_eth_set_link_cb(net_eth_link_cb_t cb)
{
    s_link_cb = cb;
}

bool net_eth_has_dhcp_ip(void)
{
    if (s_ipscan_on) {
        return false;       /* IP Scan 静态模式下地址是本机自配的，不算 DHCP 地址 */
    }
    if (s_has_dhcp_ip) {
        return true;
    }
    /* 标志没置上但链路 up 且网卡上确有地址：说明是 DHCP Client 拿到的地址
     * （IP Scan 静态入口必先置 s_ipscan_on，上面已排除），同步标志并按有地址处理。 */
    esp_netif_ip_info_t live;
    if (net_eth_get_ip_info(&live)) {
        s_has_dhcp_ip = true;
        return true;
    }
    return false;
}

bool net_eth_ipscan_allowed(void)
{
    /* IP Scan 任何时候都可以打开：
     *   有 DHCP 地址 -> 按当前 DHCP 网段扫描（保持 DHCP Client，不进静态模式）；
     *   没有地址     -> 静态地址 + DHCP Server（直连设备场景）。
     * 是否真的切静态由调用方（UI / disc_boot_task）按 net_eth_has_dhcp_ip() 判断。 */
    return true;
}

bool net_eth_ipscan_active(void)
{
    return s_ipscan_on;
}

void net_eth_set_lease_cb(net_eth_lease_cb_t cb)
{
    s_lease_cb = cb;
}

esp_err_t net_eth_ipscan_enter(uint32_t ip_host)
{
    ESP_RETURN_ON_FALSE(s_netif != NULL, ESP_ERR_INVALID_STATE, TAG, "netif 未初始化");
    ESP_RETURN_ON_FALSE(ip_host != 0, ESP_ERR_INVALID_ARG, TAG, "IP 无效");

    if (s_ipscan_on && s_ipscan_ip_host == ip_host) {
        /* 已在静态 IP Scan：把缓存状态对齐一遍（链路 up 时地址必然生效），
         * 再把 DHCP Server 拉起来（上次可能因链路未起没启动成功）。 */
        if (s_link_up) {
            s_ip_info = s_static_info;
            s_ip_ready = (s_static_info.ip.addr != 0);
            s_has_dhcp_ip = false;
            if (s_ip_ready && !net_dhcps_running()) {
                return ipscan_start_dhcps();
            }
        }
        return ESP_OK;
    }

    /* 切换地址或首次进入：先停旧 Server，再停 DHCP Client */
    if (s_ipscan_on) {
        (void)net_dhcps_stop();
    }

    s_ipscan_on = true;
    s_has_dhcp_ip = false;
    s_ipscan_ip_host = ip_host;

    esp_err_t err = esp_netif_dhcpc_stop(s_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "停止 DHCP Client 失败: %s", esp_err_to_name(err));
    }

    esp_netif_ip_info_t info;
    memset(&info, 0, sizeof(info));
    info.ip.addr      = htonl(ip_host);
    info.netmask.addr = htonl(0xFFFFFF00u);
    info.gw.addr      = 0;      /* 不当默认路由，互联网仍走 WiFi */

    dns_guard_save();           /* set_ip_info 会清全局 DNS，先备份 WiFi 的 */
    err = esp_netif_set_ip_info(s_netif, &info);
    dns_guard_restore();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置 IP Scan 静态地址失败: %s", esp_err_to_name(err));
        return err;
    }
    s_static_info = info;

    if (s_link_up) {
        s_ip_info = info;
        s_ip_ready = true;
        ipscap_log_static("已生效");
        return ipscan_start_dhcps();
    }

    /* 链路还没起来：地址已存进 esp_netif，等 ETHERNET_EVENT_CONNECTED 再起 Server */
    s_ip_ready = false;
    memset(&s_ip_info, 0, sizeof(s_ip_info));
    ipscap_log_static("等待链路 UP");
    return ESP_OK;
}

esp_err_t net_eth_ipscan_leave(void)
{
    ESP_RETURN_ON_FALSE(s_netif != NULL, ESP_ERR_INVALID_STATE, TAG, "netif 未初始化");
    if (!s_ipscan_on) {
        return ESP_OK;
    }

    (void)net_dhcps_stop();
    s_ipscan_on = false;
    s_has_dhcp_ip = false;
    s_ip_ready = false;
    memset(&s_ip_info, 0, sizeof(s_ip_info));
    s_ipscan_ip_host = 0;

    dns_guard_save();           /* dhcpc_start 同样会清全局 DNS，先备份 WiFi 的 */
    esp_err_t err = esp_netif_dhcpc_start(s_netif);
    dns_guard_restore();
    if (err == ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        err = ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "恢复 DHCP Client 失败: %s", esp_err_to_name(err));
        return err;
    }
    ESP_LOGI(TAG, "已退出 IP Scan：DHCP Server 停止，恢复 DHCP Client");
    return ESP_OK;
}

esp_err_t net_eth_get_link(eth_speed_t *speed, eth_duplex_t *duplex)
{
    ESP_RETURN_ON_FALSE(s_eth, ESP_ERR_INVALID_STATE, TAG, "驱动未初始化");

    esp_err_t err = esp_eth_ioctl(s_eth, ETH_CMD_G_SPEED, speed);
    if (err != ESP_OK) {
        return err;
    }
    return esp_eth_ioctl(s_eth, ETH_CMD_G_DUPLEX_MODE, duplex);
}

esp_err_t net_eth_read_phy_id(uint32_t *phy_id)
{
    ESP_RETURN_ON_FALSE(s_eth && phy_id, ESP_ERR_INVALID_STATE, TAG, "驱动未初始化");

    uint32_t id1 = 0, id2 = 0;
    esp_eth_phy_reg_rw_data_t rw = { .reg_addr = 0x02, .reg_value_p = &id1 };
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(s_eth, ETH_CMD_READ_PHY_REG, &rw), TAG,
                        "读 PHY 寄存器 0x02 失败");

    rw.reg_addr = 0x03;
    rw.reg_value_p = &id2;
    ESP_RETURN_ON_ERROR(esp_eth_ioctl(s_eth, ETH_CMD_READ_PHY_REG, &rw), TAG,
                        "读 PHY 寄存器 0x03 失败");

    *phy_id = ((id1 & 0xFFFF) << 16) | (id2 & 0xFFFF);

    /* IP101 的 PHYID1（寄存器 0x02）= 0x0243 */
    if ((id1 & 0xFFFF) == 0x0243) {
        ESP_LOGI(TAG, "PHY ID = 0x%08X（IP101，PHYID1=0x%04X）", (unsigned)*phy_id,
                 (unsigned)(id1 & 0xFFFF));
    } else {
        ESP_LOGW(TAG, "PHY ID = 0x%08X，PHYID1=0x%04X 与 IP101(0x0243) 不符，检查 PHY addr/引脚",
                 (unsigned)*phy_id, (unsigned)(id1 & 0xFFFF));
    }
    return ESP_OK;
}

esp_err_t net_eth_init(void)
{
    ESP_RETURN_ON_FALSE(s_netif == NULL, ESP_ERR_INVALID_STATE, TAG, "已初始化");

    /* ---- 1. MAC + PHY ---- */
    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.phy_addr = APP_PHY_ADDR;
    phy_cfg.reset_gpio_num = APP_PHY_RST_GPIO;

    eth_esp32_emac_config_t emac_cfg = ETH_ESP32_EMAC_DEFAULT_CONFIG();
    emac_cfg.smi_gpio.mdc_num = APP_ETH_MDC_GPIO;
    emac_cfg.smi_gpio.mdio_num = APP_ETH_MDIO_GPIO;

    esp_eth_mac_t *mac = esp_eth_mac_new_esp32(&emac_cfg, &mac_cfg);
    ESP_RETURN_ON_FALSE(mac, ESP_FAIL, TAG, "MAC 创建失败");

    esp_eth_phy_t *phy = esp_eth_phy_new_ip101(&phy_cfg);
    if (phy == NULL) {
        mac->del(mac);
        ESP_LOGE(TAG, "PHY 创建失败");
        return ESP_FAIL;
    }

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_err_t err = esp_eth_driver_install(&eth_cfg, &s_eth);
    if (err != ESP_OK) {
        mac->del(mac);
        phy->del(phy);
        ESP_LOGE(TAG, "Ethernet 驱动安装失败: %s", esp_err_to_name(err));
        return err;
    }

    /* ---- 2. netif：IDF 默认 ETH 配置（if_key = ETH_DEF，DHCP Client） ---- */
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_netif = esp_netif_new(&netif_cfg);
    ESP_RETURN_ON_FALSE(s_netif, ESP_FAIL, TAG, "netif 创建失败");

    s_glue = esp_eth_new_netif_glue(s_eth);
    if (s_glue == NULL) {
        ESP_LOGE(TAG, "netif glue 创建失败");
        esp_netif_destroy(s_netif);
        s_netif = NULL;
        return ESP_FAIL;
    }

    ESP_RETURN_ON_ERROR(esp_netif_attach(s_netif, s_glue), TAG, "netif attach 失败");

    /* ---- 3. 事件：必须在 esp_eth_start() 之前注册 ---- */
    ESP_RETURN_ON_ERROR(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                                   eth_event_handler, NULL),
                        TAG, "注册 ETH 事件失败");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                                   ip_event_handler, NULL),
                        TAG, "注册 ETH GOT_IP 事件失败");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_LOST_IP,
                                                   ip_event_handler, NULL),
                        TAG, "注册 ETH LOST_IP 事件失败");

    /* ---- 4. 打印 MAC，便于和 PC 的 arp -a 对照 ---- */
    uint8_t mac_addr[6] = {0};
    if (esp_eth_ioctl(s_eth, ETH_CMD_G_MAC_ADDR, mac_addr) == ESP_OK) {
        ESP_LOGI(TAG, "P4 ETH MAC = %02x:%02x:%02x:%02x:%02x:%02x",
                 mac_addr[0], mac_addr[1], mac_addr[2],
                 mac_addr[3], mac_addr[4], mac_addr[5]);
    }

    ESP_LOGI(TAG, "netif 就绪：%s（DHCP Client，路由器分配地址）", APP_NETIF_KEY);
    return ESP_OK;
}

esp_err_t net_eth_start(void)
{
    ESP_RETURN_ON_FALSE(s_eth, ESP_ERR_INVALID_STATE, TAG, "驱动未初始化");
    return esp_eth_start(s_eth);
}
