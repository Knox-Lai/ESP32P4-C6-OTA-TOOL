/**
 * @file  app_config.h
 * @brief 全局可调参数。改配置只改这里，其它 .c 不要出现魔数。
 *
 * 板级以太网参数来自开发板自带示例的实测配置
 * （ethernet / esp_brookesia_phone 两个工程一致）：
 *   PHY = IP101，addr = 1，MDC = GPIO31，MDIO = GPIO52，nRST = GPIO51
 */
#pragma once

/* ---------------- 板级以太网（IP101 / RMII） ---------------- */
#define APP_ETH_MDC_GPIO        31
#define APP_ETH_MDIO_GPIO       52
#define APP_PHY_RST_GPIO        51
#define APP_PHY_ADDR            1

/* ---------------- OTA 工具自身网络 ---------------- */
/* 网段：192.168.31.0/24
 *
 * 换网段只改这里的 A/B/C 和下面地址池的起止主机号 —— netif 静态 IP、
 * DHCP 地址池、DISCOVER 广播地址（.255）全部由这几个宏派生，别处没有硬编码。
 *
 * 三个约束：
 *   1. **不能是 192.168.4.x** —— WiFi 热点（net_wifi.c 的 s_ap_ip）占着
 *      192.168.4.1/24，以太网再选同一段，两个 netif 会撞车。
 *   2. **不能是家用路由的默认段**（192.168.1.x / 192.168.0.x / 192.168.31.x 之外
 *      的常见段）。板子的 WiFi 是 STA 模式，会连现场路由器并拿到同段地址；
 *      一旦与这里的 A/B/C 重合，板子上就有两个同网段 netif，目的地在范围内时
 *      lwIP 走哪个接口不确定 —— 探测包很可能从 WiFi 出去，设备（在 eth 侧）
 *      永远收不到，表现为"DHCP 租约正常、mDNS 有实例名、HTTP 却一直 SYN 超时"。
 *      TPLink 家用路由默认网关就是 192.168.1.1，与工具静态地址撞同一个 IP，
 *      比撞段更狠（两个 MAC 抢一个地址）。
 *   3. PC 侧如果要访问工具，必须走直连网线或板子自己的 WiFi AP；只连现场
 *      路由器是到不了这个网段的。
 *
 * 历史留档：10.77.0.0/24 → 192.168.4.0/24（池 100~150）→ 192.168.1.0/24
 *          → 192.168.31.0/24（2026-12-10，现场 WiFi 为 TPLink_E6C0=192.168.1.x，
 *            板子 STA 又拿到 192.168.1.116，双接口同段 + 网关撞车）。
 */
#define APP_NET_A               192
#define APP_NET_B               168
#define APP_NET_C               31

/* 工具自身地址（PC 的"默认网关"与"DHCP 服务器"都应显示这个） */
#define APP_TOOL_HOST           1

/* DHCP 地址池：PC/设备从这里分配。数量上限受 DHCPS_MAX_LEASE(100) 限制
 * 当前 200~230 共 31 个地址，与工具地址 .1 隔开，便于一眼看出"这是分配来的" */
#define APP_POOL_START          200
#define APP_POOL_END            230

/* 租约时长（秒）。实际写入的是 秒 / CONFIG_LWIP_DHCPS_LEASE_UNIT */
#define APP_LEASE_SECONDS       3600

/* netif 接口名，避免与默认 ETH_DEF 冲突 */
#define APP_NETIF_KEY           "ETH_OTA"

/* 状态自检周期（毫秒）。只在状态变化时才打印一行，稳态完全静默，
 * 否则 5 s 一条会把串口命令行输入冲得没法看。 */
#define APP_MONITOR_PERIOD_MS   5000

/* 可用堆告警阈值：低于它在状态行里升级成 WARN，恢复后再报一次 */
#define APP_HEAP_WARN_BYTES     (100 * 1024)

/* ---------------- 设备发现（阶段 4） ---------------- */
/* 工具与设备共用的 UDP 端口（PC 侧模拟器 tools/ota_sim.py 也监听这个端口） */
#define APP_DISCOVERY_PORT          4010

/* 设备表容量。放在 RAM 里，单槽约 120 B，16 槽不到 2 KB */
#define APP_DEV_MAX                 16

/* 广播 DISCOVER 的兜底周期（只在静态 IP 设备 / 租约表丢失时才靠它） */
#define APP_DISCOVER_BROADCAST_MS   5000

/* 未识别设备的探测节奏：先快后慢。
 * 快档 1 s × 3 次（约 3 s）—— 覆盖“设备刚拿到租约、UDP 服务已就绪”这一最常见情况；
 * 慢档之后 10 s 一次 —— 真实设备可能 DHCP 之后还要几秒才起应用层，
 * 而普通 PC 永远不会应答，绝不能因为 3 s 没回音就认定它掉线。 */
#define APP_IDENTIFY_RETRY_MS       1000
#define APP_IDENTIFY_FAST_TRIES     3
#define APP_IDENTIFY_SLOW_MS        10000

/* 已识别设备的心跳间隔（连续 3 次无应答判离线，约 15 s） */
#define APP_POLL_INTERVAL_MS        5000

/* 轮询任务的唤醒粒度：决定 DHCP 事件到首次 QUERY_INFO 的延迟上限 */
#define APP_POLL_TASK_TICK_MS       500

