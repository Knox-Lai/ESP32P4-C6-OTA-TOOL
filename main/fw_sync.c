/**
 * @file  fw_sync.c
 * @brief 在线固件清单拉取（HTTPS GET → 必要时 gunzip → .tmp → rename）
 *
 * 设计前提：**没网也要能用**。所以这里把"为什么没拉成"分得很细，
 * 并且任何失败都不碰旧缓存 —— 上层（fw_catalog）继续按卡上内容工作。
 */
#include "fw_sync.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"     /* ESP_ERR_ESP_TLS：区分"握手失败"与"连不上" */
#include "miniz.h"          /* ROM 里的 tinfl_decompress_mem_to_mem（gzip 解压用） */

#include "bsp_sdcard.h"
#include "fw_store.h"
#include "net_eth.h"
#include "net_wifi.h"

/* 只借 esp_crt_bundle_attach 这一个符号。include <esp_crt_bundle.h> 会把整条
 * mbedtls 头链（含 tf-psa-crypto 的生成配置头）拉进来，跟本文件无关；
 * 原型与 IDF 的 `esp_err_t esp_crt_bundle_attach(void *conf)` 一致。
 * 链接期由 REQUIRES 里的 mbedtls 组件提供实现。 */
extern esp_err_t esp_crt_bundle_attach(void *conf);

static const char *TAG = "fw_sync";

/* ---------------- 文案 ---------------- */

const char *fw_sync_err_str(fw_sync_err_t e)
{
    switch (e) {
    case FW_SYNC_OK:            return "成功";
    case FW_SYNC_ERR_NO_NET:    return "没有网络";
    case FW_SYNC_ERR_DNS:       return "DNS 解析失败";
    case FW_SYNC_ERR_CONNECT:   return "连不上服务器";
    case FW_SYNC_ERR_TLS:       return "HTTPS 握手失败";
    case FW_SYNC_ERR_TIMEOUT:   return "超时";
    case FW_SYNC_ERR_HTTP:      return "服务器返回错误";
    case FW_SYNC_ERR_NOT_JSON:  return "返回内容不是清单";
    case FW_SYNC_ERR_GZIP:      return "解压失败";
    case FW_SYNC_ERR_STORAGE:   return "没有可写的存储";
    case FW_SYNC_ERR_IO:        return "写入失败";
    case FW_SYNC_ERR_NOMEM:     return "内存不足";
    default:                    return "未知错误";
    }
}

const char *fw_sync_err_hint(fw_sync_err_t e)
{
    switch (e) {
    case FW_SYNC_OK:
        return "不需要处理";
    case FW_SYNC_ERR_NO_NET:
        return "先让 WiFi 连上路由器（以太网口只给设备发地址，不能上网）";
    case FW_SYNC_ERR_DNS:
        return "WiFi 通了但解析不了域名：检查路由器的 DNS，或把 WiFi 重连一次";
    case FW_SYNC_ERR_CONNECT:
        return "网络能出但连不上 S3：可能被防火墙拦了 443，或现场网络限制了外网";
    case FW_SYNC_ERR_TLS:
        return "证书校验失败多半是系统时间不对：串口执行 time set 校正后重试";
    case FW_SYNC_ERR_TIMEOUT:
        return "网络太慢或信号弱：靠近路由器重试一次";
    case FW_SYNC_ERR_HTTP:
        return "看 HTTP 码：404 = 清单地址换了，403 = 没权限，5xx = 服务器故障";
    case FW_SYNC_ERR_NOT_JSON:
        return "拿到的是网页/错误页：多半是被网关劫持或代理拦截了";
    case FW_SYNC_ERR_GZIP:
        return "数据被截断：重试一次；连续失败说明链路不稳";
    case FW_SYNC_ERR_STORAGE:
        return "插一张 FAT32 的 TF 卡（清单要存下来，下次离线才能用）";
    case FW_SYNC_ERR_IO:
        return "检查 TF 卡是否写保护/已满/松脱";
    case FW_SYNC_ERR_NOMEM:
        return "重启工具后再试";
    default:
        return "重试一次；连续失败联系研发";
    }
}

