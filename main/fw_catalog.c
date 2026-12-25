/**
 * @file  fw_catalog.c
 * @brief 清单 + 本地文件合并（文档 §3.5 的统一固件信息视图）
 */
#include "fw_catalog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "bsp_sdcard.h"
#include "fw_md5.h"
#include "prod_cfg.h"       /* 支持产品清单白名单（文档 §2.1 三款产品） */

static const char *TAG = "fw_catalog";

/* 只合并受支持的产品（prod_cfg.c 那一张表）：线上清单里还有 gen2fan / fan_g4 /
 * sls 等未适配产品，本工具既没有它们的设备发现方式也没有升级协议，
 * 塞进表格只会误导。以后适配新产品，只改 prod_cfg.c。 */
static bool product_supported(const char *p)
{
    return prod_is_supported(p);
}

/* 清单放在哪：卡根 /sdcard/manifest.json 是 fw_sync 的固定缓存位置（优先）；
 * firmware/manifest.json 为旧位置兼容；内部仓库那份给"没插卡也能跑"的场合。
 * 按顺序找，第一个读成功的算数。 */
static const char *const k_mani_paths[] = {
    BSP_SD_MOUNT_POINT "/" FW_STORE_MANI_NAME,
    FW_STORE_FW_ROOT "/" FW_STORE_MANI_NAME,
    FW_STORE_INT_MOUNT "/" FW_STORE_MANI_NAME,
};

static SemaphoreHandle_t s_mtx = NULL;

static fw_cat_entry_t *s_entries = NULL;
static int             s_n = 0;
static uint32_t        s_gen = 0;

static bool s_mani_ok = false;
static char s_mani_path[FW_STORE_PATH_LEN] = "";
static uint32_t s_mani_mtime = 0;       /* 清单文件自身的时间，离线时用来说明"多久以前" */

static bool     s_built = false;
static uint32_t s_store_gen_seen = 0;
static uint32_t s_mani_mtime_seen = 0;

/* ---------------- 依赖数据的暂存区（静态，任何任务里调都不顶栈） ---------------- */

/* 清单暂存区与认领标记改为 refresh() 内临时堆分配（PSRAM 优先），
 * s_entries 放在 PSRAM 常驻（init 时申请），省下 ~15 KB 内部 .bss。 */

/* ---------------- 小工具 ---------------- */

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    const size_t n = strlen(src);
    const size_t k = (n < cap - 1) ? n : cap - 1;
    memcpy(dst, src, k);
    dst[k] = '\0';
}

/* 产品子目录自带产品名；平铺目录里的文件只能从清单认领，认领不到就是空 */
static void entry_from_file(fw_cat_entry_t *e, const fw_item_t *it)
{
    memset(e, 0, sizeof(*e));
    copy_str(e->product, sizeof(e->product), it->product);
    /* 按 <product>/<module>/ 摆的，目录名就是模块名 —— 没有清单也能显示模块 */
    copy_str(e->module, sizeof(e->module), it->module);
    copy_str(e->type, sizeof(e->type), it->module);
    copy_str(e->name, sizeof(e->name), it->name);
    copy_str(e->path, sizeof(e->path), it->path);
    e->size = it->size;
    e->src  = it->src;
    e->has_file = true;
    e->in_manifest = false;
    e->md5_state = FW_MD5_UNKNOWN;
    e->sub_type = FW_MF_SUB_NONE;
}

/* 返回清单文件当前 mtime（读不到给 0），ensure() 用它判断"清单有没有被换过" */
static uint32_t mani_mtime(const char *path)
{
    struct stat st;
    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    if (stat(path, &st) != 0) {
        return 0;
    }
    return (st.st_mtime > 0) ? (uint32_t)st.st_mtime : 0;
}

static void publish(int n)
{
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    s_n = n;
    s_gen++;
    s_built = true;
    s_store_gen_seen = fw_store_generation();
    s_mani_mtime = mani_mtime(s_mani_path);
    s_mani_mtime_seen = s_mani_mtime;
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
}

/* ---------------- 重建 ---------------- */

