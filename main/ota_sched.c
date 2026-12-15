/**
 * @file  ota_sched.c
 * @brief 多设备升级调度：每台一个队列，全局一个 worker 轮着发
 *
 * §5.6 的流水线在这里落地成"协作式"：
 *   发一颗（阻塞几秒~几十秒）→ 顺手推进一台设备的复核 → 再发下一颗。
 * 所以同一时刻只有一路 POST（并发上限 1），但可以有多台同时处于
 * 等重启 / 等重连 / 回读中。这样既满足第一版的并发约束，又不用为复核
 * 单开任务 —— dev_rest 的响应缓冲只有一份，两个任务同时探设备会互相踩。
 *
 * 判定口径与 Phase 4A 完全一致（真机验证过）：PANEL/ELV/DMX/SCM 写的是各自
 * 的目标芯片、主控不重启，只有 IOTM 写完才整机重启，所以一台设备发完
 * 一轮后统一回读一次，不逐颗等重启。
 *
 * 并发约定：s_dev[] 只有 worker 会写（写的一律进锁，界面快照才是一致的），
 * worker 自己读不加锁；界面/串口读一律加锁。
 */
#include "ota_sched.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"   /* APP_DEV_MAX */
#include "dev_table.h"
#include "fw_ota.h"
#include "fw_store.h"

static const char *TAG = "ota_sched";

/* esp_http_client 的调用链 + dev_rest 的 JSON 处理要几 KB 栈 */
#define SCHED_TASK_STACK    12288
/* 发完到开始问的静默期：设备收到 200 后可能立刻重启，这一刻去问必然失败 */
#define VERIFY_SETTLE_MS     3000
/* 一台设备发完后的统一复核上限（重启 + 五颗读到，DCM 家族要等 controller 握手） */
#define VERIFY_ALL_MS      120000
#define VERIFY_STEP_MS       1500
#define VERIFY_OFFLINE_STEP_MS 3000
#define IDLE_TICK_MS          150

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
    bool     online_seen;
    bool     need[OTA_PLAN_MOD_MAX];
    bool     saw[OTA_PLAN_MOD_MAX];  /* 复核期间确实读到过这颗的版本 */
    char     target[OTA_PLAN_MOD_MAX][16];
} sched_dev_t;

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
static SemaphoreHandle_t  s_mtx   = NULL;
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
    d->p.n   = OTA_PLAN_MOD_MAX;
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
    for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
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
    for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
        if (s_dev[di].p.task[i].st == OTA_T_PENDING) {
            s_dev[di].p.task[i].st = OTA_T_CANCELLED;
            copy_str(s_dev[di].p.task[i].note, sizeof(s_dev[di].p.task[i].note), "用户取消");
        }
    }
    st_unlock();
}

/* 发送阶段结束：要么进复核等待，要么整台就此结束 */
static void finish_sending(int di)
{
    sched_dev_t *d = &s_dev[di];

    if (ota_plan_next_pending(&d->p, 0) >= 0) {
        return;                         /* 还有待发的（不该发生，安全起见） */
    }
    if (d->sent_n == 0) {
        dev_done(di, false);            /* 全是最新 / 全受阻，没什么可复核 */
        return;
    }

    st_lock();
    d->st        = DEV_WAITING;
    d->verify_at = now_ms() + VERIFY_SETTLE_MS;
    d->deadline  = d->verify_at + VERIFY_ALL_MS;
    d->probe_at  = d->verify_at;
    st_unlock();

    ESP_LOGI(TAG, "%s 本台发完 %d 颗，%d s 后复核",
             devname(d), d->sent_n, VERIFY_SETTLE_MS / 1000);
}

