/**
 * @file  fw_batch.c
 * @brief 批量推送实现：单后台任务串行执行 + 状态快照
 */
#include "fw_batch.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR：批量状态放 PSRAM */
#include "esp_log.h"
#include "esp_timer.h"

#include "dev_rest.h"
#include "dev_table.h"
#include "err_log.h"        /* 失败设备与原因落盘到 SD 卡 /sdcard/log */
#include "fw_manifest.h"    /* fw_ver_from_name / fw_ver_to_tuple */
#include "prod_cfg.h"       /* prod_default_ota_hdr：WAC Home HOST → SCM */

static const char *TAG = "fw_batch";

/* esp_http_client 一次 open/write/read 的调用链要几 KB 栈（TLS 也走同一条），
 * 4 KB 会在读响应那一步溢出，给 8 KB。 */
#define BATCH_TASK_STACK   8192

/* 回读确认：Basic OTA 之后设备要重启才跑新镜像，/device 在此之前一直报旧版本，
 * 所以"发完立刻查"必然失败，只能等。
 * 为什么给到 90 s（原来 45 s）：IOTM/SCM 那种十几秒就回来，但 DCM 的 ELV/PANEL
 * 是"设备收完 → 写目标芯片 → 整机重启"，实测从发完到重新上线要 50~60 s，
 * 45 s 的窗口刚好卡在门外，会把一次成功的升级报成"未确认"。 */
#define VERIFY_TIMEOUT_MS  90000
#define VERIFY_STEP_MS     3000

/* "设备在线、但这颗的版本读不到"的宽限期。
 *
 * 不能一读到空就判"跳过"：设备重启时 httpd 先起来，controller 跟外挂模组的
 * 握手要晚几秒。实测 ELV 那台 17:07:17 的 /fixture 已回 200、detail 里没有
 * fwVer，17:07:22（5 s 后）就报 05.84 了。只探一次会把这种"还没好"当成
 * "永远读不到"，界面就挂在 not verified 上。 */
#define VERIFY_NV_GRACE_MS  30000

/* 回读三颗外挂芯片（DMX / ELV / PANEL）的版本走**和设备详情页同一套入口**：
 *   ELV / PANEL → POST /fixture {"action":3,"addr":N} → detail.fwVer
 *   DMX         → POST /dmx     {"action":6}          → fwVer
 * 见 dev_rest_probe_controller_ver()。
 * 不用 /batchOTA：那张 imageVersion 是 IOTM flash 里缓存的镜像表，
 * 出厂设备常常是空对象 {}，反映不了芯片上真正在跑的版本。 */

typedef struct {
    char        path[FW_STORE_PATH_LEN];
    char        name[FW_STORE_NAME_LEN];
    char        expect_ver[16];     /* 期望版本，空 = 不做回读 */
    uint32_t    size;
    fw_module_t module;
    uint32_t    ips[APP_DEV_MAX];
    int         n;
    bool        disable_verify;     /* 特殊版本：发送前关固件校验、不做回读 */
} batch_job_t;

EXT_RAM_BSS_ATTR static fw_batch_status_t s_st;
static batch_job_t       s_job;
static SemaphoreHandle_t s_mtx     = NULL;
static volatile bool     s_abort   = false;
static volatile bool     s_running = false;

/* 把一条失败写进 SD 卡失败日志（异步无阻塞） */
static void batch_log_fail(err_log_stage_t stage, int i,
                           const char *module, const char *reason)
{
    const uint32_t ip = s_job.ips[i];
    uint8_t mac[6] = {0};
    char dev_name[33] = "";
    char model[24] = "";
    const dev_entry_t *e = dev_table_find_ip(ip);
    if (e != NULL && e->used) {
        dev_table_stable_id(e, mac);
        snprintf(dev_name, sizeof(dev_name), "%s", e->hostname);
        dev_model_display(e->id.model, model, sizeof(model));
    }
    err_log_fail(stage, ip, mac, dev_name, model, NULL, module, reason);
}

/* ---------------- 内部工具 ---------------- */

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

/* 进度回调在 fw_ota 的写循环里被调，可能每 4 KB 一次。
 * 只更新当前那台的 sent，不碰别的字段。 */
