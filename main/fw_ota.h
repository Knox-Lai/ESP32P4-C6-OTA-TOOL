/**
 * @file  fw_ota.h
 * @brief 单台设备的固件推送：按 IoT_Interface 文档的 Basic OTA 规范
 *
 * 文档 §Basic OTA（POST /ota）：
 *   Content-Type: application/ota-stream
 *   Module: IOTM | SCM | DCM
 *   Address: <fixture address>     仅 Module=DCM 时生效
 *   payload: 该模块的二进制镜像本体（**无包头、无版本字段、无校验字段**）
 *   200 响应体: {"result":"<枚举>"}，0 成功，-1 ~ -12 为各类失败
 *
 * 和旧的私有 4011 帧协议的区别：
 *   - 传输是普通 HTTP，服务端是设备自带的 80 端口，不需要设备额外开端口；
 *   - **没有会话、没有重传**：一次 POST 发完整个镜像，中途断了就是整次失败，
 *     重试由上层（firmware batch）决定，不在这一层偷偷续传；
 *   - 成功与否只看 HTTP 200 + result 枚举，不读设备版本号。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_OTA_PORT          80
#define FW_OTA_HTTP_TIMEOUT_MS  20000   /* 单次读写超时；大文件靠连续写，不是靠调大它 */
/* 发完之后等设备回 200 的单独上限（用 esp_http_client_set_timeout_ms 在发完那一刻切换）。
 * 三款设备（ColorScaping / Ventrix / WAC Home）的每一颗模块都统一等真实 result
 * 再往下发下一颗，不按模块分短长窗口：2026-12-24 现场实测 DCM 外挂 ELV 21 KB
 * 要 70.5 s 才回 {"result":"0"}，SCM 59.7 s、IOTM 12.5~107.6 s、HOST 111.9 s，
 * 旧 60 s 上限对 ELV 已经很紧。放宽到 120 s（仍小于 WAC Home 复核总预算 360 s），
 * 覆盖所有模块；若设备确实重启不回话，到点后仍走"发完无响应 → 复核确认"兜底，
 * 不算发送失败。 */
#define FW_OTA_RESP_TIMEOUT_MS  120000
/* 兼容别名：慢响应模块也用同一上限（IOTM / HOST / SCM / DCM 家族全等真实 result）。 */
#define FW_OTA_RESP_TIMEOUT_SLOW_MS  FW_OTA_RESP_TIMEOUT_MS
#define FW_OTA_CHUNK         8192       /* 读盘块大小，也是进度回调的粒度 */
/* 取消检查粒度：每次 esp_http_client_write 最多写这么多字节。
 * 必须保持与 FW_OTA_CHUNK 一致（整块一次写）：2026-12-23 实测把发送拆成
 * 1 KB 子块后，WAC ColorScaping 的 SCM 升级在累计 9216 B 处 TCP 发送窗口
 * 卡死 20 s（transport_base: Poll timeout，errno=EINPROGRESS）导致失败，
 * 恢复 8 KB 整块写入后正常。取消的即时性改由发送各阶段 abort 检查 +
 * 取消时 SO_LINGER(1,0) 强制 RST 断连保证，不能靠拆小 TCP 写块换取。 */
#define FW_OTA_ABORT_CHUNK   FW_OTA_CHUNK
#define FW_OTA_RESP_MAX      512        /* result 响应体上限，正常只有几十字节 */

/* ColorScaping 三颗外挂芯片在设备端 RS485 总线上的固定升级地址（实测 2026-12-09）。
 * 升级时 Module 头都是 DCM，只有 Address 不同。
 *
 * 注意这两套地址**不能混用**：
 *   - 这里的是 ColorScaping **升级**用的，放在 `Address` 头里；
 *   - **读版本**走另一套入口，不用地址表：
 *       ELV / PANEL → POST /fixture {"action":3,"addr":<这里对应值>}
 *       DMX         → POST /dmx     {"action":6}          （不带地址）
 *     见 dev_rest_probe_controller_ver()。
 *
 * Ventrix 的 DMX 地址**不固定**：由 /dmx action 6 读出（dev_entry_t.dmx_addr），
 * 经 fw_ota_req_t.address 覆盖这里的默认值；ColorScaping 保持固定 FW_ADDR_DMX。 */
