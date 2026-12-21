/**
 * @file  ota_sched.c
 * @brief 多设备升级调度：调度任务 + 4 个纯发送 worker（设备级并发）
 *
 * 线程分工（方案 A）：
 *   - sched_task（唯一）：判版、状态机推进、失败隔离、回读复核，以及
 *     对 dev_rest 的探测调用 —— dev_rest 只有一份全局响应缓冲 s_resp，
 *     所以探测绝不能并发，全部留在这一个任务里串行；
 *   - tx_worker × SCHED_TX_WORKERS（常驻）：只负责阻塞的 ota_plan_send()
 *     （内部就是 fw_ota_run：读盘 → HTTP POST → 等 result），不碰
 *     dev_rest / dev_table / fw_catalog；
 *   - 调度器把"某台设备当前 PENDING 的模块"作为任务投进队列，
 *     同一台设备同一时刻最多在飞 1 颗（模块顺序仍严格按任务表），
 *     最多 SCHED_TX_WORKERS 台设备同时在发。
 *
 * 判定口径与 Phase 4A 完全一致（真机验证过）：PANEL/ELV/DMX/SCM 写的是各自
 * 的目标芯片、主控不重启，只有 IOTM 写完才整机重启，所以一台设备发完
 * 一轮后统一回读一次，不逐颗等重启。
 *
 * 并发约定：
 *   - s_dev[] 的状态字段只由 sched_task 写，写的一律进锁；
 *   - tx worker 只写 on_prog 的 sent/total，以及完成时的结果槽 res_ready；
 *     （同样都在锁内），不直接改状态机；
 *   - 界面/串口读一律加锁。
 */
#include "ota_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"   /* APP_DEV_MAX */
#include "dev_model.h"    /* 型号白名单：非支持产品不进自动升级 */
#include "dev_rest.h"     /* 特殊版本发送前 POST /scmDebug 关闭固件校验 */
#include "dev_table.h"
#include "fw_ota.h"
#include "fw_store.h"
#include "sp_record.h"    /* 特殊版本：复核通过后记录已刷写包，避免重复升级 */

static const char *TAG = "ota_sched";

/* esp_http_client 的调用链 + dev_rest 的 JSON 处理要几 KB 栈 */
#define SCHED_TASK_STACK    12288
/* 纯发送 worker：只跑 ota_plan_send/fw_ota_run，8 KB 与 fw_batch 一致 */
#define SCHED_TX_WORKERS     4
#define TX_TASK_STACK     8192
/* 低于调度任务（idle+3）一档，给 LVGL(3) 让路：4 路发送时 UI 不至于发卡 */
#define TX_TASK_PRIO      (tskIDLE_PRIORITY + 2)
/* 发完到开始问的静默期：设备收到 200 后可能立刻重启，这一刻去问必然失败 */
#define VERIFY_SETTLE_MS     3000
/* 一台设备发完后的统一复核上限（重启 + 五颗读到，DCM 家族要等 controller 握手）。
 * 20 s 内还没确认成功就按失败收尾，不再拖两分钟。 */
#define VERIFY_ALL_MS       20000
/* 特殊版本也走复核（等 IOTM 重启上线后重读版本才算成功）：
 *   - IOTM 发完先等 10 s 再开始探（整机重启需要时间，期间 /device 不通）；
 *   - 重启 + 重新握手约 40 s，给 75 s 总预算，避免 20 s 窗口把正常重启判成失败。 */
#define VERIFY_REBOOT_SETTLE_MS 10000u
#define VERIFY_ALL_MS_SPECIAL   75000u
/* 复核期间 controller 三颗（ELV/DMX/PANEL）最多每 5 s 重读一次：
 * 刚重启时 /device 先通、子板可能还没握手完，只读一次会停在旧版本。 */
#define VERIFY_MOD_REFRESH_MS   5000u
#define VERIFY_STEP_MS       1500
#define VERIFY_OFFLINE_STEP_MS 3000
#define IDLE_TICK_MS          150
/* 自动模式：轮询设备表有没有"中途接入且已识别"的新设备（每 400 ms 一次）；
 * 全部现有设备做完后再等 AUTO_LINGER_MS，捞住刚好在收尾瞬间识别出来的设备。 */
#define AUTO_JOIN_POLL_MS     400
#define AUTO_LINGER_MS        4000u

typedef enum {
    DEV_FREE = 0,
    DEV_QUEUED,         /* 已入队，还没判版 */
    DEV_ANALYZING,
    DEV_SENDING,        /* 还有 PENDING 要发 */
    DEV_WAITING,        /* 发完了，等静默期 / 设备重启 */
    DEV_VERIFYING,      /* 正在回读版本 */
    DEV_DONE,
} dev_st_t;

typedef struct {
    dev_st_t          st;
    char              product[FW_STORE_PROD_LEN];
    ota_plan_status_t p;            /* 对外快照就是它 */

    /* 调度私有（仅 worker 读写） */
    int      next_idx;
    int      sent_n;                /* 本轮拿到 result=0 的颗数 */
    uint32_t verify_at;             /* 静默期结束时刻 */
    uint32_t probe_at;              /* 下一次探测时刻 */
    uint32_t deadline;              /* 复核总上限 */
    bool     mods_done;             /* 本轮复核已刷过 controller 三颗 */
    uint32_t mods_at;               /* 上次刷 controller 版本的时刻（周期重读） */
    bool     verify_closed;         /* 特殊版本：本台已发过一次 /scmDebug 关闭固件校验 */
    bool     online_seen;
    bool     need[OTA_PLAN_MOD_MAX];
    bool     saw[OTA_PLAN_MOD_MAX];  /* 复核期间确实读到过这颗的版本 */
    char     target[OTA_PLAN_MOD_MAX][16];

    /* 发送 worker 回传（均受 s_mtx 保护）：
     * 一台设备同一时刻最多一颗在飞，所以单结果槽就够 */
    bool          inflight;         /* 已投递、等 worker 回报 */
    bool          res_ready;        /* worker 已写结果，等调度任务应用 */
    int           res_idx;
    ota_post_t    res_kind;
    fw_ota_res_t  res;
} sched_dev_t;

/* 投递给发送 worker 的任务（值拷贝进队列，worker 不碰 s_dev 除 on_prog） */
typedef struct {
    int          di;
    int          idx;
    uint32_t     ip;
    fw_module_t  module;
    uint32_t     address;
    const char  *ota_hdr;       /* 产品配置给的 Basic OTA Module 头（静态串，值传递安全） */
    char         path[FW_STORE_PATH_LEN];
} sched_job_t;

static sched_dev_t        s_dev[OTA_SCHED_DEV_MAX];
static ota_plan_status_t  s_prev;               /* 预览槽：界面进页面先摆计划 */
static uint32_t           s_prev_ip;
static char               s_prev_prod[FW_STORE_PROD_LEN];
/* 预览写回哪个批量槽：-1 = 只写预览槽。
 * 跑过一轮以后，同一台设备再判版必须写回它自己的槽 —— 否则 by_ip 永远先命中
 * 批量槽里的旧结论，卡上换了新固件却还显示"已最新"，按钮再也点不动。 */