static void on_prog(void *ud, uint32_t sent, uint32_t total)
{
    int idx = (int)(intptr_t)ud;
    if (idx < 0 || idx >= APP_DEV_MAX) {
        return;
    }
    st_lock();
    s_st.dev[idx].sent  = sent;
    s_st.dev[idx].total = total;
    st_unlock();
}

/* 把 [from, n) 里还停在 WAIT 的标成 ABORT —— 队列已经散了，
 * 不能让界面继续显示"排队中"。 */
static void mark_waiting_aborted(int from)
{
    st_lock();
    for (int i = from; i < s_st.n; i++) {
        if (s_st.dev[i].st == FWQ_WAIT) {
            s_st.dev[i].st = FWQ_ABORT;
            s_st.aborted++;
        }
    }
    st_unlock();
}


/* ---------------- 版本回读 ---------------- */

/* 两边的版本都已经归一成 4 段数字，逐段比 */
static bool dev_ver_equal(const unsigned want[4], const unsigned got[4])
{
    return want[0] == got[0] && want[1] == got[1] &&
           want[2] == got[2] && want[3] == got[3];
}

/* 设备报的 4 字节版本 → 可读串，patch 为 0 时省掉那一段（和清单写法一致） */
static void fmt_dev_ver(char *out, size_t cap, const uint8_t v[4])
{
    if (v[2] != 0) {
        snprintf(out, cap, "%02u.%02u.%02u.%04u",
                 (unsigned)v[0], (unsigned)v[1], (unsigned)v[2], (unsigned)v[3]);
    } else {
        snprintf(out, cap, "%02u.%02u.%04u",
                 (unsigned)v[0], (unsigned)v[1], (unsigned)v[3]);
    }
}

/* 本批里所有"发送成功"的设备标成同一个回读结论 */
static void verify_mark_all(uint8_t verdict, const char *why)
{
    st_lock();
    for (int i = 0; i < s_job.n; i++) {
        if (s_st.dev[i].st == FWQ_OK) {
            s_st.dev[i].verify = verdict;
        }
    }
    st_unlock();
    if (why != NULL) {
        ESP_LOGW(TAG, "跳过回读确认：%s", why);
    }
}

/* 取设备当前跑的某模块版本，写进 out（可读串）和 out_t（归一成四段数字）。
 *   IOTM / SCM        —— /device 的 fwVer / scmVer（4 字节）
 *   DMX / ELV / PANEL —— 和设备详情页同一套：ELV/PANEL 走 /fixture action 3，
 *                        DMX 走 /dmx action 6，读出来是 detail.fwVer 字符串
 * 三次探测的成本：/device 一次（同时用来判断"到底上没上线"），
 * 三颗芯片那个入口内部再串行发 /fixture×2 + /dmx。 */
/* 回读一次的结果 */
typedef enum {
    VER_PROBE_NONE = 0,     /* 没连上 / 还没上线，继续等 */
    VER_PROBE_OK,           /* 读到版本了 */
    VER_PROBE_NO_VALUE,     /* 设备在线，但设备表里没有这个模块的版本 —— 再等也没用 */
} ver_probe_t;

static ver_probe_t probe_module_ver(uint32_t ip, fw_module_t m,
                                    char *out, size_t cap, unsigned out_t[4])
{
    dev_entry_t *e;

    if (m == FW_MOD_DMX || m == FW_MOD_ELV || m == FW_MOD_PANEL) {
        /* 先用 /device 确认设备到底上没上线：重启期间连不上属于"再等一会儿"，
         * 不能当成"读不到版本"直接放弃。 */
        if (dev_rest_probe_device(ip, 0) != ESP_OK) {
            return VER_PROBE_NONE;
        }

        /* 在线，再按详情页那套读一遍三颗芯片（/fixture×2 + /dmx） */
        (void)dev_rest_probe_controller_ver(ip);

        e = dev_table_find_ip(ip);
        if (e == NULL) {
            return VER_PROBE_NONE;
        }
        const char *v = (m == FW_MOD_DMX) ? e->mod_dmx
                        : (m == FW_MOD_ELV) ? e->mod_elv
                                            : e->mod_panel;
        if (v[0] == '\0') {
            /* 设备在线（刚才 /device 通了）但没有这颗的版本：不可能是"等重启"，
             * 直接告诉调用方别等了 */
            return VER_PROBE_NO_VALUE;
        }
        snprintf(out, cap, "%s", v);
        return fw_ver_to_tuple(v, out_t) ? VER_PROBE_OK : VER_PROBE_NO_VALUE;
    }

    if (dev_rest_probe_device(ip, 0) != ESP_OK) {
        return VER_PROBE_NONE;      /* 还没上线，下一轮再看 */
    }
    e = dev_table_find_ip(ip);
    if (e == NULL) {
        return VER_PROBE_NONE;
    }

    const uint8_t *got = (m == FW_MOD_SCM) ? e->scm_ver : e->id.fw_ver;
    if (got[0] == 0 && got[1] == 0 && got[2] == 0 && got[3] == 0) {
        return VER_PROBE_NONE;      /* 设备刚上线还没填？下一轮再看 */
    }
    fmt_dev_ver(out, cap, got);
    for (int i = 0; i < 4; i++) {
        out_t[i] = got[i];
    }
    return VER_PROBE_OK;
}

