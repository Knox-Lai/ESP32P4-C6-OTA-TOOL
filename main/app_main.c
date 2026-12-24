/**
 * @file  app_main.c
 * @brief ESP32-P4 Ethernet OTA 工具入口（以太网 DHCP Client + mDNS/IP Scan 发现）
 *
 * 启动顺序：
 *   nvs_flash_init → disc_cfg_init（读发现配置）
 *   → esp_netif_init → 事件循环 → net_eth_init（DHCP Client netif，if_key=ETH_DEF）
 *   → dev_discovery_init（建设备表）
 *   → net_eth_start（链路 up 后 glue 自动拉起 DHCP Client）
 *   → dev_discovery_start → dev_rest_init / dev_rest_start（mDNS + IP Scan + /device）
 *   → fw_dl_init / fw_batch_init / ota_sched_init / ota_shell_init
 *   → bsp_display_init / ui_app_start（失败不致命）
 */
#include <inttypes.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps：常驻监控任务栈放 PSRAM */
#include "freertos/task.h"

#include "esp_heap_caps.h"  /* MALLOC_CAP_SPIRAM */
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_eth.h"
#include "esp_ota_ops.h"    /* 新固件首次启动的"确认有效"（取消回滚） */
#include "esp_system.h"
#include "esp_timer.h"      /* esp_timer_get_time：DHCP 自愈重试的限频时间戳 */
#include "nvs_flash.h"      /* 界面语言偏好持久化 */

#include "app_config.h"
#include "net_eth.h"
#include "net_iface.h"
#include "net_wifi.h"
#include "disc_cfg.h"
#include "dev_discovery.h"
#include "dev_rest.h"
#include "dev_table.h"
#include "fw_batch.h"
#include "fw_dl.h"
#include "fw_catalog.h"
#include "ota_sched.h"
#include "ota_shell.h"
#include "bsp_display.h"
#include "bsp_sdcard.h"
#include "err_log.h"
#include "fw_store.h"
#include "sys_clock.h"
#include "ui_app.h"

static const char *TAG = "app";

/**
 * @brief 链路变化：拔网线就把设备表清空，插回来重播一次 DISCOVER。
 *
 * 为什么拔线要清表：链路一断，整条网段都不存在了，DHCP 租约也不会再续，
 * 表里的条目只剩"上次见过"的意义。UI 上继续挂着这些设备会让用户以为
 * 还能点升级。清空后 dev_table_count() 归零，列表、状态栏、详情页
 * 都会在下一拍 400 ms 刷新里自动变成空状态（detail_fill 已有 gone 分支）。
 *
 * 本函数在 ETH 事件任务上下文执行，所以：
 *   - 清表：内部只持一把互斥，够快，直接做；
 *   - 广播：sendto 有可能阻塞，绝不能在事件任务里发，只置标志，
 *     由 monitor_task 下一拍代发。
 */
static volatile bool s_need_broadcast = false;

/* IP Scan 模式自建 DHCP Server 分配新租约：入表 + 立刻探测身份
 * （dev_discovery_handle_lease 内部会唤醒探测，不再整网段重扫） */
static void on_eth_lease(uint32_t ip_net, const uint8_t mac[6])
{
    dev_discovery_handle_lease(ip_net, mac, "");
}

/* 开机恢复 IP Scan 模式时的判定（IP Scan 任何时候都可用，不再因为拿到 DHCP 就切回 mDNS）：
 *   - 保存的模式是 IP Scan 时，先让 DHCP Client 等链路、等 DHCP 地址；
 *   - 拿到地址（现场有路由器）→ 保持 IP Scan，按本机 DHCP 网段扫描；
 *   - 链路起来后 6 s 仍没地址（直连设备/无 DHCP Server）→ 静态地址 + DHCP Server。 */