static int                s_prev_slot = -1;
static ota_sched_status_t s_run;
static bool               s_run_auto;           /* 本轮设备表由 worker 自己挑 */
static bool               s_run_special;        /* 本轮是特殊版本（SD special 源） */
static SemaphoreHandle_t  s_mtx   = NULL;
static QueueHandle_t      s_job_q = NULL;       /* sched_task → tx worker */
static int                s_inflight = 0;       /* 队列中 + 正在发的任务数（受 s_mtx 保护） */
static volatile bool      s_busy  = false;
static volatile bool      s_abort = false;

/* ---------------- 锁与小工具 ---------------- */

static void st_lock(void)
{
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
}

static void st_unlock(void)
{
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
}

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        src = "";
    }
    snprintf(dst, cap, "%s", src);
}

static const char *devname(const sched_dev_t *d)
{
    return d->p.dev_name[0] ? d->p.dev_name : "设备";
}

/* 当前计划里实际有几颗（产品配置决定：ColorScaping 5 / WAC Home 1 / Ventrix 10） */
static int plan_n(const ota_plan_status_t *p)
{
    return (p->n > 0 && p->n <= OTA_PLAN_MOD_MAX) ? p->n : 0;
}

/* 产品配置里这颗模块的 Basic OTA Module 头（nullptr = 未适配） */
static const char *plan_ota_hdr(const ota_plan_status_t *p, fw_module_t m)
{
    const prod_info_t *pi = prod_by_key(p->product);
    const prod_mod_t *mc = (pi != NULL) ? prod_find_mod(pi, m) : NULL;
    return (mc != NULL) ? mc->ota_hdr : NULL;
}

static void ip_str(char *out, size_t cap, uint32_t ip)
{
    snprintf(out, cap, "%u.%u.%u.%u",
             (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
             (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF));
}

/* 进度回调：在 worker 里被 fw_ota 调，写的是这台设备的当前行 */
static void on_prog(void *ud, int idx, uint32_t sent, uint32_t total)
{
    sched_dev_t *d = (sched_dev_t *)ud;
    if (idx < 0 || idx >= OTA_PLAN_MOD_MAX) {
        return;
    }
    st_lock();
    d->p.task[idx].sent  = sent;
    d->p.task[idx].total = total;
    st_unlock();
}

/* ---------------- 队列动作 ---------------- */

static void dev_reset(sched_dev_t *d, uint32_t ip, const uint8_t mac[6], const char *product)
{
    memset(d, 0, sizeof(*d));
    d->st = DEV_QUEUED;
    copy_str(d->product, sizeof(d->product), product);

    d->p.st  = OTA_PLAN_ANALYZING;
    d->p.ip  = ip;
    d->p.cur = -1;
    d->p.n   = 0;      /* 判版后按产品配置填（<= OTA_PLAN_MOD_MAX） */
    if (mac != NULL) {
        memcpy(d->p.mac, mac, sizeof(d->p.mac));
    }
}

/* 一台设备收尾：重算计数、定终态、累加批量统计。重复调用无副作用。 */
static void dev_done(int di, bool aborted)
{
    sched_dev_t *d = &s_dev[di];

    st_lock();
    if (d->st == DEV_DONE) {
        st_unlock();
        return;
    }

    ota_plan_recount(&d->p);
    d->p.cur = -1;
    d->p.elapsed_ms = (d->p.started_ms != 0) ? (now_ms() - d->p.started_ms) : 0;
    d->p.st = aborted ? OTA_PLAN_ABORTED : OTA_PLAN_DONE;
    d->st   = DEV_DONE;

    const int ok   = d->p.ok;
    const int up   = d->p.uptodate;
    const int blk  = d->p.blocked;
    const int fail = d->p.failed;
    const int unk  = d->p.unknown;
    const int todo = d->p.todo;
    const uint32_t ms = d->p.elapsed_ms;

    s_run.finished++;
    if (!aborted) {
        /* 取消的台不计入成功/失败统计：它没跑完，算进任何一栏都会误导现场 */
        if (todo == 0) {
            s_run.uptodate++;
        } else if (fail == 0 && unk == 0) {
            s_run.dev_ok++;
        } else {
            s_run.dev_bad++;
        }
    }
    s_run.cur = -1;
    st_unlock();

    ESP_LOGI(TAG, "%s 结束：成功 %d / 已最新 %d / 受阻 %d / 失败 %d / 未知 %d"
                  "（%s，用时 %u s）",
             devname(d), ok, up, blk, fail, unk,
             aborted ? "已取消" : (fail || unk ? "有未完成项" : "完成"),
             (unsigned)(ms / 1000));
}

/* 该设备后续模块不再下发（§5.8：单台失败暂停该设备队列）。
 * 标 PAUSED 而不是 CANCELLED：取消是用户动作，不能混。 */
static void pause_rest(int di, const char *why)
{
    st_lock();
    const int n = plan_n(&s_dev[di].p);
    for (int i = 0; i < n; i++) {
        if (s_dev[di].p.task[i].st == OTA_T_PENDING) {
            s_dev[di].p.task[i].st = OTA_T_PAUSED;
            copy_str(s_dev[di].p.task[i].note, sizeof(s_dev[di].p.task[i].note), why);
        }
    }
    st_unlock();
}

static void cancel_rest(int di)
{
    st_lock();
    const int n = plan_n(&s_dev[di].p);
    for (int i = 0; i < n; i++) {
        if (s_dev[di].p.task[i].st == OTA_T_PENDING) {
            s_dev[di].p.task[i].st = OTA_T_CANCELLED;
            copy_str(s_dev[di].p.task[i].note, sizeof(s_dev[di].p.task[i].note), "用户取消");
        }
    }
    st_unlock();
}

/* 本台已成功下发的模块里有没有 IOTM：IOTM 写完会整机重启，复核前要多等一会 */
static bool sent_iotm(const sched_dev_t *d)
{
    const int n = plan_n(&d->p);
    for (int k = 0; k < n; k++) {
        if (d->p.task[k].module == FW_MOD_IOTM &&
            d->p.task[k].st == OTA_T_SUCCESS) {
            return true;
        }
    }
    return false;
}

/* 发送阶段结束：要么进复核等待，要么整台就此结束 */
static void finish_sending(int di)
{
    sched_dev_t *d = &s_dev[di];

    if (ota_plan_next_pending(&d->p, 0) >= 0) {
        return;                         /* 还有待发的（不该发生，安全起见） */
    }
    if (d->sent_n == 0) {
        dev_done(di, false);            /* 全是最新 / 全受阻 / 全跳过，没什么可复核 */
        return;
    }

    /* 特殊版本同样进复核：不能拿 result=0 直接算成功 —— 最后一颗 IOTM 发完
     * 设备要整机重启，若当场判成功，界面上会先绿、紧接着设备离线消失，
     * 过一会又冒出来。这里等它真正重启上线并重新读到正确版本后才收尾。 */
    const uint32_t settle = (s_run_special && sent_iotm(d)) ? VERIFY_REBOOT_SETTLE_MS
                                                            : VERIFY_SETTLE_MS;
    const uint32_t budget = s_run_special ? VERIFY_ALL_MS_SPECIAL : VERIFY_ALL_MS;
    const uint32_t now    = now_ms();

    st_lock();
    d->st        = DEV_WAITING;
    d->verify_at = now + settle;
    d->deadline  = d->verify_at + budget;
    d->probe_at  = d->verify_at;
    d->mods_at   = 0;
    st_unlock();

    ESP_LOGI(TAG, "%s 本台发完 %d 颗，%u s 后复核（%s）",
             devname(d), d->sent_n, (unsigned)(settle / 1000),
             s_run_special ? "特殊版本：等设备重启上线并重读版本" : "正常版本");
}

/* 应用一颗的结果：只由 sched_task 调用（发送完成后在锁内 ota_plan_apply）。
 * 结果决定这台设备继续下一颗、暂停后续、还是进复核。 */
static void apply_result(int di, int idx, ota_post_t kind, const fw_ota_res_t *res)
{
    sched_dev_t *d = &s_dev[di];
    fw_module_t mod;
    char note[64];

    st_lock();
    mod = d->p.task[idx].module;
    ota_plan_apply(&d->p, idx, kind, res);
    copy_str(note, sizeof(note), d->p.task[idx].note);
    st_unlock();

    switch (kind) {
    case OTA_POST_OK:
        d->sent_n++;
        ESP_LOGI(TAG, "[%s] %s 设备回 result=0（%.1f s）",
                 devname(d), fw_module_str(mod), res->ms / 1000.0);
        if (ota_plan_next_pending(&d->p, d->next_idx) < 0) {
            finish_sending(di);
        }
        break;

    case OTA_POST_SAME:
        ESP_LOGI(TAG, "[%s] %s 设备回 -5，已是最新", devname(d), fw_module_str(mod));
        /* 特殊版本：设备回 -5 说明镜像已相同、没写 flash 也不会重启；
         * 顺手记下"这份包已在这台设备上生效"，下次进升级页直接跳过，
         * 免得每次进来都重推一遍再收一次 -5。 */
        if (s_run_special &&
            (d->p.mac[0] | d->p.mac[1] | d->p.mac[2] |
             d->p.mac[3] | d->p.mac[4] | d->p.mac[5]) != 0) {
            char now[16];
            char path[FW_STORE_PATH_LEN];
            uint32_t size;
            st_lock();
            copy_str(path, sizeof(path), d->p.task[idx].path);
            size = d->p.task[idx].size;
            st_unlock();
            if (ota_plan_running_ver(d->p.ip, mod, now, sizeof(now)) &&
                path[0] != '\0' &&
                sp_record_note(d->p.mac, mod, path, size, now) != ESP_OK) {
                ESP_LOGW(TAG, "[%s] %s 已刷写记录保存失败", devname(d), fw_module_str(mod));
            }
        }
        if (ota_plan_next_pending(&d->p, d->next_idx) < 0) {
            finish_sending(di);
        }
        break;

    case OTA_POST_CANCELLED:
        ESP_LOGW(TAG, "[%s] %s 发送被取消", devname(d), fw_module_str(mod));
        cancel_rest(di);
        dev_done(di, true);
        break;

    case OTA_POST_FAILED:
    default:
        ESP_LOGE(TAG, "[%s] %s 发送失败：%s",
                 devname(d), fw_module_str(mod), note);
        pause_rest(di, "前序模块失败，已暂停");
        /* 同一台已经发过的颗不再复核：设备这一路已经不稳，别为它再等二十秒。
         * 但也不能抹掉 result=0 的证据，只在结论里注明"没复核"。 */
        st_lock();
        const int n = plan_n(&d->p);
        for (int k = 0; k < n; k++) {
            if (d->p.task[k].st == OTA_T_SUCCESS) {
                copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "result=0，同设备后续失败未复核");
            }
        }
        st_unlock();
        dev_done(di, false);
        break;
    }
}