#define FW_ADDR_DMX          117741713u     /* 0x07049891（仅 ColorScaping） */
#define FW_ADDR_ELV          167772157u     /* 0x09FFFFFD */
#define FW_ADDR_PANEL        134217729u     /* 0x08000001 */

/* SCM 调试通道（POST /scmDebug）下的模块地址，特殊版本刷写前用它关闭固件校验。
 * Postman scm 集合 "关闭固件校验" 用的就是 67115845 = 0x04001B45（高字节 0x04 = SCM 段）。
 * 外挂三颗（DMX/ELV/PANEL）在 /scmDebug 里复用升级地址 FW_ADDR_*（样例里的
 * ELV 167772157 两者一致）；IOTM 没有调试地址，特殊模式跳过关闭校验。 */
#define FW_ADDR_SCM_DBG      67115845u      /* 0x04001B45 */

/**
 * 可升级的模块。
 *
 * 报文层面**只有三种 Module 头**：IOTM / SCM / DCM（文档 §4.2 Basic OTA）。
 * controller 上的三颗外挂芯片 DMX / ELV / PANEL 都属于 DCM 家族：
 * 升级时 `Module: DCM`，靠 `Address` 头指向具体那颗（地址见 FW_ADDR_* ）。
 * 版本则从 `/batchOTA {"action":0}` 的 imageVersion 里读。
 *
 * 所以这个枚举表达的是"要升哪颗芯片"（UI 与挑包用），不是报文里的 Module 值：
 * 想拿 header 值用 fw_module_ota_header()（产品配置可用 req->ota_hdr 覆盖），
 * 想拿地址用 fw_module_ota_addr()（req->address 非 0 时覆盖，供 Ventrix 动态 DMX 用）。
 */
typedef enum {
    FW_MOD_IOTM  = 0,
    FW_MOD_SCM   = 1,
    FW_MOD_DCM   = 2,
    FW_MOD_DMX   = 3,
    FW_MOD_ELV   = 4,
    FW_MOD_PANEL = 5,
    /* 以下为 Ventrix 清单里的模块（文档 §2.1 / 清单 ventrix；Basic OTA 通道待确认，
     * 见 prod_cfg.c）：dcm2( type=dcm)、CCT( key=dcm2_cct)、sensor/sensor2、motor/motor2。 */
    FW_MOD_DCM2    = 6,
    FW_MOD_CCT     = 7,
    FW_MOD_SENSOR  = 8,
    FW_MOD_SENSOR2 = 9,
    FW_MOD_MOTOR   = 10,
    FW_MOD_MOTOR2  = 11,
    /* WAC SLS（归在 WAC Home 产品下）的 HOST 侧固件：版本取 /device 的
     * hostVer；没有确认 Basic OTA 通道，不进自动升级计划（只供详情页显示）。 */
    FW_MOD_HOST    = 12,
    /* WAC SLS 网关的两份清单固件：
     *   sls_gateway_linux → 界面模块 IOTM（版本与 /device iotmVer 对应）
     *   sls_gateway_host  → 界面模块 HOST（版本与 /device hostVer 对应）
     * 固件更新页按清单下载，OTA 通道未确认。 */
    FW_MOD_SLS_HOST  = 13,
    FW_MOD_SLS_LINUX = 14,
    FW_MOD_COUNT
} fw_module_t;