/* ---------------- 网络预检 ---------------- */

fw_sync_err_t fw_sync_net_check(char *detail, size_t cap)
{
    if (detail == NULL || cap == 0) {
        return FW_SYNC_ERR_NO_NET;
    }

    const char *ip = net_wifi_ip();
    if (net_wifi_enabled() && ip != NULL && ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0) {
        snprintf(detail, cap, "WiFi 已连接，本机 %s", ip);
        return FW_SYNC_OK;
    }

    if (!net_wifi_enabled()) {
        snprintf(detail, cap, "WiFi 没开%s",
                 net_eth_link_up() ? "（以太网口在给设备发地址，不是上网出口）" : "，网线也没插");
        return FW_SYNC_ERR_NO_NET;
    }

    snprintf(detail, cap, "WiFi %s，还没拿到地址（先去 WiFi 页连路由器）",
             net_wifi_state_str());
    return FW_SYNC_ERR_NO_NET;
}

/* 拿 URL 里的主机名（https://host/path → host） */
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

/* 先把域名解出来再发请求：否则 DNS 失败和 TLS 失败都会报成同一个含糊错误 */
static bool dns_resolve(const char *host, char *detail, size_t cap)
{
    /* 兜底：以太网链路 up / IP Scan 切换可能把 lwIP 全局 DNS 清空，
     * 解析前先尝试用 WiFi DHCP 记下的 DNS 恢复一次。 */
    net_wifi_dns_restore();

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *r = NULL;
    const int rc = getaddrinfo(host, "443", &hints, &r);
    if (rc != 0 || r == NULL) {
        /* lwIP 的 netdb.h 没导 gai_strerror，直接给 EAI 码，配合 hint 足够判断方向 */
        net_wifi_dns_log(host);
        snprintf(detail, cap, "%s 解析不了（EAI %d）", host, rc);
        return false;
    }
    freeaddrinfo(r);
    return true;
}

/* ---------------- 换源 ---------------- */

/* 读一个"只放了一行 URL"的文件。成功返回 true 且 out 里是 http(s) 开头的串 */
static bool read_url_line(const char *path, char *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }

    char buf[512];
    const size_t got = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (got == 0) {
        return false;
    }
    buf[got] = '\0';

    /* 跳过 UTF-8 BOM 与空白 */
    size_t i = 0;
    if ((unsigned char)buf[0] == 0xEF && (unsigned char)buf[1] == 0xBB &&
        (unsigned char)buf[2] == 0xBF) {
        i = 3;
    }
    while (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n') {
        i++;
    }
    if (strncmp(buf + i, "http", 4) != 0) {
        return false;
    }

    /* 认到换行/引号/空白为止 */
    size_t n = 0;
    while (buf[i] != '\0' && buf[i] != '\r' && buf[i] != '\n' && buf[i] != '"' &&
           buf[i] != ' ' && buf[i] != '\t' && n + 1 < cap) {
        out[n++] = buf[i++];
    }
    out[n] = '\0';
    return (n > 8);
}

static void write_url_line(const char *path, const char *url)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        ESP_LOGW(TAG, "存不下换源地址 %s", path);
        return;
    }
    fprintf(f, "%s\n", url);
    fclose(f);
}

/* 决定这次请求谁：换源文件 > 缓存里的 URL 指针 > 编译期默认 */
static void resolve_url(char *url, size_t cap)
{
    char tmp[192];

    snprintf(url, cap, "%s", FW_SYNC_MANIFEST_URL);

    if (read_url_line(FW_SYNC_URL_PATH, tmp, sizeof(tmp))) {
        snprintf(url, cap, "%s", tmp);
        return;
    }

    if (read_url_line(FW_SYNC_CACHE_PATH, tmp, sizeof(tmp))) {
        /* 有人直接把一行 URL 写进 manifest.json。这里认下来，同时转存成
         * manifest.url —— 否则本次下载会把这个指针覆盖成清单内容。 */
        snprintf(url, cap, "%s", tmp);
        write_url_line(FW_SYNC_URL_PATH, tmp);
        ESP_LOGW(TAG, "manifest.json 里是一个链接，已转存到 %s", FW_SYNC_URL_PATH);
    }
}

