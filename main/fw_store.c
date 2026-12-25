/**
 * @file  fw_store.c
 * @brief 固件仓库实现：双介质扫描裸 .bin + 缓存 + 原子导入
 */
#include "fw_store.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "wear_levelling.h"

#include "bsp_sdcard.h"
#include "prod_cfg.h"

static const char *TAG = "fw_store";

#define SCAN_PERIOD_MS     2000     /* 后台任务唤醒粒度，只有 dirty 才真扫 */
#define IMPORT_CHUNK       4096u
#define FREE_SLACK_B       (32u * 1024u)   /* FAT 簇对齐 + 目录项余量 */
/* 挂载 8 MB 分区要先走 FAT 格式化（wl_sector 缓冲 + VFS 路径），1 KB 级的
 * 栈不够用；扫描本身已不再占栈（见 s_scan_buf），这里给的是足够余量。 */
#define STORE_TASK_STACK   6144
/* 单包上限。SCM/IOTM 镜像都在几 MB 量级；再大基本是误把整片 Flash 镜像拖进来了。 */
#define FW_BIN_MAX_BYTES   (8u * 1024u * 1024u)

static wl_handle_t       s_wl        = WL_INVALID_HANDLE;
static bool              s_int_mounted = false;
static SemaphoreHandle_t s_mtx       = NULL;

static fw_item_t *s_cache = NULL;
static int        s_count = 0;

/* 扫描暂存区改为**每次扫描时堆分配**：条目 32 × ~196 B ≈ 6.3 KB，
 * 常驻在 .bss 里白占 internal RAM（整机已经很紧），而扫描本身只在
 * "文件变了/插拔卡/敲命令"时才跑，分配一次的成本可以忽略。
 * 保留扫描互斥量：串口命令和后台任务可能同时进来。 */
static SemaphoreHandle_t s_scan_mtx  = NULL;

static volatile bool s_dirty  = true;
static char          s_int_prod[FW_STORE_PROD_LEN] = ""; /* 内部存储当前存的产品，缓存供 UI 只读 */
static bool          s_sd_was = false;
static volatile uint32_t s_gen = 0;      /* 每次扫描完成 +1，UI 靠它判断要不要重建列表 */
static bool          s_special = false;  /* true = 只扫 /sdcard/special（特殊版本模式） */

/* 文档 §2.3 的产品子目录名（colorscaping / wachome / ventrix）统一从
 * prod_cfg 取，顺序即"同名文件冲突时的优先级"：先扫到的排在前面，
 * dedupe 保留靠前的那条。加产品只改 prod_cfg.c。 */

/* ---------------- 内部挂载 ---------------- */

static esp_err_t int_mount(void)
{
    if (s_int_mounted) {
        return ESP_OK;
    }

    const esp_vfs_fat_mount_config_t cfg = {
        /* 这块分区从没被格式化过，首次必须允许格式化；之后正常挂载不会擦数据 */
        .format_if_mount_failed = true,
        .max_files              = 4,
        .allocation_unit_size   = 4096,
    };

    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(FW_STORE_INT_MOUNT, "storage", &cfg, &s_wl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "挂载 %s 失败：%s（内部仓库不可用，TF 卡仍可用）",
                 FW_STORE_INT_MOUNT, esp_err_to_name(err));
        return err;
    }

    s_int_mounted = true;
    if (mkdir(FW_STORE_INT_DIR, 0777) != 0) {
        ESP_LOGD(TAG, "%s 已存在", FW_STORE_INT_DIR);
    }
    ESP_LOGI(TAG, "内部仓库已挂载：%s", FW_STORE_INT_DIR);
    return ESP_OK;
}

bool fw_store_int_mounted(void)
{
    return s_int_mounted;
}

/* ---------------- 扫描 ---------------- */