/**
 * 回读确认：等设备重启上线，用 /device 报的版本和期望值比对。
 *
 * 只对"发送成功"的设备做；IOTM 取 id.fw_ver，SCM 取 scm_ver。
 * DCM 的版本不在 /device 里（每盏灯的 detail.fwVer，要 /fixture 才拿得到），
 * 这条先标 SKIP 并说明，等 DCM 那条链路真跑通再补。
 */
static void verify_devices(void)
{
    unsigned want[4];
    int pending = 0;

    st_lock();
    for (int i = 0; i < s_job.n; i++) {
        if (s_st.dev[i].st == FWQ_OK) {
            s_st.dev[i].verify  = FWQ_VERIFY_NONE;
            s_st.dev[i].ver_now[0] = '\0';
            pending++;
        }
    }
    st_unlock();

    if (pending == 0) {
        return;
    }
    if (!fw_ver_to_tuple(s_job.expect_ver, want)) {
        verify_mark_all(FWQ_VERIFY_SKIP, "不知道这个包的期望版本（文件名里没有版本号）");
        return;
    }
    if (s_job.module == FW_MOD_DCM) {
        verify_mark_all(FWQ_VERIFY_SKIP,
                        "DCM 版本在每盏灯的 detail.fwVer 里（按 Address 分），整机不报");
        return;
    }

    ESP_LOGI(TAG, "回读确认：期望 %s，等设备重启上线（最多 %d s）",
             s_job.expect_ver, VERIFY_TIMEOUT_MS / 1000);

    st_lock();
    s_st.verifying = 1;
    st_unlock();

    const int64_t deadline = esp_timer_get_time() / 1000 + VERIFY_TIMEOUT_MS;

    /* 首次"在线但没版本"的时刻：宽限期从这里起算。0 = 还没出现过。 */
    int64_t nv_first[APP_DEV_MAX]  = {0};
    bool    nv_warned[APP_DEV_MAX] = {false};

    for (;;) {
        for (int i = 0; i < s_job.n; i++) {
            if (pending <= 0) {
                break;
            }

            st_lock();
            const bool need = (s_st.dev[i].st == FWQ_OK &&
                               s_st.dev[i].verify == FWQ_VERIFY_NONE);
            st_unlock();
            if (!need) {
                continue;
            }

            /* 现场问一次设备（比等后台心跳快）：IOTM/SCM 走 /device，
             * DMX/ELV/PANEL 走 /batchOTA action 0 */
            char now[20];
            unsigned got[4];
            const ver_probe_t pr = probe_module_ver(s_job.ips[i], s_job.module,
                                                    now, sizeof(now), got);
            if (pr == VER_PROBE_NONE) {
                continue;               /* 还没上线，下一轮再看 */
            }
            if (pr == VER_PROBE_NO_VALUE) {
                /* 设备在线但这一刻读不到这颗的版本 —— 最常见的不是"模组没插"，
                 * 而是"刚重启、controller 还没跟模组握手完"（200 有了，fwVer 还没填）。
                 * 给它一段宽限期继续问；宽限期满了还是空，才认定真读不到。 */
                const int64_t t = esp_timer_get_time() / 1000;
                if (nv_first[i] == 0) {
                    nv_first[i] = t;
                }
                if (t - nv_first[i] < VERIFY_NV_GRACE_MS) {
                    if (!nv_warned[i]) {
                        nv_warned[i] = true;
                        ESP_LOGW(TAG, "[%d/%d] 设备在线，但这一刻还没读到 %s 的版本"
                                      "（刚重启，模组还没握手完），继续等 %d s",
                                 i + 1, s_job.n, fw_module_str(s_job.module),
                                 VERIFY_NV_GRACE_MS / 1000);
                    }
                    continue;
                }

                st_lock();
                s_st.dev[i].verify = FWQ_VERIFY_SKIP;
                st_unlock();
                pending--;
                ESP_LOGW(TAG, "[%d/%d] 跳过回读：等了 %d s 仍未读到 %s 的版本"
                              "（%s 回 HTTP 200，缺的是版本字段）",
                         i + 1, s_job.n, VERIFY_NV_GRACE_MS / 1000,
                         fw_module_str(s_job.module),
                         (s_job.module == FW_MOD_DMX) ? "/dmx action 6"
                                                      : "/fixture action 3");
                continue;
            }

            bool matched = false;
            st_lock();
            snprintf(s_st.dev[i].ver_now, sizeof(s_st.dev[i].ver_now), "%s", now);
            if (dev_ver_equal(want, got)) {
                s_st.dev[i].verify = FWQ_VERIFY_OK;
                matched = true;
                pending--;
            }
            st_unlock();

            if (matched) {
                ESP_LOGI(TAG, "[%d/%d] 回读一致：设备报 %s", i + 1, s_job.n, now);
            }
        }

        if (pending <= 0 || s_abort || esp_timer_get_time() / 1000 >= deadline) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(VERIFY_STEP_MS));
    }

    /* 收尾：读到过版本但一直不等于期望 → 没生效；在线但读不到版本 → 跳过；
     * 连上线都没有 → 没上线 */
    int ok = 0;
    int bad = 0;
    int off = 0;
    int skip = 0;

    st_lock();
    for (int i = 0; i < s_job.n; i++) {
        if (s_st.dev[i].st != FWQ_OK) {
            continue;
        }
        if (s_st.dev[i].verify == FWQ_VERIFY_NONE) {
            /* 被取消的批次：没等到结论就停了，留 NONE（"未知"），
             * 不能算成"未生效/未上线"—— 那是冤枉设备。 */
            if (s_abort) {
                s_st.dev[i].verify = FWQ_VERIFY_NONE;
            } else if (s_st.dev[i].ver_now[0] != '\0') {
                s_st.dev[i].verify = FWQ_VERIFY_MISMATCH;
            } else if (nv_first[i] != 0) {
                /* 上线过、只是一直没读到这颗的版本 —— 别报成"设备一直没上线" */
                s_st.dev[i].verify = FWQ_VERIFY_SKIP;
            } else {
                s_st.dev[i].verify = FWQ_VERIFY_OFFLINE;
            }
        }
        switch (s_st.dev[i].verify) {
        case FWQ_VERIFY_OK:       ok++;   break;
        case FWQ_VERIFY_MISMATCH: bad++;  break;
        case FWQ_VERIFY_OFFLINE:  off++;  break;
        case FWQ_VERIFY_SKIP:     skip++; break;
        default: break;
        }
    }
    s_st.verifying = 0;
    st_unlock();

    for (int i = 0; i < s_job.n; i++) {
        if (s_st.dev[i].st != FWQ_OK) {
            continue;
        }
        if (s_st.dev[i].verify == FWQ_VERIFY_MISMATCH) {
            ESP_LOGE(TAG, "[%d/%d] 已下发但**未生效**：设备报 %s，期望 %s"
                          "（可能没重启 / 写到了备用槽没切换）",
                     i + 1, s_job.n,
                     s_st.dev[i].ver_now[0] ? s_st.dev[i].ver_now : "?",
                     s_job.expect_ver);
            char why[96];
            snprintf(why, sizeof(why), "复核超时不一致：%.15s / %.15s",
                     s_st.dev[i].ver_now[0] ? s_st.dev[i].ver_now : "?",
                     s_job.expect_ver);
            batch_log_fail(ERR_LOG_STAGE_VERIFY, i,
                           fw_module_str(s_job.module), why);
        } else if (s_st.dev[i].verify == FWQ_VERIFY_OFFLINE) {
            ESP_LOGE(TAG, "[%d/%d] 已下发但**读不到版本**：设备一直没上线"
                          "（重启失败/掉线，稍后手动 dev 确认）", i + 1, s_job.n);
            batch_log_fail(ERR_LOG_STAGE_VERIFY, i,
                           fw_module_str(s_job.module),
                           "复核超时：设备没重新上线");
        }
    }

    ESP_LOGI(TAG, "回读结果：一致 %d，未生效 %d，未上线 %d，跳过 %d",
             ok, bad, off, skip);
}