/* 发送 worker：常驻，阻塞等队列任务，只跑阻塞的 ota_plan_send。
 * 不碰 dev_rest / dev_table / fw_catalog，也不改状态机；
 * 完成的结果放进该设备的结果槽，由 sched_task 统一应用。 */
static void tx_worker_task(void *arg)
{
    (void)arg;
    sched_job_t job;

    for (;;) {
        if (xQueueReceive(s_job_q, &job, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        fw_ota_res_t res;
        memset(&res, 0, sizeof(res));
        res.result = FW_OTA_RESULT_NONE;

        if (s_abort) {
            /* 已取消：排队中的任务不再发起网络请求，直接按取消回报 */
            res.err = FW_OTA_ERR_ABORT;
        } else {
            sched_dev_t *d = &s_dev[job.di];
            const ota_send_req_t req = {
                .ip      = job.ip,
                .module  = job.module,
                .address = job.address,
                .path    = job.path,
                .ota_hdr = job.ota_hdr,
                .idx     = job.idx,
                .prog    = on_prog,
                .ud      = d,
                .abort   = &s_abort,
            };
            ota_plan_send(&req, &res);
        }

        const ota_post_t kind = ota_plan_classify(&res);

        st_lock();
        sched_dev_t *d = &s_dev[job.di];
        d->res       = res;
        d->res_idx   = job.idx;
        d->res_kind  = kind;
        d->res_ready = true;
        s_inflight--;
        st_unlock();
    }
}

/* 特殊版本发送前要关闭固件校验的模块 → /scmDebug 的 addr（与 fw_batch.c 同一张表）：
 * SCM 走调试地址 FW_ADDR_SCM_DBG，DMX/ELV/PANEL（Basic OTA 头都是 DCM）用各自
 * 的 FW_ADDR_*；IOTM 没有 /scmDebug 地址，返回 false 直接跳过这一步。 */
static bool special_verify_addr(fw_module_t m, uint32_t *out)
{
    switch (m) {
    case FW_MOD_SCM:   *out = FW_ADDR_SCM_DBG; return true;
    case FW_MOD_DMX:   *out = FW_ADDR_DMX;     return true;
    case FW_MOD_ELV:   *out = FW_ADDR_ELV;     return true;
    case FW_MOD_PANEL: *out = FW_ADDR_PANEL;   return true;
    default:           return false;
    }
}

/* 调度器派发：给还没在飞的 DEV_SENDING 设备投下一颗 PENDING，
 * 最多同时在飞 SCHED_TX_WORKERS 路（同设备最多一路）。 */
static void dispatch_jobs(void)
{
    for (int i = 0; i < s_run.ndev; i++) {
        st_lock();
        const int inflight = s_inflight;
        st_unlock();
        if (inflight >= SCHED_TX_WORKERS) {
            return;
        }

        sched_dev_t *d = &s_dev[i];
        if (d->st != DEV_SENDING || d->inflight) {
            continue;
        }
        const int idx = ota_plan_next_pending(&d->p, d->next_idx);
        if (idx < 0) {
            finish_sending(i);          /* 这台没待发的了：进复核或收尾 */
            continue;
        }

        sched_job_t job;
        memset(&job, 0, sizeof(job));
        job.di      = i;
        job.idx     = idx;
        job.ip      = d->p.ip;
        job.module  = d->p.task[idx].module;
        job.address = d->p.task[idx].address;
        job.ota_hdr = plan_ota_hdr(&d->p, job.module);
        copy_str(job.path, sizeof(job.path), d->p.task[idx].path);

        /* 特殊版本：每台设备只在首次下发前 POST 一次 /scmDebug 关闭固件校验
         * （payload "ota_ver_verify_en 0"，action 6）。关闭一次后该台所有 DCM
         * 模块（SCM/DMX/ELV/PANEL）都能正常刷写；不能每颗模块都发 —— 重复关闭
         * 会打断设备通信，导致后续升级失败。这一步必须在调度任务里串行做：
         * 发送 worker 是并发的，而 dev_rest 只有一份共享响应缓冲。
         * 关校验失败就不发固件，这颗按失败处理（后续模块被我方暂停）。 */
        if (s_run_special && !d->verify_closed) {
            uint32_t vaddr = 0;
            if (special_verify_addr(job.module, &vaddr)) {
                ESP_LOGI(TAG, "[%s] 特殊版本：先关闭 %s 固件校验（/scmDebug addr=%lu，本台只关一次）",
                         devname(d), fw_module_str(job.module), (unsigned long)vaddr);
                if (dev_rest_disable_ota_verify(job.ip, vaddr) != ESP_OK) {
                    fw_ota_res_t fail;
                    memset(&fail, 0, sizeof(fail));
                    fail.err    = FW_OTA_ERR_PREP;
                    fail.result = FW_OTA_RESULT_NONE;
                    ESP_LOGE(TAG, "[%s] 特殊版本：关闭 %s 固件校验失败，本次不发送",
                             devname(d), fw_module_str(job.module));
                    apply_result(i, idx, OTA_POST_FAILED, &fail);
                    continue;
                }
                d->verify_closed = true;
            } else {
                ESP_LOGI(TAG, "[%s] 特殊版本：%s 没有 /scmDebug 地址，跳过关闭固件校验",
                         devname(d), fw_module_str(job.module));
            }
        }

        st_lock();
        ota_task_t *t = &d->p.task[idx];
        t->st    = OTA_T_SENDING;
        t->sent  = 0;
        t->total = t->size;
        d->p.cur = idx;
        if (d->p.started_ms == 0) {
            d->p.started_ms = now_ms();
        }
        d->p.st      = OTA_PLAN_RUNNING;
        d->inflight  = true;
        d->res_ready = false;
        d->next_idx  = idx + 1;
        s_run.cur    = i;
        s_inflight++;
        st_unlock();

        if (xQueueSend(s_job_q, &job, 0) != pdTRUE) {
            /* 队列满（理论上 s_inflight 已封顶不会发生）：回滚，下一拍再试 */
            st_lock();
            d->inflight = false;
            d->p.task[idx].st = OTA_T_PENDING;
            d->p.cur   = -1;
            d->next_idx = idx;
            s_inflight--;
            s_run.cur = -1;
            st_unlock();
            ESP_LOGW(TAG, "发送队列已满，下一拍重试");
            return;
        }

        ESP_LOGI(TAG, "[%s] %s 开始推送（%.32s）",
                 devname(d), fw_module_str(job.module), job.path);
    }
}

/* 收发送结果：worker 把结果写进设备槽后，这里在调度任务上下文里
 * 逐个 ota_plan_apply 并推进状态机（单写者，不需要在锁里做日志/收尾）。 */
static void handle_completions(void)
{
    for (int i = 0; i < s_run.ndev; i++) {
        sched_dev_t *d = &s_dev[i];
        bool ready;
        int idx = 0;
        ota_post_t kind = OTA_POST_FAILED;
        fw_ota_res_t res;

        st_lock();
        ready = d->res_ready;
        if (ready) {
            idx  = d->res_idx;
            kind = d->res_kind;
            res  = d->res;
            d->res_ready = false;
            d->inflight  = false;
            d->p.cur     = -1;
            /* 并发下 cur 只作"还有一台在发"的提示：指向任一在飞设备 */
            s_run.cur = -1;
            for (int k = 0; k < s_run.ndev; k++) {
                if (s_dev[k].inflight) {
                    s_run.cur = k;
                    break;
                }
            }
        }
        st_unlock();

        if (ready) {
            apply_result(i, idx, kind, &res);
        }
    }
}

/* ---------------- 复核（等重启 → 重连 → 回读版本） ---------------- */

static void verify_finish(int di)
{
    sched_dev_t *d = &s_dev[di];

    st_lock();
    const int n = plan_n(&d->p);
    for (int k = 0; k < n; k++) {
        if (!d->need[k]) {
            continue;
        }
        d->need[k] = false;
        if (s_abort) {
            d->p.task[k].st = OTA_T_CANCELLED;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note), "用户取消，未完成复核");
        } else {
            /* 复核到点仍没成功：一律判失败，按最后观测到的状态写清原因 */
            d->p.task[k].st = OTA_T_FAILED;
            if (d->saw[k]) {
                snprintf(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "复核超时不一致：%.15s / %.15s",
                         d->p.task[k].ver_run, d->target[k]);
            } else if (d->online_seen) {
                snprintf(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "复核超时：设备在线但没读到版本");
            } else {
                copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "复核超时：设备没重新上线");
            }
        }
    }
    st_unlock();

    dev_done(di, s_abort);
}

