/**
 * @file  fw_dl.c
 * @brief 从清单下载固件到 TF 卡：清单 link → https → .tmp → MD5 → rename
 */
#include "fw_dl.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "dirent.h"

#include "fw_catalog.h"     /* fw_catalog_manifest_path() / fw_catalog_ensure() */
#include "fw_md5.h"
#include "prod_cfg.h"       /* 清单过滤白名单 + 产品 key 归一（wachome ↔ gen3fan） */
#include "fw_sync.h"        /* fw_sync_net_check()：没网时给出同样的原因 */

/* 只借 esp_crt_bundle_attach 一个符号，理由同 fw_sync.c（避免把 mbedtls 头链拉进来） */
extern esp_err_t esp_crt_bundle_attach(void *conf);

static const char *TAG = "fw_dl";

#define DL_TASK_STACK   8192
#define DL_CHUNK        4096

typedef struct {
    char     product[FW_STORE_PROD_LEN];
    char     module[FW_MF_MODULE_LEN];
} dl_job_t;

static fw_dl_status_t   s_st;
static dl_job_t         s_job;
static SemaphoreHandle_t s_mtx = NULL;
static volatile bool    s_abort = false;
static volatile bool    s_running = false;
/* dl_one 里的具体失败原因（中文），外层拼进 s_st.last_err */
static char             s_detail[96];

/* ---------------- 状态 ---------------- */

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

void fw_dl_get(fw_dl_status_t *out)
{
    if (out == NULL) {
        return;
    }
    st_lock();
    *out = s_st;
    st_unlock();
}

/* ---------------- DNS ---------------- */

/* 拿 URL 里的主机名（https://host/path → host）。fw_sync.c 里也有一份同样的小函数，
 * 两边各自 standalone，避免为一个 10 行的解析去加依赖。 */
static void url_host(const char *url, char *out, size_t cap)
{
    out[0] = '\0';
    const char *p = strstr(url, "://");
    p = (p != NULL) ? p + 3 : url;

    size_t n = 0;
    while (p[n] != '\0' && p[n] != '/' && p[n] != ':' && n + 1 < cap) {
        out[n] = p[n];
        n++;
    }
    out[n] = '\0';
}

/* 当前 WiFi 用的 DNS 服务器，写进提示里 —— 用来区分"路由器没给 DNS"还是"给了但不通" */
static void dns_server_str(char *out, size_t cap)
{
    out[0] = '\0';
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (n == NULL) {
        return;
    }

    esp_netif_dns_info_t d;
    if (esp_netif_get_dns_info(n, ESP_NETIF_DNS_MAIN, &d) != ESP_OK) {
        return;
    }
    esp_ip4addr_ntoa(&d.ip.u_addr.ip4, out, cap);
}

/**
 * 先自己解析一次域名，再交给 esp_http_client。
 *
 * 为什么：esp-tls 的报错是 "couldn't get hostname ... getaddrinfo() returns 202"，
 * 从日志上看像是"连不上"，其实是 DNS 挂了；而且不预解析的话，一次 DNS 超时
 * 要干等十几秒（lwIP 默认 DNS 超时）才报错。
 * 这里失败一次就再试一次（lwIP 的 DNS 偶尔会瞬断），仍然失败才报，
 * 并把 EAI 码和当前 DNS 服务器一起写出来。
 */