/* 发一颗：阻塞几秒到几十秒。回来的结果决定这台要不要继续。 */
static void post_one(int di)
{
    sched_dev_t *d = &s_dev[di];
    const int idx = ota_plan_next_pending(&d->p, d->next_idx);
    if (idx < 0) {
        finish_sending(di);
        return;
    }

    ota_task_t *t = &d->p.task[idx];

    st_lock();
    t->st    = OTA_T_SENDING;
    t->sent  = 0;
    t->total = t->size;
    d->p.cur = idx;
    if (d->p.started_ms == 0) {
        d->p.started_ms = now_ms();
    }
    d->p.st   = OTA_PLAN_RUNNING;
    s_run.cur = di;
    st_unlock();

    d->next_idx = idx + 1;

    ESP_LOGI(TAG, "[%s] %s 开始推送（%.32s）", devname(d), fw_module_str(t->module), t->path);

    ota_send_req_t req = {
        .ip      = d->p.ip,
        .module  = t->module,
        .address = t->address,
        .path    = t->path,
        .idx     = idx,
        .prog    = on_prog,
        .ud      = d,
        .abort   = &s_abort,
    };
    fw_ota_res_t res;
    ota_plan_send(&req, &res);
    const ota_post_t kind = ota_plan_classify(&res);

    st_lock();
    s_run.cur = -1;
    d->p.cur  = -1;
    ota_plan_apply(&d->p, idx, kind, &res);
    st_unlock();

    switch (kind) {
    case OTA_POST_OK:
        d->sent_n++;
        ESP_LOGI(TAG, "[%s] %s 设备回 result=0（%.1f s）",
                 devname(d), fw_module_str(t->module), res.ms / 1000.0);
        if (ota_plan_next_pending(&d->p, d->next_idx) < 0) {
            finish_sending(di);
        }
        break;

    case OTA_POST_SAME:
        ESP_LOGI(TAG, "[%s] %s 设备回 -5，已是最新", devname(d), fw_module_str(t->module));
        if (ota_plan_next_pending(&d->p, d->next_idx) < 0) {
            finish_sending(di);
        }
        break;

    case OTA_POST_CANCELLED:
        ESP_LOGW(TAG, "[%s] %s 发送被取消", devname(d), fw_module_str(t->module));
        cancel_rest(di);
        dev_done(di, true);
        break;

    case OTA_POST_FAILED:
    default:
        ESP_LOGE(TAG, "[%s] %s 发送失败：%s",
                 devname(d), fw_module_str(t->module), t->note);
        pause_rest(di, "前序模块失败，已暂停");
        /* 同一台已经发过的颗不再复核：设备这一路已经不稳，别为它再等两分钟。
         * 但也不能抹掉 result=0 的证据，只在结论里注明"没复核"。 */
        st_lock();
        for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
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

/* ---------------- 复核（等重启 → 重连 → 回读版本） ---------------- */

static void verify_finish(int di)
{
    sched_dev_t *d = &s_dev[di];

    st_lock();
    for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
        if (!d->need[k]) {
            continue;
        }
        d->need[k] = false;
        if (s_abort) {
            d->p.task[k].st = OTA_T_CANCELLED;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note), "用户取消，未完成复核");
        } else if (d->saw[k]) {
            /* 复核到点仍不一致：确实读到过版本但一直没追平 */
            d->p.task[k].st = OTA_T_FAILED;
            snprintf(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "复核超时不一致：%.15s / %.15s",
                     d->p.task[k].ver_run, d->target[k]);
        } else if (d->online_seen) {
            /* 上线了但读不到这颗的版本：result=0 已说明设备收下了，不冤枉成失败 */
            d->p.task[k].st = OTA_T_SUCCESS;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "result=0，复核未读到版本");
        } else {
            d->p.task[k].st = OTA_T_UNKNOWN;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "result=0，复核时没重新上线");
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
    const bool refresh = !d->mods_done;
    d->mods_done   = true;
    d->online_seen = true;
    st_unlock();

    /* controller 三颗的版本一轮只刷一次：每颗要 3 条只读请求，别每行都刷 */
    if (refresh) {
        ota_plan_refresh_mods(ip);
    }

    for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
        if (!d->need[k]) {
            continue;
        }
        char now[16];
        if (!ota_plan_running_ver(ip, d->p.task[k].module, now, sizeof(now))) {
            continue;                   /* 这颗还没读到（刚重启、模组还没握手完） */
        }

        const fw_module_t mod  = d->p.task[k].module;
        const bool        same = ota_plan_ver_eq(now, d->target[k]);

        st_lock();
        d->saw[k] = true;
        copy_str(d->p.task[k].ver_run, sizeof(d->p.task[k].ver_run), now);
        if (same) {
            d->need[k]      = false;
            d->p.task[k].st = OTA_T_SUCCESS;
            copy_str(d->p.task[k].note, sizeof(d->p.task[k].note),
                     "复核：版本与目标一致");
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
        } else {
            ESP_LOGW(TAG, "[%s] 复核 %s 暂不一致：设备报 %s，目标 %s（可能仍在重启，继续等待）",
                     devname(d), fw_module_str(mod), now, d->target[k]);
        }
    }

    bool left = false;
    for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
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
            d->online_seen = false;
            for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
                d->need[k] = (d->p.task[k].st == OTA_T_SUCCESS);
                d->saw[k]  = false;
                copy_str(d->target[k], sizeof(d->target[k]), d->p.task[k].ver_target);
                if (d->need[k]) {
                    /* 先挂"校验中"：这几行否则一直绿着，出了问题再变红太突然 */
                    d->p.task[k].st = OTA_T_VERIFYING;
                }
            }
            st_unlock();
            ESP_LOGI(TAG, "%s 复核开始（%d 颗，最多 %d s）",
                     devname(d), d->sent_n, VERIFY_ALL_MS / 1000);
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