/* 一轮探测：先确认在线（离线时看重试预算），在线则刷新 controller 三颗，
 * 再把这一轮发过的模块逐个读一遍比对。每次调用只做一轮，不阻塞批量。 */
static bool verify_pass(int di)
{
    sched_dev_t *d = &s_dev[di];
    const uint32_t ip = d->p.ip;
    const uint32_t t  = now_ms();

    if (!ota_plan_online(ip)) {
        const bool over = ((int32_t)(t - d->deadline) >= 0);
        if (!over) {
            /* 离线的重试间隔放宽一点：每次探测都会在 dev_rest 打一条错误日志，
             * 重启中的设备 1.5 s 一敲会刷屏 */
            st_lock();
            d->probe_at = t + VERIFY_OFFLINE_STEP_MS;
            st_unlock();
            ESP_LOGW(TAG, "%s 复核：还没重新上线，%d s 后再探",
                     devname(d), VERIFY_OFFLINE_STEP_MS / 1000);
            return true;
        }
        ESP_LOGW(TAG, "%s 复核超时：设备一直没重新上线", devname(d));
        verify_finish(di);
        return true;
    }

    st_lock();
    const bool refresh = !d->mods_done ||
                         (uint32_t)(now_ms() - d->mods_at) >= VERIFY_MOD_REFRESH_MS;
    d->mods_done   = true;
    d->mods_at     = now_ms();
    d->online_seen = true;
    st_unlock();

    /* controller 三颗的版本：首次上线立刻读一次；未全部确认期间每 5 s 重读，
     * 避免重启后子板还没握手完就读到旧值、之后再也不刷新。 */
    if (refresh) {
        ota_plan_refresh_mods(ip);
    }

    const int nmod = plan_n(&d->p);
    for (int k = 0; k < nmod; k++) {
        if (!d->need[k]) {
            continue;
        }
        char now[16];
        if (!ota_plan_running_ver(ip, d->p.task[k].module, now, sizeof(now))) {
            continue;                   /* 这颗还没读到（刚重启、模组还没握手完） */
        }

        const fw_module_t mod  = d->p.task[k].module;
        const bool        no_target = (d->target[k][0] == '\0');
        /* 文件名推不出版本的特殊包（无目标版本可比）：只要设备重新上线并
         * 读到当前版本就按成功收尾；有目标版本的按数值比对。 */
        const bool        same = no_target ? true : ota_plan_ver_eq(now, d->target[k]);

        st_lock();
        d->saw[k] = true;
        copy_str(d->p.task[k].ver_run, sizeof(d->p.task[k].ver_run), now);
        if (same) {
            d->need[k]      = false;
            d->p.task[k].st = OTA_T_SUCCESS;
            if (no_target) {
                copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "复核：设备已上线（包名无版本号）");
            } else {
                copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                         "复核：版本与目标一致");
            }
        } else {
            /* 读到旧版本不立刻判死：模块写完后设备可能还要整机重启
             * （IOTM 写完要重启，重启窗口内 /device 仍返回旧版本）。
             * 保留 need[k] 与 VERIFYING，下一拍继续重读，直到追平或总预算到点。 */
            d->p.task[k].st = OTA_T_VERIFYING;
            snprintf(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "等待重启后重读：%.15s / %.15s", now, d->target[k]);
        }
        st_unlock();

        if (same) {
            ESP_LOGI(TAG, "[%s] 复核 %s 一致：%s", devname(d), fw_module_str(mod), now);
            /* 特殊版本：复核通过才算真正完成，把这份包与设备复核后的运行版本
             * 记进 NVS —— 下次重新进入升级页时计划据此直接判"已升级过"，
             * 不再重复下发同一颗包（文件读取 + NVS 写不持锁，避免卡住 UI）。 */
            if (s_run_special &&
                (d->p.mac[0] | d->p.mac[1] | d->p.mac[2] |
                 d->p.mac[3] | d->p.mac[4] | d->p.mac[5]) != 0) {
                const esp_err_t rerr = sp_record_note(d->p.mac, mod,
                                                      d->p.task[k].path,
                                                      d->p.task[k].size, now);
                if (rerr != ESP_OK) {
                    ESP_LOGW(TAG, "[%s] %s 已刷写记录保存失败（%s），下次进入可能重刷",
                             devname(d), fw_module_str(mod), esp_err_to_name(rerr));
                }
            }
        } else {
            ESP_LOGW(TAG, "[%s] 复核 %s 暂不一致：设备报 %s，目标 %s（可能仍在重启，继续等待）",
                     devname(d), fw_module_str(mod), now, d->target[k]);
        }
    }

    bool left = false;
    for (int k = 0; k < nmod; k++) {
        if (d->need[k]) {
            left = true;
        }
    }
    if (!left) {
        verify_finish(di);
        return true;
    }

    const uint32_t t2 = now_ms();
    if ((int32_t)(t2 - d->deadline) >= 0) {
        ESP_LOGW(TAG, "%s 复核到点，还有模块没读到版本", devname(d));
        verify_finish(di);
        return true;
    }
    st_lock();
    d->probe_at = t2 + VERIFY_STEP_MS;
    st_unlock();
    return true;
}