static bool has_bin_suffix(const char *name)
{
    size_t l = strlen(name);
    if (l >= 4 && strcasecmp(name + l - 4, ".bin") == 0) {
        return true;
    }
    /* WAC SLS 的 Linux 侧固件在清单里是 .jffs2（sls_gateway_linux） */
    if (l >= 7 && strcasecmp(name + l - 6, ".jffs2") == 0) {
        return true;
    }
    return false;
}

/* 一次扫描要带上的归属信息：这个目录属于哪个产品、哪个模块 */
typedef struct {
    fw_src_t    src;
    const char *product;    /* 可为 NULL */
    const char *module;     /* 可为 NULL（<product>/<module>/ 时才有） */
} scan_tag_t;

static int scan_dir(const char *dir, const scan_tag_t *tag,
                    fw_item_t *out, int cap, int n)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return n;                    /* 目录不存在 = 没放过固件，不是错误 */
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (n >= cap) {
            ESP_LOGW(TAG, "条目超过上限 %d，%s 里其余文件不再列出", cap, dir);
            break;
        }
        if (!has_bin_suffix(de->d_name)) {
            continue;
        }

        char path[FW_STORE_PATH_LEN];
        int m = snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        if (m < 0 || m >= (int)sizeof(path)) {
            ESP_LOGW(TAG, "路径过长，跳过 %s/%s", dir, de->d_name);
            continue;
        }

        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            ESP_LOGW(TAG, "读不到 %s 的属性，跳过", path);
            continue;
        }
        if (st.st_size <= 0) {
            ESP_LOGW(TAG, "跳过空文件 %s", path);
            continue;
        }
        if ((uint64_t)st.st_size > FW_BIN_MAX_BYTES) {
            ESP_LOGW(TAG, "跳过 %s：%u KB 超过单包上限 %u KB", path,
                     (unsigned)(st.st_size / 1024), (unsigned)(FW_BIN_MAX_BYTES / 1024));
            continue;
        }

        fw_item_t *it = &out[n];
        memset(it, 0, sizeof(*it));
        it->src  = tag->src;
        it->size = (uint32_t)st.st_size;
        it->mtime = (st.st_mtime > 0) ? (uint32_t)st.st_mtime : 0;
        memcpy(it->path, path, strlen(path) + 1);
        /* 文件名只留 basename，列表里不显示目录；d_name 是 256 B，按运行时精度截断 */
        snprintf(it->name, sizeof(it->name), "%.*s",
                 (int)sizeof(it->name) - 1, de->d_name);
        if (tag->product != NULL && tag->product[0] != '\0') {
            snprintf(it->product, sizeof(it->product), "%s", tag->product);
        }
        if (tag->module != NULL && tag->module[0] != '\0') {
            snprintf(it->module, sizeof(it->module), "%s", tag->module);
        }
        n++;
    }
    closedir(d);
    return n;
}

/* 扫 <product>/<module>/ 这一层：现场实际就是按模块分目录摆的
 * （firmware/colorscaping/iotm/IOTM-01-04-0196.bin）。
 * 只下钻一层：再深就不是我们约定的布局了，硬找容易把备份目录里的旧包也拖进来。 */
static int scan_module_dirs(const char *dir, fw_src_t src, const char *product,
                            fw_item_t *out, int cap, int n)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return n;
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (n >= cap) {
            break;
        }
        if (de->d_name[0] == '.') {
            continue;
        }

        char sub[FW_STORE_PATH_LEN];
        const int m = snprintf(sub, sizeof(sub), "%s/%s", dir, de->d_name);
        if (m < 0 || m >= (int)sizeof(sub)) {
            continue;
        }

        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }

        const scan_tag_t tag = { .src = src, .product = product, .module = de->d_name };
        n = scan_dir(sub, &tag, out, cap, n);
    }
    closedir(d);
    return n;
}