static bool resolve_host(const char *url, char *msg, size_t cap)
{
    char host[64];
    url_host(url, host, sizeof(host));
    if (host[0] == '\0') {
        snprintf(msg, cap, "URL 里取不到主机名：%.60s", url);
        return false;
    }

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    int rc = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        const int64_t t0 = esp_timer_get_time() / 1000;

        struct addrinfo *r = NULL;
        rc = getaddrinfo(host, "443", &hints, &r);
        if (rc == 0 && r != NULL) {
            freeaddrinfo(r);
            return true;
        }
        if (r != NULL) {
            freeaddrinfo(r);
        }

        /* 只在"很快就失败"时重试：lwIP 的 DNS 超时本身就有十几秒，
         * 一台设备上 6 个文件各等两遍会把现场拖死。快失败多半是瞬断，值得再试一次；
         * 慢慢超时则说明 DNS 就是不通，重试也没用。 */
        const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000 - t0);
        if (attempt == 0 && ms < 3000) {
            ESP_LOGW(TAG, "%s 解析失败（EAI %d，%u ms），800 ms 后重试一次", host, rc,
                     (unsigned)ms);
            vTaskDelay(pdMS_TO_TICKS(800));
            continue;
        }
        break;
    }

    char dns[24];
    dns_server_str(dns, sizeof(dns));
    snprintf(msg, cap, "DNS 解析失败（EAI %d）：%s，DNS 服务器 %s", rc, host,
             (dns[0] != '\0') ? dns : "(没拿到)");
    return false;
}

/* ---------------- 目录与路径 ---------------- */

static bool is_dir(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

/* 选目标目录：已有同一模块的目录就复用，都没有才按清单 key 新建。
 * 别名/大小写不同的目录也算同一模块（fw_store_module_eq 负责归一）：
 *   panel ↔ ctrl_panel
 *   WAC Home: sls_gateway_linux ↔ LINUX、sls_gateway_host ↔ host
 * 否则现场卡上已有 LINUX/ 还会再建一个 sls_gateway_linux/，变成两套目录。 */
static bool pick_dir(char *out, size_t cap, const char *product, const char *key)
{
    char parent[FW_STORE_PATH_LEN];
    if (snprintf(parent, sizeof(parent), "%s/%s", FW_STORE_FW_ROOT, product) >=
        (int)sizeof(parent)) {
        return false;
    }

    if (snprintf(out, cap, "%s/%s", parent, key) >= (int)cap) {
        return false;
    }
    if (is_dir(out)) {
        return true;
    }

    DIR *d = opendir(parent);
    if (d != NULL) {
        bool found = false;
        struct dirent *de;
        while (!found && (de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.') {
                continue;
            }
            if (!fw_store_module_eq(de->d_name, key)) {
                continue;
            }
            char alt[FW_STORE_PATH_LEN];
            if (snprintf(alt, sizeof(alt), "%s/%s", parent, de->d_name) <
                    (int)sizeof(alt) && is_dir(alt)) {
                snprintf(out, cap, "%s", alt);
                found = true;
            }
        }
        closedir(d);
        if (found) {
            return true;
        }
    }

    /* 都没有：建出来 */
    (void)mkdir(FW_STORE_FW_ROOT, 0777);
    (void)mkdir(parent, 0777);
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "建不了目录 %s（errno=%d）", out, errno);
        return false;
    }
    return true;
}

/* 目录里是不是已经有这个模块、这个版本的包了。
 *
 * 为什么不能只看目标文件名：清单里 panel 模块的 link 叫 `CTRL_PANEL-05-23-0000.bin`，
 * 而卡上现场那个目录叫 `panel/`、里面多半是 `PANEL-05-23-0000.bin` ——
 * 只比文件名会当成"缺"，下一份重复的进来。所以按"模块归属 + 版本号"比。 */
static bool dir_has_version(const char *dir, const fw_mf_item_t *it)
{
    DIR *d = opendir(dir);
    if (d == NULL) {
        return false;
    }

    const bool has_ver = (it->version[0] != '\0');
    bool found = false;

    struct dirent *de;
    while (!found && (de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') {
            continue;
        }
        if (!fw_store_name_is_module(de->d_name, it->module)) {
            continue;
        }
        if (!has_ver) {
            /* 清单没给版本号时没法比版本，只能认"有同类文件" */
            found = true;
            break;
        }
        char v[16];
        if (fw_ver_from_name(de->d_name, v, sizeof(v)) && strcmp(v, it->version) == 0) {
            found = true;
        }
    }
    closedir(d);
    return found;
}

/* ---------------- 单条下载 ---------------- */