/* 推进一台设备的复核：静默期结束 → 开始复核 → 到点探测。
 * 返回 true 表示这一拍确实做了事（网络动作），调用方就不用再等了。 */
static bool verify_step(void)
{
    const uint32_t t = now_ms();

    for (int i = 0; i < s_run.ndev; i++) {
        sched_dev_t *d = &s_dev[i];

        if (d->st == DEV_WAITING) {
            if ((int32_t)(t - d->verify_at) < 0) {
                continue;
            }
            st_lock();
            d->st          = DEV_VERIFYING;
            d->probe_at    = t;
            d->mods_done   = false;
            d->mods_at     = 0;
            d->online_seen = false;
            const int nmod = plan_n(&d->p);
            for (int k = 0; k < nmod; k++) {
                d->need[k] = (d->p.task[k].st == OTA_T_SUCCESS);
                d->saw[k]  = false;
                copy_str(d->target[k], sizeof(d->target[k]), d->p.task[k].ver_target);
                if (d->need[k]) {
                    /* 先挂"校验中"：这几行否则一直绿着，出了问题再变红太突然 */
                    d->p.task[k].st = OTA_T_VERIFYING;
                }
            }
            st_unlock();
            const uint32_t budget = s_run_special ? VERIFY_ALL_MS_SPECIAL : VERIFY_ALL_MS;
            ESP_LOGI(TAG, "%s 复核开始（%d 颗，最多 %u s）",
                     devname(d), d->sent_n, (unsigned)(budget / 1000));
            return true;                /* 下一拍再探，别连着发请求 */
        }

        if (d->st != DEV_VERIFYING) {
            continue;
        }
        if ((int32_t)(t - d->probe_at) < 0) {
            continue;
        }
        return verify_pass(i);
    }
    return false;
}

static bool all_done(void)
{
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_DONE) {
            return false;
        }
    }
    return true;
}

/* ---------------- worker ---------------- */

/* 自动挑设备：所有在线且已识别的（认不出型号就定不了模块表）。
 * 设备表快照 ~5 KB，放 PSRAM，别压在 12 KB 的任务栈上。 */