/* 缓存写到哪：有 TF 卡写卡，没卡写内部 storage；都不可写返回 NULL */
static const char *pick_cache_path(bool *on_sd)
{
    if (on_sd != NULL) {
        *on_sd = false;
    }
    if (bsp_sdcard_mounted()) {
        if (mkdir(FW_STORE_FW_ROOT, 0777) != 0 && errno != EEXIST) {
            ESP_LOGW(TAG, "建不了 %s：errno=%d", FW_STORE_FW_ROOT, errno);
        }
        if (on_sd != NULL) {
            *on_sd = true;
        }
        return FW_SYNC_CACHE_PATH;
    }
    if (fw_store_int_mounted()) {
        return FW_SYNC_CACHE_ALT;
    }
    return NULL;
}

/* ---------------- gzip ---------------- */

/* gzip 头长度（含 FEXTRA/FNAME/FCOMMENT/FHCRC 可选段）。不是 gzip 返回 0 */
static size_t gzip_hdr_len(const uint8_t *p, size_t n)
{
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) {
        return 0;
    }
    const uint8_t flg = p[3];
    size_t off = 10;

    if (flg & 0x04) {                       /* FEXTRA */
        if (off + 2 > n) {
            return 0;
        }
        off += 2u + ((size_t)p[off] | ((size_t)p[off + 1] << 8));
    }
    if (flg & 0x08) {                       /* FNAME（零结尾） */
        while (off < n && p[off] != 0) {
            off++;
        }
        off++;
    }
    if (flg & 0x10) {                       /* FCOMMENT（零结尾） */
        while (off < n && p[off] != 0) {
            off++;
        }
        off++;
    }
    if (flg & 0x02) {                       /* FHCRC */
        off += 2;
    }

    /* 头 + 8 字节 trailer 都必须留在输入里 */
    return (off + 8 <= n) ? off : 0;
}

/**
 * gzip 解压到 out。
 *
 * S3 上这份清单是以 Content-Encoding: gzip 存的，而且请求 Accept-Encoding: identity
 * 也照旧返回压缩字节（对象元数据就是这么存的），所以必须自己解。
 * gzip 的负载就是一段 raw deflate，P4 的 ROM 自带 tinfl（miniz），
 * 跳过 10 字节头、砍掉 8 字节 trailer 直接喂进去，不需要引入 zlib 组件。
 *
 * @return 解压后的字节数；失败返回 -1
 */
