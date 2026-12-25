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
#include "freertos/idf_additions.h"   /* 保留：其他 IDF 扩展 API 可能用到 */
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR：历史/预览缓冲放 PSRAM */
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"   /* APP_DEV_MAX */
#include "dev_model.h"    /* 型号白名单：非支持产品不进自动升级 */
#include "dev_rest.h"     /* 特殊版本发送前 POST /scmDebug 关闭固件校验 */
#include "dev_table.h"
#include "err_log.h"      /* 失败设备与原因落盘到 SD 卡 /sdcard/log */
#include "prod_cfg.h"     /* 按产品 key 区分 Ventrix / WAC Home（整机重启慢） */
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
 * 正常模式 / 特殊模式 / Ventrix 一律 50 s，不再按产品分档。 */
#define VERIFY_ALL_MS       50000u
/* Ventrix 的 IOTM 写完是整机重启，现场实测 25~35 s 才重新上线，
 * 静默期给 10 s，避免一上来就对重启中的设备发请求。 */
#define VERIFY_SETTLE_MS_VENTRIX  10000u
/* WAC Home 的 linux 写完整机重启，现场实测：发完到换 IP 重新上线约 249 s
 * （其中重启约 60 s，设备表重新识别又要一两分钟）。静默期仍 15 s，总预算
 * 放宽到 360 s —— 覆盖最慢的重新上线 + 重新识别，普通/Ventrix 仍是 50 s。 */
#define VERIFY_SETTLE_MS_WACHOME  15000u
#define VERIFY_ALL_MS_WACHOME     360000u
/* 特殊版本 IOTM 发完先等 10 s 再开始探（整机重启期间 /device 不通）。 */
#define VERIFY_REBOOT_SETTLE_MS 10000u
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

/* 调度槽放 PSRAM：16 槽 × 每槽完整计划（约 4 KB）≈ 64 KB，挪出内部 RAM。
 * 只在 sched_task / 预览任务与界面读快照之间用互斥量保护，不做 DMA。 */
static sched_dev_t       *s_dev = NULL;
EXT_RAM_BSS_ATTR static ota_plan_status_t s_prev; /* 预览槽：界面进页面先摆计划 */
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

/* ---------------- 升级页会话台账 ----------------
 *
 * 现场会在一张升级页上停很久：累计刷上百台，同一时间只插十几台，
 * 升完一台拔下来马上换新设备（DHCP 往往把同一个 IP 立刻分给新设备）。
 * 因此每台设备的结论不能只绑在"当前这一轮的 IP 槽"上：
 *   - 会话台账按稳定身份（MAC/UID）记下每台设备的最终结论；
 *   - 已完成的设备还插着时，界面从台账取结论（不会因新一轮起而变空）；
 *   - 换进来新设备即使拿到旧 IP，也查不到旧设备的计划/台账；
 *   - 累计完成/失败跨轮次保留，拔下设备也不会把"完成"数减回去。
 * 台账只存结论计数（每条约 16 B），256 条 ≈ 4 KB；环形覆盖最旧的记录，
 * 覆盖时累计数不回退（那是本次会话的总产出）。
 */
#define HIST_MAX   256

typedef struct {
    uint8_t  used;
    uint8_t  mac[6];
    uint32_t ip;
    uint8_t  todo;
    uint8_t  ok;
    uint8_t  uptodate;
    uint8_t  blocked;
    uint8_t  failed;
    uint8_t  unknown;
} sched_hist_t;

EXT_RAM_BSS_ATTR static sched_hist_t s_hist[HIST_MAX];
static int          s_hist_next;
static int          s_sess_done;
static int          s_sess_fail;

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

static bool id_nonzero(const uint8_t id[6])
{
    return (id[0] | id[1] | id[2] | id[3] | id[4] | id[5]) != 0;
}

/* 槽位/预览槽里的计划是不是这台当前设备（按稳定身份，不只看 IP）。
 * 旧计划没记身份（全 0）时退回按 IP 匹配，兼容旧路径。 */
