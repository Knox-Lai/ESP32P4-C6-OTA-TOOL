/**
 * @file  ota_server.h
 * @brief 本机 OTA：手机连热点 → 浏览器传 .bin → 写进另一个 OTA 槽 → 重启
 *
 * 只在用户主动进入"设置 → 关于 → 固件升级"时才启动，离开页面就关掉，
 * 不常驻占用射频和内存。整个流程：
 *
 *   ota_server_start()
 *     ├─ SoftAP "WAC_OTA_TOOL_XXXX"（密码 12345678，走 net_wifi_ap_start）
 *     ├─ DHCP option 114 + DNS 劫持：手机连上就弹登录页（免手输 IP）
 *     ├─ esp_http_server 监听 80，内嵌一个中英双语上传页
 *     ├─ POST /upload  原始二进制 body → esp_ota_write()
 *     ├─ 其它任意 URI → 302 回升级页（captive portal 探测用）
 *     ├─ esp_ota_end() 校验镜像（magic / 芯片型号 / SHA）
 *     ├─ esp_ota_set_boot_partition() 切启动槽
 *     └─ 2.5 s 后 esp_restart()
 *
 * 状态全部无锁只读（8 位/32 位原子写），界面每 400 ms 轮询即可。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    OTA_SRV_IDLE = 0,   /* 没启动 */
    OTA_SRV_STARTING,   /* 正在起热点 / HTTP 服务 */
    OTA_SRV_WAIT,       /* 热点已就绪，等手机上传 */
    OTA_SRV_UPLOAD,     /* 正在接收并写 flash */
    OTA_SRV_VERIFY,     /* 收完，校验镜像 */
    OTA_SRV_DONE,       /* 成功，即将重启 */
    OTA_SRV_FAIL,
} ota_srv_state_t;

/** 失败原因（界面按枚举取文案，不要把 esp_err_t 直接显示给用户） */
typedef enum {
    OTA_SRV_ERR_NONE = 0,
    OTA_SRV_ERR_AP,        /* 热点起不来：C6 固件不支持 AP / WiFi 硬件不可用 */
    OTA_SRV_ERR_HTTP,      /* HTTP 服务起不来（内存不足） */
    OTA_SRV_ERR_NO_PART,   /* 没有可写的 OTA 槽（分区表不是双槽） */
    OTA_SRV_ERR_BEGIN,     /* esp_ota_begin 失败 */
    OTA_SRV_ERR_WRITE,     /* 写入失败：手机断开 / flash 错误 */
    OTA_SRV_ERR_IMAGE,     /* 镜像不合法：不是本芯片的固件、被截断、OTA 描述符坏 */
} ota_srv_err_t;

/** @brief 启动升级热点与网页服务。异步：立刻返回，进度看 ota_server_state()。 */
esp_err_t ota_server_start(void);

/** @brief 关掉网页服务与热点。上传/校验进行中会拒绝（返回后状态仍是原状态）。 */
void ota_server_stop(void);

bool ota_server_running(void);

ota_srv_state_t ota_server_state(void);

ota_srv_err_t ota_server_error(void);

/** @brief 上传进度 0..100 */
int ota_server_progress(void);

/** @brief 热点名，如 "WAC_OTA_TOOL_1A2B"（start() 之后有效） */
const char *ota_server_ssid(void);

/** @brief 热点密码（固定 12345678） */
const char *ota_server_pass(void);

/** @brief 网页地址，如 "192.168.4.1" */
const char *ota_server_url(void);

#ifdef __cplusplus
}
#endif