static int gunzip_to(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap)
{
    const size_t hdr = gzip_hdr_len(in, in_len);
    if (hdr == 0) {
        ESP_LOGE(TAG, "gzip 头不合法（%u 字节）", (unsigned)in_len);
        return -1;
    }

    const size_t body = in_len - hdr - 8;   /* 去掉 8 字节 trailer */
    tinfl_decompressor *r = heap_caps_malloc(sizeof(tinfl_decompressor),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (r == NULL) {
        r = malloc(sizeof(tinfl_decompressor));
    }
    if (r == NULL) {
        ESP_LOGE(TAG, "解压状态机申请失败（%u 字节）", (unsigned)sizeof(tinfl_decompressor));
        return -1;
    }

    tinfl_init(r);
    size_t in_bytes = body;
    size_t out_bytes = out_cap;
    const tinfl_status st = tinfl_decompress(r, in + hdr, &in_bytes, out, out, &out_bytes,
                                             TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    free(r);

    if (st != TINFL_STATUS_DONE || out_bytes == 0 || out_bytes >= out_cap) {
        ESP_LOGE(TAG, "解压失败（status=%d，压缩 %u 字节，输出 %u/%u）",
                 (int)st, (unsigned)body, (unsigned)out_bytes, (unsigned)out_cap);
        return -1;
    }
    return (int)out_bytes;
}

/* ---------------- 下载 ---------------- */

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
} dl_ctx_t;

static esp_err_t on_data(esp_http_client_event_t *e)
{
    dl_ctx_t *c = (dl_ctx_t *)e->user_data;

    if (e->event_id != HTTP_EVENT_ON_DATA || c == NULL || e->data == NULL || e->data_len <= 0) {
        return ESP_OK;
    }
    if (c->len + (uint32_t)e->data_len > c->cap) {
        ESP_LOGE(TAG, "响应超过 %u 字节上限，放弃", (unsigned)c->cap);
        return ESP_FAIL;
    }
    memcpy(c->buf + c->len, e->data, (size_t)e->data_len);
    c->len += (uint32_t)e->data_len;
    return ESP_OK;
}

/* 内容必须像一份 JSON（跳过空白后首个字节是 '{'） */
static bool looks_like_json(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == ' ' || p[i] == '\t' || p[i] == '\r' || p[i] == '\n') {
            continue;
        }
        return p[i] == '{';
    }
    return false;
}

/* esp_err_t + errno → 细分原因。能把"连不上"和"握手失败"分开，现场才有得查 */
static fw_sync_err_t classify(esp_err_t err, int sock_errno, char *detail, size_t cap)
{
    if (err == ESP_OK) {
        return FW_SYNC_OK;
    }

    /* esp-tls 的错误码集中在 ESP_ERR_ESP_TLS_BASE 起的 0x100 区间，里面还能再分：
     * 解析不了域名 / 连不上主机 / 连接超时 / 真正的握手（证书）失败。 */
    if ((int)err >= ESP_ERR_ESP_TLS_BASE && (int)err < ESP_ERR_ESP_TLS_BASE + 0x100) {
        if (err == ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME) {
            snprintf(detail, cap, "TLS 阶段域名解析失败（%s）", esp_err_to_name(err));
            return FW_SYNC_ERR_DNS;
        }
        if (err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT ||
            err == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT) {
            snprintf(detail, cap, "TLS 阶段超时（%s）", esp_err_to_name(err));
            return FW_SYNC_ERR_TIMEOUT;
        }
        if (err == ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST ||
            err == ESP_ERR_ESP_TLS_CANNOT_CREATE_SOCKET) {
            snprintf(detail, cap, "TLS 阶段连不上主机（%s）", esp_err_to_name(err));
            return FW_SYNC_ERR_CONNECT;
        }
        snprintf(detail, cap, "%s（多半是证书/系统时间）", esp_err_to_name(err));
        return FW_SYNC_ERR_TLS;
    }

    if (err == ESP_ERR_TIMEOUT || sock_errno == ETIMEDOUT) {
        snprintf(detail, cap, "超时（上限 %d ms）", FW_SYNC_TIMEOUT_MS);
        return FW_SYNC_ERR_TIMEOUT;
    }
    if (err == ESP_ERR_HTTP_CONNECT || err == ESP_ERR_HTTP_CONNECTING) {
        snprintf(detail, cap, "连接失败%s%s",
                 (sock_errno != 0) ? "：" : "",
                 (sock_errno == ECONNREFUSED) ? "端口被拒绝"
                 : (sock_errno == EHOSTUNREACH) ? "主机不可达"
                 : (sock_errno == ENETUNREACH) ? "网络不可达"
                 : (sock_errno != 0) ? strerror(sock_errno) : "");
        return FW_SYNC_ERR_CONNECT;
    }

    snprintf(detail, cap, "%s（errno=%d）", esp_err_to_name(err), sock_errno);
    return FW_SYNC_ERR_OTHER;
}

