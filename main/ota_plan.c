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
#include "sp_record.h"      /* 特殊版本：已刷写包记录，避免重复下发 */

static const char *TAG = "ota_plan";

/* 产品模块表 / 升级顺序 / 地址 / 运行版本来源 / Basic OTA 头统一来自 prod_cfg.c
 * （ColorScaping / WAC Home / Ventrix）。这里只负责按产品配置逐颗判版；
 * 未确认通道的模块（prod_mod_t.ota_hdr == NULL 或产品 ota_ready == false）
 * 在计划里固定标 OTA_T_BLOCKED_NOT_ADAPTED，永远不会进 PENDING（文档 §9）。 */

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
    case OTA_T_BLOCKED_NOT_ADAPTED: return "待适配";
    case OTA_T_SKIPPED_NO_PACKAGE:  return "已跳过";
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
static bool running_ver(const dev_entry_t *e, fw_module_t m, int ver_src,
                        char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (e == NULL || !e->identified) {
        return false;
    }

    /* 运行版本来源由产品配置逐模块指定（PROD_VS_*）：Ventrix 的 DCM2/CCT/
     * SENSOR/MOTOR 等还没确认从哪条只读链路回读，ver_src=NONE 一律返回
     * false → 计划标 VERSION_UNKNOWN/待适配，不会瞎判。 */
    switch (ver_src) {
    case PROD_VS_IOTM:
        if (e->iotm_ver[0] != '\0') {
            copy_str(out, cap, e->iotm_ver);
            return true;
        }
        if (ver_bytes_set(e->id.fw_ver)) {
            fmt_dev_ver(out, cap, e->id.fw_ver);
            return true;
        }
        return false;
    case PROD_VS_SCM:
        if (e->scm_ver_raw[0] != '\0') {
            copy_str(out, cap, e->scm_ver_raw);
            return true;
        }
        if (ver_bytes_set(e->scm_ver)) {
            fmt_dev_ver(out, cap, e->scm_ver);
            return true;
        }
        return false;
    case PROD_VS_DMX:
        if (e->mod_dmx[0] != '\0') {
            copy_str(out, cap, e->mod_dmx);
            return true;
        }
        return false;
    case PROD_VS_ELV:
        if (e->mod_elv[0] != '\0') {
            copy_str(out, cap, e->mod_elv);
            return true;
        }
        return false;
    case PROD_VS_PANEL:
        if (e->mod_panel[0] != '\0') {
            copy_str(out, cap, e->mod_panel);
            return true;
        }
        return false;
    case PROD_VS_HOST:
        if (e->host_ver[0] != '\0') {
            copy_str(out, cap, e->host_ver);
            return true;
        }
        return false;
    default:
        (void)m;
        return false;
    }
}

/* 产品 key：调用方指定优先，否则按设备型号推（prod_cfg 的型号映射）。
 * 指定值认工具 key 也认清单 key（colorscaping / wachome / gen3fan / ventrix）。 */
