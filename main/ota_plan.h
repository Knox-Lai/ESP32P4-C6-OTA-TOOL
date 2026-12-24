/**
 * @file  ota_plan.h
 * @brief 单台设备的自动判版与模块推送引擎（开发文档 v1.2 §5.2 ~ §5.4 / Phase 4A）
 *
 * 分工（§6 软件模块划分）：
 *   ota_plan  = Version Analyzer + OTA Protocol
 *               "这一台设备该升哪几颗、能不能升、怎么发、发完怎么读回来"
 *               只处理**一台**设备，不持有队列、不起任务，纯函数式。
 *   ota_sched = OTA Task Manager + OTA Scheduler
 *               多台设备的队列、轮询、重启等待、失败隔离（Phase 4B）。
 *
 * 谁调 ota_plan：
 *   - ota_sched 的 worker 调 build()/send()/apply() 完成一台设备的闭环；
 *   - 串口 dry-run 与界面预览调 build() 只拿结论，不下发。
 *
 * 三方版本（§5.2）：
 *   running  设备当前运行版本 —— /device 的 iotmVer / scmVer，
 *            /dmx action 6 与 /fixture action 3 的 fwVer（dev_table 里已缓存）
 *   local    TF 卡上这个模块的 BIN 版本 —— 清单 version + 文件存在 + MD5 校验
 *   target   清单里的最新版本；在线清单不可用时用卡上的缓存清单，界面/日志要标明
 *
 * 任务生成规则（§5.2 表）：
 *   running == target                         → SKIPPED_UP_TO_DATE（不生成任务）
 *   running >  target                         → BLOCKED_HIGHER_VER（默认不降级）
 *   running <  target，local == target 且有效  → PENDING（生成 Basic OTA 任务）
 *   running <  target，local 缺失/落后/校验失败 → BLOCKED_NO_FIRMWARE
 *   读不到 running                            → VERSION_UNKNOWN（不自动下发）
 *   清单没有这个模块                           → MANIFEST_NOT_FOUND
 *
 * 执行顺序（§5.3，仅 ColorScaping controller 已确认）：
 *   PANEL → ELV → DMX → SCM → IOTM
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "fw_manifest.h"
#include "fw_ota.h"
#include "fw_store.h"
#include "prod_cfg.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 单台设备计划里的任务数组上限 = 单产品最多模块数（Ventrix 10 条；ColorScaping
 * 计划里只放 5 颗 controller 芯片，dcm(RGBWW) 是外接灯具不进自动计划）。
 * 产品模块表与顺序统一来自 prod_cfg.c，不再写死 ColorScaping 五颗。 */
#define OTA_PLAN_MOD_MAX  PROD_MOD_MAX

/** 任务状态（§5.7 表；名字与文档一致，便于现场按文档对日志） */
typedef enum {
    OTA_T_PENDING = 0,          /* 已生成，等待调度 */
    OTA_T_READY,                /* 前置条件满足（分析完就是 READY→发送前一刻） */
    OTA_T_SENDING,              /* 正在发送固件 */
    OTA_T_WAITING_REBOOT,       /* 已发完，等设备重启 / 恢复通信 */
    OTA_T_VERIFYING,            /* 设备已恢复，正在回读运行版本 */
    OTA_T_SUCCESS,              /* 回读版本 == 目标版本 */
    OTA_T_SKIPPED_UP_TO_DATE,   /* 设备已经是目标版本 */
    OTA_T_BLOCKED_NO_FIRMWARE,  /* 本地没有匹配且有效的目标固件 */
    OTA_T_BLOCKED_HIGHER_VER,   /* 设备版本高于目标：默认禁止降级 */
    OTA_T_VERSION_UNKNOWN,      /* 读不到运行版本，不自动下发 */
    OTA_T_MANIFEST_NOT_FOUND,   /* 清单没有这个产品/模块，无法定目标版本 */
    OTA_T_FAILED,               /* 明确失败（连接/HTTP/设备拒绝/回读不一致） */
    OTA_T_UNKNOWN,              /* 发完但结果不明确（超时、回读读不到） */
    OTA_T_PAUSED,               /* 前序模块失败，该设备后续任务不再下发（§5.8） */
    OTA_T_CANCELLED,            /* 用户取消 */
    OTA_T_BLOCKED_NOT_ADAPTED,  /* 该产品/模块的 OTA 通道未确认（§9）：只提示，不自动下发 */
    OTA_T_SKIPPED_NO_PACKAGE,   /* 无条件跳过（特殊版本卡上无包 / Ventrix 读不到 DMX 地址），不算受阻/失败 */
} ota_task_st_t;

