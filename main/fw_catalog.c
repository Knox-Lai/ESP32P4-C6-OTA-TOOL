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

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "bsp_sdcard.h"
#include "fw_md5.h"

static const char *TAG = "fw_catalog";

/* 只合并这三款产品的条目（文档 §2.1）。线上清单里还有 gen2fan / fan_g4 / sls 等
 * 8 个产品，本工具既没有它们的设备发现方式也没有升级协议，塞进表格只会误导。
 * 以后适配新产品，改这一行即可。 */
static const char *const k_products[] = {
    "colorscaping",
    "wachome",
    "ventrix",
};

static bool product_supported(const char *p)
{
    if (p == NULL || p[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_products) / sizeof(k_products[0]); i++) {
        if (strcasecmp(p, k_products[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* 清单放在哪：文档 §2.3 是 firmware/manifest.json；卡根是早期手工摆法；
 * 内部仓库那份给"没插卡也能跑"的场合。按顺序找，第一个读成功的算数。 */
static const char *const k_mani_paths[] = {
    FW_STORE_FW_ROOT "/" FW_STORE_MANI_NAME,
    BSP_SD_MOUNT_POINT "/" FW_STORE_MANI_NAME,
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

    /* 1) 固件库：文件侧的 path/size/src + 清单暂存区（临时堆缓冲，刷新完就还） */
    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    fw_mf_item_t *mf = malloc(sizeof(fw_mf_item_t) * FW_CAT_MAX);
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
     *    按白名单解析，只留受支持的产品（清单里 36 条 → 这里 ≤16 条）。 */
    int nm = 0;
    s_mani_ok = false;
    s_mani_path[0] = '\0';

    for (size_t i = 0; i < sizeof(k_mani_paths) / sizeof(k_mani_paths[0]); i++) {
        copy_str(s_mani_path, sizeof(s_mani_path), k_mani_paths[i]);
        int n = 0;
        if (fw_manifest_load_filter(k_mani_paths[i], mf, FW_CAT_MAX, &n,
                                    k_products,
                                    (int)(sizeof(k_products) / sizeof(k_products[0]))) == ESP_OK) {
            nm = n;
            s_mani_ok = true;
            break;
        }
        s_mani_path[0] = '\0';
    }
    if (!s_mani_ok) {
        ESP_LOGW(TAG, "没有可用的清单（找过 %s/manifest.json、卡根、内部仓库）"
                      "：只按文件名列固件，没有版本与 MD5", FW_STORE_FW_ROOT);
    }

    /* 3) 合并：清单条目优先，按 fw_mf_file_name() 推的文件名去库里认领 */
    int n = 0;
    for (int i = 0; i < nm && n < FW_CAT_MAX; i++) {
        const fw_mf_item_t *m = &mf[i];
        if (!product_supported(m->product)) {
            continue;               /* 解析时已过滤，这里是双保险 */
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

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    int n = 0;
    for (int i = 0; i < s_n && n < max; i++) {
        if (product != NULL && product[0] != '\0' &&
            strcasecmp(s_entries[i].product, product) != 0) {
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
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        if (!s_entries[i].in_manifest || s_entries[i].has_file) {
            continue;
        }
        if (product != NULL && product[0] != '\0' &&
            strcasecmp(s_entries[i].product, product) != 0) {
            continue;
        }
        k++;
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

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    for (int i = 0; i < s_n; i++) {
        if (!s_entries[i].in_manifest || s_entries[i].version[0] == '\0') {
            continue;
        }
        if (product != NULL && product[0] != '\0' &&
            strcasecmp(s_entries[i].product, product) != 0) {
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
