/**
 * @file  ota_plan.c
 * @brief 单台设备的自动判版 + 单模块推送 + 版本回读（引擎层）
 *
 * 只走 Basic OTA（POST /ota），不调用 /batchOTA、/updateImage、/scheduleOta。
 * 版本读取沿用已验证的 /device、/dmx action 6、/fixture action 3 三条只读链路。
 *
 * 这里**不起任务、不持队列、不建互斥量**：多台设备的排队与调度在 ota_sched.c。
 * 一个函数只做一件事，调度器才知道"发完这颗该等多久、要不要停下这台"。
 */
#include "ota_plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "dev_model.h"      /* 型号 → 产品 key 的兜底推断 */
#include "dev_rest.h"
#include "dev_table.h"
#include "fw_catalog.h"
#include "fw_md5.h"

static const char *TAG = "ota_plan";

/* ColorScaping controller 固定五模块，顺序即文档 §5.3 表（从外到内）。
 * 其他产品没有确认过顺序与地址，不套用这张表（产品配置与调度引擎分离，§6）。 */
typedef struct {
    fw_module_t module;
    const char *key;        /* 清单/本地目录的模块名；ctrl_panel 与 panel 内部归一 */
} plan_mod_t;

static const plan_mod_t k_cs_order[OTA_PLAN_MOD_MAX] = {
    { FW_MOD_PANEL, "panel" },
    { FW_MOD_ELV,   "elv"   },
    { FW_MOD_DMX,   "dmx"   },
    { FW_MOD_SCM,   "scm"   },
    { FW_MOD_IOTM,  "iotm"  },
};

/* ---------------- 小工具 ---------------- */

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

const char *ota_plan_task_str(ota_task_st_t st)
{
    switch (st) {
    case OTA_T_PENDING:             return "等待调度";
    case OTA_T_READY:               return "可发送";
    case OTA_T_SENDING:             return "发送中";
    case OTA_T_WAITING_REBOOT:      return "等待重启";
    case OTA_T_VERIFYING:           return "回读版本";
    case OTA_T_SUCCESS:             return "成功";
    case OTA_T_SKIPPED_UP_TO_DATE:  return "已是最新";
    case OTA_T_BLOCKED_NO_FIRMWARE: return "缺有效固件";
    case OTA_T_BLOCKED_HIGHER_VER:  return "设备版本更高";
    case OTA_T_VERSION_UNKNOWN:     return "版本未知";
    case OTA_T_MANIFEST_NOT_FOUND:  return "清单无此模块";
    case OTA_T_FAILED:              return "失败";
    case OTA_T_UNKNOWN:             return "结果未知";
    case OTA_T_PAUSED:              return "已暂停";
    case OTA_T_CANCELLED:           return "已取消";
    default:                        return "?";
    }
}

/* ---------------- 版本映射（§5.2 表的第一列） ---------------- */

/* 设备报的 4 字节版本 → 可读串（与 fw_batch 的写法一致：
 * patch 为 0 时省掉那一段，和清单的三段写法对得上）。
 *
 * 先拼进本地 20 字节再显式截断：字段是 uint8_t，%02u 只保证最小宽度，
 * 每段最多 3 位，四段最坏 16 字符 + 结尾 0 = 17，超过调用方的 char[16]。
 * 直接把 cap 传给 snprintf 会被 -Werror=format-truncation 拦下（警告是对的）。 */
static void fmt_dev_ver(char *out, size_t cap, const uint8_t v[4])
{
    if (out == NULL || cap == 0) {
        return;
    }

    char tmp[20];
    if (v[2] != 0) {
        snprintf(tmp, sizeof(tmp), "%02u.%02u.%02u.%04u",
                 (unsigned)v[0], (unsigned)v[1], (unsigned)v[2], (unsigned)v[3]);
    } else {
        snprintf(tmp, sizeof(tmp), "%02u.%02u.%04u",
                 (unsigned)v[0], (unsigned)v[1], (unsigned)v[3]);
    }

    size_t n = strlen(tmp);
    if (n > cap - 1) {
        n = cap - 1;
    }
    memcpy(out, tmp, n);
    out[n] = '\0';
}

static bool ver_bytes_set(const uint8_t v[4])
{
    return v[0] != 0 || v[1] != 0 || v[2] != 0 || v[3] != 0;
}