static int prepare_auto(void)
{
    dev_entry_t *snap = heap_caps_malloc(sizeof(dev_entry_t) * APP_DEV_MAX,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL) {
        snap = malloc(sizeof(dev_entry_t) * APP_DEV_MAX);
    }
    if (snap == NULL) {
        ESP_LOGE(TAG, "设备表快照申请失败，本轮不启动");
        return 0;
    }

    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    int cnt = 0;
    for (int i = 0; i < n && cnt < OTA_SCHED_DEV_MAX; i++) {
        if (!snap[i].used || !snap[i].online || snap[i].ip == 0) {
            continue;
        }
        if (!snap[i].identified) {
            char ipb[16];
            ip_str(ipb, sizeof(ipb), snap[i].ip);
            ESP_LOGI(TAG, "%s 尚未识别，先不入队（识别完成后会自动补入本轮）", ipb);
            continue;
        }
        if (!dev_model_known(snap[i].id.model)) {
            char ipb[16];
            ip_str(ipb, sizeof(ipb), snap[i].ip);
            ESP_LOGW(TAG, "%s 型号 '%s' 不在支持产品列表（ColorScaping/WAC Home/Ventrix），不进自动升级",
                     ipb, snap[i].id.model);
            continue;
        }
        dev_reset(&s_dev[cnt], snap[i].ip, snap[i].mac, NULL);
        cnt++;
    }
    free(snap);
    return cnt;
}

/* 判版一台已经放进 s_dev 的设备：填好计划、统计，返回 true 表示需要升级。
 * 初始批量和中途新接入的设备都走同一个入口，规则只写一份。 */
static bool analyze_slot(int di)
{
    sched_dev_t *d = &s_dev[di];
    ota_plan_status_t tmp;

    st_lock();
    d->st = DEV_ANALYZING;
    st_unlock();

    const esp_err_t err = ota_plan_build(&tmp, d->p.ip, d->product);
    if (err != ESP_OK) {
        st_lock();
        d->p.n = OTA_PLAN_MOD_MAX;
        for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
            d->p.task[k].st = OTA_T_FAILED;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "设备不在表里，判不了版");
        }
        d->p.st = OTA_PLAN_DONE;
        d->st   = DEV_DONE;
        s_run.analyzed++;
        s_run.finished++;
        s_run.dev_bad++;
        st_unlock();
        ESP_LOGE(TAG, "%s 判版失败：%s", devname(d), esp_err_to_name(err));
        return false;
    }

    ota_plan_log(&tmp);

    st_lock();
    d->p    = tmp;
    d->p.st = (tmp.todo > 0) ? OTA_PLAN_RUNNING : OTA_PLAN_DONE;
    d->p.cur = -1;
    d->st    = (tmp.todo > 0) ? DEV_SENDING : DEV_DONE;
    s_run.analyzed++;
    if (tmp.todo == 0) {
        s_run.finished++;
        s_run.uptodate++;
    }
    st_unlock();

    return (tmp.todo > 0);
}

/* 自动模式：把本批开始后才上线/才识别完的设备补进 s_dev 并立刻判版。
 * 设备表快照由调用方传进来（sched_task 里一次性分配，别每次轮询都申请堆）。 */
static int auto_add_devices(dev_entry_t *snap)
{
    if (!s_run_auto || snap == NULL) {
        return 0;
    }

    int added = 0;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);

    for (int i = 0; i < n; i++) {
        if (!snap[i].used || !snap[i].online || !snap[i].identified || snap[i].ip == 0) {
            continue;
        }
        /* 支持产品之外（如 iotGW）不加入升级列表/任务 */
        if (!dev_model_known(snap[i].id.model)) {
            continue;
        }

        st_lock();
        const int cnt = s_run.ndev;
        bool dup = false;
        for (int j = 0; j < cnt; j++) {
            if (s_dev[j].st == DEV_FREE) {
                continue;
            }
            if (s_dev[j].p.ip == snap[i].ip) {
                dup = true;
                break;
            }
            const bool mac_ok = (snap[i].mac[0] | snap[i].mac[1] | snap[i].mac[2] |
                                 snap[i].mac[3] | snap[i].mac[4] | snap[i].mac[5]) != 0;
            if (mac_ok && memcmp(s_dev[j].p.mac, snap[i].mac, 6) == 0) {
                dup = true;
                break;
            }
        }
        st_unlock();
        if (dup) {
            continue;
        }

        if (cnt >= OTA_SCHED_DEV_MAX) {
            static uint32_t s_full_log_ms;
            const uint32_t t = now_ms();
            if ((uint32_t)(t - s_full_log_ms) >= 5000u) {
                s_full_log_ms = t;
                ESP_LOGW(TAG, "本轮已满 %d 台，新接入设备本轮不再加入", OTA_SCHED_DEV_MAX);
            }
            break;
        }

        /* 先在锁内把槽位和 ndev 一起公布：界面这一拍就能看到"准备中"，
         * 不会扫到半截槽位。 */
        st_lock();
        dev_reset(&s_dev[cnt], snap[i].ip, snap[i].mac, NULL);
        s_run.ndev = cnt + 1;
        st_unlock();

        char ipb[16];
        ip_str(ipb, sizeof(ipb), snap[i].ip);
        ESP_LOGI(TAG, "%s 新接入（已识别），加入本轮升级：第 %d 台", ipb, cnt + 1);
        added++;

        (void)analyze_slot(cnt);
    }

    return added;
}