typedef struct {
    FILE      *f;
    fw_md5_ctx_t md5;
    uint32_t   bytes;
    uint32_t   total;
    int        idx;
} dl_ctx_t;

static esp_err_t on_data(esp_http_client_event_t *e)
{
    dl_ctx_t *c = (dl_ctx_t *)e->user_data;

    /* 抓 Content-Length：进度条要百分比就得知道总大小 */
    if (e->event_id == HTTP_EVENT_ON_HEADER && c != NULL && e->header_key != NULL &&
        e->header_value != NULL && strcasecmp(e->header_key, "Content-Length") == 0) {
        c->total = (uint32_t)strtoul(e->header_value, NULL, 10);
        st_lock();
        s_st.total = c->total;
        st_unlock();
        return ESP_OK;
    }

    if (e->event_id != HTTP_EVENT_ON_DATA || c == NULL || e->data == NULL || e->data_len <= 0) {
        return ESP_OK;
    }
    if (s_abort) {
        ESP_LOGW(TAG, "用户取消，中断下载");
        return ESP_FAIL;                    /* 让 perform 提前结束 */
    }

    if (fwrite(e->data, 1, (size_t)e->data_len, c->f) != (size_t)e->data_len) {
        ESP_LOGE(TAG, "写 tmp 文件失败（卡满/写保护？）");
        return ESP_FAIL;
    }
    fw_md5_update(&c->md5, e->data, (size_t)e->data_len);

    c->bytes += (uint32_t)e->data_len;
    st_lock();
    s_st.sent = c->bytes;
    st_unlock();
    return ESP_OK;
}

/**
 * 下载一条并校验落盘。
 * @return ESP_OK 成功；ESP_ERR_NOT_FOUND 本地已有（跳过）；其它 = 失败
 */