typedef struct {
    fw_module_t  module;
    uint32_t     address;               /* DCM 家族的目标芯片地址；IOTM/SCM 为 0 */
    ota_task_st_t st;

    char         ver_run[16];           /* 设备运行版本原串，空 = 读不到 */
    char         ver_local[16];         /* 卡上 BIN 的版本，空 = 没文件/推不出 */
    char         ver_target[16];        /* 清单目标版本，空 = 无清单 */

    char         path[FW_STORE_PATH_LEN];   /* 实际下发的文件，空 = 没有 */
    uint32_t     size;
    uint32_t     sent;
    uint32_t     total;                 /* 本次发送的总字节（= size，进度用） */

    int          result;                /* 设备 result 枚举，FW_OTA_RESULT_NONE = 没拿到 */
    fw_ota_err_t err;
    uint32_t     ms;                    /* 发送耗时（不含重启等待） */
    char         note[64];              /* 一句话结论/阻塞原因（串口与日志直接用） */
} ota_task_t;

typedef enum {
    OTA_PLAN_IDLE = 0,
    OTA_PLAN_ANALYZING,
    OTA_PLAN_RUNNING,
    OTA_PLAN_DONE,
    OTA_PLAN_ABORTED,
} ota_plan_state_t;

/** 一台设备的计划与结果（§5.7 任务表；调度器每台设备一份） */
typedef struct {
    ota_plan_state_t st;
    uint32_t ip;
    uint8_t  mac[6];                 /* 设备唯一标识；全 0 = 只靠 IP（§5.7 提醒 IP 会变） */
    char     product[FW_STORE_PROD_LEN];
    char     dev_name[33];
    char     model[24];

    int      n;                     /* 计划里的模块数（按产品配置，<= OTA_PLAN_MOD_MAX） */
    int      cur;                   /* 正在执行的下标，-1 = 没有 */

    int      ok;                    /* SUCCESS */
    int      uptodate;              /* SKIPPED_UP_TO_DATE */
    int      blocked;               /* NO_FIRMWARE / HIGHER_VER / VERSION_UNKNOWN / MANIFEST_NOT_FOUND */
    int      failed;                /* FAILED */
    int      unknown;               /* UNKNOWN / CANCELLED */
    int      todo;                  /* 生成时需要升级的模块数（执行前固定） */

    bool     manifest_ok;           /* 目标版本来自可用清单（否则全是 NOT_FOUND） */
    uint32_t manifest_mtime;        /* 清单 mtime，0 = 没有缓存 */

    uint32_t started_ms;            /* 本设备开始发送的时刻（esp_timer 毫秒） */
    uint32_t elapsed_ms;

    ota_task_t task[OTA_PLAN_MOD_MAX];
} ota_plan_status_t;

/* ---------------- 判版（Version Analyzer） ---------------- */