/**
 * 设备当前运行的某模块版本（可读串）。
 *
 * IOTM / SCM：优先用 /device 的原串（iotmVer / scmVer，显示最准），
 *             设备刚重启、原串还没填时退回解析后的 4 字节；
 *             两者都没有 = 读不到，不能自动决策。
 * DMX / ELV / PANEL：用 dev_rest 读到的 fwVer 原串。
 * 来源与详情页同一套，不重新发 /batchOTA（§4.7 / §5.9）。
 */
static bool running_ver(const dev_entry_t *e, fw_module_t m, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (e == NULL || !e->identified) {
        return false;
    }

    switch (m) {
    case FW_MOD_IOTM:
        if (e->iotm_ver[0] != '\0') {
            copy_str(out, cap, e->iotm_ver);
            return true;
        }
        if (ver_bytes_set(e->id.fw_ver)) {
            fmt_dev_ver(out, cap, e->id.fw_ver);
            return true;
        }
        return false;
    case FW_MOD_SCM:
        if (e->scm_ver_raw[0] != '\0') {
            copy_str(out, cap, e->scm_ver_raw);
            return true;
        }
        if (ver_bytes_set(e->scm_ver)) {
            fmt_dev_ver(out, cap, e->scm_ver);
            return true;
        }
        return false;
    case FW_MOD_DMX:
        if (e->mod_dmx[0] != '\0') {
            copy_str(out, cap, e->mod_dmx);
            return true;
        }
        return false;
    case FW_MOD_ELV:
        if (e->mod_elv[0] != '\0') {
            copy_str(out, cap, e->mod_elv);
            return true;
        }
        return false;
    case FW_MOD_PANEL:
        if (e->mod_panel[0] != '\0') {
            copy_str(out, cap, e->mod_panel);
            return true;
        }
        return false;
    default:
        return false;
    }
}

/* 产品 key：调用方指定优先，否则按设备型号推。
 * WAC Home / Ventrix 的模块映射还没确认（Phase 5），这里只把型号翻成 key，
 * 模块表仍然只用 k_cs_order —— 未知产品在分析阶段会全部落 MANIFEST_NOT_FOUND，
 * 不会拿 ColorScaping 的地址去刷别的产品。 */
static const char *product_of(const dev_entry_t *e, const char *want)
{
    if (want != NULL && want[0] != '\0') {
        return want;
    }
    if (e == NULL) {
        return "";
    }
    switch (e->model_id) {
    case FW_MODEL_CS_XFMR: return "colorscaping";
    case FW_MODEL_VENTRIX: return "ventrix";
    case FW_MODEL_WAC_GW:  return "wachome";      /* 待 Phase 5 确认 */
    default:               return "";
    }
}

/* 两串版本是否相等：按 '.' 分段数值比较（§5.2：不能按字符串排序）。
 * target 解析失败（段数 < 2）时一律不相等 —— 不能拿解析不了的版本当"已是最新"。 */
bool ota_plan_ver_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL || a[0] == '\0' || b[0] == '\0') {
        return false;
    }
    unsigned va[4], vb[4];
    if (!fw_ver_to_tuple(a, va) || !fw_ver_to_tuple(b, vb)) {
        return false;
    }
    return va[0] == vb[0] && va[1] == vb[1] && va[2] == vb[2] && va[3] == vb[3];
}

/* ---------------- 判版（Version Analyzer） ---------------- */

/* 本地这个模块的候选文件里，找一个"版本 = target 且 MD5 有效"的。
 *
 * 为什么不直接挑版本最大的：卡上常留着一旧一新两份同名以外的包（没删），
 * 版本最大那份还可能下了一半 / MD5 不符；先按 target 精确匹配再看校验，
 * 才是文档要求的"版本一致且校验通过才允许进入队列"。 */
