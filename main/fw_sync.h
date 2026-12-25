/**
 * @file  fw_sync.h
 * @brief 在线固件清单拉取（unifiedfirmwares.json → 本地缓存）
 *
 * 清单**不是**固定文件：它挂在这个地址上，由维护方随时更新
 *   https://strut-firmware.s3.us-east-2.amazonaws.com/firmwareDetails/prod/unifiedfirmwares.json
 * 所以工具不能"拷一份 json 进卡里就完事"，必须能自己拉。
 *
 * 但**没有网络也必须能用**（文档 §1.1 第 3 条）：
 *   - 拉取失败一律不动旧缓存，fw_catalog 继续用上次的清单；
 *   - 连缓存都没有时，fw_catalog 只按文件名列固件（版本/MD5 显示 -），
 *     用户手选 Module 照样能升级；
 *   - 失败原因细分到"该去做什么"（没连 WiFi / DNS 不通 / 证书时间不对 / 404 …），
 *     见 fw_sync_err_str() 与 fw_sync_err_hint()。
 *
 * 三层来源（优先级从高到低）：
 *   1. `/sdcard/manifest.url`  一行 URL，现场换源用（不改代码）；
 *   2. `/sdcard/manifest.json` 里如果只写了一行 URL（有人就这么放），
 *      当成换源指令，同时转存进 manifest.url，免得下次被缓存内容覆盖掉；
 *   3. 编译期默认地址 FW_SYNC_MANIFEST_URL。
 *
 * 落盘规则（和文档 §3.4 对固件的要求一致）：
 *   清单缓存固定放 TF 卡根目录 `/sdcard/manifest.json`，不写进 firmware/；
 *   先写 `manifest.json.tmp`，HTTP 200 + 内容像 JSON 才 rename 覆盖正式文件；
 *   任何一步失败都删掉 tmp，**旧缓存原样保留**。
 *   没插 TF 卡时缓存写到内部 storage（`/storage/manifest.json`），
 *   这样"卡拔了也能联网更新清单"仍然成立。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_SYNC_MANIFEST_URL \
    "https://strut-firmware.s3.us-east-2.amazonaws.com/firmwareDetails/prod/unifiedfirmwares.json"

#define FW_SYNC_CACHE_PATH   "/sdcard/manifest.json"
#define FW_SYNC_CACHE_ALT    "/storage/manifest.json"   /* 没插卡时的缓存位置 */
#define FW_SYNC_URL_PATH     "/sdcard/manifest.url"
/* 旧版换源指针位置，只读兼容（不再写入） */
#define FW_SYNC_URL_PATH_OLD "/sdcard/firmware/manifest.url"
/* 实测：压缩 2003 B / 明文 8316 B；上限给 32 KB，够清单再扩到三四十个产品 */
#define FW_SYNC_MAX_BYTES    (32u * 1024u)
#define FW_SYNC_TIMEOUT_MS   15000

/** 失败原因（越靠前越"环境问题"，越靠后越"数据问题"） */
typedef enum {
    FW_SYNC_OK = 0,
    FW_SYNC_ERR_NO_NET,     /* 没有上网出口：WiFi 没开 / 没连 / 没拿到地址 */
    FW_SYNC_ERR_DNS,        /* 域名解析失败（能上网但 DNS 不通） */
    FW_SYNC_ERR_CONNECT,    /* TCP 连不上：路由不通 / 被拒 / 端口被封 */
    FW_SYNC_ERR_TLS,        /* TLS 握手失败：多半是系统时间不对导致证书校验失败 */
    FW_SYNC_ERR_TIMEOUT,    /* 连上了但没在超时内拿到数据 */
    FW_SYNC_ERR_HTTP,       /* 服务器回非 200（404 = 地址换了，403 = 没权限） */
    FW_SYNC_ERR_NOT_JSON,   /* 拿到的是错误页/HTML，不是清单 */
    FW_SYNC_ERR_GZIP,       /* gzip 解压失败（传输截断？） */
    FW_SYNC_ERR_STORAGE,    /* 哪儿都存不下：TF 卡没挂、内部存储也挂了 */
    FW_SYNC_ERR_IO,         /* 写盘失败（空间满 / 卡写保护 / 卡掉了） */
    FW_SYNC_ERR_NOMEM,
    FW_SYNC_ERR_OTHER,
} fw_sync_err_t;

typedef struct {
    fw_sync_err_t err;              /* 细分原因，OK 时是 FW_SYNC_OK */
    char     url[192];              /* 实际请求的地址（可能是换源后的） */
    char     detail[96];            /* 一句话现场：WiFi 状态 / errno / HTTP 码 / 存哪了 */
    int      http_status;
    uint32_t bytes;                 /* 收到的字节（gzip 时是压缩后） */
    uint32_t plain_bytes;           /* gzip 解压后的字节，非 gzip 时等于 bytes */
    uint32_t elapsed_ms;
    char     saved_path[64];        /* 实际写入的缓存路径，失败时为空 */
} fw_sync_res_t;

/** @brief 失败原因的短标题（"没有网络" / "DNS 解析失败" …） */
const char *fw_sync_err_str(fw_sync_err_t e);

/** @brief 失败原因对应的处置建议（给现场的人看，一句话） */
const char *fw_sync_err_hint(fw_sync_err_t e);

/**
 * @brief 判断现在有没有上网出口（只读状态，不发起连接）
 * @param detail/cap  输出人话说明，如 "WiFi 已连接（192.168.1.23）"
 * @return FW_SYNC_OK 可以联网；否则 FW_SYNC_ERR_NO_NET
 * @note  本工具的以太网口是 **DHCP Server**（给设备发地址），不是上网出口；
 *        能不能拉清单只取决于 WiFi STA 有没有拿到地址。
 */
fw_sync_err_t fw_sync_net_check(char *detail, size_t cap);

/**
 * @brief 拉一次清单并覆盖缓存。阻塞，几秒（TLS 握手 + 约 2 KB 压缩数据）
 * @param res  可为 NULL；成功/失败都会填满（排查/提示用）
 * @return ESP_OK 已更新；失败返回具体错误码（原因看 res->err）
 * @note  只能在任务里调（shell / 后台同步任务），别放进 LVGL 回调。
 *        失败时旧缓存保持不变，调用方可以继续用 fw_catalog。
 *
 * @warning **调用方任务至少留 16 KB 空闲栈**，否则会 panic（Stack protection fault）：
 *          TLS 握手约 2~3 KB，而 gzip 路径用的 ROM 函数
 *          `tinfl_decompress_mem_to_mem` 自带一个 **11,000 字节**的
 *          `tinfl_decompressor`（实测 sizeof），全部在调用者栈上。
 *          命令行任务已因此从 12 KB 提到 24 KB（APP_SHELL_TASK_STACK）。
 */
esp_err_t fw_sync_manifest(fw_sync_res_t *res);

#ifdef __cplusplus
}
#endif
