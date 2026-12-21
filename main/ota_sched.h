/**
 * @file  ota_sched.h
 * @brief 多设备升级调度（开发文档 v1.2 §5.5 ~ §5.8 / Phase 4B）
 *
 * 一台设备一个队列，调度任务 + 发送 worker 池：
 *   - 判版交给 ota_plan（每台一次，全部判完再动手，沿用 §5.4-1 的做法）；
 *   - 发送由 SCHED_TX_WORKERS（4）个常驻 worker 并发执行，同一台设备仍按
 *     PANEL → ELV → DMX → SCM → IOTM 逐颗串行，最多 4 台同时收固件；
 *   - 复核（重启等待 / 重连 / 回读）由调度任务在派发间隙推进，
 *     所以"一台在等 IOTM 重启"的同时，别的设备照样在收固件；
 *   - 单台失败只暂停该台（§5.8），其余设备继续。
 *
 * 为什么探测不在 worker 里做：esp_http_client + dev_rest 的响应缓冲都不是
 * 可重入的（dev_rest 只有一个全局 s_resp），所以 ota_plan_online/refresh_mods
 * 只由调度任务串行调用；发送 worker 只跑 fw_ota_run（不碰 dev_rest）。
 *
 * 线程模型：调度任务（12 KB 栈）+ 4 个常驻发送 worker（各 8 KB 栈）；
 * 状态由互斥量保护，UI/串口只读快照，不在 LVGL 回调里做任何阻塞动作。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "ota_plan.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次批量最多几台（§5.10 阶段 B：4 ~ 8 台混合版本）。 */
#define OTA_SCHED_DEV_MAX  8

typedef enum {
    OTA_SCHED_IDLE = 0,
    OTA_SCHED_ANALYZING,        /* 逐台判版中，还没开始发 */
    OTA_SCHED_RUNNING,          /* 正在发 / 等重启 / 复核 */
    OTA_SCHED_DONE,
    OTA_SCHED_ABORTED,
} ota_sched_st_t;

/** 调度器整体状态（界面顶部汇总、串口 batch 用） */
typedef struct {
    ota_sched_st_t st;
    int      ndev;              /* 本轮参与设备数 */
    int      analyzed;          /* 已判完版的台数 */
    int      finished;          /* 已终态的台数 */
    int      uptodate;          /* 无需升级的台数（todo == 0） */
    int      dev_ok;            /* 有下发且全部成功的台数 */
    int      dev_bad;           /* 有失败 / 未确认的台数 */
    int      cur;               /* 并发发送时任意一台在飞设备下标，-1 = 无 */
    uint32_t started_ms;
    uint32_t elapsed_ms;
} ota_sched_status_t;

/** 一台设备的轻量摘要（左卡每行徽标用，别为了一个徽标拷 1.2 KB） */
typedef struct {
    bool             has;
    bool             ran;       /* 真跑过一轮（started_ms != 0），用来区分预览与结论 */
    ota_plan_state_t st;
    int              todo;      /* 需要升级的模块数 */
    int              done_n;    /* 需升级模块里已发完/有结论的个数（0 ~ todo；不含本来就最新/受阻的） */
    int              cur_pct;   /* 正在发送的模块已发字节百分比（0 ~ 99；没在发为 0） */
    int              ok;
    int              failed;
    int              unknown;
    int              blocked;
} ota_sched_brief_t;

/** @brief 建互斥量（app_main 里和其他任务一起初始化） */
esp_err_t ota_sched_init(void);

/**
 * @brief 只判版、不执行（界面进页面先摆计划用，后台任务）
 * @note  有任务在跑时返回 ESP_ERR_INVALID_STATE。结果进"预览槽"，
 *        用 ota_sched_by_ip() 取，批量跑起来后同一个 IP 会切到批量槽。
 */
esp_err_t ota_sched_preview(uint32_t ip, const char *product);

/**
 * @brief 启动批量升级（后台任务，立刻返回）
 * @param ips      参与设备（网络字节序）；NULL/0 台 = 所有在线且已识别的设备
 * @param n        台数（上限 OTA_SCHED_DEV_MAX）
 * @note  设备身份按 MAC 记（§5.7），IP 只作当前地址；设备掉了 IP 变了不追。
 */
esp_err_t ota_sched_start(const uint32_t *ips, int n);

/** @brief 取消：正在发的包会在块边界停下，未开始/未复核的模块标 CANCELLED */
void ota_sched_cancel(void);

/** @brief 有任务在跑（判版或执行） */
bool ota_sched_busy(void);

/** @brief 读整体状态 */
void ota_sched_status(ota_sched_status_t *out);

/** @brief 本轮（或最近一轮）参与设备数 */
int ota_sched_count(void);

/** @brief 读第 i 台设备的计划快照（批量槽；只含本轮参与的设备） */
bool ota_sched_at(int i, ota_plan_status_t *out);

/**
 * @brief 按 IP 取这台设备的计划快照
 *
 * 先找批量槽（本轮参与的设备），再退回预览槽。返回 false = 这个 IP 还没有
 * 任何计划（界面据此去 ota_sched_preview 起一次判版）。
 */
bool ota_sched_by_ip(uint32_t ip, ota_plan_status_t *out);

/** @brief 取一台设备的轻量摘要（左卡徽标用） */
bool ota_sched_brief(uint32_t ip, ota_sched_brief_t *out);

#ifdef __cplusplus
}
#endif
