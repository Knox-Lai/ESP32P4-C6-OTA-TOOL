/**
 * @file  dev_rest.h
 * @brief 按 WAC IoT Unified REST 规范发现设备并读取身份
 *
 * 为什么单独一个文件而不是塞进 dev_discovery.c：
 *   dev_discovery.c 是自研 UDP 4010 那套（没有文档时先跑通用的），
 *   和这条通道在传输层、数据结构、错误处理上全都不一样。
 *   两条通道都往同一张 dev_table 写，按 MAC/IP 合并，互不干扰。
 *
 * 流程（依据 docs/IoT_Interface.docx）：
 *   1) mDNS 查 _easylink._tcp → 拿 hostname / port / TXT(MAC, Firmware Ver)
 *   2) mdns_query_a 解析 IPv4
 *   3) POST /device  {"query":true}  Content-Type: application/json
 *   4) 取 systemType / iotmVer / scmVer / staMac，映射进 dev_identity_t
 *
 * 注意：/device 没有 hw 版本和 flash 容量字段，这两项只能留 0；
 *       版本号是 xx.xx.xxxx 格式，映射到 fw_ver[4] 时见 dev_rest.c 的注释。
 */
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 初始化 mDNS（必须在网络栈起来之后调，即 netif 已 up）。
 * @note  只初始化一次；重复调用返回 ESP_OK。
 */
esp_err_t dev_rest_init(void);

/**
 * @brief 创建扫描任务，并立即扫一次。
 * @note  依赖 dev_table_init 已执行（由 dev_discovery_init 负责）。
 */
esp_err_t dev_rest_start(void);

/** @brief 请求立刻重扫一次（设置页"立即扫描"用；会清掉 IP Scan 判空缓存） */
void dev_rest_scan_now(void);

/**
 * @brief 强制重读一台设备的全部版本（详情页右上角"刷新"按钮）
 *
 * 跨任务只置标志，由 rest_task 串行执行，不阻塞调用方（LVGL 事件回调）：
 *   1) `POST /device` 重读 IOTM / SCM / HOST / restVer 并落表；
 *   2) 清 `mod_ver_asked`，让 ColorScaping 的三颗外挂模组（ELV / DMX / PANEL）
 *      立刻走 /fixture + /dmx 重读，而不是等 8 s 心跳或下一次重启/升级。
 * 只升部分模块、设备不重启时，心跳不会清模组标记，界面可能一直显示旧版本，
 * 这个入口用来手动纠偏。升级进行中（ota_busy）会暂存请求，等发完再执行，
 * 避免敲正忙于收 ota-stream 的设备 httpd。
 */
void dev_rest_refresh_ver(uint32_t ip_net);

/**
 * @brief 发现方式切换（mDNS ↔ IP Scan）或地址变更后调用：
 *        清掉旧模式遗留的扫描状态与 IP Scan 判空缓存，立刻按当前模式重扫，
 *        并给一段"新网段宽限期"（期间的探测失败不进 60 s 判空缓存），
 *        避免切换时设备还没拿到地址/还没应答就被缓存挡住，必须重启才能搜到。
 * @note  任意任务可调（内部只置标志，不阻塞）。
 */
void dev_rest_on_mode_change(void);

/**
 * @brief 收到新的 DHCP 租约：租约已由 dev_discovery_handle_lease 写入设备表，
 *        probe_unknown 下一拍就会直接读 /device；这里只续一下宽限期并唤醒，
 *        不触发整 /24 重扫（避免切换/租约时连续两轮 12 s 阻塞扫描）。
 * @note  可能在 lwIP 线程上下文调用，只做无锁标志写。
 */
void dev_rest_lease_kick(void);

/**
 * @brief 最近一次发现扫描的状态快照（UI 轮询用，无锁原子读）。
 * @note  scanning   本轮扫描是否正在跑（mDNS 查询窗口或 IP Scan 期间为 true）
 *        scanned    本次上电后是否至少完成过一轮扫描
 *        answered   mDNS 模式下本轮是否收到过 _easylink._tcp 应答
 *        no_ip      扫描时以太网还没拿到 DHCP 地址
 *        last_found 上一轮识别/发现的设备台数
 *        last_mode  disc_mode_t（0 = mDNS，1 = IP Scan）
 */
typedef struct {
    bool     scanning;
    bool     scanned;
    bool     answered;
    bool     no_ip;
    int      last_found;
    uint8_t  last_mode;
    uint32_t last_scan_ms;
} dev_rest_status_t;

void dev_rest_get_status(dev_rest_status_t *out);

/**
 * @brief 读 IOTM / SCM 版本：发一次 `POST /device`，取 iotmVer / scmVer 原串并落表。
 * @param dump  0 = 只打两行版本；1 = 再打 /device 原文（分段，不会截断）
 * @note  串口 `readver <n> [raw]` 用。落表走的是同一份响应，所以详情页的
 *        IOTM / SCM 两格会和命令输出一致。
 */
esp_err_t dev_rest_probe_ver(uint32_t ip_net, int dump);