/**
 * @brief 同步生成一台设备的计划（不执行、不发包）
 * @param out      输出；调用方负责在持有自己锁的情况下再发布给界面
 * @param ip       设备 IP（网络字节序，与 dev_entry_t.ip 同口径）
 * @param product  产品 key；NULL/空 = 按设备型号推（colorscaping / ventrix …）
 * @return ESP_OK 计划已生成（哪怕一个任务都没有）；ESP_ERR_INVALID_STATE 设备不在表里
 * @note  会调 fw_catalog_ensure()（可能扫盘）并对候选 BIN 算 MD5；
 *        **别在 LVGL 回调里调**，也别在多个任务里同时调（会重复扫盘算 MD5）。
 */
esp_err_t ota_plan_build(ota_plan_status_t *out, uint32_t ip, const char *product);

/** @brief 把计划的判定结果打一遍日志（分析完 / 收尾时各一次） */
void ota_plan_log(const ota_plan_status_t *st);

/** @brief 按任务表重算 ok / uptodate / blocked / failed / unknown 五项计数 */
void ota_plan_recount(ota_plan_status_t *st);

/** @brief 从 from 起找下一个 PENDING 的下标，没有返回 -1 */
int ota_plan_next_pending(const ota_plan_status_t *st, int from);

/* ---------------- 发送（OTA Protocol） ---------------- */

typedef void (*ota_plan_prog_cb_t)(void *ud, int idx, uint32_t sent, uint32_t total);

/** 一次推送的参数（从 task 里取好再传，避免引擎反过来改队列） */
typedef struct {
    uint32_t         ip;
    fw_module_t      module;
    uint32_t         address;
    const char      *path;      /* .bin 的 VFS 绝对路径 */
    const char      *ota_hdr;   /* 产品配置给的 Basic OTA Module 头覆盖；NULL=按模块枚举 */
    int              idx;       /* 行号，原样回给 prog */
    ota_plan_prog_cb_t prog;    /* 可为 NULL */
    void            *ud;
    volatile bool   *abort;     /* 指向调度器的取消标志 */
} ota_send_req_t;

/** @brief 阻塞推一颗（几秒到几十秒），必须在后台任务里调 */
void ota_plan_send(const ota_send_req_t *r, fw_ota_res_t *res);

/** 发送结果分类（§5.8 那张表的前四行） */
typedef enum {
    OTA_POST_OK = 0,        /* result=0，或 Body 已发完但没回响应（DCM/IOTM）：待复核，
                             * 两者由 res->err 区分，不能一概说成设备回 result=0 */
    OTA_POST_SAME,          /* result=-5：与当前镜像相同，按已最新处理 */
    OTA_POST_FAILED,        /* 明确失败：连接中断 / HTTP 非 200 / 设备拒绝 */
    OTA_POST_CANCELLED,     /* 用户取消 */
} ota_post_t;

ota_post_t ota_plan_classify(const fw_ota_res_t *res);

/**
 * @brief 把一次发送的结果写回任务表（状态 + 一句话结论 + 耗时/字节数）
 * @note  调用方必须持有调度器锁（只改结构体，不发网络）
 */
void ota_plan_apply(ota_plan_status_t *st, int idx, ota_post_t kind, const fw_ota_res_t *res);

/* ---------------- 回读（重启后确认版本） ---------------- */

/** @brief 探一次设备是否在线（会刷新 dev_table 里这台的身份/版本缓存） */
bool ota_plan_online(uint32_t ip);

/** @brief 刷新 controller 三颗（DMX / ELV / PANEL）的版本缓存，一轮复核只需调一次 */
void ota_plan_refresh_mods(uint32_t ip);

/** @brief 只读设备表里某颗的运行版本（不发网络，要新鲜的先 refresh_mods） */
bool ota_plan_running_ver(uint32_t ip, fw_module_t m, char *out, size_t cap);

/** @brief 两串版本按 '.' 分段数值比较是否相等（解析失败一律不相等） */
bool ota_plan_ver_eq(const char *a, const char *b);

/** @brief 状态的可读串（中文，日志/串口直接用） */
const char *ota_plan_task_str(ota_task_st_t st);

#ifdef __cplusplus
}
#endif