static void disc_boot_task(void *arg)
{
    (void)arg;
    if (disc_cfg_mode() != DISC_MODE_IP_SCAN) {
        vTaskDelete(NULL);
        return;
    }

    uint32_t link_up_ms = 0;
    bool got_ip = false;
    while (disc_cfg_mode() == DISC_MODE_IP_SCAN) {
        if (net_eth_has_dhcp_ip()) {
            got_ip = true;
            break;
        }
        const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
        if (net_eth_link_up()) {
            if (link_up_ms == 0) {
                link_up_ms = now;
            } else if (now - link_up_ms >= 6000u) {
                break;
            }
        } else {
            link_up_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (disc_cfg_mode() != DISC_MODE_IP_SCAN) {
        vTaskDelete(NULL);
        return;
    }

    if (got_ip) {
        ESP_LOGI(TAG, "开机：IP Scan 使用 DHCP 网段扫描（保持 DHCP Client）");
        dev_rest_scan_now();
    } else {
        uint32_t ip_h = 0;
        if (disc_cfg_ipv4_parse(disc_cfg_ipscan_addr(), &ip_h) ||
            disc_cfg_ipv4_parse(DISC_IPSCAN_ADDR_DEFAULT, &ip_h)) {
            if (net_eth_ipscan_enter(ip_h) == ESP_OK) {
                ESP_LOGI(TAG, "开机：未获得 DHCP 地址，进入 IP Scan（静态地址 + DHCP Server）");
                dev_rest_scan_now();
            }
        }
    }
    vTaskDelete(NULL);
}

static void on_link_change(bool up)
{
    if (up) {
        s_need_broadcast = true;
    } else {
        /* 以太网拔掉但 WiFi STA 还有 IP（工具只连路由器 WiFi）时，
         * 设备可能正是通过 WiFi 发现的，不能因为网线断开就清表；
         * 设备是否离线交给 TCP 心跳探测判断。 */
        if (net_iface_discovery_ready()) {
            ESP_LOGW(TAG, "以太网链路断开，设备发现改走 WiFi，保留设备表");
            return;
        }
        int n = dev_table_count();
        if (n > 0) {
            ESP_LOGW(TAG, "链路断开，清空设备表（%d 台）", n);
        }
        dev_table_clear();
    }
}

/* 周期自检：只在"状态变了"或"出异常"时打印。
 * 稳态（链路一直 UP、IP 不变、设备数不变）完全不输出 —— 5 s 一条会把
 * 串口命令行冲掉。想恢复逐拍观察时，把日志级别开到 DEBUG。 */
static void monitor_task(void *arg)
{
    (void)arg;
    esp_netif_ip_info_t ip = {0};

    bool     have_last   = false;
    bool     last_up     = false;
    bool     last_ip_ok  = false;
    uint8_t  last_speed  = 0xFF;
    uint8_t  last_duplex = 0xFF;
    uint32_t last_ip     = 0;
    int      last_dev    = -1;
    bool     heap_warned = false;

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(APP_MONITOR_PERIOD_MS));

        /* 链路刚恢复：补一次 DISCOVER，免得空等下一轮周期广播。
         * 放在这里而不是 ETH 事件回调里，是因为 sendto 可能阻塞。 */
        if (s_need_broadcast) {
            s_need_broadcast = false;
            dev_discovery_broadcast_now();
        }

        bool up = net_eth_link_up();

        eth_speed_t  sp = ETH_SPEED_10M;
        eth_duplex_t dp = ETH_DUPLEX_HALF;
        bool detail = up && (net_eth_get_link(&sp, &dp) == ESP_OK);

        const bool ip_ok = net_eth_get_ip_info(&ip);
        if (!ip_ok) {
            memset(&ip, 0, sizeof(ip));
        }

        int      dev  = dev_table_count();
        uint32_t heap = (uint32_t)esp_get_free_heap_size();

        /* 链路 down 时 sp/dp 无意义，用 0xFF 占位，避免"上次残留值"造成假变化 */
        uint8_t cur_speed  = detail ? (uint8_t)sp : 0xFF;
        uint8_t cur_duplex = detail ? (uint8_t)dp : 0xFF;

        char speed[16] = "--";
        char duplex[8] = "--";
        if (detail) {
            strcpy(speed, (sp == ETH_SPEED_10M) ? "10M" : "100M");
            strcpy(duplex, (dp == ETH_DUPLEX_HALF) ? "half" : "full");
        }

        bool changed = !have_last
                    || up != last_up
                    || ip_ok != last_ip_ok
                    || cur_speed != last_speed
                    || cur_duplex != last_duplex
                    || ip.ip.addr != last_ip
                    || dev != last_dev;

        if (changed) {
            /* 链路断 / 未拿到 DHCP 地址属于异常，用 WARN 让它在满屏里跳出来 */
            bool normal = up && ip_ok;
            ESP_LOG_LEVEL_LOCAL(normal ? ESP_LOG_INFO : ESP_LOG_WARN, TAG,
                          "link=%s %s/%s | ip=" IPSTR "/" IPSTR " gw=" IPSTR
                          " (%s) | dev=%d | heap=%" PRIu32,
                          up ? "UP" : "DOWN", speed, duplex,
                          IP2STR(&ip.ip), IP2STR(&ip.netmask), IP2STR(&ip.gw),
                          ip_ok ? (net_eth_ipscan_active() ? "IP Scan static+DHCPS" : "DHCP ok")
                                : "waiting DHCP", dev, heap);

            have_last   = true;
            last_up     = up;
            last_ip_ok  = ip_ok;
            last_speed  = cur_speed;
            last_duplex = cur_duplex;
            last_ip     = ip.ip.addr;
            last_dev    = dev;
        } else {
            ESP_LOGD(TAG, "状态未变：link=%s ip_ok=%d dev=%d heap=%" PRIu32,
                     up ? "UP" : "DOWN", ip_ok ? 1 : 0, dev, heap);
        }

        /* 堆只在"跌破阈值"和"恢复"各报一次，不参与上面的状态变化比较 */
        if (!heap_warned && heap < APP_HEAP_WARN_BYTES) {
            heap_warned = true;
            ESP_LOGW(TAG, "可用堆偏低：%" PRIu32 " B（阈值 %d）", heap, APP_HEAP_WARN_BYTES);
        } else if (heap_warned && heap > APP_HEAP_WARN_BYTES + 16384) {
            heap_warned = false;
            ESP_LOGI(TAG, "可用堆恢复：%" PRIu32 " B", heap);
        }

        /* 设备表：内部按签名比较，只有增删/上下线/版本变化才打明细 */
        dev_discovery_log_table();
    }
}