esp_err_t fw_catalog_refresh(void)
{
    if (s_entries == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 1) 固件库：文件侧的 path/size/src + 清单暂存区（临时堆缓冲，刷新完就还）
     * 清单暂存按 FW_MF_MAX 而不是 FW_CAT_MAX：按产品白名单解析时每个产品的模块
     * 还没按 prod_cfg 裁剪（colorscaping 6 + ventrix 10 + sls 10 = 26 条），
     * 用 FW_CAT_MAX=24 会把排在清单最后的 sls_gateway_host / sls_gateway_linux
     * 截掉，WAC Home 两行就永远没有线上版本/卡上版本。 */
    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    fw_mf_item_t *mf = malloc(sizeof(fw_mf_item_t) * FW_MF_MAX);
    bool *used = calloc(FW_STORE_MAX, sizeof(bool));
    if (items == NULL || mf == NULL || used == NULL) {
        free(items);
        free(mf);
        free(used);
        ESP_LOGE(TAG, "目录刷新暂存申请失败，保留上次结果");
        return ESP_ERR_NO_MEM;
    }

    const int nf = fw_store_snapshot(items, FW_STORE_MAX);

    /* 2) 清单：版本/MD5 侧。读不到不是错误 —— 照样把手上的文件列出来。
     *    按白名单解析（三产品全部模块 26 条），合并时再按模块表裁到 ≤10 条。 */
    int nm = 0;
    s_mani_ok = false;
    s_mani_path[0] = '\0';

    int npkeys = 0;
    const char *const *pkeys = prod_manifest_keys(&npkeys);

    for (size_t i = 0; i < sizeof(k_mani_paths) / sizeof(k_mani_paths[0]); i++) {
        copy_str(s_mani_path, sizeof(s_mani_path), k_mani_paths[i]);
        int n = 0;
        if (fw_manifest_load_filter(k_mani_paths[i], mf, FW_MF_MAX, &n,
                                    pkeys, npkeys) == ESP_OK) {
            nm = n;
            s_mani_ok = true;
            break;
        }
        s_mani_path[0] = '\0';
    }
    if (!s_mani_ok) {
        ESP_LOGW(TAG, "没有可用的清单（找过卡根、%s/manifest.json、内部仓库）"
                      "：只按文件名列固件，没有版本与 MD5", FW_STORE_FW_ROOT);
    }

    /* 3) 合并：清单条目优先，按 fw_mf_file_name() 推的文件名去库里认领 */
    int n = 0;
    for (int i = 0; i < nm && n < FW_CAT_MAX; i++) {
        const fw_mf_item_t *m = &mf[i];
        const prod_info_t *pi = prod_by_key(m->product);
        if (!product_supported(m->product) || pi == NULL ||
            prod_find_mod_key(pi, m->module) == NULL) {
            /* 解析时已按产品白名单过滤；这里再按产品模块表裁掉不需要的模块
             * （清单 sls 的 10 个模块只留网关 host/linux，ventrix 只留
             * dmx/iotm/scm），否则待下载数会把其余模块也算进去。 */
            continue;
        }
        fw_cat_entry_t *e = &s_entries[n];

        memset(e, 0, sizeof(*e));
        copy_str(e->product, sizeof(e->product), m->product);
        copy_str(e->module, sizeof(e->module), m->module);
        copy_str(e->type, sizeof(e->type), m->type);
        e->sub_type = m->sub_type;
        copy_str(e->desc, sizeof(e->desc), m->desc);
        copy_str(e->version, sizeof(e->version), m->version);
        copy_str(e->md5, sizeof(e->md5), m->md5);
        copy_str(e->link, sizeof(e->link), m->link);
        e->in_manifest = true;
        e->md5_state = FW_MD5_UNKNOWN;

        char want[FW_STORE_NAME_LEN];
        fw_mf_file_name(m, want, sizeof(want));
        copy_str(e->name, sizeof(e->name), want);

        /* 认领文件，按可信度从高到低四轮：
         *   0) 文件名一致 + 产品一致 + 模块目录也指同一个模块（最稳）
         *   1) 文件名一致 + 产品一致（模块目录名写错/没分目录）
         *   2) 产品 + 模块目录一致（文件被改过名，但摆在正确的模块目录里）
         *   3) 只认文件名（手拖到卡根/旧目录、没有产品和模块信息的）
         * 少了第 2 轮，把 IOTM-01-04-0196.bin 改名成 iotm_new.bin 就会显示"本地缺文件"。 */
        int hit = -1;
        for (int pass = 0; pass < 4 && hit < 0; pass++) {
            for (int j = 0; j < nf; j++) {
                if (used[j]) {
                    continue;
                }
                const bool name_ok = (strcasecmp(items[j].name, want) == 0);
                const bool prod_ok = (items[j].product[0] == '\0' ||
                                      strcasecmp(items[j].product, e->product) == 0);
                /* 模块比较走别名归一：卡上目录叫 panel，清单里叫 ctrl_panel */
                const bool mod_ok  = (items[j].module[0] != '\0' &&
                                      fw_store_module_eq(items[j].module, e->module));

                bool ok = false;
                switch (pass) {
                case 0: ok = name_ok && prod_ok && items[j].module[0] != '\0' && mod_ok; break;
                case 1: ok = name_ok && prod_ok; break;
                case 2: ok = mod_ok && prod_ok; break;
                /* 3) 只认文件名，**仅限没有产品归属的散落副本**（卡根 / 旧
                 * firmware/ 平铺目录）。这里必须排除 product 非空的文件：
                 * 线上清单里 ventrix 和 colorscaping 的 iotm/dmx 用的是同一个
                 * 文件名（都叫 IOTM-01-04-0196.bin / DMX-01-30-0000.bin），
                 * 而 ventrix 在 JSON 里排在前面。若这一轮不看产品，ventrix
                 * 条目会把 colorscaping/<module>/ 里的新包先领走，colorscaping
                 * 的同名条目就只能退到第 2 轮捡目录里剩下的旧包，再拿新版本的
                 * MD5 去校验旧文件 —— 现场表现就是"刚下完的新固件仍显示
                 * no file / MD5 不符"。 */
                default: ok = name_ok && items[j].product[0] == '\0'; break;
                }
                if (ok) {
                    hit = j;
                    break;
                }
            }
        }

        if (hit >= 0) {
            used[hit] = true;
            copy_str(e->path, sizeof(e->path), items[hit].path);
            copy_str(e->name, sizeof(e->name), items[hit].name);
            e->size = items[hit].size;
            e->src = items[hit].src;
            e->has_file = true;
            if (e->product[0] == '\0') {      /* 清单条目没产品名时用目录名兜底 */
                copy_str(e->product, sizeof(e->product), items[hit].product);
            }
        }
        n++;
    }

    /* 4) 清单里没有的文件（手拖副本、还没写进清单的新包）也列出来 */
    for (int j = 0; j < nf && n < FW_CAT_MAX; j++) {
        if (used[j]) {
            continue;
        }
        entry_from_file(&s_entries[n], &items[j]);
        n++;
    }

    publish(n);
    free(used);
    free(mf);
    free(items);

    int have = 0;
    for (int i = 0; i < n; i++) {
        if (s_entries[i].has_file) {
            have++;
        }
    }
    ESP_LOGI(TAG, "目录刷新：%d 条（清单命中 %d 条 / 本地有文件 %d 条 / 清单=%s）",
             n, nm, have, s_mani_ok ? s_mani_path : "无");

    if (n == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

esp_err_t fw_catalog_ensure(void)
{
    if (!s_built) {
        return fw_catalog_refresh();
    }
    if (s_store_gen_seen != fw_store_generation()) {
        return fw_catalog_refresh();
    }
    /* 固件库换代抓不到"只换了 manifest.json"（它不是 .bin，不参与扫描），
     * 所以再看一眼 mtime：一个 stat，比每次重读 8 KB JSON 便宜得多。 */
    if (s_mani_mtime_seen != mani_mtime(s_mani_path)) {
        return fw_catalog_refresh();
    }
    if (s_n == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

/* ---------------- 查询 ---------------- */

uint32_t fw_catalog_generation(void)
{
    return s_gen;
}

int fw_catalog_count(void)
{
    return s_n;
}

int fw_catalog_snapshot(fw_cat_entry_t *out, int max, const char *product)
{
    if (out == NULL || max <= 0) {
        return 0;
    }

    const char *want = (product != NULL) ? prod_canon_key(product) : NULL;
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    int n = 0;
    for (int i = 0; i < s_n && n < max; i++) {
        if (want != NULL && want[0] != '\0' &&
            strcasecmp(s_entries[i].product, want) != 0) {
            continue;
        }
        out[n++] = s_entries[i];
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    return n;
}

int fw_catalog_pending(void)
{
    int k = 0;
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        if (s_entries[i].in_manifest && !s_entries[i].has_file) {
            k++;
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    return k;
}

int fw_catalog_pending_product(const char *product)
{
    int k = 0;
    const char *want = (product != NULL) ? prod_canon_key(product) : NULL;
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        const fw_cat_entry_t *e = &s_entries[i];
        if (!e->in_manifest) {
            continue;
        }
        if (want != NULL && want[0] != '\0' &&
            strcasecmp(e->product, want) != 0) {
            continue;
        }
        /* 不能只看 has_file：refresh() 第 2 轮会把"同模块目录里文件名对不上"
         * 的旧版本文件认领给清单条目。实际文件版本要和清单版本一致才算不缺，
         * 否则界面会显示"已是最新固件"而卡上还是旧包。 */
        bool ok = e->has_file;
        if (ok && e->version[0] != '\0') {
            char lv[FW_MF_VER_LEN] = "";
            ok = fw_ver_from_name(e->name, lv, sizeof(lv)) &&
                 strcmp(lv, e->version) == 0;
        }
        if (!ok) {
            k++;
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    return k;
}

/* 清单里这个模块的最新版本。走 s_entries（已按产品白名单收好、并且每条都带着
 * 清单版本），不直接翻 s_mf —— s_mf 的写入不在互斥量里，读它可能撞上半份表。
 * 模块名比较用 fw_store_module_eq：清单的 `ctrl_panel` 和界面的 `panel` 是同一颗。 */
bool fw_catalog_latest_ver(const char *product, const char *module,
                           char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (module == NULL || module[0] == '\0') {
        return false;
    }

    bool found = false;
    char best[FW_MF_VER_LEN] = "";
    const char *want = (product != NULL) ? prod_canon_key(product) : NULL;

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        if (!s_entries[i].in_manifest || s_entries[i].version[0] == '\0') {
            continue;
        }
        if (want != NULL && want[0] != '\0' &&
            strcasecmp(s_entries[i].product, want) != 0) {
            continue;
        }
        if (!fw_store_module_eq(s_entries[i].module, module)) {
            continue;
        }
        if (!found || fw_ver_cmp(s_entries[i].version, best) > 0) {
            copy_str(best, sizeof(best), s_entries[i].version);
            found = true;
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (found) {
        copy_str(out, cap, best);
    }
    return found;
}

bool fw_catalog_has_ver(const char *product, const char *module,
                        const char *version)
{
    if (module == NULL || module[0] == '\0' ||
        version == NULL || version[0] == '\0') {
        return false;
    }

    const char *want = (product != NULL) ? prod_canon_key(product) : NULL;
    bool ok = false;

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n && !ok; i++) {
        const fw_cat_entry_t *e = &s_entries[i];
        if (!e->has_file) {
            continue;
        }
        if (want != NULL && want[0] != '\0' && e->product[0] != '\0' &&
            strcasecmp(e->product, want) != 0) {
            continue;
        }
        if (!fw_store_module_eq(e->module, module)) {
            continue;
        }
        char lv[FW_MF_VER_LEN] = "";
        if (fw_ver_from_name(e->name, lv, sizeof(lv)) &&
            strcmp(lv, version) == 0) {
            ok = true;
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    return ok;
}

bool fw_catalog_card_ver(const char *product, const char *module,
                         char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (module == NULL || module[0] == '\0') {
        return false;
    }

    bool found = false;
    char best[FW_MF_VER_LEN] = "";
    const char *want = (product != NULL) ? prod_canon_key(product) : NULL;

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        const fw_cat_entry_t *e = &s_entries[i];
        if (!e->has_file) {
            continue;
        }
        /* 散落副本（产品为空）也算候选；属于别的产品的跳过 */
        if (want != NULL && want[0] != '\0' && e->product[0] != '\0' &&
            strcasecmp(e->product, want) != 0) {
            continue;
        }
        if (!fw_store_module_eq(e->module, module)) {
            continue;
        }

        char lv[FW_MF_VER_LEN] = "";
        if (!fw_ver_from_name(e->name, lv, sizeof(lv))) {
            /* 文件名带不出版本的副本无法与线上版本比较，跳过（下载侧同样
             * 认不出它，会按缺失重新下一份标准命名的包） */
            continue;
        }
        if (!found || fw_ver_cmp(lv, best) > 0) {
            copy_str(best, sizeof(best), lv);
            found = true;
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (found) {
        copy_str(out, cap, best);
    }
    return found;
}

/* 特殊版本用：清单缓存里这个（清单产品 key, 模块, 版本）条目的期望 MD5。
 *
 * 设备 REST 只报运行版本串（/device 的 iotmVer/scmVer、/fixture 与 /dmx 的 fwVer），
 * 不报运行镜像的 MD5；特殊版本要判断"卡上这颗包和设备正在跑的那份是否同一份"，
 * 只能拿卡上清单缓存（manifest.json）里该版本的 md5 当参照。
 * 只读本地缓存（不联网、不扫描固件目录）；找不到就返回 false，调用方照常下发，
 * 绝不能把"查不到"当成"相同"而误跳过。 */
bool fw_catalog_manifest_md5(const char *manifest_product, const char *module,
                             const char *version, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return false;
    }
    out[0] = '\0';
    if (manifest_product == NULL || manifest_product[0] == '\0' ||
        module == NULL || module[0] == '\0' ||
        version == NULL || version[0] == '\0') {
        return false;
    }

    fw_mf_item_t *v = heap_caps_malloc(sizeof(fw_mf_item_t) * FW_MF_MAX,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (v == NULL) {
        v = malloc(sizeof(fw_mf_item_t) * FW_MF_MAX);
    }
    if (v == NULL) {
        return false;
    }

    int pn = 0;
    const char *const *prods = prod_manifest_keys(&pn);
    bool found = false;
    for (size_t i = 0; i < sizeof(k_mani_paths) / sizeof(k_mani_paths[0]) && !found; i++) {
        /* 不存在的路径自己先静默跳过：fw_manifest_load 对打不开会打 W 级日志，
         * 特殊版本每颗模块都要查一次，卡上没放清单时不能因此刷屏 */
        struct stat st;
        if (stat(k_mani_paths[i], &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        int n = 0;
        if (fw_manifest_load_filter(k_mani_paths[i], v, FW_MF_MAX, &n, prods, pn) != ESP_OK) {
            continue;
        }
        for (int k = 0; k < n; k++) {
            if (strcasecmp(v[k].product, manifest_product) != 0) {
                continue;
            }
            if (!fw_store_module_eq(v[k].module, module)) {
                continue;
            }
            if (fw_ver_cmp(v[k].version, version) != 0) {
                continue;
            }
            if (v[k].md5[0] == '\0') {
                continue;
            }
            copy_str(out, cap, v[k].md5);
            found = true;
            break;
        }
    }

    free(v);
    return found;
}

const char *fw_catalog_manifest_path(void)
{
    return s_mani_path;
}

bool fw_catalog_manifest_ok(void)
{
    return s_mani_ok;
}

uint32_t fw_catalog_manifest_mtime(void)
{
    return s_mani_mtime;
}

/* ---------------- MD5 按需校验 ---------------- */

esp_err_t fw_catalog_verify(int idx, char *hex, size_t hex_cap, fw_md5_state_t *state)
{
    if (state != NULL) {
        *state = FW_MD5_UNKNOWN;
    }
    if (hex != NULL && hex_cap > 0) {
        hex[0] = '\0';
    }

    fw_cat_entry_t e;
    bool found = false;

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    if (idx >= 0 && idx < s_n) {
        e = s_entries[idx];
        found = true;
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (!found) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!e.has_file || e.path[0] == '\0') {
        return ESP_ERR_NOT_FOUND;
    }
    if (hex != NULL && hex_cap < FW_MD5_HEX_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t digest[FW_MD5_LEN];
    char hx[FW_MD5_HEX_LEN];

    if (!fw_md5_file(e.path, digest)) {
        ESP_LOGE(TAG, "读不了 %s，无法校验", e.path);
        return ESP_FAIL;
    }
    fw_md5_hex(digest, hx);
    if (hex != NULL) {
        copy_str(hex, hex_cap, hx);
    }

    /* 清单没给 MD5 就只能算出摘要，判不了对错 —— 状态保持 UNKNOWN，
     * 免得界面上把"没校验"显示成"校验通过"。 */
    fw_md5_state_t st = FW_MD5_UNKNOWN;
    if (e.md5[0] != '\0') {
        st = (strcasecmp(hx, e.md5) == 0) ? FW_MD5_OK : FW_MD5_BAD;
        if (st == FW_MD5_BAD) {
            ESP_LOGW(TAG, "%s MD5 不符：实际 %s / 清单 %s", e.name, hx, e.md5);
        }
    }

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    if (idx < s_n) {
        s_entries[idx].md5_state = st;
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (state != NULL) {
        *state = st;
    }
    return ESP_OK;
}

void fw_catalog_log(void)
{
    if (!s_built) {
        (void)fw_catalog_ensure();
    }
    ESP_LOGI(TAG, "清单：%s（%s）", s_mani_ok ? "已加载" : "不可用",
             (s_mani_path[0] != '\0') ? s_mani_path : "-");
    for (int i = 0; i < s_n; i++) {
        const fw_cat_entry_t *e = &s_entries[i];
        ESP_LOGI(TAG, "  [%d] %-12s %-10s %-11s %7u KB %s %s",
                 i, e->product[0] ? e->product : "-", e->module[0] ? e->module : "-",
                 e->version[0] ? e->version : "-",
                 (unsigned)((e->size + 1023u) / 1024u),
                 e->has_file ? "有文件" : "缺文件", e->name);
    }
}

esp_err_t fw_catalog_prune_old(const char *product, fw_prune_res_t *res)
{
    if (res != NULL) {
        memset(res, 0, sizeof(*res));
    }
    if (product == NULL || product[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    /* 产品 key 归一：传清单 key（gen3fan）或工具 key（wachome）都指向同一目录 */
    product = prod_canon_key(product);

    /* 目录条目 24 × ~250 B ≈ 6 KB：用堆而不是栈（调用任务栈只有 8 KB） */
    fw_cat_entry_t *v = malloc(sizeof(*v) * FW_CAT_MAX);
    if (v == NULL) {
        return ESP_ERR_NO_MEM;
    }

    int n = 0;
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n && n < FW_CAT_MAX; i++) {
        if (strcasecmp(s_entries[i].product, product) == 0) {
            v[n++] = s_entries[i];
        }
    }
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    char prefix[FW_STORE_PATH_LEN];
    const int plen = snprintf(prefix, sizeof(prefix), "%s/%s/", FW_STORE_FW_ROOT, product);
    if (plen < 0 || plen >= (int)sizeof(prefix)) {
        free(v);
        return ESP_ERR_INVALID_SIZE;
    }

    int removed = 0;
    int failed  = 0;
    uint32_t bytes = 0;

    for (int i = 0; i < n; i++) {
        const fw_cat_entry_t *e = &v[i];
        if (e->in_manifest || !e->has_file || e->src != FW_SRC_SD) {
            continue;
        }
        /* 只清下载目录（带模块子目录）里的文件；平铺/卡根副本不归这里管 */
        if (e->module[0] == '\0' || e->path[0] == '\0' ||
            strncasecmp(e->path, prefix, (size_t)plen) != 0) {
            continue;
        }

        /* 同模块的清单条目必须本地已经有文件（新版本落卡）才允许删旧的 */
        const fw_cat_entry_t *m = NULL;
        for (int k = 0; k < n; k++) {
            if (!v[k].in_manifest || !v[k].has_file) {
                continue;
            }
            if (fw_store_module_eq(e->module, v[k].module)) {
                m = &v[k];
                break;
            }
        }
        if (m == NULL || strcasecmp(m->path, e->path) == 0) {
            continue;
        }

        /* 文件名版本和清单最新版本一致：是重命名副本，不是旧版本，保留 */
        char ev[FW_MF_VER_LEN];
        if (m->version[0] != '\0' && fw_ver_from_name(e->name, ev, sizeof(ev)) &&
            strcmp(ev, m->version) == 0) {
            continue;
        }

        if (unlink(e->path) == 0) {
            removed++;
            bytes += e->size;
            ESP_LOGI(TAG, "清理旧固件 %s（模块 %s 最新 %s）", e->path,
                     m->module, m->version[0] ? m->version : "-");
        } else {
            failed++;
            ESP_LOGW(TAG, "旧固件删不掉：%s", e->path);
        }
    }

    free(v);

    if (res != NULL) {
        res->removed = removed;
        res->failed  = failed;
        res->bytes   = bytes;
    }
    if (removed > 0) {
        fw_store_request_scan();
    }
    return ESP_OK;
}

esp_err_t fw_catalog_init(void)
{
    if (s_entries == NULL) {
        s_entries = heap_caps_calloc(FW_CAT_MAX, sizeof(fw_cat_entry_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_entries == NULL) {
            s_entries = calloc(FW_CAT_MAX, sizeof(fw_cat_entry_t));
        }
        if (s_entries == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    ESP_LOGI(TAG, "固件目录层就绪（清单 + 本地文件合并，表上限 %d 条）", FW_CAT_MAX);
    return ESP_OK;
}