static bool pick_local(const fw_cat_entry_t *cat, int n, const char *prod,
                       const char *key, const char *target,
                       ota_task_t *t, char *why, size_t why_cap)
{
    bool have_file = false;
    bool md5_bad   = false;
    bool md5_none  = false;
    bool size_bad  = false;
    char best[16]  = "";

    for (int i = 0; i < n; i++) {
        const fw_cat_entry_t *c = &cat[i];
        /* 产品目录里的条目：只认本产品；卡根/旧目录的散落副本（product 空）
         * 也留着候选 —— 它们没有产品归属，但下面要求版本与 MD5 都和清单一致，
         * 内容对得上才用，刷错产品的风险由 MD5 兜住。 */
        if (c->product[0] != '\0' && strcasecmp(c->product, prod) != 0) {
            continue;
        }
        if (!c->has_file || !fw_store_module_eq(c->module, key)) {
            continue;
        }
        have_file = true;

        char lv[FW_MF_VER_LEN] = "";
        if (c->version[0] != '\0') {
            copy_str(lv, sizeof(lv), c->version);
        } else {
            (void)fw_ver_from_name(c->name, lv, sizeof(lv));
        }
        if (lv[0] != '\0' && (best[0] == '\0' || fw_ver_cmp(lv, best) > 0)) {
            copy_str(best, sizeof(best), lv);
        }

        if (lv[0] == '\0' || target[0] == '\0' || !ota_plan_ver_eq(lv, target)) {
            continue;                   /* 版本对不上，不用看 MD5 */
        }
        if (c->size == 0) {
            size_bad = true;
            continue;
        }
        if (c->md5[0] == '\0') {
            md5_none = true;            /* 清单没给 MD5：算得出摘要也判不了对错 */
            continue;
        }

        uint8_t digest[FW_MD5_LEN];
        char hx[FW_MD5_HEX_LEN];
        if (!fw_md5_file(c->path, digest)) {
            ESP_LOGW(TAG, "%s 读不了，跳过这个候选", c->name);
            continue;
        }
        fw_md5_hex(digest, hx);
        if (strcasecmp(hx, c->md5) != 0) {
            ESP_LOGW(TAG, "%s MD5 不符：实际 %s / 清单 %s", c->name, hx, c->md5);
            md5_bad = true;
            continue;
        }

        /* 命中：版本一致 + MD5 通过 */
        copy_str(t->path, sizeof(t->path), c->path);
        t->size = c->size;
        copy_str(t->ver_local, sizeof(t->ver_local), lv);
        /* 文件名最长 FW_STORE_NAME_LEN，直接塞会超 why 的 64 字节，
         * 限一个明确的上界让编译器能证明不溢出 */
        snprintf(why, why_cap, "本地 %.32s 校验通过", c->name);
        return true;
    }

    if (!have_file) {
        snprintf(why, why_cap, "卡上没有 %s 的固件", key);
    } else if (size_bad) {
        snprintf(why, why_cap, "本地 %s 文件为 0 字节", key);
    } else if (md5_bad) {
        snprintf(why, why_cap, "本地 %s MD5 不符", key);
    } else if (md5_none) {
        snprintf(why, why_cap, "清单没给 %s 的 MD5，无法校验", key);
    } else if (best[0] != '\0') {
        snprintf(why, why_cap, "本地 %s 版本 %s ≠ 目标 %s", key, best, target);
        copy_str(t->ver_local, sizeof(t->ver_local), best);
    } else {
        snprintf(why, why_cap, "本地 %s 版本推不出来", key);
    }
    return false;
}