static void sched_task(void *arg)
{
    (void)arg;

    /* ① 判版：先全部判完再动手，避免升到一半才发现后面缺固件（§5.4-1） */
    int run_dev = s_run.ndev;
    if (s_run_auto) {
        run_dev = prepare_auto();
        st_lock();
        s_run.ndev = run_dev;
        st_unlock();
        ESP_LOGI(TAG, "自动选设备：%d 台在线且已识别（上限 %d）", run_dev, OTA_SCHED_DEV_MAX);
    }

    int todo_dev = 0;

    for (int i = 0; i < run_dev; i++) {
        if (s_abort) {
            break;
        }
        if (analyze_slot(i)) {
            todo_dev++;
        }
    }

    st_lock();
    if (s_run.st == OTA_SCHED_ANALYZING) {
        s_run.st = OTA_SCHED_RUNNING;
    }
    st_unlock();

    if (!s_abort && todo_dev > 0) {
        ESP_LOGI(TAG, "开始执行：%d 台需升级 / 共 %d 台（%d 台无需升级），"
                      "最多 %d 路并发发送",
                 todo_dev, run_dev, run_dev - todo_dev, SCHED_TX_WORKERS);
    }

    /* ② 执行：发送交给 worker 池（每台仍逐颗串行），调度任务负责派发、
     *    收结果、推进复核，并轮询等待在飞任务结束。
     *
     * 自动模式下设备是陆续上电的：本批开始后才识别出来的设备，在这里按
     * 设备表快照补进 s_dev 并立刻判版，和初始设备走同一套发送/复核流程，
     * 不需要重启任务，也不需要人工点重试。 */
    dev_entry_t *dsnap = NULL;
    if (s_run_auto) {
        dsnap = heap_caps_malloc(sizeof(dev_entry_t) * APP_DEV_MAX,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (dsnap == NULL) {
            dsnap = malloc(sizeof(dev_entry_t) * APP_DEV_MAX);
        }
        if (dsnap == NULL) {
            ESP_LOGW(TAG, "中途接入轮询缓冲申请失败：只处理启动时已在表的设备");
        }
    }

    uint32_t last_join_ms = 0;
    uint32_t all_done_ms  = 0;
    for (;;) {
        if (s_abort) {
            break;
        }
        const uint32_t t_loop = now_ms();
        if (s_run_auto && dsnap != NULL &&
            (uint32_t)(t_loop - last_join_ms) >= AUTO_JOIN_POLL_MS) {
            last_join_ms = t_loop;
            if (auto_add_devices(dsnap) > 0) {
                all_done_ms = 0;
            }
        }

        handle_completions();
        dispatch_jobs();
        (void)verify_step();

        st_lock();
        const int inflight = s_inflight;
        st_unlock();
        if (inflight == 0 && all_done()) {
            if (s_run_auto && dsnap != NULL) {
                if (auto_add_devices(dsnap) > 0) {
                    all_done_ms = 0;
                    continue;
                }
                const uint32_t t_end = now_ms();
                if (all_done_ms == 0) {
                    all_done_ms = t_end;
                }
                if ((uint32_t)(t_end - all_done_ms) < AUTO_LINGER_MS) {
                    vTaskDelay(pdMS_TO_TICKS(IDLE_TICK_MS));
                    continue;
                }
            }
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(IDLE_TICK_MS));
    }

    /* 取消时等所有在飞发送退出：worker 还在写 s_dev / 回调 on_prog，
     * 不等干净就收尾会与下一次批量撞上。worker 在块边界查 s_abort，
     * 队列里没开跑的任务直接按取消回报。 */
    for (;;) {
        st_lock();
        const int inflight = s_inflight;
        st_unlock();
        if (inflight == 0) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    handle_completions();

    /* ③ 收尾：取消/中断时把没做完的标清楚，别让界面挂着"发送中" */
    for (int i = 0; i < s_run.ndev; i++) {
        sched_dev_t *d = &s_dev[i];
        if (d->st == DEV_DONE) {
            continue;
        }
        if (d->st == DEV_WAITING || d->st == DEV_VERIFYING) {
            verify_finish(i);           /* 内部按 s_abort 标 CANCELLED */
            continue;
        }
        cancel_rest(i);
        dev_done(i, true);
    }

    st_lock();
    s_run.cur = -1;
    s_run.elapsed_ms = (s_run.started_ms != 0) ? (now_ms() - s_run.started_ms) : 0;
    s_run.st = s_abort ? OTA_SCHED_ABORTED : OTA_SCHED_DONE;
    const ota_sched_status_t tot = s_run;
    st_unlock();

    ESP_LOGI(TAG, "批量结束：%d 台（成功 %d / 无需升级 %d / 有失败或未确认 %d），用时 %u s",
             tot.ndev, tot.dev_ok, tot.uptodate, tot.dev_bad,
             (unsigned)(tot.elapsed_ms / 1000));

    s_busy = false;
    free(dsnap);
    vTaskDelete(NULL);
}

/* ---------------- 预览任务 ---------------- */

static void preview_task(void *arg)
{
    (void)arg;

    char prod[FW_STORE_PROD_LEN];
    st_lock();
    const uint32_t ip = s_prev_ip;
    copy_str(prod, sizeof(prod), s_prev_prod);
    st_unlock();

    ota_plan_status_t tmp;
    const bool ok = (ota_plan_build(&tmp, ip, prod) == ESP_OK);
    if (ok) {
        ota_plan_log(&tmp);
    }

    st_lock();
    const int slot = s_prev_slot;
    if (slot >= 0 && slot < s_run.ndev) {
        if (ok) {
            s_dev[slot].p = tmp;
        } else {
            memset(&s_dev[slot].p, 0, sizeof(s_dev[slot].p));
            s_dev[slot].p.ip = ip;
        }
        s_dev[slot].p.st  = OTA_PLAN_DONE;   /* 预览：结论摆出来，不发包 */
        s_dev[slot].p.cur = -1;
        if (s_dev[slot].p.n == 0) {
            s_dev[slot].p.n = 0;
        }
        s_dev[slot].st = DEV_DONE;
        copy_str(s_dev[slot].product, sizeof(s_dev[slot].product), prod);
    } else {
        if (ok) {
            s_prev = tmp;
        } else {
            memset(&s_prev, 0, sizeof(s_prev));
            s_prev.ip = ip;
            s_prev.n  = 0;
        }
        s_prev.st  = OTA_PLAN_DONE;
        s_prev.cur = -1;
    }
    st_unlock();

    s_busy = false;
    vTaskDelete(NULL);
}

/* ---------------- 对外接口 ---------------- */

esp_err_t ota_sched_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
        s_job_q = xQueueCreate(SCHED_TX_WORKERS, sizeof(sched_job_t));
        if (s_job_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
        /* 发送 worker 常驻（不在每批里反复建删），阻塞在队列上 */
        for (int i = 0; i < SCHED_TX_WORKERS; i++) {
            char name[16];
            snprintf(name, sizeof(name), "ota_tx%d", i);
            if (xTaskCreate(tx_worker_task, name, TX_TASK_STACK, NULL,
                            TX_TASK_PRIO, NULL) != pdPASS) {
                ESP_LOGE(TAG, "发送 worker 创建失败（%d/%d）", i + 1, SCHED_TX_WORKERS);
                return ESP_ERR_NO_MEM;
            }
        }
    }

    s_inflight = 0;
    memset(s_dev, 0, sizeof(s_dev));
    memset(&s_prev, 0, sizeof(s_prev));
    s_prev.st = OTA_PLAN_IDLE;
    s_prev.cur = -1;
    s_prev_ip = 0;
    s_prev_prod[0] = '\0';

    memset(&s_run, 0, sizeof(s_run));
    s_run.st  = OTA_SCHED_IDLE;
    s_run.cur = -1;
    s_run_auto = false;
    s_run_special = false;
    return ESP_OK;
}

esp_err_t ota_sched_preview(uint32_t ip, const char *product)
{
    if (s_mtx == NULL || ip == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_busy) {
        return ESP_ERR_INVALID_STATE;
    }

    s_abort = false;
    s_busy  = true;

    st_lock();
    int slot = -1;
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_FREE && s_dev[i].p.ip == ip) {
            slot = i;
            break;
        }
    }
    s_prev_slot = slot;
    s_prev_ip   = ip;
    copy_str(s_prev_prod, sizeof(s_prev_prod), product);

    if (slot >= 0) {
        s_dev[slot].p.st  = OTA_PLAN_ANALYZING;
        s_dev[slot].p.cur = -1;
    } else {
        memset(&s_prev, 0, sizeof(s_prev));
        s_prev.st  = OTA_PLAN_ANALYZING;
        s_prev.ip  = ip;
        s_prev.cur = -1;
        s_prev.n   = 0;
    }
    st_unlock();

    if (xTaskCreate(preview_task, "ota_prev", SCHED_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        st_lock();
        if (slot >= 0) {
            s_dev[slot].p.st = OTA_PLAN_DONE;
        } else {
            s_prev.st = OTA_PLAN_IDLE;
        }
        st_unlock();
        s_busy = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t ota_sched_start(const uint32_t *ips, int n)
{
    if (s_mtx == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_busy) {
        return ESP_ERR_INVALID_STATE;
    }

    int cnt = 0;

    /* 先把台数清零：下面填 s_dev 的过程中界面来读，也不会翻到半截的槽 */
    st_lock();
    s_run.ndev = 0;
    st_unlock();

    if (ips != NULL && n > 0) {
        for (int i = 0; i < n && cnt < OTA_SCHED_DEV_MAX; i++) {
            if (ips[i] == 0) {
                continue;
            }
            dev_entry_t *e = dev_table_find_ip(ips[i]);
            if (e == NULL || !e->used) {
                char ipb[16];
                ip_str(ipb, sizeof(ipb), ips[i]);
                ESP_LOGW(TAG, "跳过 %s：不在设备表里", ipb);
                continue;
            }
            if (!e->identified) {
                char ipb[16];
                ip_str(ipb, sizeof(ipb), ips[i]);
                ESP_LOGW(TAG, "跳过 %s：身份未知，定不了模块表", ipb);
                continue;
            }
            if (!dev_model_known(e->id.model)) {
                char ipb[16];
                ip_str(ipb, sizeof(ipb), ips[i]);
                ESP_LOGW(TAG, "跳过 %s：型号 '%s' 不在支持产品列表，不升级",
                         ipb, e->id.model);
                continue;
            }
            dev_reset(&s_dev[cnt], ips[i], e->mac, NULL);
            cnt++;
        }
        if (cnt == 0) {
            return ESP_ERR_NOT_FOUND;
        }
    }

    st_lock();
    if (cnt == 0) {
        memset(s_dev, 0, sizeof(s_dev));    /* 自动模式：worker 里再填 */
    }
    memset(&s_run, 0, sizeof(s_run));
    s_run.st         = OTA_SCHED_ANALYZING;
    s_run.cur        = -1;
    s_run.ndev       = cnt;
    s_run.started_ms = now_ms();
    st_unlock();

    s_run_auto = (cnt == 0);
    s_run_special = fw_store_is_special();
    s_abort    = false;
    s_busy     = true;

    if (xTaskCreate(sched_task, "ota_sched", SCHED_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
        s_busy = false;
        st_lock();
        s_run.st = OTA_SCHED_IDLE;
        st_unlock();
        return ESP_ERR_NO_MEM;
    }

    if (s_run_auto) {
        ESP_LOGI(TAG, "批量升级启动：设备由扫描结果自动挑选");
    } else {
        ESP_LOGI(TAG, "批量升级启动：%d 台", cnt);
    }
    return ESP_OK;
}

void ota_sched_cancel(void)
{
    if (s_busy) {
        s_abort = true;
        ESP_LOGW(TAG, "请求取消批量升级");
    }
}

bool ota_sched_busy(void)
{
    return s_busy;
}

void ota_sched_status(ota_sched_status_t *out)
{
    if (out == NULL) {
        return;
    }
    st_lock();
    *out = s_run;
    st_unlock();
}

int ota_sched_count(void)
{
    st_lock();
    const int n = s_run.ndev;
    st_unlock();
    return n;
}

bool ota_sched_at(int i, ota_plan_status_t *out)
{
    if (out == NULL) {
        return false;
    }
    bool ok = false;
    st_lock();
    if (i >= 0 && i < s_run.ndev && s_dev[i].st != DEV_FREE) {
        *out = s_dev[i].p;
        ok = true;
    }
    st_unlock();
    return ok;
}

bool ota_sched_by_ip(uint32_t ip, ota_plan_status_t *out)
{
    if (out == NULL || ip == 0) {
        return false;
    }

    bool found = false;
    st_lock();
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_FREE && s_dev[i].p.ip == ip) {
            *out = s_dev[i].p;
            found = true;
            break;
        }
    }
    if (!found && s_prev_ip == ip && s_prev.st != OTA_PLAN_IDLE) {
        *out = s_prev;
        found = true;
    }
    st_unlock();
    return found;
}

bool ota_sched_brief(uint32_t ip, ota_sched_brief_t *out)
{
    if (out == NULL || ip == 0) {
        return false;
    }

    memset(out, 0, sizeof(*out));

    bool found = false;
    st_lock();
    const ota_plan_status_t *p = NULL;
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_FREE && s_dev[i].p.ip == ip) {
            p = &s_dev[i].p;
            break;
        }
    }
    if (p == NULL && s_prev_ip == ip && s_prev.st != OTA_PLAN_IDLE) {
        p = &s_prev;
    }
    if (p != NULL) {
        out->has     = true;
        out->ran     = (p->started_ms != 0);
        out->st      = p->st;
        out->todo    = p->todo;
        out->ok      = p->ok;
        out->failed  = p->failed;
        out->unknown = p->unknown;
        out->blocked = p->blocked;
        /* 计划里"不用升级"的（本来就最新 / 受阻 / 读不到版本）固定有
         * n - todo 颗，它们在下面这套终态表里也各占一个；
         * 相减之后 done_n 就只统计"确实要升级且已经出结论"的颗数。
         * VERIFYING 也算已完成：发完进复核时进度条不能往回缩。 */
        const int nmod = plan_n(p);
        int raw_done = 0;
        for (int k = 0; k < nmod; k++) {
            switch (p->task[k].st) {
            case OTA_T_SUCCESS:
            case OTA_T_SKIPPED_UP_TO_DATE:
            case OTA_T_SKIPPED_NO_PACKAGE:
            case OTA_T_FAILED:
            case OTA_T_UNKNOWN:
            case OTA_T_CANCELLED:
            case OTA_T_PAUSED:
            case OTA_T_VERIFYING:
            case OTA_T_WAITING_REBOOT:
            case OTA_T_BLOCKED_NO_FIRMWARE:
            case OTA_T_BLOCKED_HIGHER_VER:
            case OTA_T_VERSION_UNKNOWN:
            case OTA_T_MANIFEST_NOT_FOUND:
            case OTA_T_BLOCKED_NOT_ADAPTED:
                raw_done++;
                break;
            case OTA_T_SENDING:
                if (p->task[k].total > 0) {
                    uint64_t v = ((uint64_t)p->task[k].sent * 100u) / p->task[k].total;
                    if (v > 99u) {
                        v = 99u;
                    }
                    out->cur_pct = (int)v;
                }
                break;
            default:
                break;
            }
        }
        int done = raw_done - (nmod - p->todo);
        if (done < 0) {
            done = 0;
        }
        if (done > p->todo) {
            done = p->todo;
        }
        out->done_n = done;
        found = true;
    }
    st_unlock();
    return found;
}