static bool plan_matches_dev(const ota_plan_status_t *p, uint32_t ip,
                             const uint8_t cur_id[6], bool has_cur_id)
{
    if (p == NULL || p->ip != ip) {
        return false;
    }
    if (has_cur_id && id_nonzero(p->mac) &&
        memcmp(p->mac, cur_id, 6) != 0) {
        return false;
    }
    return true;
}

/* 取当前设备表里这个 IP 对应的稳定身份（必须在 st_lock 之外调用：
 * dev_table 自己有锁，别和外层调度锁嵌套）。 */
static bool cur_dev_id(uint32_t ip, uint8_t out[6])
{
    memset(out, 0, 6);
    if (ip == 0) {
        return false;
    }
    const dev_entry_t *e = dev_table_find_ip(ip);
    if (e == NULL || !e->used) {
        return false;
    }
    dev_table_stable_id(e, out);
    return id_nonzero(out);
}

/* 以下 hist_* 均要求调用方已持 st_lock。 */
static int hist_find_locked(const uint8_t mac[6], uint32_t ip)
{
    const bool has_id = (mac != NULL) && id_nonzero(mac);
    for (int i = 0; i < HIST_MAX; i++) {
        if (!s_hist[i].used) {
            continue;
        }
        if (has_id) {
            if (memcmp(s_hist[i].mac, mac, 6) == 0) {
                return i;
            }
        } else if (!id_nonzero(s_hist[i].mac) && s_hist[i].ip == ip) {
            return i;
        }
    }
    return -1;
}

/* 结论归类：成功完成 / 失败；受阻（缺固件）等不算完成也不算失败，
 * 留在"待升级"里由现场处理卡上固件。 */
static void hist_classify(const sched_hist_t *h, int *done, int *fail)
{
    if (done != NULL) {
        *done = 0;
    }
    if (fail != NULL) {
        *fail = 0;
    }
    if (h->failed > 0 || h->unknown > 0) {
        if (fail != NULL) {
            *fail = 1;
        }
        return;
    }
    if (h->blocked > 0) {
        return;
    }
    if (h->todo == 0 || h->ok > 0) {
        if (done != NULL) {
            *done = 1;
        }
    }
}

static void hist_store_locked(const ota_plan_status_t *p)
{
    if (p == NULL) {
        return;
    }
    const bool has_id = id_nonzero(p->mac);
    int idx = hist_find_locked(p->mac, p->ip);
    if (idx < 0) {
        idx = s_hist_next;
        s_hist_next = (s_hist_next + 1) % HIST_MAX;
        /* 覆盖最旧记录：累计数不回退，只是之后不能再按身份查它。 */
    } else {
        int od = 0, of = 0;
        hist_classify(&s_hist[idx], &od, &of);
        if (od) {
            s_sess_done--;
        }
        if (of) {
            s_sess_fail--;
        }
    }
    sched_hist_t *h = &s_hist[idx];
    memset(h, 0, sizeof(*h));
    h->used = 1;
    if (has_id) {
        memcpy(h->mac, p->mac, 6);
    }
    h->ip       = p->ip;
    h->todo     = (uint8_t)((p->todo >= 0 && p->todo <= 255) ? p->todo : 0);
    h->ok       = (uint8_t)((p->ok >= 0 && p->ok <= 255) ? p->ok : 0);
    h->uptodate = (uint8_t)((p->uptodate >= 0 && p->uptodate <= 255) ? p->uptodate : 0);
    h->blocked  = (uint8_t)((p->blocked >= 0 && p->blocked <= 255) ? p->blocked : 0);
    h->failed   = (uint8_t)((p->failed >= 0 && p->failed <= 255) ? p->failed : 0);
    h->unknown  = (uint8_t)((p->unknown >= 0 && p->unknown <= 255) ? p->unknown : 0);

    int nd = 0, nf = 0;
    hist_classify(h, &nd, &nf);
    if (nd) {
        s_sess_done++;
    }
    if (nf) {
        s_sess_fail++;
    }
}

static const char *devname(const sched_dev_t *d)
{
    return d->p.dev_name[0] ? d->p.dev_name : "设备";
}

/* 把一条失败写进 SD 卡失败日志（err_log_fail 只做栈上格式化 + 无阻塞入队，
 * 在 st_lock 内调用也不会死锁/拖慢调度）。 */