/* 特殊版本目录 /sdcard/special 的扫描。
 *
 * 现场摆法：/sdcard/special/colorscaping/<module> 下的 bin 文件（和 firmware/ 镜像），
 * 同时兼容 /sdcard/special/<module> 与直接摊平的 /sdcard/special 根下 bin：
 *   - 第一层子目录名是模块名（iotm/scm/dmx/elv/panel/dcm）→ 当模块目录；
 *   - 否则当产品目录 → 扫它的平铺文件，再下钻一层当模块目录；
 *   - 只扫 TF 卡，不碰内部仓库 / 卡根 / 旧目录，保证"特殊版本固件只来自 SD special"。
 */
static bool special_is_module_dir(const char *name)
{
    /* 所有产品的模块 key（fw_ota 里的归一表）都算模块目录：Ventrix 的
     * dcm2 / dcm2_cct / sensor / sensor2 / motor / motor2 也算，否则
     * /sdcard/special/ventrix/sensor2/ 会被当成"产品目录"再往下扫错层。 */
    for (int i = 0; i < FW_MOD_COUNT; i++) {
        if (fw_store_module_eq(name, fw_module_key((fw_module_t)i))) {
            return true;
        }
    }
    return false;
}

static int scan_special_tree(fw_item_t *out, int cap, int n)
{
    const scan_tag_t flat = { .src = FW_SRC_SD, .product = NULL, .module = NULL };
    n = scan_dir(FW_STORE_SPECIAL_DIR, &flat, out, cap, n);

    DIR *d = opendir(FW_STORE_SPECIAL_DIR);
    if (d == NULL) {
        return n;                    /* special 目录不存在 = 没放特殊固件 */
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (n >= cap) {
            break;
        }
        if (de->d_name[0] == '.') {
            continue;
        }

        char sub[FW_STORE_PATH_LEN];
        const int m = snprintf(sub, sizeof(sub), "%s/%s", FW_STORE_SPECIAL_DIR, de->d_name);
        if (m < 0 || m >= (int)sizeof(sub)) {
            continue;
        }

        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) {
            continue;
        }

        if (special_is_module_dir(de->d_name)) {
            const scan_tag_t tag = { .src = FW_SRC_SD, .product = NULL, .module = de->d_name };
            n = scan_dir(sub, &tag, out, cap, n);
        } else {
            const scan_tag_t tag = { .src = FW_SRC_SD, .product = de->d_name, .module = NULL };
            n = scan_dir(sub, &tag, out, cap, n);
            n = scan_module_dirs(sub, FW_SRC_SD, de->d_name, out, cap, n);
        }
    }
    closedir(d);
    return n;
}

/* 平铺命名的产品目录：firmware-<product>-<module>（现场已有这种目录名，如
 * /sdcard/firmware-wachome-LINUX、/sdcard/firmware-ventrix-IOTM）。
 * 名称里的模块段原样存成 module（可能是 LINUX / host / 大写 IOTM），
 * 后续比较统一走 fw_store_module_eq() 做别名与大小写归一。 */
static int scan_flat_tagged_dirs(const char *parent, fw_item_t *out, int cap, int n)
{
    DIR *d = opendir(parent);
    if (d == NULL) {
        return n;
    }

    struct dirent *de;
    while (n < cap && (de = readdir(d)) != NULL) {
        if (strncasecmp(de->d_name, "firmware-", 9) != 0) {
            continue;
        }
        const char *rest = de->d_name + 9;
        for (int i = 0; i < prod_count(); i++) {
            const prod_info_t *pc = prod_at(i);
            if (pc == NULL) {
                continue;
            }
            const size_t pl = strlen(pc->key);
            if (strncasecmp(rest, pc->key, pl) != 0) {
                continue;
            }
            if (rest[pl] != '-' && rest[pl] != '_') {
                continue;
            }
            const char *mod = rest + pl + 1;
            if (mod[0] == '\0') {
                continue;
            }
            char sub[FW_STORE_PATH_LEN];
            const int m = snprintf(sub, sizeof(sub), "%s/%s", parent, de->d_name);
            if (m < 0 || m >= (int)sizeof(sub)) {
                continue;
            }
            struct stat st;
            if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode)) {
                continue;
            }
            const scan_tag_t tag = { .src = FW_SRC_SD, .product = pc->key, .module = mod };
            n = scan_dir(sub, &tag, out, cap, n);
            break;
        }
    }
    closedir(d);
    return n;
}