/* 轮询挑一台有 PENDING 的设备（公平：从上次的下一位开始找） */
static int pick_post(int *rr)
{
    for (int k = 0; k < s_run.ndev; k++) {
        const int i = (*rr + k) % s_run.ndev;
        sched_dev_t *d = &s_dev[i];

        if (d->st != DEV_SENDING) {
            continue;
        }
        if (ota_plan_next_pending(&d->p, d->next_idx) < 0) {
            finish_sending(i);          /* 这台没待发的了：进复核或收尾 */
            continue;
        }
        *rr = (i + 1) % s_run.ndev;
        return i;
    }
    return -1;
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
            ESP_LOGW(TAG, "%s 身份未知，跳过（先在设备页识别一次）", ipb);
            continue;
        }
        dev_reset(&s_dev[cnt], snap[i].ip, snap[i].mac, NULL);
        cnt++;
    }
    free(snap);
    return cnt;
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
        sched_dev_t *d = &s_dev[i];
        ota_plan_status_t tmp;

        st_lock();
        d->st = DEV_ANALYZING;
        st_unlock();

        const esp_err_t err = ota_plan_build(&tmp, d->p.ip, d->product);
        if (err != ESP_OK) {
            st_lock();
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
            continue;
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

        if (tmp.todo > 0) {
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
                      "同一时刻只发一路 POST",
                 todo_dev, run_dev, run_dev - todo_dev);
    }

    /* ② 执行：发一颗 → 推一次复核 → 再发；没有可发的就等复核 */
    int rr = 0;
    for (;;) {
        if (s_abort) {
            break;
        }
        (void)verify_step();
        const int di = pick_post(&rr);
        if (di >= 0) {
            post_one(di);
            continue;
        }
        if (all_done()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(IDLE_TICK_MS));
    }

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
            s_dev[slot].p.n = OTA_PLAN_MOD_MAX;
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
    }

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
        s_prev.n   = OTA_PLAN_MOD_MAX;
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
        /* 5 颗里"不用升级"的（本来就最新 / 受阻 / 读不到版本）固定有
         * OTA_PLAN_MOD_MAX - todo 颗，它们在下面这套终态表里也各占一个；
         * 相减之后 done_n 就只统计"确实要升级且已经出结论"的颗数。
         * VERIFYING 也算已完成：发完进复核时进度条不能往回缩。 */
        int raw_done = 0;
        for (int k = 0; k < OTA_PLAN_MOD_MAX; k++) {
            switch (p->task[k].st) {
            case OTA_T_SUCCESS:
            case OTA_T_SKIPPED_UP_TO_DATE:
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
        int done = raw_done - (OTA_PLAN_MOD_MAX - p->todo);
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