static void plan_log_fail(err_log_stage_t stage, const ota_plan_status_t *p,
                          const char *module, const char *reason)
{
    err_log_fail(stage, p->ip, p->mac,
                 p->dev_name, p->model, p->product, module, reason);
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

/* 界面显示用的模块名：优先产品配置里的 label（WAC Home 的 SLS Linux 也显示 IOTM） */
static const char *plan_mod_label(const ota_plan_status_t *p, fw_module_t m)
{
    const prod_info_t *pi = prod_by_key(p->product);
    const prod_mod_t *mc = (pi != NULL) ? prod_find_mod(pi, m) : NULL;
    if (mc != NULL && mc->label != NULL && mc->label[0] != '\0') {
        return mc->label;
    }
    return fw_module_str(m);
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
        /* 会话台账按稳定身份记下结论：这一台随后拔掉、或下一轮为别的新设备
         * 重启时，界面/累计数字仍能认出它已经处理过，不会重复升级/归零。 */
        hist_store_locked(&d->p);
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

/* Ventrix / WAC Home 按产品 key 判（prod_by_key 大小写不敏感），不走字符串裸比较 */
static bool dev_is_ventrix(const sched_dev_t *d)
{
    const prod_info_t *pi = prod_by_key(d->product);
    return (pi != NULL && pi->id == PROD_ID_VENTRIX);
}

static bool dev_is_wachome(const sched_dev_t *d)
{
    const prod_info_t *pi = prod_by_key(d->product);
    return (pi != NULL && pi->id == PROD_ID_WACHOME);
}

/* 复核总预算：正常 / 特殊 / Ventrix 统一 50 s；WAC Home 整机重启 + 换 IP
 * 后重新识别很慢，单独放宽到 360 s。deadline 在 finish_sending 里一次性
 * 算好，这里只用于日志，两处必须走同一函数免得显示和实际不一致。 */
static uint32_t verify_budget(const sched_dev_t *d)
{
    return dev_is_wachome(d) ? VERIFY_ALL_MS_WACHOME : VERIFY_ALL_MS;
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
    const bool     iotm    = sent_iotm(d);
    const bool     ventrix = dev_is_ventrix(d);
    const bool     wachome = dev_is_wachome(d);
    const uint32_t settle = wachome              ? VERIFY_SETTLE_MS_WACHOME
                          : (s_run_special && iotm) ? VERIFY_REBOOT_SETTLE_MS
                          : (ventrix && iotm)      ? VERIFY_SETTLE_MS_VENTRIX
                                                   : VERIFY_SETTLE_MS;
    const uint32_t budget = verify_budget(d);
    const uint32_t now    = now_ms();

    st_lock();
    d->st        = DEV_WAITING;
    d->verify_at = now + settle;
    d->deadline  = d->verify_at + budget;
    d->probe_at  = d->verify_at;
    d->mods_at   = 0;
    st_unlock();

    ESP_LOGI(TAG, "%s 本台发完 %d 颗，%u s 后复核（%s，上限 %u s）",
             devname(d), d->sent_n, (unsigned)(settle / 1000),
             wachome       ? "WAC Home：等 linux 整机重启上线并重读版本"
             : s_run_special ? "特殊版本：等设备重启上线并重读版本"
             : ventrix     ? "Ventrix：等 IOTM 重启上线并重读版本"
                           : "正常版本",
             (unsigned)(budget / 1000));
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
        /* OTA_POST_OK 有两种来源：真收到 HTTP 200 {"result":"0"}（FW_OTA_OK），
         * 或镜像发完但等响应超时（FW_OTA_ERR_TIMEOUT，交给复核定论）。
         * 后者绝不能打成"设备回 result=0"——2026-12-24 现场两颗都 30 s 超时
         * 却打印 result=0，掩盖了 IOTM 实际没升级成功。 */
        if (res->err == FW_OTA_OK) {
            ESP_LOGI(TAG, "[%s] %s 设备回 result=0（%.1f s）",
                     devname(d), fw_module_str(mod), res->ms / 1000.0);
        } else {
            ESP_LOGW(TAG, "[%s] %s 镜像已发完但设备没回响应（%.1f s），待复核确认",
                     devname(d), fw_module_str(mod), res->ms / 1000.0);
        }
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
        plan_log_fail(ERR_LOG_STAGE_SEND, &d->p, fw_module_str(mod), note);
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
    if (s_abort) {
        return;                 /* 已取消：不再派发新任务（含 /scmDebug 前置请求） */
    }
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_abort) {
            return;
        }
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
            plan_log_fail(ERR_LOG_STAGE_VERIFY, &d->p,
                          fw_module_str(d->p.task[k].module),
                          d->p.task[k].note);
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

    /* WAC Home 整机重启后会换 IP（现场实测 .62 → .63），设备表会先移出旧
     * 条目、重新识别后再以新 IP 建条目。复核若一直用发包时的旧地址去探，
     * 设备明明已升级成功并换 IP 上线，也会被判"没重新上线"而超时失败
     * （2026-12-22 现场复现）。这里按稳定身份 MAC 从设备表解析当前 IP。 */
    uint32_t ip = d->p.ip;
    if (dev_is_wachome(d) && id_nonzero(d->p.mac)) {
        const dev_entry_t *e = dev_table_find_stable_id(d->p.mac);
        if (e != NULL && e->used && e->ip != 0) {
            if (e->ip != ip) {
                char old_ip[16], new_ip[16];
                ip_str(old_ip, sizeof(old_ip), ip);
                ip_str(new_ip, sizeof(new_ip), e->ip);
                ESP_LOGW(TAG, "%s 复核：IP 漂移 %s → %s，切到新地址继续探",
                         devname(d), old_ip, new_ip);
                st_lock();
                d->p.ip = e->ip;
                st_unlock();
                ip = e->ip;
            }
        } else {
            /* 设备表里还没这个 MAC：整机重启中（旧条目已移出、新的尚未识别）。
             * 不要拿旧 IP 去敲 —— 刷错误日志，且旧 IP 可能已被别的设备占用，
             * 探到也不是本台。等下一拍再查设备表；总预算到点才判超时。 */
            const uint32_t t0   = now_ms();
            const bool     over = ((int32_t)(t0 - d->deadline) >= 0);
            if (!over) {
                st_lock();
                d->probe_at = t0 + VERIFY_OFFLINE_STEP_MS;
                st_unlock();
                ESP_LOGW(TAG, "%s 复核：设备重启中，等待重新识别（%d s 后再查）",
                         devname(d), VERIFY_OFFLINE_STEP_MS / 1000);
                return true;
            }
            ESP_LOGW(TAG, "%s 复核超时：设备一直没重新上线", devname(d));
            verify_finish(di);
            return true;
        }
    }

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
            const uint32_t budget = verify_budget(d);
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
        uint8_t sid[6];
        dev_table_stable_id(&snap[i], sid);

        /* 本次升级页会话已经处理过（成功/失败/缺固件都算有结论）：
         * 不再重复判版/下发。点"重试"时 ota_sched_retry_failed() 会先把
         * 未成功的台账清掉，下一轮这里就会重新带上它们。 */
        st_lock();
        const bool seen = (hist_find_locked(sid, snap[i].ip) >= 0);
        st_unlock();
        if (seen) {
            continue;
        }
        dev_reset(&s_dev[cnt], snap[i].ip, sid, NULL);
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
        ota_plan_recount(&d->p);
        s_run.analyzed++;
        s_run.finished++;
        s_run.dev_bad++;
        hist_store_locked(&d->p);
        st_unlock();
        ESP_LOGE(TAG, "%s 判版失败：%s", devname(d), esp_err_to_name(err));
        plan_log_fail(ERR_LOG_STAGE_ANALYZE, &d->p, "-", "设备不在表里，判不了版");
        return false;
    }

    ota_plan_log(&tmp);

    /* 判版阶段的受阻项（缺有效固件 / 版本未知 / 禁止降级 / 未适配等）同样记进
     * 当天失败日志，现场一眼能看出"为什么这台今天没升成"。 */
    for (int k = 0; k < plan_n(&tmp); k++) {
        const ota_task_t *t = &tmp.task[k];
        switch (t->st) {
        case OTA_T_BLOCKED_NO_FIRMWARE:
        case OTA_T_BLOCKED_HIGHER_VER:
        case OTA_T_BLOCKED_NOT_ADAPTED:
        case OTA_T_VERSION_UNKNOWN:
        case OTA_T_MANIFEST_NOT_FOUND:
            plan_log_fail(ERR_LOG_STAGE_BLOCKED, &tmp,
                          fw_module_str(t->module), t->note);
            break;
        default:
            break;
        }
    }

    st_lock();
    d->p    = tmp;
    /* 自动模式 dev_reset(..., NULL) 时 product 是空的，判版时 ota_plan_build
     * 才按设备型号推断出真实产品。必须回填，否则 dev_is_ventrix() 永远 false，
     * Ventrix 的复核超时分支根本进不去（2026-12-22 现场复现）。 */
    copy_str(d->product, sizeof(d->product), tmp.product);
    d->p.st = (tmp.todo > 0) ? OTA_PLAN_RUNNING : OTA_PLAN_DONE;
    d->p.cur = -1;
    d->st    = (tmp.todo > 0) ? DEV_SENDING : DEV_DONE;
    s_run.analyzed++;
    if (tmp.todo == 0) {
        s_run.finished++;
        s_run.uptodate++;
        hist_store_locked(&d->p);
    }
    st_unlock();

    return (tmp.todo > 0);
}