esp_err_t ota_plan_build(ota_plan_status_t *out, uint32_t ip, const char *product)
{
    if (out == NULL || ip == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ota_plan_status_t st;
    memset(&st, 0, sizeof(st));
    st.st  = OTA_PLAN_ANALYZING;
    st.ip  = ip;
    st.cur = -1;
    st.n   = OTA_PLAN_MOD_MAX;

    dev_entry_t *e = dev_table_find_ip(ip);
    if (e == NULL || !e->used) {
        ESP_LOGE(TAG, "%u.%u.%u.%u 不在设备表里（先扫一次）",
                 (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
                 (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF));
        return ESP_ERR_INVALID_STATE;
    }

    memcpy(st.mac, e->mac, sizeof(st.mac));
    const char *prod = product_of(e, product);
    copy_str(st.product, sizeof(st.product), prod);
    copy_str(st.dev_name, sizeof(st.dev_name), e->hostname);
    if (e->identified) {
        char mname[24];
        dev_model_display(e->id.model, mname, sizeof(mname));
        copy_str(st.model, sizeof(st.model), mname);
    }

    /* 分析前补一次只读版本刷新（§5.1-3：分析要基于设备"当前"运行版本）。
     * 刚发现的设备可能还没轮到 8 s 心跳轮询，表里 mod_* 还是空的，
     * 直接判 VERSION_UNKNOWN 会让现场以为"这个模块读不到版本"。
     * 只读接口，不发任何 OTA 命令（§5.9）。 */
    if (e->identified) {
        (void)dev_rest_probe_device(ip, 0);
        if (e->mod_dmx[0] == '\0' || e->mod_elv[0] == '\0' || e->mod_panel[0] == '\0') {
            (void)dev_rest_probe_controller_ver(ip);
        }
    }

    /* 目录不一定建过：ensure 失败不致命（手拖文件也能凑出计划），
     * 只是没有 target 时所有模块都会落 MANIFEST_NOT_FOUND。 */
    (void)fw_catalog_ensure();
    st.manifest_ok    = fw_catalog_manifest_ok();
    st.manifest_mtime = fw_catalog_manifest_mtime();

    /* 固件目录快照（只取本产品）：几 KB，放堆上；PSRAM 优先，退内部 RAM */
    fw_cat_entry_t *cat = NULL;

    /* 目前只有 ColorScaping 的模块映射/顺序/地址经真机确认（§5.3）。
     * 其他产品（WAC Home / Ventrix）只把型号翻成 key，不能套用这五个地址，
     * 否则会拿 ColorScaping 的 DCM 地址去刷别的产品 —— 比不升级危险得多。 */
    const bool prod_ok = (strcasecmp(prod, "colorscaping") == 0);

    if (prod[0] == '\0' || !prod_ok) {
        for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
            ota_task_t *t = &st.task[i];
            t->module = k_cs_order[i].module;
            t->address = fw_module_ota_addr(t->module);
            t->st = OTA_T_MANIFEST_NOT_FOUND;
            copy_str(t->note, sizeof(t->note),
                     prod[0] == '\0' ? "认不出产品型号，请指定产品参数"
                                     : "该产品的模块映射未确认（Phase 5）");
        }
        ota_plan_recount(&st);
        *out = st;
        return ESP_OK;
    }

    cat = heap_caps_malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cat == NULL) {
        cat = malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX);
    }
    /* 快照取全表（不按产品过滤）：手拖到卡根/旧目录的散落副本 product 为空，
     * 按产品过滤会把它们漏掉，现场就会看到"卡里明明有这个包却判缺固件"。
     * 归属与是否可用由 pick_local 里的"产品目录匹配 + 版本 + MD5"三重条件决定。 */
    const int ncat = (cat != NULL) ? fw_catalog_snapshot(cat, FW_CAT_MAX, NULL) : 0;

    for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
        ota_task_t *t = &st.task[i];
        const char *key = k_cs_order[i].key;
        t->module  = k_cs_order[i].module;
        t->address = fw_module_ota_addr(t->module);

        /* ① 目标版本：清单里的最新版本（在线清单或卡上缓存，二者都算"已知最新"） */
        const bool tgt_ok = fw_catalog_latest_ver(prod, key,
                                                  t->ver_target, sizeof(t->ver_target));
        /* ② 运行版本：读不到 → 不自动下发 */
        char rv[16];
        const bool run_ok = running_ver(e, t->module, rv, sizeof(rv));
        if (run_ok) {
            copy_str(t->ver_run, sizeof(t->ver_run), rv);
        }

        if (!tgt_ok) {
            t->st = OTA_T_MANIFEST_NOT_FOUND;
            copy_str(t->note, sizeof(t->note),
                     st.manifest_ok ? "清单里没有这个产品的这个模块" : "没有可用的固件清单");
            continue;
        }
        if (!run_ok) {
            t->st = OTA_T_VERSION_UNKNOWN;
            copy_str(t->note, sizeof(t->note), "设备没报这个模块的版本，不能自动决策");
            continue;
        }
        unsigned probe[4];
        if (!fw_ver_to_tuple(rv, probe)) {
            t->st = OTA_T_VERSION_UNKNOWN;
            copy_str(t->note, sizeof(t->note), "设备报的版本串解析不了");
            continue;
        }

        const int cmp = fw_ver_cmp(rv, t->ver_target);
        if (cmp == 0) {
            t->st = OTA_T_SKIPPED_UP_TO_DATE;
            copy_str(t->note, sizeof(t->note), "设备已是目标版本，跳过");
            continue;
        }
        if (cmp > 0) {
            t->st = OTA_T_BLOCKED_HIGHER_VER;
            copy_str(t->note, sizeof(t->note), "设备版本高于清单目标，默认不降级");
            continue;
        }

        /* ③ cmp < 0：需要升级，查本地是否真有"目标版本且校验通过"的包 */
        char why[64] = "";
        if (cat == NULL) {
            t->st = OTA_T_BLOCKED_NO_FIRMWARE;
            copy_str(t->note, sizeof(t->note), "固件目录快照申请失败");
        } else if (pick_local(cat, ncat, prod, key, t->ver_target, t, why, sizeof(why))) {
            t->st = OTA_T_PENDING;
            copy_str(t->note, sizeof(t->note), why);
            st.todo++;
        } else {
            t->st = OTA_T_BLOCKED_NO_FIRMWARE;
            copy_str(t->note, sizeof(t->note), why);
        }
    }

    free(cat);
    ota_plan_recount(&st);
    *out = st;
    return ESP_OK;
}

