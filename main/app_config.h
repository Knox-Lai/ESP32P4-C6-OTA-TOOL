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

/* ---------------- OTA 工具自身网络（以太网 = DHCP Client） ----------------
 * 依据 docs/mdns_device_discovery_development_plan.md：
 *   现场由路由器（或其它 DHCP Server）分配地址，OTA 工具与目标设备都作为
 *   DHCP Client 接入同一交换机。工具**不再**在以太网上运行 DHCP Server；
 *   以太网负责 mDNS 发现 / REST 读取 / OTA 上传，WiFi STA 只负责互联网
 *   出口（拉 manifest、下固件）。回退方式 IP Scan 按本机以太网 DHCP 拿到
 *   的 IP / Netmask 推导候选网段，不再写死 192.168.31.x。
 *
 * if_key 必须是 "ETH_DEF"：espressif/mdns 的预定义 ETH 接口按这个 key
 * 绑定 netif（CONFIG_MDNS_PREDEF_NETIF_ETH），换成别的名字 mDNS 不会
 * 在这个接口上收发组播，表现就是"设备在线但永远查不到 _easylink"。
 */
#define APP_NETIF_KEY           "ETH_DEF"

/* IP Scan 模式（本机没被 DHCP 分配到 IP 时可用）：
 * 工具在以太网上自配静态地址（来自 设置 → 设备发现 → IP Scan 地址，默认
 * 192.168.1.100/24）并启动 DHCP Server 给直连设备分配地址，再扫该 /24。
 * 池由 lwIP 按服务器地址自动推导（同 /24 另一半，最多 100 个租约）。 */
#define APP_IPSCAN_LEASE_SECONDS  3600
#define APP_DHCP_LEASE_SECONDS    APP_IPSCAN_LEASE_SECONDS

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
 * 快档 1 s × 15 次（约 15 s）—— 覆盖“设备刚拿到租约、httpd/UDP 服务稍后才就绪”
 * 这一最常见情况。真机（colorscaping）从 DHCP 拿地址到 /device 开始回 200
 * 实测要 10 s 以上（2026-12-17 日志：租约 08:20:37，识别 08:20:50），原来只给
 * 3 次快探，第 4 次就掉进 10 s 慢档，刚好把就绪那一刻错过。慢档之后 10 s 一次 ——
 * 绝不能因为 15 s 没回音就认定它掉线。
 * 两条通道共用：legacy 的 UDP poll_pass（开发期）与 REST 的未识别直探
 * （dev_table_note_identify_miss → probe_unknown）。 */
#define APP_IDENTIFY_RETRY_MS       1000
#define APP_IDENTIFY_FAST_TRIES     15
#define APP_IDENTIFY_SLOW_MS        10000

/* 未识别槽的"刚进表"宽限期：快探窗口内即使连续失败也不判离线，
 * 避免设备还在启动时被标灰、随后 1.5 s 内被移出表。18 s 略大于
 * 1 s × 15 次快探总时长。 */
#define APP_IDENTIFY_GRACE_MS       18000u

/* 已识别设备的心跳间隔（判离线由更快的 TCP 判活 probe_alive 负责） */
#define APP_POLL_INTERVAL_MS        5000

/* 轮询任务的唤醒粒度：决定 DHCP 事件到首次 QUERY_INFO 的延迟上限 */
#define APP_POLL_TASK_TICK_MS       500

/* 连续多少次无应答判离线。
 * 单次 TCP 判活受 IP Scan 扫描后 ARP 表抖动、设备 httpd 忙/会话回收影响，
 * 取 1 次会在设备刚被识别后立刻判离线；取 2 次即可压掉偶发失败，同时配合
 * 0.8 s 判活节拍约 1.6~2 s 判灰，比原来 3 次×3 s 快一截。 */
#define APP_DEV_OFFLINE_MISS        3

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

/* mDNS 扫描周期（Auto Scan 开启时的周期重扫）。
 * 真设备不会频繁上下线，30 s 足够；每次查询在 3 s 窗口内持续收集应答，
 * 按 MAC 去重，不会因为收到第一条就提前结束。 */