static esp_err_t dl_one(const fw_mf_item_t *it, const char *dir)
{
    s_detail[0] = '\0';

    char url[192];
    if (!fw_link_to_url(it->link, url, sizeof(url))) {
        ESP_LOGE(TAG, "%s/%s 清单里没有可用的 link", it->product, it->module);
        return ESP_ERR_INVALID_ARG;
    }

    /* 先解析域名：DNS 不通时别让后面干等十几秒，也便于给出准确原因 */
    char dmsg[96];
    if (!resolve_host(url, dmsg, sizeof(dmsg))) {
        snprintf(s_detail, sizeof(s_detail), "%s", dmsg);
        ESP_LOGE(TAG, "%s", dmsg);
        return ESP_ERR_INVALID_STATE;
    }

    char name[FW_STORE_NAME_LEN];
    fw_mf_file_name(it, name, sizeof(name));

    char target[FW_STORE_PATH_LEN];
    char tmp[FW_STORE_PATH_LEN + 8];
    if (snprintf(target, sizeof(target), "%s/%s", dir, name) >= (int)sizeof(target) ||
        snprintf(tmp, sizeof(tmp), "%s.tmp", target) >= (int)sizeof(tmp)) {
        ESP_LOGE(TAG, "路径过长：%s/%s", dir, name);
        return ESP_ERR_INVALID_SIZE;
    }

    /* 同名文件在 = 这个版本已经有了（文件名里带版本号） */
    struct stat st;
    if (stat(target, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        ESP_LOGI(TAG, "%s 已存在（%u KB），跳过", name, (unsigned)(st.st_size / 1024));
        return ESP_ERR_NOT_FOUND;
    }

    /* 名字不同但模块 + 版本相同（PANEL-… vs CTRL_PANEL-…）：也不再下一份 */
    if (dir_has_version(dir, it)) {
        ESP_LOGI(TAG, "%s/%s 已有同版本（%s）的包，跳过下载", it->module,
                 it->version, name);
        return ESP_ERR_NOT_FOUND;
    }

    FILE *f = fopen(tmp, "wb");
    if (f == NULL) {
        snprintf(s_detail, sizeof(s_detail), "建不了 .tmp（TF 卡没挂载或写保护）");
        ESP_LOGE(TAG, "建不了 %s（卡没挂载/写保护？）", tmp);
        return ESP_ERR_NOT_FOUND;
    }

    dl_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.f = f;
    fw_md5_init(&ctx.md5);

    ESP_LOGI(TAG, "↓ %s", url);

    const esp_http_client_config_t cfg = {
        .url               = url,
        .method            = HTTP_METHOD_GET,
        .timeout_ms        = 15000,
        .buffer_size       = 2048,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler     = on_data,
        .user_data         = &ctx,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        fclose(f);
        unlink(tmp);
        return ESP_FAIL;
    }

    const int64_t t0 = esp_timer_get_time() / 1000;
    const esp_err_t err = esp_http_client_perform(c);
    const int status = esp_http_client_get_status_code(c);
    const int64_t clen = esp_http_client_get_content_length(c);
    esp_http_client_cleanup(c);

    const int cl = fclose(f);
    if (cl != 0) {
        unlink(tmp);
        ESP_LOGE(TAG, "%s 关闭失败（写盘出错？）", tmp);
        return ESP_FAIL;
    }

    const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000 - t0);

    if (err != ESP_OK || status != 200) {
        unlink(tmp);
        if (status > 0) {
            snprintf(s_detail, sizeof(s_detail), "HTTP %d", status);
        } else if (err == ESP_ERR_TIMEOUT) {
            snprintf(s_detail, sizeof(s_detail), "超时（%u 字节后停下）", (unsigned)ctx.bytes);
        } else {
            snprintf(s_detail, sizeof(s_detail), "连接失败：%s", esp_err_to_name(err));
        }
        ESP_LOGE(TAG, "下载失败：%s（%u 字节）", s_detail, (unsigned)ctx.bytes);
        return (err != ESP_OK) ? err : ESP_FAIL;
    }

    /* 大小：能拿到 Content-Length 就对一下，抓"传一半" */
    if (clen > 0 && (uint64_t)ctx.bytes != (uint64_t)clen) {
        unlink(tmp);
        snprintf(s_detail, sizeof(s_detail), "字节数不符：收到 %u，应为 %u",
                 (unsigned)ctx.bytes, (unsigned)clen);
        ESP_LOGE(TAG, "%s", s_detail);
        return ESP_FAIL;
    }
    if (ctx.bytes == 0) {
        unlink(tmp);
        snprintf(s_detail, sizeof(s_detail), "收到 0 字节");
        ESP_LOGE(TAG, "%s", s_detail);
        return ESP_FAIL;
    }

    /* MD5：清单给了就必须对上，否则不许落盘 */
    char hex[FW_MD5_HEX_LEN];
    uint8_t digest[FW_MD5_LEN];
    fw_md5_final(&ctx.md5, digest);
    fw_md5_hex(digest, hex);

    if (it->md5[0] != '\0' && strcasecmp(hex, it->md5) != 0) {
        unlink(tmp);
        snprintf(s_detail, sizeof(s_detail), "MD5 不符（实得 %.8s…，清单 %.8s…）", hex, it->md5);
        ESP_LOGE(TAG, "%s（旧文件保持不动）", s_detail);
        return ESP_FAIL;
    }

    /* 原子替换：先删旧的再 rename（FAT 上 rename 到已存在目标不保证覆盖） */
    unlink(target);
    if (rename(tmp, target) != 0) {
        unlink(tmp);
        snprintf(s_detail, sizeof(s_detail), "rename 到正式文件名失败（卡满？）");
        ESP_LOGE(TAG, "rename 到 %s 失败", target);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "✓ %s  %u KB  %u ms  md5=%s%s", name, (unsigned)(ctx.bytes / 1024),
             (unsigned)ms, hex, (it->md5[0] == '\0') ? "（清单没给 MD5）" : "（与清单一致）");
    return ESP_OK;
}

/* ---------------- 批次任务 ---------------- */