typedef enum {
    FW_OTA_OK = 0,
    FW_OTA_ERR_ARG,         /* 参数不合法（路径空、文件 0 字节等） */
    FW_OTA_ERR_FILE,        /* 打不开 / 读失败（卡被拔、文件被截断） */
    FW_OTA_ERR_CONNECT,     /* 连不上设备的 80 端口 */
    FW_OTA_ERR_HTTP,        /* 连上了但状态码不是 200，或响应体里没有 result */
    FW_OTA_ERR_DEVICE,      /* 设备明确回了 result != 0，看 res->result */
    FW_OTA_ERR_TIMEOUT,     /* 发完了但等不到响应 */
    FW_OTA_ERR_ABORT,       /* 用户取消 */
    FW_OTA_ERR_PREP,        /* 发送前置动作失败：特殊版本关闭固件校验失败 */
} fw_ota_err_t;

/** 进度回调：在调用 fw_ota_run 的那个任务上下文里执行，
 *  不要在回调里做 LVGL 操作（那里通常是后台任务，不是 LVGL 任务）。 */
typedef void (*fw_ota_prog_cb_t)(void *ud, uint32_t sent, uint32_t total);

typedef struct {
    uint32_t         ip;        /* 网络字节序，与 dev_entry_t.ip 同一口径 */
    fw_module_t      module;
    uint32_t         address;   /* 显式指定 Address 头（非 0 时覆盖产品默认地址）；
                                 * 外接灯具、以及 Ventrix 动态 DMX 地址走这里 */
    /**
     * 产品配置给出的 Module 头覆盖值（prod_mod_t.ota_hdr）；NULL = 按
     * fw_module_ota_header(module) 推。三款产品的模块映射不同，由 ota_plan
     * 从 prod_cfg 取出后传进来，fw_ota 层只负责按值发。
     */
    const char      *ota_hdr;
    const char      *path;      /* .bin 的 VFS 绝对路径 */
    fw_ota_prog_cb_t prog;      /* 可为 NULL */
    void            *ud;
    volatile bool   *abort;     /* 指向外部中断标志，可为 NULL */
} fw_ota_req_t;

typedef struct {
    fw_ota_err_t err;
    int          result;        /* 设备返回的枚举；没收到时为 FW_OTA_RESULT_NONE */
    int          http_status;
    uint32_t     sent;
    uint32_t     total;
    uint32_t     ms;
} fw_ota_res_t;

#define FW_OTA_RESULT_NONE   (0x7FFFFFFF)   /* 没拿到 result 字段 */
#define FW_OTA_RESULT_SAME   (-5)            /* 设备回"与当前镜像相同"（已经是最新） */

/** @brief 阻塞执行一次推送（内部约几秒到几十秒，必须在独立任务里调） */
esp_err_t fw_ota_run(const fw_ota_req_t *req, fw_ota_res_t *res);

/** @brief "IOTM" / "SCM" / "DCM" / "DMX" / "ELV" / "PANEL"（Header 里用的值） */
const char *fw_module_str(fw_module_t m);

/** @brief 报文里的 Module 头值：DMX / ELV / PANEL 都映射成 "DCM"；
 *         Ventrix 的 DCM2 / CCT / SENSOR / MOTOR（及 sensor2/motor2）通道未确认，
 *         返回 NULL —— fw_ota_run 收到 NULL 直接拒绝，不发半截请求。 */
const char *fw_module_ota_header(fw_module_t m);

/**
 * @brief 升级该模块时要填的 Address（0 = 不带 Address 头）
 * @note  FW_MOD_DCM 返回 0：外接灯具的地址由调用方通过 req->address 传。
 */
uint32_t fw_module_ota_addr(fw_module_t m);

/** @brief 小写模块键："iotm" / "scm" / "dcm" / "dmx" / "elv" / "panel"
 *         （用来对 TF 卡目录名和文件名前缀，见 fw_store_module_score） */
const char *fw_module_key(fw_module_t m);

/** @brief 错误码的可读串（中文，直接上屏） */
const char *fw_ota_err_str(fw_ota_err_t e);

/** @brief 设备 result 枚举的可读串；未知值返回 "未知" */
const char *fw_ota_result_str(int result);

#ifdef __cplusplus
}
#endif