void app_main(void)
{
    /* 第一件事：把背光钉死。
     *
     * 复位后 GPIO23 是高阻，板上电路把它顶成高 → 背光亮着，而面板/DSI 还
     * 没初始化，屏上就是"无信号"的那片蓝。display 初始化排在以太网、WiFi、
     * SD 卡之后（几百毫秒到一两秒），这段时间本来全是蓝的。
     * 提前到 app_main 第一行，蓝只剩 bootloader 那一段（应用代码管不到）。
     * 详见 bsp_display_backlight_early_off() 的注释。 */
    (void)bsp_display_backlight_early_off();

    ESP_LOGI(TAG, "===== ESP32-P4 Ethernet OTA 工具 =====");
    ESP_LOGI(TAG, "PHY=IP101 addr=%d MDC=GPIO%d MDIO=GPIO%d nRST=GPIO%d",
             APP_PHY_ADDR, APP_ETH_MDC_GPIO, APP_ETH_MDIO_GPIO, APP_PHY_RST_GPIO);
    ESP_LOGI(TAG, "以太网 = DHCP Client（接口 %s），设备发现默认 mDNS 查 _easylink._tcp；IP Scan 任何时候都可选（有 DHCP 地址时扫本机网段，无地址时静态地址 + DHCP Server）",
             APP_NETIF_KEY);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* 0) NVS：界面语言偏好存在这里。
     *    首次烧录/换分区表后常见 NO_FREE_PAGES / NEW_VERSION_FOUND，擦一次重来。 */
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 需要重新格式化：%s", esp_err_to_name(nvs_err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        nvs_err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(nvs_err);

    /* 0.1) 设备发现配置：Discovery Mode（mDNS / IP Scan）与 Auto Scan。
     *      必须在 dev_rest_start 之前读出来。 */
    disc_cfg_init();

    /* 0) I2C0 总线：触摸 GT911 与 RTC RX8025 共用，必须先建好，
     *    时钟初始化才能从 RTC 读时间。重复调用返回同一句柄。 */
    bsp_i2c_bus_init();

    /* 0) 系统时钟：优先读 RTC；无电池/未对过时退回编译时间。
     *    必须在 UI 之前，状态栏一建出来就要有值。 */
    sys_clock_init();

    /* 0.5) TF 卡：后台任务异步挂载，不阻塞启动。
     *      放这里是为了让桌面第一帧就有机会读到卡状态（没插就显示"未插入"）。 */
    bsp_sdcard_init();

    /* 0.55) 升级失败日志：后台异步写 /sdcard/log/YYYY-MM-DD.txt，保留 3 个月。
     *      不碰 UI；依赖上面的 sys_clock（本地时间）与 bsp_sdcard（挂载状态）。 */
    ESP_ERROR_CHECK(err_log_init());

    /* 0.6) 固件仓库：挂内部 storage 分区（FAT+WL）并起后台扫描。
     *      首次挂载会格式化 8 MB 分区，耗时放在自己的任务里，不拖启动。 */
    fw_store_init();

    /* 0.65) 固件目录：清单与本地文件的合并层。这里只建锁，不读盘 ——
     *       TF 卡此刻还没挂上，真正第一次合并由用到它的地方（fwcat / 升级页）
     *       调 fw_catalog_ensure() 触发。 */
    fw_catalog_init();

    /* 0.7) WiFi：只读 NVS 里的开关与凭据就返回，真正的 esp_wifi_init
     *      （要跟 C6 走一遍 SDIO 握手，最坏几秒）在自己的任务里做，
     *      不能拖慢第一帧。必须在 esp_netif_init 之后。 */
    net_wifi_init();

    /* 1) 建 netif（DHCP Client，if_key = ETH_DEF）与驱动 */
    ESP_ERROR_CHECK(net_eth_init());

    /* 2) 发现模块：建表（legacy 通道关闭时不再挂租约事件，设备由 mDNS / IP Scan 入表） */
    ESP_ERROR_CHECK(dev_discovery_init());

    /* IP Scan 自建 DHCP Server 的租约回调（lwIP 线程上下文 → 入表 + 踢扫描） */
    net_eth_set_lease_cb(on_eth_lease);

    /* 2.5) 链路变化 → 清空/重建设备表（拔网线后列表不再显示"幽灵设备"）。
     *      必须在 net_eth_start 之前注册，否则第一个 CONNECTED 事件收不到。 */
    net_eth_set_link_cb(on_link_change);

    /* 3) 启动 EMAC；链路 UP 后 glue 自动拉起 DHCP Client 获取 IP */
    ESP_ERROR_CHECK(net_eth_start());

    /* 4) 自检：PHY 型号 */
    uint32_t phy_id = 0;
    net_eth_read_phy_id(&phy_id);

    /* 5) 启动 legacy 发现入口（APP_DISC_LEGACY=0 时为空实现） */
    ESP_ERROR_CHECK(dev_discovery_start());