static void dl_task(void *arg)
{
    (void)arg;

    /* 清单解析结果：48 条 × ~240 B ≈ 11.5 KB，一次性堆分配（宿主机也是这条路） */
    fw_mf_item_t *items = malloc(sizeof(fw_mf_item_t) * FW_MF_MAX);
    if (items == NULL) {
        st_lock();
        s_st.st = FW_DL_DONE;
        snprintf(s_st.last_err, sizeof(s_st.last_err), "内存不足（清单表）");
        s_st.fail = 1;
        st_unlock();
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    /* 清单路径来自目录模块：没建过就先建一次（顺带把清单解析做掉）。
     * 先重扫固件库，保证下面"卡上是否已有同版本"的判断基于最新文件。 */
    (void)fw_store_scan();
    (void)fw_catalog_ensure();
    const char *mf = fw_catalog_manifest_path();
    int n = 0;
    esp_err_t err = ESP_ERR_NOT_FOUND;
    if (mf != NULL && mf[0] != '\0') {
        /* 按支持产品白名单解析：清单里还有未适配产品，别让它们挤占输出表；
         * 解析时产品 key 已归一到工具 key（gen3fan → wachome）。 */
        int npkeys = 0;
        const char *const *pkeys = prod_manifest_keys(&npkeys);
        err = fw_manifest_load_filter(mf, items, FW_MF_MAX, &n, pkeys, npkeys);
    }

    if (err != ESP_OK) {
        st_lock();
        s_st.st = FW_DL_DONE;
        snprintf(s_st.last_err, sizeof(s_st.last_err),
                 "没有可用的清单，先敲 fwsync 拉一份（或拷 manifest.json 进卡）");
        s_st.fail = 1;
        st_unlock();
        free(items);
        s_running = false;
        vTaskDelete(NULL);
        return;
    }

    /* 先把要处理的条目挑出来（产品 + 模块过滤 + 卡上已是最新的跳过）。
     * 模块比较必须走 fw_store_module_eq()：清单里 panel 的 key 是 `ctrl_panel`，
     * 命令和界面传的是 `panel`，严格 strcasecmp 会一条都筛不出来。
     * 版本已经一致的不算进总数、也不再进入下载循环：界面此前已经做过对比，
     * 点"下载最新"只应下真正缺的/版本有变的那几份，而不是全部走一遍再逐个跳过。 */
    int todo = 0;
    int uptodate = 0;
    for (int i = 0; i < n; i++) {
        const prod_info_t *pi = prod_by_key(items[i].product);
        if (pi == NULL ||
            prod_find_mod_key(pi, items[i].module) == NULL) {
            continue;               /* 只下载各产品模块表里支持的固件 */
        }
        if (s_job.product[0] != '\0' &&
            strcasecmp(items[i].product, s_job.product) != 0) {
            continue;
        }
        if (s_job.module[0] != '\0' &&
            !fw_store_module_eq(items[i].module, s_job.module)) {
            continue;
        }
        if (fw_catalog_has_ver(items[i].product, items[i].module, items[i].version)) {
            uptodate++;
            continue;               /* 卡上已有同版本：不列入本次下载 */
        }
        todo++;
    }

    st_lock();
    s_st.n = todo;
    st_unlock();

    ESP_LOGI(TAG, "开始下载：产品=%s 模块=%s 需下载 %d 条（已最新 %d 条跳过，清单 %s）",
             s_job.product[0] ? s_job.product : "(全部)",
             s_job.module[0] ? s_job.module : "(全部)",
             todo, uptodate, mf);

    int idx = 0;
    for (int i = 0; i < n; i++) {
        if (s_abort) {
            break;
        }
        const prod_info_t *pi = prod_by_key(items[i].product);
        if (pi == NULL ||
            prod_find_mod_key(pi, items[i].module) == NULL) {
            continue;
        }
        if (s_job.product[0] != '\0' &&
            strcasecmp(items[i].product, s_job.product) != 0) {
            continue;
        }
        if (s_job.module[0] != '\0' &&
            !fw_store_module_eq(items[i].module, s_job.module)) {
            continue;
        }
        if (fw_catalog_has_ver(items[i].product, items[i].module, items[i].version)) {
            continue;               /* 与上面统计一致：已是最新的不下 */
        }

        char dir[FW_STORE_PATH_LEN];
        if (!pick_dir(dir, sizeof(dir), items[i].product, items[i].module)) {
            st_lock();
            s_st.fail++;
            snprintf(s_st.last_err, sizeof(s_st.last_err), "目标目录建不出来");
            st_unlock();
            idx++;
            continue;
        }

        char name[FW_STORE_NAME_LEN];
        fw_mf_file_name(&items[i], name, sizeof(name));

        st_lock();
        s_st.cur = idx;
        snprintf(s_st.cur_name, sizeof(s_st.cur_name), "%s", name);
        s_st.sent  = 0;
        s_st.total = 0;
        st_unlock();

        const esp_err_t r = dl_one(&items[i], dir);

        st_lock();
        if (r == ESP_OK) {
            s_st.ok++;
        } else if (r == ESP_ERR_NOT_FOUND) {
            s_st.skip++;
        } else {
            s_st.fail++;
            snprintf(s_st.last_err, sizeof(s_st.last_err), "%.40s：%.48s",
                     name, (s_detail[0] != '\0') ? s_detail : esp_err_to_name(r));
        }
        st_unlock();

        idx++;
    }

    free(items);

    st_lock();
    s_st.st  = FW_DL_DONE;
    s_st.cur = -1;
    const int ok = s_st.ok;
    const int skip = s_st.skip;
    const int fail = s_st.fail;
    st_unlock();

    ESP_LOGI(TAG, "下载结束：成功 %d，跳过 %d，失败 %d%s", ok, skip, fail,
             s_abort ? "（已取消）" : "");

    s_running = false;
    vTaskDelete(NULL);
}

/* ---------------- 对外接口 ---------------- */

esp_err_t fw_dl_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(&s_st, 0, sizeof(s_st));
    s_st.st  = FW_DL_IDLE;
    s_st.cur = -1;
    return ESP_OK;
}