/* 连续多少次无应答判离线。
 * 心跳周期 8 s，取 2 就是 16 s 才变灰 —— 现场拔线后要盯着屏幕等，
 * 现在要求"快点显示离线"，改成 1 次：一轮 8 s 就变灰。
 * 敢取 1 是因为 REST 通道先做 200 ms 的 TCP 判活（局域网 SYN-ACK <1 ms），
 * 单次丢包被打成"离线"的概率很低；万一误判，20 s 内还有一次复探能翻回来。 */
#define APP_DEV_OFFLINE_MISS        1

/* ---------------- 发现通道选择 ----------------
 * 两条通道并存，靠下面两个宏切换（可以同时为 1，互不干扰：一个走 UDP 4010，
 * 一个走 mDNS + HTTP，设备表按 MAC/IP 合并）。
 *
 * LEGACY：自研 UDP 4010 DISCOVER。没有文档时为了先跑通做的，
 *         现在只剩 tools/ota_sim.py 和自家 P4 从机在用，默认关。
 *         （原来配套的 4011 传固件通道已整个删除，升级统一走 REST /ota。）
 * REST  ：WAC IoT Unified REST 规范（docs/IoT_Interface.docx）：
 *         mDNS 服务 _easylink._tcp 发现，POST /device 读身份。
 *         真设备（systemType = strut / colorscaping / gen3fan）走这条。
 */
#define APP_DISC_LEGACY             0
#define APP_DISC_REST               1

/* mDNS 重扫周期。真设备不会频繁上下线，30 s 足够；
 * 太短会让 mdns_query_ptr 反复占用组播，太长则插上设备后要等很久才出现。 */
#define APP_REST_SCAN_MS            30000

/* 已识别设备的 /device 刷新周期（兼作心跳）。
 * 15 s → 8 s：拔线后要"连续 MISS 次都失败"才判离线，周期越长反应越慢。
 * 每轮对在线设备发一次 /device，8 台 ≈ 1 req/s，局域网和设备的 HTTP 都吃得下。
 * 判死用的是 200 ms 的 TCP 判活，不走 HTTP 超时（见 dev_rest.c poll_identified）。 */
#define APP_REST_POLL_MS            8000

/* 兜底直探周期：mDNS 收不到组播时（WiFi/C6 路径、交换机 IGMP snooping），
 * 对表内"有 IP 但未识别"的槽直接 POST /device。只试 80 端口，图快。 */
#define APP_REST_PROBE_MS           60000

/* 单次 HTTP 事务超时。设备就在直连网段，正常 <50 ms；
 * 3 s 只为兜住"ARP 到了但 HTTP 没起"的情况，不能让 UI 等太久。 */
#define APP_REST_HTTP_TIMEOUT_MS    3000

/* /device 响应缓冲上限。实测完整 JSON 约 1.2~1.8 KB，
 * 给 4 KB 留足（含 RGBPreset 数组和 nwkState 的全部字段）。 */
#define APP_REST_RESP_MAX           4096

/* 判离线后的复探间隔：留一条"复活"通道，设备重新上电/恢复后能自己回到 ONLINE。
 *
 * 8 s = 与在线心跳同频。原因：离线后只给 20 s 的移除窗口（见下一个宏），
 * 若还按 30 s 才探一次，那一刻设备早就被删了，"恢复"永远走不到。
 * 代价是已关机设备每 8 s 被 TCP 判活敲一次（200 ms 超时），16 槽最多 3.2 s
 * 一轮，且 20 s 后条目就没了，稳态开销可以忽略。 */
#define APP_OFFLINE_PROBE_MS        8000

/* 判离线后多久从设备表里删掉。
 *
 * 为什么要删：表只有 16 槽，而"关机了但路由器还在"的设备会一直占着槽、一直
 * 出现在设备页上 —— 用户看到的是一台早就拔了电的设备，还占掉了新设备的名额。
 * 删掉不影响复活：设备再上电时 DHCP 租约 / mDNS / ANNOUNCE / 兜底直探都会
 * 让它重新进表（身份还在设备自己身上，工具这边不需要记着）。
 *
 * 20 s 是现场要求的"拔了就让它消失"，对已识别和未识别一视同仁。
 * 时钟从**判离线那一刻**起算（dev_entry_t.offline_since_ms），不是最后一次
 * 应答：8 s 判灰 + 20 s = 拔线后约 28 s 从列表消失，灰色能看清但不拖沓。
 *
 * 代价：设备自己重启（不在本工具发起的 OTA 里）超过 20 s 就会先消失，
 * 等它重新 mDNS/DHCP 上线（最多再 30 s）才回来 —— 设备页会闪一下。
 * 本工具发起的升级不受影响：ota_busy 期间跳过了心跳，不会判离线。 */
#define APP_DEV_OFFLINE_TTL_MS      20000u

/* ---------------- 固件升级 ---------------- */
/* 走 IoT_Interface 文档的 Basic OTA：POST http://<ip>/ota，
 * 头部 Content-Type: application/ota-stream + Module，body 是模块 .bin 本体。
 * 超时、块大小都在 fw_ota.h 里（属于传输层自己的参数，不放全局配置）。
 * 原来的自研 UDP 4010 发现 + TCP 4011 传固件那一套已整体删除。 */

/* 命令行任务栈：
 *   - cmd_ota 同步调 fw_ota_run（esp_http_client，明文 80），6 KB 会溢出 → 12 KB；
 *   - cmd_fwsync 走 HTTPS（TLS 握手约 2 KB），tinfl_decompressor 已移至堆/PSRAM，
 *     不再压栈，14 KB 足够安全。 */
#define APP_SHELL_TASK_STACK        14336
