/**
 * @file  sp_record.c
 * @brief 特殊版本已刷写包记录（NVS 小表 + 包内容 MD5 比对）
 */
#include "sp_record.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "nvs.h"

#include "fw_md5.h"
#include "fw_manifest.h"    /* fw_ver_cmp */

static const char *TAG = "sp_record";

#define SP_REC_NS        "spflash"
#define SP_REC_KEY       "recs"
#define SP_REC_MAGIC     0x31525053u   /* "SPR1" */
#define SP_REC_MAX       16

typedef struct {
    uint8_t  valid;         /* 1 = 有效槽 */
    uint8_t  module;        /* fw_module_t */
    uint8_t  mac[6];
    uint32_t size;          /* 包大小（字节） */
    uint8_t  md5[FW_MD5_LEN];
    char     name[24];      /* 文件名（仅用于日志辨认，不参与匹配） */
    char     ver_run[16];   /* 复核时设备上报的运行版本 */
} sp_rec_t;

typedef struct {
    uint32_t magic;
    uint32_t next;          /* 满表时轮转淘汰下标 */
    sp_rec_t rec[SP_REC_MAX];
} sp_blob_t;

static bool mac_is_zero(const uint8_t mac[6])
{
    if (mac == NULL) {
        return true;
    }
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static const char *base_name(const char *path)
{
    if (path == NULL) {
        return "";
    }
    const char *a = strrchr(path, '/');
    const char *b = strrchr(path, '\\');
    const char *p = (a > b) ? a : b;
    return (p != NULL) ? (p + 1) : path;
}

/* 读整张记录表；失败/空白时返回全 0 的表（magic=0 表示没有可用记录）。 */
static sp_blob_t *blob_load(void)
{
    sp_blob_t *b = calloc(1, sizeof(*b));
    if (b == NULL) {
        return NULL;
    }

    nvs_handle_t h;
    if (nvs_open(SP_REC_NS, NVS_READONLY, &h) != ESP_OK) {
        return b;       /* 还没写过记录：等价于空表 */
    }
    size_t len = sizeof(*b);
    if (nvs_get_blob(h, SP_REC_KEY, b, &len) != ESP_OK ||
        len != sizeof(*b) || b->magic != SP_REC_MAGIC) {
        memset(b, 0, sizeof(*b));
    }
    nvs_close(h);
    return b;
}

static esp_err_t blob_save(const sp_blob_t *b)
{
    if (b == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open(SP_REC_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(h, SP_REC_KEY, b, sizeof(*b));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static sp_rec_t *rec_find(sp_blob_t *b, const uint8_t mac[6], fw_module_t module)
{
    for (int i = 0; i < SP_REC_MAX; i++) {
        sp_rec_t *r = &b->rec[i];
        if (r->valid && r->module == (uint8_t)module &&
            memcmp(r->mac, mac, sizeof(r->mac)) == 0) {
            return r;
        }
    }
    return NULL;
}

esp_err_t sp_record_note(const uint8_t mac[6], fw_module_t module,
                         const char *path, uint32_t size, const char *ver_run)
{
    if (mac_is_zero(mac) || path == NULL || path[0] == '\0' || size == 0 ||
        ver_run == NULL || ver_run[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t digest[FW_MD5_LEN];
    if (!fw_md5_file(path, digest)) {
        ESP_LOGW(TAG, "算不了包 MD5（%s），本次不记录", path);
        return ESP_FAIL;
    }

    sp_blob_t *b = blob_load();
    if (b == NULL) {
        return ESP_ERR_NO_MEM;
    }
    b->magic = SP_REC_MAGIC;

    sp_rec_t *r = rec_find(b, mac, module);
    if (r == NULL) {
        /* 先找空槽，满了按轮转淘汰最旧的一格 */
        for (int i = 0; i < SP_REC_MAX; i++) {
            if (!b->rec[i].valid) {
                r = &b->rec[i];
                break;
            }
        }
        if (r == NULL) {
            r = &b->rec[b->next % SP_REC_MAX];
            b->next++;
        }
    }
    memset(r, 0, sizeof(*r));
    r->valid  = 1;
    r->module = (uint8_t)module;
    memcpy(r->mac, mac, sizeof(r->mac));
    r->size = size;
    memcpy(r->md5, digest, sizeof(r->md5));
    snprintf(r->name, sizeof(r->name), "%s", base_name(path));
    snprintf(r->ver_run, sizeof(r->ver_run), "%s", ver_run);

    const esp_err_t err = blob_save(b);
    char hex[FW_MD5_HEX_LEN];
    fw_md5_hex(digest, hex);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "记录已刷写：%s %02X%02X%02X%02X%02X%02X %s/%u B MD5=%.8s… 设备版本=%s",
                 r->name,
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                 fw_module_str(module), (unsigned)size, hex, ver_run);
    } else {
        ESP_LOGW(TAG, "记录保存失败：%s（%s）", esp_err_to_name(err), r->name);
    }
    free(b);
    return err;
}

bool sp_record_is_done(const uint8_t mac[6], fw_module_t module,
                       const char *path, uint32_t size, const char *ver_run)
{
    if (mac_is_zero(mac) || path == NULL || path[0] == '\0' ||
        size == 0 || ver_run == NULL || ver_run[0] == '\0') {
        return false;
    }

    sp_blob_t *b = blob_load();
    if (b == NULL) {
        return false;
    }
    bool done = false;
    const sp_rec_t *r = rec_find(b, mac, module);
    if (r != NULL && r->size == size && r->ver_run[0] != '\0' &&
        fw_ver_cmp(r->ver_run, ver_run) == 0) {
        /* 大小和运行版本都对上了，再算一次包内容 MD5 确认是同一份镜像：
         * 同名同大小但重新编译过的包 MD5 会变，不能被误跳过。 */
        uint8_t digest[FW_MD5_LEN];
        if (fw_md5_file(path, digest) && memcmp(digest, r->md5, sizeof(digest)) == 0) {
            done = true;
        }
    }
    free(b);
    return done;
}