#if APP_DISC_REST
    /* 6.5) REST 通道：mDNS 必须等 netif up 之后才能初始化，
     *      否则组播加入会失败且不会自动重试。 */
    if (dev_rest_init() == ESP_OK) {
        ESP_ERROR_CHECK(dev_rest_start());
    } else {
        ESP_LOGW(TAG, "REST 通道初始化失败，设备发现不可用");
    }
#endif

    /* 7) 升级：批量推送调度 + 串口命令行（阶段 5） */
    ESP_ERROR_CHECK(fw_dl_init());
    ESP_ERROR_CHECK(fw_batch_init());
    ESP_ERROR_CHECK(ota_sched_init());      /* 多设备判版队列与调度（Phase 4A/4B） */
    ESP_ERROR_CHECK(ota_shell_init());

    /* 8) 显示与界面（阶段 8）。屏/触摸起不来不该拖死整个工具：
     *    串口命令仍然可用，只是没有界面。 */
    if (bsp_display_init() == ESP_OK) {
        if (ui_app_start() != ESP_OK) {
            ESP_LOGW(TAG, "界面启动失败，继续用串口命令");
        }
    } else {
        ESP_LOGW(TAG, "显示初始化失败（屏/触摸），继续用串口命令");
    }

    /* 若保存的发现方式是 IP Scan，等 DHCP 结果后再决定进入静态 + DHCP Server 还是切回 mDNS */
    if (disc_cfg_mode() == DISC_MODE_IP_SCAN) {
        xTaskCreate(disc_boot_task, "disc_boot", 4096, NULL, tskIDLE_PRIORITY + 2, NULL);
    }

    /* 常驻监控任务：只做链路/内存读数与日志，不写 Flash，栈放 PSRAM */
    xTaskCreateWithCaps(monitor_task, "eth_monitor", 4096, NULL,
                        tskIDLE_PRIORITY + 3, NULL, MALLOC_CAP_SPIRAM);

    /* 9) 确认这次启动的固件是好的（CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE）。
     *
     * 本机 OTA 刷进来的固件第一次启动时处于 ESP_OTA_IMG_PENDING_VERIFY：
     * 跑到这里说明 NVS、时钟、TF、固件仓库、WiFi、以太网、显示全部初始化过
     * 一遍没崩，才敢把这颗"待确认"标记落实。不确认的话下次重启 bootloader
     * 会自动回滚到上一个槽 —— 那是给真正起不来的固件兜底的，不是给正常
     * 启动的固件用的。
     *
     * 成功路径上是空操作（不是 PENDING 状态时返回 ESP_ERR_INVALID_STATE），
     * 所以每次开机调用都安全。 */
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running != NULL) {
        esp_ota_img_states_t ost = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(running, &ost) == ESP_OK &&
            ost == ESP_OTA_IMG_PENDING_VERIFY) {
            esp_err_t ok = esp_ota_mark_app_valid_cancel_rollback();
            ESP_LOGI(TAG, "新固件首次启动，确认有效（%s，槽 %s）",
                     esp_err_to_name(ok), running->label);
        }
    }

    ESP_LOGI(TAG, "等待以太网 DHCP 地址：插网线 → 路由器 DHCP 分配 IP 后自动 mDNS 发现设备");
    ESP_LOGI(TAG, "设置 → 设备发现 可切换 mDNS / IP Scan；串口输入 help 查看命令");
}