/* ---------------- 批次任务 ---------------- */

/* 特殊版本：哪些模块需要先关闭固件校验，以及它们在 /scmDebug 里的 addr。
 * 地址表与 fw_ota.h 保持一致（ELV 样例 167772157，SCM 用 Postman 的 67115845）；
 * IOTM 是板载主控，没有 /scmDebug 目标地址，返回 false 表示跳过。 */
static bool verify_disable_addr(fw_module_t m, uint32_t *out)
{
    switch (m) {
    case FW_MOD_SCM:   *out = FW_ADDR_SCM_DBG; return true;
    case FW_MOD_DMX:   *out = FW_ADDR_DMX;     return true;
    case FW_MOD_ELV:   *out = FW_ADDR_ELV;     return true;
    case FW_MOD_PANEL: *out = FW_ADDR_PANEL;   return true;
    default:           return false;
    }
}

static void batch_task(void *arg)
{
    (void)arg;

    for (int i = 0; i < s_job.n; i++) {
        if (s_abort) {
            mark_waiting_aborted(i);
            break;
        }

        st_lock();
        s_st.cur = i;
        s_st.dev[i].st    = FWQ_SENDING;
        s_st.dev[i].sent  = 0;
        s_st.dev[i].total = s_job.size;
        st_unlock();

        /* 特殊版本：先关目标模块的固件校验。失败就不发固件 —— 带着版本校验
         * 刷非预期版本只会被设备拒掉（还会留一条容易误判的失败记录）。 */
        if (s_job.disable_verify) {
            uint32_t vaddr = 0;
            if (verify_disable_addr(s_job.module, &vaddr)) {
                ESP_LOGI(TAG, "[%d/%d] 特殊版本：先关闭 %s 固件校验（/scmDebug addr=%lu）",
                         i + 1, s_job.n, fw_module_str(s_job.module),
                         (unsigned long)vaddr);
                const esp_err_t derr = dev_rest_disable_ota_verify(s_job.ips[i], vaddr);
                if (derr != ESP_OK) {
                    st_lock();
                    s_st.dev[i].st     = FWQ_FAIL;
                    s_st.dev[i].err    = FW_OTA_ERR_PREP;
                    s_st.dev[i].result = FW_OTA_RESULT_NONE;
                    s_st.dev[i].ms     = 0;
                    s_st.fail++;
                    st_unlock();
                    ESP_LOGE(TAG, "[%d/%d] 关闭固件校验失败（%s），本次不发送固件",
                             i + 1, s_job.n, esp_err_to_name(derr));
                    char why[96];
                    snprintf(why, sizeof(why), "特殊版本：关闭固件校验失败（%s）",
                             esp_err_to_name(derr));
                    batch_log_fail(ERR_LOG_STAGE_SEND, i,
                                   fw_module_str(s_job.module), why);
                    continue;
                }
            } else {
                ESP_LOGI(TAG, "[%d/%d] 特殊版本：%s 没有 /scmDebug 地址，跳过关闭固件校验",
                         i + 1, s_job.n, fw_module_str(s_job.module));
            }
        }

        ESP_LOGI(TAG, "[%d/%d] 开始推送", i + 1, s_job.n);

        /* Ventrix 的 DMX 地址不固定，用设备表里 /dmx action 6 读到的值；
         * ColorScaping 保持 fw_ota.h 里的固定 FW_ADDR_DMX（传 0 走默认）。 */
        uint32_t dmx_addr = 0;
        if (s_job.module == FW_MOD_DMX) {
            const dev_entry_t *e = dev_table_find_ip(s_job.ips[i]);
            if (e != NULL && e->model_id == FW_MODEL_VENTRIX) {
                dmx_addr = e->dmx_addr;
            }
        }

        /* Module 头按产品配置取：WAC Home 的 sls_gateway_host → "SCM"，
         * Ventrix 的 DMX → "DCM"；没确认的模块保持 NULL 由 fw_ota 拒绝。 */
        fw_ota_req_t req = {
            .ip      = s_job.ips[i],
            .module  = s_job.module,
            .address = dmx_addr,
            .ota_hdr = prod_default_ota_hdr(s_job.module),
            .path    = s_job.path,
            .prog    = on_prog,
            .ud      = (void *)(intptr_t)i,
            .abort   = &s_abort,
        };

        fw_ota_res_t res;
        (void)fw_ota_run(&req, &res);

        fwq_state_t ns;
        if (res.err == FW_OTA_OK) {
            ns = FWQ_OK;
        } else if (res.err == FW_OTA_ERR_TIMEOUT && res.sent >= res.total) {
            /* 镜像**全发出去了**，只是没等到设备的 200。
             * 这不是失败：DCM 那一路设备收完就闷头写目标芯片、写完直接重启，
             * 根本不回话（实测 ELV 17 KB：推完 20 s 没响应，整机断了近 1 分钟后
             * 带着新版本回来）。这时候判 FAIL 是冤枉它，而回读一问就知道真假。
             * 所以走 FWQ_OK 的后续流程：一样进 verify_devices()，只是 result 是空的。
             * 半路断掉的不会走到这里 —— 那是 FW_OTA_ERR_CONNECT/FILE，照样算失败。 */
            ESP_LOGW(TAG, "[%d/%d] 镜像已发完（%u B）但设备没回响应，改由回读确认",
                     i + 1, s_job.n, (unsigned)res.sent);
            ns = FWQ_OK;
        } else if (res.err == FW_OTA_ERR_DEVICE && res.result == FW_OTA_RESULT_SAME) {
            /* -5 = 与当前镜像相同：设备已经是最新，不是失败。
             * 走这条路径设备不会写 flash、也不会重启，所以后面不用回读。 */
            ns = FWQ_SAME;
        } else if (res.err == FW_OTA_ERR_ABORT) {
            ns = FWQ_ABORT;
        } else {
            ns = FWQ_FAIL;
        }

        st_lock();
        s_st.dev[i].st     = ns;
        s_st.dev[i].err    = res.err;
        s_st.dev[i].result = res.result;
        s_st.dev[i].ms     = res.ms;
        s_st.dev[i].sent   = res.sent;
        s_st.dev[i].total  = res.total;
        if (ns == FWQ_OK) {
            s_st.ok++;
            /* 升级成功 = 模块版本变了，把"已取过版本"标记清掉，
             * 让 poll_identified 下一轮重新问 /batchOTA，详情页才不会是旧版本。 */
            dev_table_invalidate_mod_ver(dev_table_find_ip(s_job.ips[i]));
        } else if (ns == FWQ_SAME) {
            s_st.same++;
        } else if (ns == FWQ_ABORT) {
            s_st.aborted++;
        } else {
            s_st.fail++;
        }
        st_unlock();

        if (ns == FWQ_FAIL) {
            char why[96];
            if (res.err == FW_OTA_ERR_DEVICE) {
                snprintf(why, sizeof(why), "设备拒绝：%s",
                         fw_ota_result_str(res.result));
            } else {
                snprintf(why, sizeof(why), "%s（状态码 %d）",
                         fw_ota_err_str(res.err), res.http_status);
            }
            batch_log_fail(ERR_LOG_STAGE_SEND, i,
                           fw_module_str(s_job.module), why);
        }

        if (ns == FWQ_ABORT) {
            mark_waiting_aborted(i + 1);
            break;
        }
    }

    /* 发送阶段结束。取消过的批次不再回读（设备可能停在半包上，问了也没意义）。 */
    if (!s_abort) {
        verify_devices();
    } else {
        verify_mark_all(FWQ_VERIFY_NONE, NULL);
    }

    st_lock();
    s_st.st  = FW_BATCH_DONE;
    s_st.cur = -1;
    s_st.verifying = 0;
    int v_ok = 0;
    int v_bad = 0;
    int v_off = 0;
    int v_skip = 0;
    for (int i = 0; i < s_st.n; i++) {
        if (s_st.dev[i].st != FWQ_OK) {
            continue;
        }
        switch (s_st.dev[i].verify) {
        case FWQ_VERIFY_OK:       v_ok++;   break;
        case FWQ_VERIFY_MISMATCH: v_bad++;  break;
        case FWQ_VERIFY_OFFLINE:  v_off++;  break;
        case FWQ_VERIFY_SKIP:     v_skip++; break;
        default: break;
        }
    }
    st_unlock();

    ESP_LOGI(TAG, "批次结束：成功 %d，已最新 %d，失败 %d，取消 %d（共 %d）；"
                  "回读一致 %d / 未生效 %d / 未上线 %d / 跳过 %d",
             s_st.ok, s_st.same, s_st.fail, s_st.aborted, s_st.n,
             v_ok, v_bad, v_off, v_skip);

    s_running = false;
    vTaskDelete(NULL);
}