static void detect_int_product(void);

/* 排序与同名去重规则在 fw_store_pick.c（纯函数，宿主机可测） */
int fw_store_scan(void)
{
    if (s_scan_mtx != NULL) {
        xSemaphoreTake(s_scan_mtx, portMAX_DELAY);
    }

    /* 暂存区堆分配（原来放静态 .bss，白占 6.3 KB internal RAM）。
     * 注意不能放栈上：fw_store 任务只有 6 KB 栈，历史上就是这里炸过。 */
    fw_item_t *tmp = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    if (tmp == NULL) {
        ESP_LOGE(TAG, "扫描缓冲申请失败（%u 字节），保留上次结果",
                 (unsigned)(sizeof(fw_item_t) * FW_STORE_MAX));
        if (s_scan_mtx != NULL) {
            xSemaphoreGive(s_scan_mtx);
        }
        return s_count;
    }
    int n = 0;

    if (s_special) {
        /* 特殊模式：只认 TF 卡 /sdcard/special，正常固件目录与内部仓库一律不扫 */
        n = scan_special_tree(tmp, FW_STORE_MAX, n);
    } else {
        /* 1) 文档 §2.3 的产品目录，两种摆法都认：
         *      firmware/<product>/<module>/xxx.bin   现场实际用的（按模块分目录）
         *      firmware/<product>/xxx.bin            直接放产品目录下
         *    顺序决定"同名冲突时谁优先"：先产品目录、再模块子目录。 */
        for (int i = 0; i < prod_count(); i++) {
            const prod_info_t *pc = prod_at(i);
            if (pc == NULL) {
                continue;
            }
            char dir[FW_STORE_PATH_LEN];
            const int m = snprintf(dir, sizeof(dir), "%s/%s", FW_STORE_FW_ROOT, pc->key);
            if (m < 0 || m >= (int)sizeof(dir)) {
                continue;
            }
            const scan_tag_t tag = { .src = FW_SRC_SD, .product = pc->key, .module = NULL };
            n = scan_dir(dir, &tag, tmp, FW_STORE_MAX, n);
            n = scan_module_dirs(dir, FW_SRC_SD, pc->key, tmp, FW_STORE_MAX, n);
        }
        /* 1b) 平铺命名的产品目录 firmware-<product>-<module>/（卡根或 firmware/ 下） */
        n = scan_flat_tagged_dirs(BSP_SD_MOUNT_POINT, tmp, FW_STORE_MAX, n);
        n = scan_flat_tagged_dirs(FW_STORE_FW_ROOT, tmp, FW_STORE_MAX, n);
        /* 2) 直接摊在 firmware/ 下的（清单在的话，正规摆法不会放这里） */
        const scan_tag_t flat = { .src = FW_SRC_SD, .product = NULL, .module = NULL };
        n = scan_dir(FW_STORE_FW_ROOT, &flat, tmp, FW_STORE_MAX, n);
        /* 3) 旧目录与卡根：多数人早期直接把 .bin 丢在这两处，不能"看不见" */
        n = scan_dir(FW_STORE_SD_DIR, &flat, tmp, FW_STORE_MAX, n);
        n = scan_dir(BSP_SD_MOUNT_POINT, &flat, tmp, FW_STORE_MAX, n);
        /* 4) 内部仓库：8 MB 只放一款产品，和 SD 卡一样按 <product>/[module/] 摆，
         *    带上产品归属，避免不同产品的同名 IOTM/DMX 包互相认领；
         *    旧平铺 /storage/fw 下的 .bin 放最后只读兼容。 */
        for (int i = 0; i < prod_count(); i++) {
            const prod_info_t *pc = prod_at(i);
            if (pc == NULL) {
                continue;
            }
            char dir[FW_STORE_PATH_LEN];
            if (snprintf(dir, sizeof(dir), "%s/%s", FW_STORE_INT_DIR, pc->key) >=
                (int)sizeof(dir)) {
                continue;
            }
            const scan_tag_t tag = { .src = FW_SRC_FLASH, .product = pc->key, .module = NULL };
            n = scan_dir(dir, &tag, tmp, FW_STORE_MAX, n);
            n = scan_module_dirs(dir, FW_SRC_FLASH, pc->key, tmp, FW_STORE_MAX, n);
        }
        const scan_tag_t flash = { .src = FW_SRC_FLASH, .product = NULL, .module = NULL };
        n = scan_dir(FW_STORE_INT_DIR, &flash, tmp, FW_STORE_MAX, n);
    }

    n = fw_store_sort_pick(tmp, n);
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    memcpy(s_cache, tmp, (size_t)n * sizeof(tmp[0]));
    s_count = n;
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    free(tmp);

    detect_int_product();
    s_dirty = false;
    s_gen++;

    if (s_scan_mtx != NULL) {
        xSemaphoreGive(s_scan_mtx);
    }
    return n;
}