#define APP_REST_SCAN_MS            30000

/* 单轮 mDNS 查询窗口（文档建议 3–5 s）：_easylink._tcp 多播应答可能延迟，
 * 窗口内收集全部 PTR/SRV/TXT/A 结果。 */
#define APP_DISC_MDNS_TIMEOUT_MS    3000

/* 快速 mDNS 探测（仅用于加速"设备拔插/重新上线"的识别）：
 * 设备接入网络后会响应 mDNS 查询，但完整扫描要等满 3 s 窗口收齐所有应答。
 * Auto Scan 打开时，两轮快探的间隔阈值 APP_DISC_MDNS_FAST_MS = 200 ms，
 * 每次查询窗口 APP_DISC_MDNS_FAST_TIMEOUT_MS = 500 ms，加上主循环末尾的
 * 200 ms 休眠，实际约每 700 ms 一轮（只更新设备表，不碰 UI 的扫描状态/统计）。
 * LAN 内 ESP 设备的 mDNS 应答通常几十毫秒内到齐，250 ms 够用；但 Linux 网关
 * （WAC Home）上的 Avahi 对 PTR 这类共享记录有 20~120 ms 随机延迟，启动忙时
 * 还会更久，250 ms 窗口会反复错过它，表现就是 "WAC Home 上线很慢，要等 30 s
 * 一轮的完整扫描才出现"。放宽到 500 ms 窗口，同时覆盖共享记录延迟与慢应答方。 */
#define APP_DISC_MDNS_FAST_MS          200
#define APP_DISC_MDNS_FAST_TIMEOUT_MS  500

/* IP Scan 回退：按本机 Ethernet DHCP 的 IP / Netmask 推导网段，最多按 /24
 * 扫描（即使拿到 /16 也不扩大范围），批量并发 TCP 探测、带超时。
 * 并发和超时都放缓一档：IP Scan 会一次敲整个 /24，过密会冲刷本机 ARP 表、
 * 让紧接着的设备判活探测出现瞬时失败（设备反复上下线的诱因之一）。 */
#define APP_DISC_IPSCAN_BATCH       6      /* 同时非阻塞 connect 的候选数 */
#define APP_DISC_IPSCAN_CONN_MS     300    /* 单批 TCP 连接超时 */
#define APP_DISC_IPSCAN_MAX_HOSTS   254    /* 单轮最多扫描主机数上限 */

/* 已识别设备的 /device 刷新周期（兼作心跳）。
 * 每轮对在线设备发一次 /device，8 台 ≈ 1 req/s，局域网和设备的 HTTP 都吃得下。
 * 判死用的是 200 ms 的 TCP 判活，不走 HTTP 超时（见 dev_rest.c poll_identified）。
 * 拔线检测另有一条更快的轻量通道 APP_REST_ALIVE_MS，只做 TCP 判活，不读 /device。 */
#define APP_REST_POLL_MS            8000

/* 轻量在线判活周期：只对已识别设备做 TCP 80 判活，不读 /device。
 * 0.8 s 一拍 + APP_DEV_OFFLINE_MISS=2 → 约 1.6~2 s 判灰（原来 2 s 一拍约 4 s）；
 * 判活成功会清零 miss，偶发一次失败不会再被累加放大。已离线设备按
 * APP_OFFLINE_PROBE_MS 复探。 */
#define APP_REST_ALIVE_MS           1200

/* 兜底直探（mDNS 收不到组播时，如 WiFi/C6 路径、交换机 IGMP snooping）：
 * 对表内"有 IP 但未识别"的槽直接 POST /device，只试 80 端口。
 *
 * 原来这里是 60 s 的全局周期（APP_REST_PROBE_MS），租约事件触发的那一次
 * 又排在 2 s 的 mDNS 超时之后，正好落在设备 httpd 还没起来的窗口里打空，
 * 之后要干等 60 s —— 现场表现就是"插上后先显示 UNKNOWN，很久才识别"。
 * 现在改成**逐槽排期**：租约入表立刻探，失败后按 APP_IDENTIFY_RETRY_MS /
 * APP_IDENTIFY_FAST_TRIES / APP_IDENTIFY_SLOW_MS 快慢档重探，
 * 判离线后按 APP_OFFLINE_PROBE_MS 复探（见 dev_table_note_identify_miss）。 */