/**
 * @brief 诊断：对指定设备发一次 `POST /batchOTA {"action":0}`，
 *        把**原始响应体**打到日志，并解析出的四个模块版本写进设备表。
 * @param dump  0 = 不打响应；1 = 打印原文；2 = 再加一份十六进制转储
 * @note  串口 `fwver <n> [hex]` 用（已不在 help 里宣传，留作 /batchOTA 的后备诊断）。
 *        出厂设备的 imageVersion.DCMVer 是空对象，四个模块版本要靠
 *        dev_rest_probe_fixture 走 /fixture 才拿得到。
 */
esp_err_t dev_rest_probe_mod_ver(uint32_t ip_net, int dump);

/**
 * @brief 读 controller 三颗外挂芯片（DMX / ELV / PANEL）的版本并落表。
 *
 * 两个入口，和真机实测一致：
 *   - ELV / PANEL：`POST /fixture {"action":3,"addr":N}` → `detail.fwVer`
 *   - DMX        ：`POST /dmx {"action":6}`                → `fwVer` / `dmxVer` / `addr`
 *                  （ColorScaping 与 Ventrix 都读；Ventrix 另存动态 addr 供 OTA 用）
 *
 * @note  升级后回读确认（fw_batch）走的就是这条路径，与设备详情页同一份数据；
 *        三个请求串行，最坏 3 × APP_REST_HTTP_TIMEOUT_MS。
 * @return ESP_OK 至少读到一个；ESP_FAIL 一个都没读到
 */
esp_err_t dev_rest_probe_controller_ver(uint32_t ip_net);

/**
 * @brief 诊断：现发一次 `POST /device`，打印**原始响应体**并落表。
 * @param dump  0 = 不打响应；1 = 打印原文；2 = 再加十六进制转储
 * @note  串口 `devjson <n> [hex]` 用，用来确认某个字段到底有没有。
 */
esp_err_t dev_rest_probe_device(uint32_t ip_net, int dump);

/**
 * @brief 读 DCM 版本：`POST /fixture {"action":3,"addr":N}`。
 * @param addr  **必须有地址**。高字节是模块段号（实测 dmx=0x06 / panel=0x08 /
 *              elv=0x09），整体视为不透明 ID，原样当 number 发出去，
 *              不做字节序处理、也不自己拼。
 * @param dump  0 = 只打标题 + 版本摘要（名字含 ver 的字段）；
 *              1 = 再加响应原文和键清单；2 = 再加十六进制转储
 * @note  串口 `readdcm <n> [dmx|elv|panel|<addr>] [raw] [hex]` 用。
 *        **只打印、不写设备表**：字段名和返回形态（单对象 / fixture 数组 /
 *        count+fixture）还要按真机原文确认，再决定怎么上界面。
 */
esp_err_t dev_rest_probe_fixture(uint32_t ip_net, uint32_t addr, int dump);

/**
 * @brief 读 DMX 模组：`POST /dmx {"action":N}`。
 * @param action  原样写进 body（文档没写全取值，实测 6 能读到版本）
 * @param dump    0 = 只打标题 + 版本摘要；1 = 再加原文和键清单；2 = 再加 hex
 * @note  串口 `readdmx <n> [action] [raw] [hex]` 用。
 *        **DMX 不走 /fixture**：真机上把 action 3 打在 0x0600DE33 只回 55 字节、
 *        没有版本字段 —— 它是挂在 controller 后面的总线模组，不是一盏灯。
 */
esp_err_t dev_rest_probe_dmx(uint32_t ip_net, int action, int dump);

/**
 * @brief 发一条 SCM 调试命令：`POST /scmDebug {"action":N,"addr":A,"payload":"…"}`。
 *
 * 文档只有两个 action：3 = 读回（payload 传 ""），4 = 设置；真机还认 6，
 * 同样是"把 payload 原样交给 SCM"，Postman 里关闭固件校验用的就是 6。
 *
 * @param action   3 读 / 4 设 / 6 真机调试通道（不校验范围，让设备自己回话）
 * @param addr     SCM 地址，整体当不透明 ID 原样发（高字节 0x04 是 SCM 模块段号）；
 *                 地址每台可能不同，由命令行填，这里不给默认值
 * @param payload  参数字符串，如 "ota_ver_verify_en 0"；读回时传 ""
 * @param dump     0 = 一行摘要（result / payload）；1 = 再 + 原文和键清单；
 *                 2 = 再 + hex
 * @note  串口 `scmdbg <n> <action> <addr> [payload…] [raw] [hex]` 用。
 *        **只打印、不写设备表**：调试参数是设备/SCM 侧的东西，跟版本表无关。
 */
esp_err_t dev_rest_probe_scm(uint32_t ip_net, int action, uint32_t addr,
                             const char *payload, int dump);

/**
 * @brief 关闭指定模块的固件版本校验（特殊版本刷写前置动作）
 *
 * 发 `POST /scmDebug {"action":6,"addr":A,"payload":"ota_ver_verify_en 0"}`，
 * 要求 HTTP 200 且响应 result 为 "0" 才算成功；任何一步失败返回非 ESP_OK。
 * addr 由调用方按模块给（SCM/DMX/ELV/PANEL 见 fw_ota.h 的 FW_ADDR_*）。
 *
 * @note 使用 dev_rest 的共享响应缓冲，firmware batch 任务在发送前串行调用；
 *       心跳在 OTA 期间本来就被挂起，不会与之并发。
 */
esp_err_t dev_rest_disable_ota_verify(uint32_t ip_net, uint32_t addr);

#ifdef __cplusplus
}
#endif