uint32_t fw_store_generation(void)
{
    return s_gen;
}

void fw_store_request_scan(void)
{
    s_dirty = true;
}

void fw_store_set_special(bool on)
{
    if (s_special == on) {
        return;
    }
    s_special = on;

    /* 清当前缓存并让代次 +1：模式切换后旧列表（正常固件/特殊固件）立刻作废，
     * 界面不会拿错来源的包；后台任务下一拍重扫出新列表。 */
    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    s_count = 0;
    s_gen++;
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    s_dirty = true;
    ESP_LOGI(TAG, "固件来源切换：%s", on ? FW_STORE_SPECIAL_DIR : FW_STORE_FW_ROOT);
}

bool fw_store_is_special(void)
{
    return s_special;
}

int fw_store_snapshot(fw_item_t *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    int n = (s_count < max) ? s_count : max;
    memcpy(out, s_cache, (size_t)n * sizeof(out[0]));
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }
    return n;
}

esp_err_t fw_store_probe(const char *path, uint32_t *size)
{
    if (path == NULL || path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (size != NULL) {
        *size = (uint32_t)st.st_size;
    }
    return ESP_OK;
}

/* ---------------- 空间 ---------------- */

bool fw_store_space(fw_src_t src, uint64_t *free_b)
{
    if (free_b == NULL) {
        return false;
    }

    if (src == FW_SRC_FLASH) {
        if (!s_int_mounted) {
            return false;
        }
        uint64_t total = 0, free_bytes = 0;
        if (esp_vfs_fat_info(FW_STORE_INT_MOUNT, &total, &free_bytes) != ESP_OK) {
            return false;
        }
        *free_b = free_bytes;
        return true;
    }

    uint64_t total_kb = 0, free_kb = 0;
    if (!bsp_sdcard_usage(&total_kb, &free_kb)) {
        return false;
    }
    *free_b = free_kb * 1024u;
    return true;
}

/* ---------------- 导入 / 删除 ---------------- */

static const char *path_basename(const char *path)
{
    const char *s = strrchr(path, '/');
    return (s != NULL) ? s + 1 : path;
}

esp_err_t fw_store_import(int idx, char *msg, size_t cap)
{
    fw_item_t it;

    if (msg == NULL || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    if (idx < 0 || idx >= s_count) {
        if (s_mtx != NULL) {
            xSemaphoreGive(s_mtx);
        }
        snprintf(msg, cap, "没有第 %d 项", idx);
        return ESP_ERR_INVALID_ARG;
    }
    it = s_cache[idx];
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (it.src != FW_SRC_SD) {
        snprintf(msg, cap, "第 %d 项已经在内部仓库里了", idx);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = int_mount();
    if (err != ESP_OK) {
        snprintf(msg, cap, "内部仓库未挂载：%s", esp_err_to_name(err));
        return err;
    }

    uint64_t free_b = 0;
    if (!fw_store_space(FW_SRC_FLASH, &free_b)) {
        snprintf(msg, cap, "读不到内部剩余空间");
        return ESP_FAIL;
    }
    if (free_b < (uint64_t)it.size + FREE_SLACK_B) {
        snprintf(msg, cap, "空间不足：需要 %u KB，剩余 %u KB",
                 (unsigned)((it.size + 1024u) / 1024u), (unsigned)(free_b / 1024u));
        return ESP_ERR_NO_MEM;
    }

    FILE *src = fopen(it.path, "rb");
    if (src == NULL) {
        snprintf(msg, cap, "打不开源文件");
        return ESP_ERR_NOT_FOUND;
    }

    /* 目标路径 = FW_STORE_INT_DIR + '/' + basename + ".part"，
     * 留足余量避免 GCC 判 -Werror=format-truncation。 */
    char dst[FW_STORE_PATH_LEN + 24];
    char tmp[FW_STORE_PATH_LEN + 32];
    int plen = snprintf(dst, sizeof(dst), "%s/%s", FW_STORE_INT_DIR, path_basename(it.path));
    if (plen < 0 || (size_t)plen >= sizeof(dst)) {
        fclose(src);
        snprintf(msg, cap, "目标路径过长");
        return ESP_ERR_INVALID_SIZE;
    }
    snprintf(tmp, sizeof(tmp), "%s.part", dst);

    uint8_t *buf = malloc(IMPORT_CHUNK);
    if (buf == NULL) {
        fclose(src);
        snprintf(msg, cap, "内存不足");
        return ESP_ERR_NO_MEM;
    }

    FILE *out = fopen(tmp, "wb");
    if (out == NULL) {
        free(buf);
        fclose(src);
        snprintf(msg, cap, "建不了 %s", tmp);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "导入 %s → %s（%u KB）", it.path, dst, (unsigned)(it.size / 1024u));

    uint32_t copied = 0;
    const uint32_t total = it.size;
    err = ESP_OK;
    while (copied < total) {
        uint32_t want = (total - copied > IMPORT_CHUNK) ? IMPORT_CHUNK : (total - copied);
        size_t got = fread(buf, 1, want, src);
        if (got != want) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
        if (fwrite(buf, 1, got, out) != got) {
            err = ESP_FAIL;
            break;
        }
        copied += (uint32_t)got;
        if ((copied % (512u * 1024u)) < IMPORT_CHUNK) {
            ESP_LOGI(TAG, "  已写 %u/%u KB", (unsigned)(copied / 1024u), (unsigned)(total / 1024u));
        }
    }

    free(buf);
    fclose(src);
    if (fclose(out) != 0 && err == ESP_OK) {
        err = ESP_FAIL;
    }

    if (err != ESP_OK) {
        unlink(tmp);
        snprintf(msg, cap, "写入失败：%s", esp_err_to_name(err));
        return err;
    }

    unlink(dst);                            /* 覆盖同名旧文件时 rename 在 FAT 上不保证覆盖 */
    if (rename(tmp, dst) != 0) {
        unlink(tmp);
        snprintf(msg, cap, "入库失败（rename）");
        return ESP_FAIL;
    }

    fw_store_request_scan();
    snprintf(msg, cap, "已入库 %s", path_basename(dst));
    return ESP_OK;
}

esp_err_t fw_store_remove(int idx)
{
    fw_item_t it;

    if (s_mtx != NULL) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
    }
    if (idx < 0 || idx >= s_count) {
        if (s_mtx != NULL) {
            xSemaphoreGive(s_mtx);
        }
        return ESP_ERR_INVALID_ARG;
    }
    it = s_cache[idx];
    if (s_mtx != NULL) {
        xSemaphoreGive(s_mtx);
    }

    if (it.src != FW_SRC_FLASH) {
        /* 用户的卡不归我们管，误删不可恢复 */
        return ESP_ERR_INVALID_STATE;
    }

    if (unlink(it.path) != 0) {
        return ESP_FAIL;
    }
    fw_store_request_scan();
    return ESP_OK;
}

/* ---------------- 内部存储单产品约束（无 SD 卡升级） ---------------- */

static bool path_is_dir(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

/* 递归删掉一个产品目录里的固件文件（不碰非固件文件），删空后由调用方 rmdir */
static void clear_bin_tree(const char *dir, int *removed, uint32_t *bytes)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        char full[FW_STORE_PATH_LEN];
        if (snprintf(full, sizeof(full), "%s/%s", dir, de->d_name) >=
            (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            clear_bin_tree(full, removed, bytes);
            (void)rmdir(full);       /* 非空时失败，忽略 */
        } else if (S_ISREG(st.st_mode) && has_bin_suffix(de->d_name)) {
            if (unlink(full) == 0) {
                if (removed != NULL) {
                    (*removed)++;
                }
                if (bytes != NULL) {
                    *bytes += (uint32_t)st.st_size;
                }
            } else {
                ESP_LOGW(TAG, "内部存储删不掉 %s（errno=%d）", full, errno);
            }
        }
    }
    closedir(d);
}

/* 扫 /storage/fw 找当前存放的产品，结果缓存到 s_int_prod，UI 只读缓存不做磁盘 IO */
static void detect_int_product(void)
{
    s_int_prod[0] = '\0';
    if (!s_int_mounted) {
        return;
    }
    DIR *d = opendir(FW_STORE_INT_DIR);
    if (d == NULL) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        for (int i = 0; i < prod_count(); i++) {
            const prod_info_t *pc = prod_at(i);
            if (pc == NULL || strcasecmp(de->d_name, pc->key) != 0) {
                continue;
            }
            char sub[FW_STORE_PATH_LEN];
            if (snprintf(sub, sizeof(sub), "%s/%s", FW_STORE_INT_DIR, de->d_name) <
                    (int)sizeof(sub) && path_is_dir(sub)) {
                snprintf(s_int_prod, sizeof(s_int_prod), "%s", pc->key);
                closedir(d);
                return;
            }
        }
    }
    closedir(d);
}

const char *fw_store_int_product(void)
{
    return s_int_prod;
}

esp_err_t fw_store_int_clear_other(const char *keep_product,
                                   int *removed, uint32_t *bytes,
                                   char *old_product, size_t old_cap)
{
    if (removed != NULL) {
        *removed = 0;
    }
    if (bytes != NULL) {
        *bytes = 0;
    }
    if (old_product != NULL && old_cap > 0) {
        old_product[0] = '\0';
    }
    if (!s_int_mounted) {
        return ESP_ERR_INVALID_STATE;
    }

    DIR *d = opendir(FW_STORE_INT_DIR);
    if (d == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        const bool is_keep = (keep_product != NULL && keep_product[0] != '\0' &&
                              strcasecmp(de->d_name, keep_product) == 0);
        char full[FW_STORE_PATH_LEN];
        if (snprintf(full, sizeof(full), "%s/%s", FW_STORE_INT_DIR, de->d_name) >=
            (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            if (is_keep) {
                continue;
            }
            /* 只动已知的产品目录，避免误删用户自己建的其他目录 */
            bool known = false;
            for (int i = 0; i < prod_count(); i++) {
                const prod_info_t *pc = prod_at(i);
                if (pc != NULL && strcasecmp(de->d_name, pc->key) == 0) {
                    known = true;
                    if (old_product != NULL && old_cap > 0) {
                        snprintf(old_product, old_cap, "%s", pc->key);
                    }
                    break;
                }
            }
            if (!known) {
                continue;
            }
            int r = 0;
            uint32_t b = 0;
            clear_bin_tree(full, &r, &b);
            if (removed != NULL) {
                *removed += r;
            }
            if (bytes != NULL) {
                *bytes += b;
            }
            (void)rmdir(full);
        } else if (S_ISREG(st.st_mode) && has_bin_suffix(de->d_name)) {
            /* 旧平铺布局的固件没有产品归属，换产品时一并清掉防串味 */
            if (unlink(full) == 0) {
                if (removed != NULL) {
                    (*removed)++;
                }
                if (bytes != NULL) {
                    *bytes += (uint32_t)st.st_size;
                }
                if (old_product != NULL && old_cap > 0 && old_product[0] == '\0') {
                    snprintf(old_product, old_cap, "old");
                }
            }
        }
    }
    closedir(d);
    detect_int_product();       /* 立即刷新缓存，UI 不用等后台重扫 */
    fw_store_request_scan();
    return ESP_OK;
}

const char *fw_src_str(fw_src_t s)
{
    switch (s) {
    case FW_SRC_SD:    return "SD";
    case FW_SRC_FLASH: return "FLASH";
    default:           return "?";
    }
}

/* ---------------- 后台任务 ---------------- */

static void fw_store_task(void *arg)
{
    (void)arg;
    bool int_tried = false;      /* 首次挂载只试一次，失败不要每 2 s 刷一条错误日志 */
    bool wm_logged = false;      /* 首次扫描后报一次剩余栈，方便现场判断栈够不够 */

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(SCAN_PERIOD_MS));

        /* 内部分区首次挂载可能要格式化 8 MB（秒级），必须在任务里做：
         * 放在 app_main 会直接拖慢开机到第一帧的时间。 */
        if (!int_tried) {
            int_tried = true;
            int_mount();
            /* 这里**不**主动去挂 TF 卡：bsp_sdcard 的开机探测已经推迟到 10 s 后
             * （要让开 C6 的 SDIO bringup，见 sd_task 注释）。首轮扫不到卡里的
             * 固件没关系 —— 卡挂上后下面那段 s_sd_was 对比会补一次重扫。 */
            s_dirty = true;
        }

        /* 探测只会由上层动作触发，挂载状态因此是"事件"了：
         * 每次真正变化（插卡后敲 sd / 刷新）都在这里补一次重扫。 */
        bool sd_now = bsp_sdcard_mounted();
        if (sd_now != s_sd_was) {
            s_sd_was = sd_now;
            s_dirty = true;
            ESP_LOGI(TAG, "TF 卡%s，重新扫描固件库", sd_now ? "已挂载" : "已拔出");
        }

        if (!s_dirty) {
            continue;
        }
        int n = fw_store_scan();
        if (!wm_logged) {
            wm_logged = true;
            ESP_LOGI(TAG, "固件库刷新：%d 项（扫描后剩余栈 %u B）", n,
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
        } else {
            ESP_LOGI(TAG, "固件库刷新：%d 项", n);
        }
    }
}

esp_err_t fw_store_init(void)
{
    if (s_cache == NULL) {
        s_cache = heap_caps_calloc(FW_STORE_MAX, sizeof(fw_item_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_cache == NULL) {
            s_cache = calloc(FW_STORE_MAX, sizeof(fw_item_t));
        }
        if (s_cache == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (s_scan_mtx == NULL) {
        s_scan_mtx = xSemaphoreCreateMutex();
        if (s_scan_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    if (xTaskCreate(fw_store_task, "fw_store", STORE_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "固件仓库任务已启动（挂载与扫描在后台进行）");
    return ESP_OK;
}