/* ---------------- 对外接口 ---------------- */

esp_err_t fw_batch_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(&s_st, 0, sizeof(s_st));
    s_st.st  = FW_BATCH_IDLE;
    s_st.cur = -1;
    return ESP_OK;
}

static esp_err_t batch_start_ex(const fw_item_t *fw, fw_module_t mod,
                                const uint32_t *ips, int n,
                                const char *expect_ver, bool disable_verify)
{
    if (fw == NULL || ips == NULL || n <= 0 || n > APP_DEV_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_mtx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_job, 0, sizeof(s_job));
    snprintf(s_job.path, sizeof(s_job.path), "%s", fw->path);
    snprintf(s_job.name, sizeof(s_job.name), "%s", fw->name);
    /* 特殊版本不设期望版本：不靠文件名推版本，后面也不做回读确认 */
    if (!disable_verify) {
        if (expect_ver != NULL && expect_ver[0] != '\0') {
            snprintf(s_job.expect_ver, sizeof(s_job.expect_ver), "%s", expect_ver);
        } else if (!fw_ver_from_name(fw->name, s_job.expect_ver, sizeof(s_job.expect_ver))) {
            s_job.expect_ver[0] = '\0';        /* 推不出来就不做回读 */
        }
    }
    s_job.disable_verify = disable_verify;
    s_job.size   = fw->size;
    s_job.module = mod;
    s_job.n      = n;
    for (int i = 0; i < n; i++) {
        s_job.ips[i] = ips[i];
    }

    s_abort = false;

    st_lock();
    memset(&s_st, 0, sizeof(s_st));
    s_st.st      = FW_BATCH_RUNNING;
    s_st.module  = mod;
    s_st.fw_size = fw->size;
    s_st.n       = n;
    s_st.cur     = -1;
    s_st.verifying = 0;
    snprintf(s_st.fw_name, sizeof(s_st.fw_name), "%s", fw->name);
    snprintf(s_st.expect_ver, sizeof(s_st.expect_ver), "%s", s_job.expect_ver);
    for (int i = 0; i < n; i++) {
        s_st.dev[i].ip     = ips[i];
        s_st.dev[i].st     = FWQ_WAIT;
        s_st.dev[i].total  = fw->size;
        s_st.dev[i].result = FW_OTA_RESULT_NONE;
    }
    st_unlock();

    s_running = true;
    if (xTaskCreate(batch_task, "fw_batch", BATCH_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
        s_running = false;
        st_lock();
        s_st.st = FW_BATCH_IDLE;
        st_unlock();
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "批次开始：%s（%u KB）Module=%s  共 %d 台  %s %s",
             s_job.name, (unsigned)(s_job.size / 1024u), fw_module_str(mod), n,
             disable_verify ? "特殊版本（关闭校验、不做回读）" : "期望版本",
             disable_verify ? "" : (s_job.expect_ver[0] ? s_job.expect_ver : "(未知，不做回读)"));
    return ESP_OK;
}

esp_err_t fw_batch_start(const fw_item_t *fw, fw_module_t mod, const uint32_t *ips, int n,
                         const char *expect_ver)
{
    return batch_start_ex(fw, mod, ips, n, expect_ver, false);
}

esp_err_t fw_batch_start_special(const fw_item_t *fw, fw_module_t mod,
                                 const uint32_t *ips, int n)
{
    return batch_start_ex(fw, mod, ips, n, NULL, true);
}

void fw_batch_cancel(void)
{
    if (s_running) {
        s_abort = true;
        ESP_LOGW(TAG, "请求取消正在进行的批次");
    }
}

bool fw_batch_busy(void)
{
    return s_running;
}

void fw_batch_get(fw_batch_status_t *out)
{
    if (out == NULL) {
        return;
    }
    st_lock();
    *out = s_st;
    st_unlock();
}