esp_err_t fw_dl_start(const char *product, const char *module)
{
    if (s_mtx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    /* 没网就别开始了：判定和 fw_sync 一致（只有 WiFi 是上网出口） */
    char why[96];
    if (fw_sync_net_check(why, sizeof(why)) != FW_SYNC_OK) {
        st_lock();
        s_st.st = FW_DL_IDLE;
        snprintf(s_st.last_err, sizeof(s_st.last_err), "没有网络：%.70s", why);
        st_unlock();
        ESP_LOGE(TAG, "没有网络：%s", why);
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_job, 0, sizeof(s_job));
    if (product != NULL && product[0] != '\0') {
        /* 认工具 key 也认清单 key（gen3fan → wachome），解析结果里是工具 key */
        snprintf(s_job.product, sizeof(s_job.product), "%s", prod_canon_key(product));
    }
    if (module != NULL && module[0] != '\0') {
        snprintf(s_job.module, sizeof(s_job.module), "%s", module);
    }

    s_abort = false;

    st_lock();
    memset(&s_st, 0, sizeof(s_st));
    s_st.st  = FW_DL_RUNNING;
    s_st.cur = -1;
    snprintf(s_st.product, sizeof(s_st.product), "%s", s_job.product);
    snprintf(s_st.module, sizeof(s_st.module), "%s", s_job.module);
    st_unlock();

    s_running = true;
    if (xTaskCreate(dl_task, "fw_dl", DL_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
        s_running = false;
        st_lock();
        s_st.st = FW_DL_IDLE;
        st_unlock();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void fw_dl_cancel(void)
{
    if (s_running) {
        s_abort = true;
        ESP_LOGW(TAG, "请求取消下载");
    }
}

bool fw_dl_busy(void)
{
    return s_running;
}