void ota_plan_recount(ota_plan_status_t *st)
{
    if (st == NULL) {
        return;
    }
    int ok = 0, up = 0, blocked = 0, failed = 0, unknown = 0;
    for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
        switch (st->task[i].st) {
        case OTA_T_SUCCESS:             ok++;      break;
        case OTA_T_SKIPPED_UP_TO_DATE:  up++;      break;
        case OTA_T_BLOCKED_NO_FIRMWARE:
        case OTA_T_BLOCKED_HIGHER_VER:
        case OTA_T_VERSION_UNKNOWN:
        case OTA_T_MANIFEST_NOT_FOUND:  blocked++; break;
        case OTA_T_FAILED:              failed++;  break;
        case OTA_T_UNKNOWN:
        case OTA_T_CANCELLED:           unknown++; break;
        default: break;
        }
    }
    st->ok       = ok;
    st->uptodate = up;
    st->blocked  = blocked;
    st->failed   = failed;
    st->unknown  = unknown;
}

int ota_plan_next_pending(const ota_plan_status_t *st, int from)
{
    if (st == NULL) {
        return -1;
    }
    for (int i = (from < 0) ? 0 : from; i < OTA_PLAN_MOD_MAX; i++) {
        if (st->task[i].st == OTA_T_PENDING) {
            return i;
        }
    }
    return -1;
}

void ota_plan_log(const ota_plan_status_t *st)
{
    if (st == NULL) {
        return;
    }

    /* 分析结果一行一条：现场看日志就能对出"为什么这颗不升" */
    ESP_LOGI(TAG, "计划：%s（%s）  %u.%u.%u.%u  产品=%s  清单=%s",
             st->dev_name[0] ? st->dev_name : "?", st->model[0] ? st->model : "?",
             (unsigned)(st->ip & 0xFF), (unsigned)((st->ip >> 8) & 0xFF),
             (unsigned)((st->ip >> 16) & 0xFF), (unsigned)((st->ip >> 24) & 0xFF),
             st->product[0] ? st->product : "-",
             st->manifest_ok ? "可用" : "不可用");
    for (int i = 0; i < OTA_PLAN_MOD_MAX; i++) {
        const ota_task_t *t = &st->task[i];
        ESP_LOGI(TAG, "  %d) %-5s run=%-10s local=%-10s target=%-10s → %s（%s）",
                 i + 1, fw_module_str(t->module),
                 t->ver_run[0] ? t->ver_run : "-",
                 t->ver_local[0] ? t->ver_local : "-",
                 t->ver_target[0] ? t->ver_target : "-",
                 ota_plan_task_str(t->st), t->note);
    }
    ESP_LOGI(TAG, "%s 需要升级 %d 个模块",
             st->dev_name[0] ? st->dev_name : "本设备", st->todo);
}

/* ---------------- 发送（OTA Protocol） ---------------- */

/* fw_ota 的进度回调只有 (ud, sent, total)，调度器还要知道是第几行，
 * 所以在这里加一层跳板把 idx 补进去 —— 直接强转函数指针是未定义行为。 */
typedef struct {
    ota_plan_prog_cb_t cb;
    void              *ud;
    int                idx;
} prog_ctx_t;

static void prog_tramp(void *ud, uint32_t sent, uint32_t total)
{
    prog_ctx_t *c = (prog_ctx_t *)ud;
    if (c != NULL && c->cb != NULL) {
        c->cb(c->ud, c->idx, sent, total);
    }
}