/* 单次 HTTP 事务超时。设备就在直连网段，正常 <50 ms；
 * 3 s 只为兜住"ARP 到了但 HTTP 没起"的情况，不能让 UI 等太久。 */
#define APP_REST_HTTP_TIMEOUT_MS    3000

/* mDNS 快速探测里对新设备/未补全设备的 /device 短超时。
 * 快速轮每 ~700 ms 跑一次，一次 POST 若卡满 3 s 会把整条发现循环（拔线判活、
 * 淘汰、下一轮快探）一起堵住；刚启动的 Linux 网关（WAC Home）httpd 晚就绪时
 * 恰好容易卡在这里。1 s 内没回就先按 mDNS 兜底入表（立刻显示在线），
 * 完整身份由 8 s 心跳或下一轮快速轮补全。 */
#define APP_REST_QUICK_HTTP_TIMEOUT_MS  1000

/* /device 超时后的"HTTP 忙"宽限（ms）。
 * 设备 TCP 80 能连上、只是 /device 响应超过 3 s 时（Ventrix 偶发如此），
 * 说明设备本身在线，只是 httpd 被上一次请求占住；紧跟着的 0.8 s 轻量 TCP
 * 判活会连吃两次失败，被 APP_DEV_OFFLINE_MISS=2 判成离线 → 1.5 s 后移出表
 * → 下一轮 mDNS 又加回来，界面反复掉线。这里从超时那一刻给一段宽限：
 * 宽限期内 TCP 判活失败只记 miss 不转离线，等设备缓过来或被 mDNS/心跳
 * 正常刷新；宽限到期后仍连续失败才判离线（真拔线只多等这一小段）。 */
#define APP_HTTP_SLOW_GRACE_MS         8000

/* /device 响应缓冲上限。实测完整 JSON 约 1.2~1.8 KB，
 * 给 4 KB 留足（含 RGBPreset 数组和 nwkState 的全部字段）。 */
#define APP_REST_RESP_MAX           4096

/* 判离线后的复探间隔：留一条"复活"通道，设备重新上电/恢复后能自己回到 ONLINE。
 *
 * 与 APP_REST_ALIVE_MS（0.8 s）/ APP_DEV_OFFLINE_TTL_MS（1.5 s）配合：
 * 判离线 2 s 后才复探，已晚于 1.5 s 的淘汰 TTL；TTL 内要救回得靠
 * mDNS 应答、DHCP 租约或心跳把 online 拉回，复探只在条目尚未淘汰时生效。 */
#define APP_OFFLINE_PROBE_MS        2000

/* 判离线后多久从设备表里删掉。
 *
 * 为什么要删：表只有 16 槽，而"关机了但路由器还在"的设备会一直占着槽、一直
 * 出现在设备页上 —— 用户看到的是一台早就拔了电的设备，还占掉了新设备的名额。
 * 删掉不影响复活：设备再上电时 DHCP 租约 / mDNS / 兜底直探都会让它重新进表。
 *
 * 留 1.5 s 补救窗口（mDNS 应答、DHCP 租约或心跳在此期间恢复即可救回；
 * APP_OFFLINE_PROBE_MS = 2 s 晚于本窗口，见上文），
 * 既不会再像 600 ms 那样把短暂抖动放大成上下线，也不会让拔掉的设备在列表里
 * 挂太久：离线约 1.6~2 s 判灰、再过 1.5 s 移出。时钟从**判离线那一刻**起算
 * （dev_entry_t.offline_since_ms），不是最后一次应答。
 *
 * 代价：设备断线后约 3~3.5 s 从列表消失；本工具发起的升级不受影响：
 * ota_busy 期间跳过了心跳与判活，不会判离线。 */
#define APP_DEV_OFFLINE_TTL_MS      2500u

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