esp_err_t fw_sync_manifest(fw_sync_res_t *res)
{
    fw_sync_res_t local;
    if (res == NULL) {
        res = &local;
    }
    memset(res, 0, sizeof(*res));

    /* 1) 有没有上网出口。没有就直接返回，不去发请求（省 15 秒超时等待） */
    res->err = fw_sync_net_check(res->detail, sizeof(res->detail));
    if (res->err != FW_SYNC_OK) {
        ESP_LOGW(TAG, "跳过拉取：%s（%s）", fw_sync_err_str(res->err), res->detail);
        return ESP_ERR_INVALID_STATE;
    }

    /* 2) 存到哪 */
    bool on_sd = false;
    const char *cache = pick_cache_path(&on_sd);
    if (cache == NULL) {
        res->err = FW_SYNC_ERR_STORAGE;
        snprintf(res->detail, sizeof(res->detail), "TF 卡没插，内部存储也没挂上");
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_ERR_NOT_FOUND;
    }

    /* 3) 请求哪 */
    resolve_url(res->url, sizeof(res->url));

    char host[64];
    url_host(res->url, host, sizeof(host));
    if (!dns_resolve(host, res->detail, sizeof(res->detail))) {
        res->err = FW_SYNC_ERR_DNS;
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_ERR_NOT_FOUND;
    }

    /* 4) 下载。压缩态最多 32 KB；解压缓冲等确认是 gzip 再申请。
     * 这两块只在"拉清单"期间短暂存在，且全程是纯 memcpy/fread/fwrite/tinfl，
     * 不喂 DMA、不直接给 spi_flash 写，放 PSRAM 省下内部 RAM。 */
    uint8_t *raw = heap_caps_malloc(FW_SYNC_MAX_BYTES,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw == NULL) {
        raw = malloc(FW_SYNC_MAX_BYTES);   /* PSRAM 不可用时退回内部 */
    }
    if (raw == NULL) {
        res->err = FW_SYNC_ERR_NOMEM;
        snprintf(res->detail, sizeof(res->detail), "申请 %u 字节失败",
                 (unsigned)FW_SYNC_MAX_BYTES);
        return ESP_ERR_NO_MEM;
    }

    dl_ctx_t ctx = { .buf = raw, .cap = FW_SYNC_MAX_BYTES, .len = 0 };
    uint8_t *plain = NULL;

    ESP_LOGI(TAG, "拉清单 %s", res->url);

    const int64_t t0 = esp_timer_get_time() / 1000;

    const esp_http_client_config_t cfg = {
        .url               = res->url,
        .method            = HTTP_METHOD_GET,
        .timeout_ms        = FW_SYNC_TIMEOUT_MS,
        .buffer_size       = 1024,
        /* S3 走系统根证书；CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 已开，
         * 不用把证书塞进固件里。 */
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler     = on_data,
        .user_data         = &ctx,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        free(raw);
        res->err = FW_SYNC_ERR_NOMEM;
        snprintf(res->detail, sizeof(res->detail), "HTTP 客户端初始化失败");
        return ESP_FAIL;
    }

    const esp_err_t err = esp_http_client_perform(c);
    res->http_status = esp_http_client_get_status_code(c);
    const int sock_errno = esp_http_client_get_errno(c);
    esp_http_client_cleanup(c);

    res->bytes      = ctx.len;
    res->elapsed_ms = (uint32_t)(esp_timer_get_time() / 1000 - t0);

    if (err != ESP_OK) {
        res->err = classify(err, sock_errno, res->detail, sizeof(res->detail));
        ESP_LOGE(TAG, "拉取失败：%s（%s）", fw_sync_err_str(res->err), res->detail);
        free(raw);
        return err;
    }

    if (res->http_status != 200) {
        res->err = FW_SYNC_ERR_HTTP;
        snprintf(res->detail, sizeof(res->detail), "HTTP %d%s", res->http_status,
                 (res->http_status == 404) ? "（地址可能换了）"
                 : (res->http_status == 403) ? "（没有权限）"
                 : (res->http_status >= 500) ? "（服务器故障）" : "");
        ESP_LOGE(TAG, "拉取失败：%s", res->detail);
        free(raw);
        return ESP_FAIL;
    }

    if (ctx.len < 18) {
        res->err = FW_SYNC_ERR_NOT_JSON;
        snprintf(res->detail, sizeof(res->detail), "只有 %u 字节", (unsigned)ctx.len);
        free(raw);
        return ESP_FAIL;
    }

    /* 5) 判定是不是 gzip：看魔数，不看 Content-Encoding（S3 的编码由对象元数据决定，
     * 说不定哪天维护方重新上传成明文，两种都得吃得下） */
    const bool gz = (raw[0] == 0x1F && raw[1] == 0x8B);
    const uint8_t *body = raw;
    int body_len = (int)ctx.len;

    if (gz) {
        plain = heap_caps_malloc(FW_SYNC_MAX_BYTES,
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (plain == NULL) {
            plain = malloc(FW_SYNC_MAX_BYTES);
        }
        if (plain == NULL) {
            free(raw);
            res->err = FW_SYNC_ERR_NOMEM;
            snprintf(res->detail, sizeof(res->detail), "解压缓冲申请失败");
            return ESP_ERR_NO_MEM;
        }
        body_len = gunzip_to(raw, ctx.len, plain, FW_SYNC_MAX_BYTES);
        if (body_len < 0) {
            free(raw);
            free(plain);
            res->err = FW_SYNC_ERR_GZIP;
            snprintf(res->detail, sizeof(res->detail), "压缩 %u 字节解不开",
                     (unsigned)ctx.len);
            return ESP_FAIL;
        }
        body = plain;
        ESP_LOGI(TAG, "响应是 gzip：%u → %d 字节", (unsigned)res->bytes, body_len);
    }
    res->plain_bytes = (uint32_t)body_len;

    if (!looks_like_json(body, (uint32_t)body_len)) {
        free(raw);
        free(plain);
        res->err = FW_SYNC_ERR_NOT_JSON;
        snprintf(res->detail, sizeof(res->detail), "首个非空白字符不是 '{'");
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_FAIL;
    }

    /* 6) 原子落盘 */
    char tmp_path[sizeof(FW_SYNC_CACHE_PATH) + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", cache);

    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL) {
        free(raw);
        free(plain);
        res->err = FW_SYNC_ERR_IO;
        snprintf(res->detail, sizeof(res->detail), "建不了 %s", tmp_path);
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_FAIL;
    }

    const size_t wrote = fwrite(body, 1, (size_t)body_len, f);
    const int cl = fclose(f);
    free(raw);
    free(plain);

    if (wrote != (size_t)body_len || cl != 0) {
        unlink(tmp_path);
        res->err = FW_SYNC_ERR_IO;
        snprintf(res->detail, sizeof(res->detail), "只写了 %u/%u 字节",
                 (unsigned)wrote, (unsigned)body_len);
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_FAIL;
    }

    /* FAT 上 rename 到已存在的目标不保证覆盖，和 fw_store 的入库做法一致 */
    unlink(cache);
    if (rename(tmp_path, cache) != 0) {
        unlink(tmp_path);
        res->err = FW_SYNC_ERR_IO;
        snprintf(res->detail, sizeof(res->detail), "rename 到 %s 失败", cache);
        ESP_LOGE(TAG, "%s", res->detail);
        return ESP_FAIL;
    }

    res->err = FW_SYNC_OK;
    snprintf(res->saved_path, sizeof(res->saved_path), "%s", cache);
    snprintf(res->detail, sizeof(res->detail), "%s%s", on_sd ? "TF 卡" : "内部存储",
             gz ? "（gzip 已解压）" : "");

    ESP_LOGI(TAG, "清单已更新：%d 字节 → %s，%u ms", body_len, cache,
             (unsigned)res->elapsed_ms);
    return ESP_OK;
}