static const char *product_of(const dev_entry_t *e, const char *want)
{
    if (want != NULL && want[0] != '\0') {
        return prod_canon_key(want);
    }
    if (e == NULL) {
        return "";
    }
    const prod_info_t *p = prod_by_model(e->model_id);
    return (p != NULL) ? p->key : "";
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

/* ---------------- 特殊版本：按 TF 卡 /sdcard/special 上的包出计划 ----------------
 *
 * 与正常判版的不同：
 *   1. 不看线上清单：卡上这个模块有包就升，没包就标 SKIPPED_NO_PACKAGE 跳过
 *      （不计入 blocked/failed，界面不会因为它亮橙/红）；
 *   2. 不比对版本：特殊包常与当前版本同号甚至更低，只要卡上有就下发；
 *   3. 但包和设备当前运行固件 MD5 完全相同时跳过：设备接口只报运行版本串，
 *      当前运行固件的 MD5 从卡上清单缓存里"该产品+模块+运行版本"的条目取
 *      （fw_catalog_manifest_md5），和卡上包实算 MD5 比对；查不到就不做这个
 *      判断、照常下发（不能把查不到当作相同）；
 *   4. 发完仍做版本回读：IOTM 推完要等整机重启上线，再按包文件名解析出的
 *      目标版本逐颗比对上报表版本（见 ota_sched.c 复核阶段），全部一致才
 *      判定成功（发送前先发 /scmDebug 关闭目标模块的固件校验）。
 *
 * 挑包规则与界面旧特殊页一致：模块目录命中（2 分）> 文件名前缀命中（1 分），
 * 同分按文件名里的版本取大，再同则取 mtime 新的。带产品目录的包只认本产品，
 * 摊平放在 /sdcard/special/<module>/ 下的包（product 为空）按公共包处理。 */
static const fw_item_t *special_pick(const fw_item_t *items, int n, const char *prod,
                                     const char *key)
{
    int best = -1;
    int best_score = 0;
    char best_ver[16] = "";
    uint32_t best_mtime = 0;

    for (int i = 0; i < n; i++) {
        const fw_item_t *it = &items[i];
        if (it->product[0] != '\0' && strcasecmp(it->product, prod) != 0) {
            continue;
        }
        const int sc = fw_store_module_score(it, key);
        if (sc == 0) {
            continue;
        }
        char ver[16] = "";
        (void)fw_ver_from_name(it->name, ver, sizeof(ver));

        bool take = false;
        if (sc != best_score) {
            take = (sc > best_score);
        } else if (best < 0) {
            take = true;
        } else {
            const int vc = (ver[0] != '\0' && best_ver[0] != '\0')
                               ? fw_ver_cmp(ver, best_ver)
                               : ((ver[0] != '\0') ? 1 : 0);
            if (vc != 0) {
                take = (vc > 0);
            } else if (it->mtime != best_mtime) {
                take = (it->mtime > best_mtime);
            }
        }
        if (!take) {
            continue;
        }
        best = i;
        best_score = sc;
        best_mtime = it->mtime;
        copy_str(best_ver, sizeof(best_ver), ver);
    }
    return (best >= 0) ? &items[best] : NULL;
}

static void ota_plan_special_build(ota_plan_status_t *st, const dev_entry_t *e,
                                   const prod_info_t *pi,
                                   const prod_mod_t *const *order, int nmod)
{
    fw_item_t *items = heap_caps_malloc(sizeof(fw_item_t) * FW_STORE_MAX,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (items == NULL) {
        items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    }
    if (items == NULL) {
        ESP_LOGE(TAG, "特殊版本：固件列表快照申请失败");
    }
    const int n = (items != NULL) ? fw_store_snapshot(items, FW_STORE_MAX) : 0;
    const bool adapted = pi->ota_ready;

    for (int i = 0; i < nmod; i++) {
        const prod_mod_t *m = order[i];
        ota_task_t *t = &st->task[i];
        const bool vt_dmx = (pi->id == PROD_ID_VENTRIX && m->mod == FW_MOD_DMX);
        t->module  = m->mod;
        t->address = vt_dmx ? e->dmx_addr
                            : ((m->ota_addr != 0) ? m->ota_addr
                                                  : fw_module_ota_addr(m->mod));

        /* Ventrix 没读到动态 DMX 地址：这颗直接跳过，不影响 SCM / IOTM */
        if (vt_dmx && t->address == 0) {
            t->st = OTA_T_SKIPPED_NO_PACKAGE;
            copy_str(t->note, sizeof(t->note), "设备没报 DMX 地址，跳过");
            ESP_LOGI(TAG, "特殊版本：设备没报 Ventrix DMX 地址，跳过该模块");
            continue;
        }
        if (!adapted || m->ota_hdr == NULL || m->ota_hdr[0] == '\0') {
            t->st = OTA_T_SKIPPED_NO_PACKAGE;
            copy_str(t->note, sizeof(t->note), "特殊版本只支持已适配产品/模块，跳过");
            continue;
        }
        const fw_item_t *it = (n > 0) ? special_pick(items, n, st->product, m->key) : NULL;
        if (it == NULL) {
            t->st = OTA_T_SKIPPED_NO_PACKAGE;
            snprintf(t->note, sizeof(t->note), "卡上无 %s 的固件，跳过", m->key);
            continue;
        }

        char fver[16] = "";
        (void)fw_ver_from_name(it->name, fver, sizeof(fver));

        /* 设备当前运行版本顺便记下来（只读表/缓存，不额外发请求）；能读到就
         * 借清单缓存里该版本的 MD5 判断"卡上这颗包是不是就是设备正在跑的那份"，
         * 是就直接跳过不刷。查不到参照（没清单/清单没这版本）照常下发。 */
        char run_ver[16] = "";
        if (running_ver(e, m->mod, m->ver_src, run_ver, sizeof(run_ver)) && run_ver[0] != '\0') {
            copy_str(t->ver_run, sizeof(t->ver_run), run_ver);

            /* 本工具此前已给这台设备刷过同内容包并复核成功（设备当前仍报
             * 当时的版本）：直接判已完成，不再重复下发。包换了（MD5 变）或
             * 设备被刷成别的版本（运行版本变）都会不命中，照常走后面的判断。 */
            if (sp_record_is_done(e->mac, m->mod, it->path, it->size, run_ver)) {
                copy_str(t->ver_local, sizeof(t->ver_local), fver);
                copy_str(t->ver_target, sizeof(t->ver_target), fver);
                t->st = OTA_T_SKIPPED_UP_TO_DATE;
                copy_str(t->note, sizeof(t->note), "已升级过该包，跳过");
                ESP_LOGI(TAG, "特殊版本：%s 的包此前已刷写过（设备版本仍为 %s），跳过",
                         fw_module_str(m->mod), run_ver);
                continue;
            }

            char run_md5[FW_MF_MD5_LEN] = "";
            uint8_t digest[FW_MD5_LEN];
            char hex[FW_MD5_HEX_LEN];
            if (fw_catalog_manifest_md5(pi->manifest_key, m->key, run_ver,
                                        run_md5, sizeof(run_md5)) &&
                fw_md5_file(it->path, digest)) {
                fw_md5_hex(digest, hex);
                if (strcasecmp(hex, run_md5) == 0) {
                    copy_str(t->ver_local, sizeof(t->ver_local), fver);
                    t->st = OTA_T_SKIPPED_UP_TO_DATE;
                    copy_str(t->note, sizeof(t->note), "与当前运行固件 MD5 相同，跳过");
                    ESP_LOGI(TAG, "特殊版本：%s 的包与设备当前运行固件 MD5 相同（%.8s…），跳过",
                             fw_module_str(m->mod), hex);
                    continue;
                }
            }
        }

        copy_str(t->path, sizeof(t->path), it->path);
        t->size = it->size;
        copy_str(t->ver_local, sizeof(t->ver_local), fver);
        copy_str(t->ver_target, sizeof(t->ver_target), fver);
        t->st = OTA_T_PENDING;
        snprintf(t->note, sizeof(t->note), "特殊版本：%.20s（%u KB）",
                 it->name, (unsigned)((it->size + 1023u) / 1024u));
        st->todo++;
    }

    free(items);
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
    st.n   = 0;

    dev_entry_t *e = dev_table_find_ip(ip);
    if (e == NULL || !e->used) {
        ESP_LOGE(TAG, "%u.%u.%u.%u 不在设备表里（先扫一次）",
                 (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
                 (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF));
        return ESP_ERR_INVALID_STATE;
    }

    dev_table_stable_id(e, st.mac);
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
        const bool need_cs = (e->model_id == FW_MODEL_CS_XFMR) &&
                             (e->mod_dmx[0] == '\0' || e->mod_elv[0] == '\0' ||
                              e->mod_panel[0] == '\0');
        /* Ventrix 只敲 /dmx action 6：读 DMX 版本 + 动态 addr（没插模块时读不到） */
        const bool need_vt = (e->model_id == FW_MODEL_VENTRIX) &&
                             (e->mod_dmx[0] == '\0' || e->dmx_addr == 0);
        if (need_cs || need_vt) {
            (void)dev_rest_probe_controller_ver(ip);
        }
    }

    /* 特殊版本不依赖清单（卡上 /sdcard/special 有包就升、没包就跳过），
     * 只需要设备身份信息；正常版本才去建清单目录索引。 */
    if (!fw_store_is_special()) {
        /* 目录不一定建过：ensure 失败不致命（手拖文件也能凑出计划），
         * 只是没有 target 时所有模块都会落 MANIFEST_NOT_FOUND。 */
        (void)fw_catalog_ensure();
        st.manifest_ok    = fw_catalog_manifest_ok();
        st.manifest_mtime = fw_catalog_manifest_mtime();
    }

    /* 产品配置（prod_cfg.c）：认不出的产品不套用任何模块表/地址，
     * 免得拿 ColorScaping 的 DCM 地址去刷别的产品 —— 比不升级危险得多。 */
    const prod_info_t *pi = prod_by_key(prod);
    if (pi == NULL) {
        st.n = 0;
        ota_plan_recount(&st);
        *out = st;
        return ESP_OK;
    }

    const prod_mod_t *order[OTA_PLAN_MOD_MAX];
    const int nmod = prod_plan_order(pi, order, OTA_PLAN_MOD_MAX);
    st.n = nmod;

    /* 特殊版本：固件只来自 TF 卡 /sdcard/special，不按版本判目标，只看卡上有没有包 */
    if (fw_store_is_special()) {
        ota_plan_special_build(&st, e, pi, order, nmod);
        ota_plan_recount(&st);
        *out = st;
        return ESP_OK;
    }

    /* 固件目录快照（全表）：几 KB，放堆上；PSRAM 优先，退内部 RAM */
    fw_cat_entry_t *cat = NULL;
    cat = heap_caps_malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX,
                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cat == NULL) {
        cat = malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX);
    }
    /* 快照取全表（不按产品过滤）：手拖到卡根/旧目录的散落副本 product 为空，
     * 按产品过滤会把它们漏掉，现场就会看到"卡里明明有这个包却判缺固件"。
     * 归属与是否可用由 pick_local 里的"产品目录匹配 + 版本 + MD5"三重条件决定。 */
    const int ncat = (cat != NULL) ? fw_catalog_snapshot(cat, FW_CAT_MAX, NULL) : 0;

    for (int i = 0; i < nmod; i++) {
        const prod_mod_t *m = order[i];
        ota_task_t *t = &st.task[i];
        const char *key = m->key;
        /* Ventrix 的 DMX 地址不固定（ColorScaping 是固定 FW_ADDR_DMX）：
         * 只用 /dmx action 6 读回的 dev_entry_t.dmx_addr，读不到就跳过这颗
         * （不计受阻/失败），绝不拿 ColorScaping 的固定地址去刷 Ventrix。 */
        const bool vt_dmx = (pi->id == PROD_ID_VENTRIX && m->mod == FW_MOD_DMX);
        t->module  = m->mod;
        t->address = vt_dmx ? e->dmx_addr
                            : ((m->ota_addr != 0) ? m->ota_addr
                                                  : fw_module_ota_addr(m->mod));

        /* ① 目标版本：清单里的最新版本（在线清单或卡上缓存，二者都算"已知最新"） */
        const bool tgt_ok = fw_catalog_latest_ver(prod, key,
                                                  t->ver_target, sizeof(t->ver_target));
        /* ② 运行版本：按产品配置指定的只读链路读（未确认的模块 ver_src=NONE） */
        char rv[16];
        const bool run_ok = running_ver(e, m->mod, m->ver_src, rv, sizeof(rv));
        if (run_ok) {
            copy_str(t->ver_run, sizeof(t->ver_run), rv);
        }

        /* Ventrix 没读到 DMX 地址：只跳过这一颗，不进 PENDING、不计入 blocked，
         * 也不写失败日志，其余模块照常升级；通道未确认（文档 §9）仍标待适配。 */
        const bool no_vt_addr = vt_dmx && (t->address == 0);
        if (no_vt_addr) {
            t->st = OTA_T_SKIPPED_NO_PACKAGE;
            copy_str(t->note, sizeof(t->note), "设备没报 DMX 地址，跳过");
            ESP_LOGI(TAG, "设备没报 Ventrix DMX 地址，跳过该模块");
            continue;
        }
        if (!pi->ota_ready || m->ota_hdr == NULL || m->ota_hdr[0] == '\0') {
            t->st = OTA_T_BLOCKED_NOT_ADAPTED;
            copy_str(t->note, sizeof(t->note),
                     !pi->ota_ready
                         ? (tgt_ok ? "该产品 OTA 通道待确认，暂不自动升级"
                                   : "该产品 OTA 通道待确认 / 清单无此模块")
                         : "该模块 OTA 通道待适配，不自动下发");
            continue;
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
    const int nmod = (st->n > 0 && st->n <= OTA_PLAN_MOD_MAX) ? st->n : 0;
    for (int i = 0; i < nmod; i++) {
        switch (st->task[i].st) {
        case OTA_T_SUCCESS:             ok++;      break;
        case OTA_T_SKIPPED_UP_TO_DATE:
        case OTA_T_SKIPPED_NO_PACKAGE:  up++;      break;
        case OTA_T_BLOCKED_NO_FIRMWARE:
        case OTA_T_BLOCKED_HIGHER_VER:
        case OTA_T_VERSION_UNKNOWN:
        case OTA_T_MANIFEST_NOT_FOUND:
        case OTA_T_BLOCKED_NOT_ADAPTED: blocked++; break;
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
    const int nmod = (st->n > 0 && st->n <= OTA_PLAN_MOD_MAX) ? st->n : 0;
    for (int i = (from < 0) ? 0 : from; i < nmod; i++) {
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
    const int nmod = (st->n > 0 && st->n <= OTA_PLAN_MOD_MAX) ? st->n : 0;
    for (int i = 0; i < nmod; i++) {
        const ota_task_t *t = &st->task[i];
        ESP_LOGI(TAG, "  %d) %-7s run=%-10s local=%-10s target=%-10s → %s（%s）",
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
        .ota_hdr = r->ota_hdr,
        .prog    = (r->prog != NULL) ? prog_tramp : NULL,
        .ud      = &ctx,
        .abort   = r->abort,
    };
    (void)fw_ota_run(&req, res);
}

ota_post_t ota_plan_classify(const fw_ota_res_t *res)
{
    if (res->err == FW_OTA_OK) {
        return OTA_POST_OK;             /* 设备真的回了 result=0 */
    }
    if (res->err == FW_OTA_ERR_ABORT) {
        return OTA_POST_CANCELLED;
    }
    if (res->err == FW_OTA_ERR_DEVICE && res->result == FW_OTA_RESULT_SAME) {
        return OTA_POST_SAME;           /* result = -5 */
    }
    if (res->err == FW_OTA_ERR_TIMEOUT && res->sent >= res->total && res->total > 0) {
        /* Body 已完整发出，只是没等到响应：DCM 家族收完就写目标芯片并重启，
         * IOTM 也可能在擦写/切分区/整机重启时不回话。不能判失败，按"已下发"
         * 处理，交给回读给结论（§5.4-6）；注意这不等于设备回过 result=0。 */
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
        if (res->err == FW_OTA_ERR_PREP) {
            copy_str(t->note, sizeof(t->note), "特殊版本：关闭固件校验失败");
        } else if (res->err == FW_OTA_ERR_DEVICE) {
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
    dev_entry_t *e = dev_table_find_ip(ip);
    int vs = PROD_VS_NONE;
    if (e != NULL) {
        const prod_info_t *pi = prod_by_model(e->model_id);
        const prod_mod_t *mc = (pi != NULL) ? prod_find_mod(pi, m) : NULL;
        if (mc != NULL) {
            vs = mc->ver_src;
        }
    }
    return running_ver(e, m, vs, out, cap);
}