void ota_plan_send(const ota_send_req_t *r, fw_ota_res_t *res)
{
    memset(res, 0, sizeof(*res));
    res->result = FW_OTA_RESULT_NONE;
    if (r == NULL || r->path == NULL || r->path[0] == '\0') {
        res->err = FW_OTA_ERR_ARG;
        return;
    }

    prog_ctx_t ctx = { .cb = r->prog, .ud = r->ud, .idx = r->idx };

    fw_ota_req_t req = {
        .ip      = r->ip,
        .module  = r->module,
        .address = r->address,
        .path    = r->path,
        .prog    = (r->prog != NULL) ? prog_tramp : NULL,
        .ud      = &ctx,
        .abort   = r->abort,
    };
    (void)fw_ota_run(&req, res);
}

ota_post_t ota_plan_classify(const fw_ota_res_t *res)
{
    if (res->err == FW_OTA_OK) {
        return OTA_POST_OK;             /* 设备回 result=0 */
    }
    if (res->err == FW_OTA_ERR_ABORT) {
        return OTA_POST_CANCELLED;
    }
    if (res->err == FW_OTA_ERR_DEVICE && res->result == FW_OTA_RESULT_SAME) {
        return OTA_POST_SAME;           /* result = -5 */
    }
    if (res->err == FW_OTA_ERR_TIMEOUT && res->sent >= res->total && res->total > 0) {
        /* Body 已完整发出，只是没等到响应：DCM 家族收完就写目标芯片并重启，
         * 根本不回话。不能判失败，按"已下发"处理，交给回读给结论（§5.4-6）。 */
        return OTA_POST_OK;
    }
    return OTA_POST_FAILED;
}

void ota_plan_apply(ota_plan_status_t *st, int idx, ota_post_t kind, const fw_ota_res_t *res)
{
    if (st == NULL || idx < 0 || idx >= OTA_PLAN_MOD_MAX) {
        return;
    }
    ota_task_t *t = &st->task[idx];
    t->err    = res->err;
    t->result = res->result;
    t->ms     = res->ms;
    t->sent   = res->sent;
    t->total  = res->total;

    switch (kind) {
    case OTA_POST_OK:
        /* result=0 是这颗写成功的直接证据，不在这里等重启：
         * PANEL/ELV/DMX/SCM 写的是各自的目标芯片、主控压根不重启，
         * 等也等不到；只有最后那颗 IOTM 会整机重启。统一放到这台设备
         * 队列末尾回读一次做最终确认（ota_sched 的复核阶段）。 */
        t->st = OTA_T_SUCCESS;
        if (res->err == FW_OTA_OK) {
            copy_str(t->note, sizeof(t->note), "result=0，待复核");
        } else {
            copy_str(t->note, sizeof(t->note), "已发完但没回响应，待复核");
        }
        break;
    case OTA_POST_SAME:
        /* result = -5：与当前镜像相同。设备不会写 flash、也不会重启，按已最新处理。 */
        t->st = OTA_T_SKIPPED_UP_TO_DATE;
        copy_str(t->note, sizeof(t->note), "设备回 -5：与当前镜像相同");
        break;
    case OTA_POST_CANCELLED:
        t->st = OTA_T_CANCELLED;
        copy_str(t->note, sizeof(t->note), "发送被取消");
        break;
    case OTA_POST_FAILED:
    default:
        t->st = OTA_T_FAILED;
        if (res->err == FW_OTA_ERR_DEVICE) {
            snprintf(t->note, sizeof(t->note), "设备拒绝：%s",
                     fw_ota_result_str(res->result));
        } else {
            snprintf(t->note, sizeof(t->note), "%s（状态码 %d）",
                     fw_ota_err_str(res->err), res->http_status);
        }
        break;
    }
}

/* ---------------- 回读（重启后确认版本） ---------------- */

bool ota_plan_online(uint32_t ip)
{
    return dev_rest_probe_device(ip, 0) == ESP_OK;
}

void ota_plan_refresh_mods(uint32_t ip)
{
    (void)dev_rest_probe_controller_ver(ip);
}

bool ota_plan_running_ver(uint32_t ip, fw_module_t m, char *out, size_t cap)
{
    return running_ver(dev_table_find_ip(ip), m, out, cap);
}
