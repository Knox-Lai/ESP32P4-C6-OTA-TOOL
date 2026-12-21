/**
 * @file  fw_batch.h
 * @brief 多设备批量推送：同一个 .bin 串行刷 N 台
 *
 * 为什么不并发：
 *   100M 直连下同时开两条 ota-stream，单台速度直接减半，而耗时瓶颈本来就在
 *   设备写 flash 而不是网络；并发还会让"这一台为什么失败"变得没法判断。
 *   串行的代价只是总时间线性增长，换来每台都有独立、可读的结果。
 *
 * 状态机（每台独立）：
 *   WAIT → SENDING → OK / FAIL / ABORT
 *   发完不直接算完事：OK 的那几台还要**回读确认**（verify 字段）。
 *   整批：
 *   IDLE → RUNNING →（全部发完）→ DONE（DONE 时 verify 已有结论）
 *   取消时正在跑的那台落到 ABORT，后面没开始的也标 ABORT（不留在 WAIT 里，
 *   否则界面上看起来"还有几台在排队"，其实队列已经散了）。
 *
 * 线程模型：
 *   一个后台任务串行执行，state 由互斥量保护；UI 只在自己的定时器里
 *   调 fw_batch_get() 读快照，不阻塞。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "app_config.h"     /* APP_DEV_MAX（设备表槽位数） */
#include "fw_ota.h"
#include "fw_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FWQ_WAIT = 0,       /* 排队中 */
    FWQ_SENDING,        /* 正在发送 */
    FWQ_OK,             /* 设备回 result=0 */
    FWQ_SAME,           /* 设备回 result=-5：与当前镜像相同（已是最新，不是失败） */
    FWQ_FAIL,           /* 网络/HTTP/设备拒绝 */
    FWQ_ABORT,          /* 用户取消，或整批被中止 */
} fwq_state_t;

/**
 * 回读确认结果。
 *
 * 为什么需要：设备回 result=0 只说明"它收下了"，镜像有没有真正写进去、
 * 重启后有没有跑起来、版本有没有变，只有再问一次设备才知道。
 * Basic OTA 之后设备通常要重启，所以回读是**等着问**，不是立刻问。
 */
typedef enum {
    FWQ_VERIFY_NONE = 0,    /* 还没结论（正在等 / 被取消） */
    FWQ_VERIFY_OK,          /* 设备报的版本 = 期望版本 */
    FWQ_VERIFY_MISMATCH,    /* 设备在线，但报的还是旧版本 —— 没生效 */
    FWQ_VERIFY_OFFLINE,     /* 一直没上线，读不到版本 */
    FWQ_VERIFY_SKIP,        /* 该模块版本不在 /device 里（DCM）或不知道期望版本 */
} fwq_verify_t;

typedef struct {
    uint32_t      ip;
    fwq_state_t   st;
    uint32_t      sent;
    uint32_t      total;
    int           result;        /* 设备返回的枚举，FW_OTA_RESULT_NONE = 没拿到 */
    fw_ota_err_t  err;
    uint32_t      ms;
    uint8_t       verify;        /* fwq_verify_t */
    char          ver_now[20];   /* 设备回读到的版本，空 = 没读到 */
} fwq_dev_t;

typedef enum {
    FW_BATCH_IDLE = 0,
    FW_BATCH_RUNNING,
    FW_BATCH_DONE,
} fw_batch_state_t;

typedef struct {
    fw_batch_state_t st;
    fw_module_t      module;
    char             fw_name[FW_STORE_NAME_LEN];
    uint32_t         fw_size;
    int              n;         /* 本批设备数 */
    int              ok;
    int              same;      /* 设备说"已经是这个版本"，没写 flash */
    int              fail;
    int              aborted;
    int              cur;       /* 正在处理的设备下标，-1 = 没有 */
    char             expect_ver[16];  /* 期望版本；空 = 不校验 */
    uint8_t          verifying;       /* 1 = 正在等设备上线回读 */
    fwq_dev_t        dev[APP_DEV_MAX];
} fw_batch_status_t;

esp_err_t fw_batch_init(void);

/**
 * @brief 开始一批。同一时间只允许一批在跑。
 * @param fw          固件条目（只用到 path/name/size，内部会拷一份）
 * @param mod         Module 头
 * @param ips         设备 IP 列表（网络字节序，与 dev_entry_t.ip 同口径）
 * @param n           设备数，1 ~ APP_DEV_MAX
 * @param expect_ver  期望版本（如 "01.04.0196"），用于升级后回读比对；
 *                    传 NULL 时从文件名推（IOTM-01-04-0196.bin → 01.04.0196）。
 *                    推不出来就不做回读（verify 全是 SKIP），不影响推送本身。
 */
esp_err_t fw_batch_start(const fw_item_t *fw, fw_module_t mod, const uint32_t *ips, int n,
                         const char *expect_ver);

/**
 * @brief 特殊版本单模块推送：不校验版本、不等待回读
 *
 * 与 fw_batch_start 的区别：
 *   - 不设期望版本（文件名里有没有版本号都不做回读确认）；
 *   - 每台发送前先发 `/scmDebug action 6 payload "ota_ver_verify_en 0"`
 *     关闭目标模块的固件校验（SCM/DMX/ELV/PANEL，地址见 FW_ADDR_*）；
 *     IOTM 没有调试地址，跳过这一步；
 *   - 关闭校验失败（连不上 / 非 200 / result 非 0）→ 该台直接判失败
 *     （err = FW_OTA_ERR_PREP），不发固件。
 */
esp_err_t fw_batch_start_special(const fw_item_t *fw, fw_module_t mod,
                                 const uint32_t *ips, int n);

/** @brief 中止整批（正在发的那台会尽量停在中途，不等它发完） */
void fw_batch_cancel(void);

/** @brief 有批次在跑（含正在收尾） */
bool fw_batch_busy(void);

/** @brief 读一份状态快照 */
void fw_batch_get(fw_batch_status_t *out);

#ifdef __cplusplus
}
#endif