/* 这个槽对应的旧设备是否还在当前设备表快照里（按稳定身份查，不按 IP：
 * 旧设备拔掉后新设备常立刻拿到同一个 IP）。不在 = 槽可回收给新设备。 */
static bool slot_dev_present_locked(const sched_dev_t *d,
                                    const dev_entry_t *snap, int n)
{
    const bool has_old = id_nonzero(d->p.mac);
    for (int i = 0; i < n; i++) {
        if (!snap[i].used) {
            continue;
        }
        uint8_t sid[6];
        dev_table_stable_id(&snap[i], sid);
        if (has_old && id_nonzero(sid)) {
            if (memcmp(sid, d->p.mac, 6) == 0) {
                return true;
            }
        } else if (!has_old && snap[i].ip == d->p.ip) {
            return true;
        }
    }
    return false;
}

/* 把一个已结束的旧槽还给新设备前，把本轮统计里属于它的那一格扣回：
 * 会话累计（hist）保留不受影响，本轮的 finished/dev_ok 等保持与当前槽一致。 */
static void unaccount_slot_locked(sched_dev_t *d)
{
    if (d->st != DEV_DONE) {
        return;
    }
    if (s_run.finished > 0) {
        s_run.finished--;
    }
    if (s_run.analyzed > 0) {
        s_run.analyzed--;
    }
    if (d->p.st == OTA_PLAN_ABORTED) {
        return;                     /* 取消的台本来就没计入成功/失败 */
    }
    const int todo = d->p.todo;
    const int fail = d->p.failed;
    const int unk  = d->p.unknown;
    if (todo == 0) {
        if (s_run.uptodate > 0) {
            s_run.uptodate--;
        }
    } else if (fail == 0 && unk == 0) {
        if (s_run.dev_ok > 0) {
            s_run.dev_ok--;
        }
    } else if (s_run.dev_bad > 0) {
        s_run.dev_bad--;
    }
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

        uint8_t sid[6];
        dev_table_stable_id(&snap[i], sid);

        st_lock();
        /* 会话里已有结论的设备不再重复入队（包括已拔掉后又被扫描到的旧设备） */
        if (hist_find_locked(sid, snap[i].ip) >= 0) {
            st_unlock();
            continue;
        }

        const int cnt = s_run.ndev;
        bool dup = false;
        for (int j = 0; j < cnt; j++) {
            if (s_dev[j].st == DEV_FREE) {
                continue;
            }
            const bool slot_has_id = id_nonzero(s_dev[j].p.mac);
            const bool new_has_id  = id_nonzero(sid);
            if (slot_has_id && new_has_id) {
                if (memcmp(s_dev[j].p.mac, sid, 6) == 0) {
                    dup = true;
                    break;
                }
            } else if (s_dev[j].p.ip == snap[i].ip) {
                /* 任一侧没有稳定身份时才退回按 IP 判重 */
                dup = true;
                break;
            }
        }
        if (dup) {
            st_unlock();
            continue;
        }

        int target = -1;
        if (cnt < OTA_SCHED_DEV_MAX) {
            target = cnt;
            dev_reset(&s_dev[target], snap[i].ip, sid, NULL);
            s_run.ndev = cnt + 1;
        } else {
            /* 槽满：找一台已经结束、且旧设备已不在设备表里的槽回收给新设备。
             * 长期停留时"升完拔掉 → 插新设备"会持续发生，不能因为旧槽占着
             * 就等整轮收尾才收新设备。 */
            for (int j = 0; j < cnt; j++) {
                if (s_dev[j].st != DEV_DONE) {
                    continue;
                }
                if (slot_dev_present_locked(&s_dev[j], snap, n)) {
                    continue;
                }
                unaccount_slot_locked(&s_dev[j]);
                dev_reset(&s_dev[j], snap[i].ip, sid, NULL);
                target = j;
                break;
            }
            if (target < 0) {
                static uint32_t s_full_log_ms;
                const uint32_t t = now_ms();
                if ((uint32_t)(t - s_full_log_ms) >= 5000u) {
                    s_full_log_ms = t;
                    ESP_LOGW(TAG, "本轮 %d 台都在升级中，新接入设备等下一轮加入",
                             OTA_SCHED_DEV_MAX);
                }
                st_unlock();
                break;
            }
        }
        st_unlock();

        char ipb[16];
        ip_str(ipb, sizeof(ipb), snap[i].ip);
        ESP_LOGI(TAG, "%s 新接入（已识别），加入本轮升级（槽 %d）", ipb, target);
        added++;

        (void)analyze_slot(target);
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
            copy_str(s_dev[slot].product, sizeof(s_dev[slot].product), tmp.product);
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
    if (s_dev == NULL) {
        s_dev = heap_caps_calloc(OTA_SCHED_DEV_MAX, sizeof(sched_dev_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_dev == NULL) {
            s_dev = calloc(OTA_SCHED_DEV_MAX, sizeof(sched_dev_t));
        }
        if (s_dev == NULL) {
            ESP_LOGE(TAG, "调度槽申请失败（%d × %u B）",
                     OTA_SCHED_DEV_MAX, (unsigned)sizeof(sched_dev_t));
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
        s_job_q = xQueueCreate(SCHED_TX_WORKERS, sizeof(sched_job_t));
        if (s_job_q == NULL) {
            return ESP_ERR_NO_MEM;
        }
        /* 发送 worker 常驻（不在每批里反复建删），阻塞在队列上。
         * 栈必须放内部 RAM，不能挪 PSRAM：无 SD 卡时 worker 要 fopen
         * /storage/fw/... 读内部 flash 上的固件，WL_Flash::read 会禁用
         * cache，而 IDF 的 esp_task_stack_is_sane_cache_disabled() 断言
         * 要求此时 SP 不能在 PSRAM，否则直接 panic 重启。 */
        for (int i = 0; i < SCHED_TX_WORKERS; i++) {
            char name[16];
            snprintf(name, sizeof(name), "ota_tx%d", i);
            if (xTaskCreate(tx_worker_task, name, TX_TASK_STACK, NULL,
                            TX_TASK_PRIO, NULL) != pdPASS) {
                ESP_LOGE(TAG, "发送 worker 创建失败（内部 RAM 不足 %d/%d）",
                         i + 1, SCHED_TX_WORKERS);
                return ESP_ERR_NO_MEM;
            }
        }
    }

    s_inflight = 0;
    memset(s_dev, 0, sizeof(sched_dev_t) * OTA_SCHED_DEV_MAX);
    memset(s_hist, 0, sizeof(s_hist));
    s_hist_next = 0;
    s_sess_done = 0;
    s_sess_fail = 0;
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
            uint8_t sid[6];
            dev_table_stable_id(e, sid);
            dev_reset(&s_dev[cnt], ips[i], sid, NULL);
            cnt++;
        }
        if (cnt == 0) {
            return ESP_ERR_NOT_FOUND;
        }
    }

    st_lock();
    if (cnt == 0) {
        memset(s_dev, 0, sizeof(sched_dev_t) * OTA_SCHED_DEV_MAX); /* 自动模式：worker 里再填 */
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

/* 复核阶段（DEV_WAITING / DEV_VERIFYING）允许发现模块的轻量 mDNS 快探继续跑：
 * 设备此时已不在收固件，且整机重启会换 IP，必须靠发现把新 IP 回填设备表，
 * 复核的按 MAC 追 IP 才有目标。仍有任何一台在判版/发送时返回 false，保持
 * 原有限制（不抢设备 httpd）。 */
bool ota_sched_discovery_allowed(void)
{
    if (!s_busy) {
        return true;
    }
    st_lock();
    bool allow = true;
    for (int i = 0; i < s_run.ndev; i++) {
        const dev_st_t st = s_dev[i].st;
        if (st == DEV_QUEUED || st == DEV_ANALYZING || st == DEV_SENDING) {
            allow = false;      /* 还有设备在判版/发送，禁发现抢 httpd */
            break;
        }
    }
    st_unlock();
    return allow;
}

void ota_sched_status(ota_sched_status_t *out)
{
    if (out == NULL) {
        return;
    }
    st_lock();
    *out = s_run;
    out->sess_done = s_sess_done;
    out->sess_fail = s_sess_fail;
    st_unlock();
}

bool ota_sched_push_info(char *fw, size_t fw_cap,
                         char *dev, size_t dev_cap, int *pct)
{
    if (fw != NULL && fw_cap > 0) {
        fw[0] = '\0';
    }
    if (dev != NULL && dev_cap > 0) {
        dev[0] = '\0';
    }
    if (pct != NULL) {
        *pct = 0;
    }
    if (s_dev == NULL) {
        return false;
    }

    bool found = false;
    st_lock();
    for (int i = 0; i < s_run.ndev; i++) {
        const sched_dev_t *d = &s_dev[i];
        if (d->st != DEV_SENDING) {
            continue;
        }
        const int idx = d->p.cur;
        if (idx < 0 || idx >= plan_n(&d->p)) {
            continue;
        }
        const ota_task_t *t = &d->p.task[idx];
        if (t->st != OTA_T_SENDING) {
            continue;
        }
        if (fw != NULL && fw_cap > 0) {
            /* 固件名优先取下发的实际文件名（basename），现场一眼知道在刷哪个包；
             * 路径为空时退回模块显示名（IOTM / SCM / …）。 */
            const char *base = NULL;
            if (t->path[0] != '\0') {
                const char *slash = strrchr(t->path, '/');
                base = (slash != NULL) ? (slash + 1) : t->path;
            }
            if (base != NULL && base[0] != '\0') {
                copy_str(fw, fw_cap, base);
            } else {
                copy_str(fw, fw_cap, plan_mod_label(&d->p, t->module));
            }
        }
        if (dev != NULL && dev_cap > 0) {
            copy_str(dev, dev_cap, d->p.dev_name);
        }
        if (pct != NULL) {
            int v = 0;
            if (t->total > 0) {
                v = (int)(((uint64_t)t->sent * 100u) / t->total);
                if (v > 100) {
                    v = 100;
                }
            }
            *pct = v;
        }
        found = true;
        break;
    }
    st_unlock();
    return found;
}

void ota_sched_session_reset(void)
{
    if (s_mtx == NULL) {
        return;
    }
    if (s_busy) {
        return;                 /* 正在跑的轮次不能被清掉（离开页面会先取消） */
    }
    st_lock();
    memset(s_hist, 0, sizeof(s_hist));
    s_hist_next = 0;
    s_sess_done = 0;
    s_sess_fail = 0;
    memset(s_dev, 0, sizeof(sched_dev_t) * OTA_SCHED_DEV_MAX);
    memset(&s_prev, 0, sizeof(s_prev));
    s_prev.st = OTA_PLAN_IDLE;
    s_prev.cur = -1;
    s_prev_ip = 0;
    s_prev_prod[0] = '\0';
    memset(&s_run, 0, sizeof(s_run));
    s_run.st  = OTA_SCHED_IDLE;
    s_run.cur = -1;
    st_unlock();
}

void ota_sched_retry_failed(void)
{
    if (s_mtx == NULL) {
        return;
    }
    st_lock();
    for (int i = 0; i < HIST_MAX; i++) {
        sched_hist_t *h = &s_hist[i];
        if (!h->used) {
            continue;
        }
        /* 成功的（升级成功 / 本来已最新）保留，避免重试时把升级过的好设备再刷一遍 */
        const bool good = (h->failed == 0 && h->unknown == 0 && h->blocked == 0 &&
                           (h->todo == 0 || h->ok > 0));
        if (good) {
            continue;
        }
        int od = 0, of = 0;
        hist_classify(h, &od, &of);
        if (od && s_sess_done > 0) {
            s_sess_done--;
        }
        if (of && s_sess_fail > 0) {
            s_sess_fail--;
        }
        memset(h, 0, sizeof(*h));
    }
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

    uint8_t cur_id[6] = {0};
    const bool has_cur = cur_dev_id(ip, cur_id);

    bool found = false;
    st_lock();
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_FREE &&
            plan_matches_dev(&s_dev[i].p, ip, cur_id, has_cur)) {
            *out = s_dev[i].p;
            found = true;
            break;
        }
    }
    if (!found && s_prev_ip == ip && s_prev.st != OTA_PLAN_IDLE &&
        plan_matches_dev(&s_prev, ip, cur_id, has_cur)) {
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

    uint8_t cur_id[6] = {0};
    const bool has_cur = cur_dev_id(ip, cur_id);

    bool found = false;
    st_lock();
    const ota_plan_status_t *p = NULL;
    for (int i = 0; i < s_run.ndev; i++) {
        if (s_dev[i].st != DEV_FREE &&
            plan_matches_dev(&s_dev[i].p, ip, cur_id, has_cur)) {
            p = &s_dev[i].p;
            break;
        }
    }
    /* 设备重启换了 IP：设备表已认回新 IP，但本轮计划槽仍记着发包时的旧 IP。
     * 这时按 IP 查不到、历史台账 s_hist 又还没写入（要等复核完成），界面会
     * 短暂掉回普通设备行。按稳定身份（MAC）兜底命中在跑计划，让状态连续地
     * 从 Verifying 过渡到「升级完成」。 */
    if (p == NULL && has_cur) {
        for (int i = 0; i < s_run.ndev; i++) {
            const ota_plan_status_t *cand = &s_dev[i].p;
            if (s_dev[i].st != DEV_FREE && id_nonzero(cand->mac) &&
                memcmp(cand->mac, cur_id, 6) == 0) {
                p = cand;
                break;
            }
        }
    }
    if (p == NULL && s_prev_ip == ip && s_prev.st != OTA_PLAN_IDLE &&
        plan_matches_dev(&s_prev, ip, cur_id, has_cur)) {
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
                    uint64_t v = ((uint64_t)p->task[k].sent * 1000u) / p->task[k].total;
                    if (v > 999u) {
                        v = 999u;
                    }
                    out->cur_permille = (int)v;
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
    } else {
        /* 不在当前轮槽位里：查本次升级页会话台账（已升完还插着、或上一轮
         * 的结论）。按稳定身份查，同 IP 的新设备不会命中旧设备记录。 */
        const int hi = hist_find_locked((has_cur ? cur_id : NULL), ip);
        if (hi >= 0 && s_hist[hi].used) {
            const sched_hist_t *h = &s_hist[hi];
            out->has     = true;
            out->ran     = true;
            out->st      = OTA_PLAN_DONE;
            out->todo    = h->todo;
            out->ok      = h->ok;
            out->blocked = h->blocked;
            out->failed  = h->failed;
            out->unknown = h->unknown;
            out->done_n  = h->todo;
            found = true;
        }
    }
    st_unlock();
    return found;
}
