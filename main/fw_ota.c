/**
 * @file  fw_ota.c
 * @brief Basic OTA（POST /ota）实现
 */
#include "fw_ota.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "lwip/sockets.h"

#include "net_iface.h"

static const char *TAG = "fw_ota";

/* ---------------- 小工具 ---------------- */

static bool aborted(const fw_ota_req_t *r)
{
    return (r->abort != NULL) && (*r->abort);
}

/* uint32（网络字节序，与 dev_entry_t.ip 同口径）→ "a.b.c.d" */
static void ip_to_str(uint32_t ip, char *out, size_t cap)
{
    snprintf(out, cap, "%u.%u.%u.%u",
             (unsigned)(ip & 0xFFu), (unsigned)((ip >> 8) & 0xFFu),
             (unsigned)((ip >> 16) & 0xFFu), (unsigned)((ip >> 24) & 0xFFu));
}

/**
 * 从 {"result":"0"} 里取出枚举值。
 *
 * 设备把这个值放在字符串里（文档示例 "x"，真机是 "-100"/"0"），所以不能
 * 直接用数字解析；个别固件会写成裸数字，这里两种都收。
 * 取不到返回 FW_OTA_RESULT_NONE —— 那说明响应体不是我们认识的形状，
 * 按"HTTP 成功但语义不明"处理，不能当成功。
 */
static int parse_result(const char *s)
{
    if (s == NULL) {
        return FW_OTA_RESULT_NONE;
    }
    const char *p = strstr(s, "\"result\"");
    if (p == NULL) {
        p = strstr(s, "result");
    }
    if (p == NULL) {
        return FW_OTA_RESULT_NONE;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return FW_OTA_RESULT_NONE;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '"') {
        p++;
    }
    if (*p != '-' && (*p < '0' || *p > '9')) {
        return FW_OTA_RESULT_NONE;
    }
    return atoi(p);
}

/* ---------------- 主流程 ---------------- */

esp_err_t fw_ota_run(const fw_ota_req_t *req, fw_ota_res_t *res)
{
    if (req == NULL || res == NULL || req->path == NULL || req->path[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    memset(res, 0, sizeof(*res));
    res->result      = FW_OTA_RESULT_NONE;
    res->http_status = 0;

    const int64_t t0 = esp_timer_get_time() / 1000;

    FILE *f = fopen(req->path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "打不开 %s", req->path);
        res->err = FW_OTA_ERR_FILE;
        return ESP_ERR_NOT_FOUND;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        res->err = FW_OTA_ERR_FILE;
        return ESP_FAIL;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        fclose(f);
        ESP_LOGE(TAG, "%s 是空文件", req->path);
        res->err = FW_OTA_ERR_ARG;
        return ESP_ERR_INVALID_SIZE;
    }
    rewind(f);
    setvbuf(f, NULL, _IONBF, 0);        /* 直接走 8 KB 块读，跳过 stdio 小缓冲二次拷贝 */

    res->total = (uint32_t)sz;

    char ipstr[16];
    ip_to_str(req->ip, ipstr, sizeof(ipstr));

    char url[64];
    snprintf(url, sizeof(url), "http://%s/ota", ipstr);

    /* 按目标 IP 选出口：设备挂在工具以太网下走 ETH，设备挂在路由器上、
     * 工具只连 WiFi 时走 WiFi STA。同网段不绑定可能从另一张网卡出去。 */
    struct ifreq ifr;
    const bool bind = net_iface_fill_ifreq_for_ip(req->ip, &ifr);

    esp_http_client_config_t cfg = {
        .url           = url,
        .method        = HTTP_METHOD_POST,
        .timeout_ms    = FW_OTA_HTTP_TIMEOUT_MS,
        .buffer_size   = 512,
        .buffer_size_tx = FW_OTA_CHUNK,
        /* 设备自签证书、80 端口是明文；字段保留是为了 443 回退时行为一致 */
        .skip_cert_common_name_check = true,
        .disable_auto_redirect       = true,
        .if_name                     = bind ? &ifr : NULL,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        fclose(f);
        res->err = FW_OTA_ERR_CONNECT;
        return ESP_ERR_NO_MEM;
    }

    /* 三个头缺一不可，设备会按 Module 决定写到哪个分区，
     * 值不认识就直接 400 —— 宁可在这里被拒，也不要发到错的分区。
     *
     * IOTM / SCM / DCM 是文档 §4.2 明确列出的值，真机验证过。
     * DMX / ELV / PANEL 这三颗外挂模组：版本能从 `/batchOTA {"action":0}`
     * 的 imageVersion（dmxVer / ELV_VER / panelVer）读到，但**升级用哪套头
     * 还没在真机上确认** —— 文档里 /batchOTA action 1 把 dmx/panel/elv
     * 都归在 "module": DCM 下面用 sub-type 区分，也就是说它们可能是
     * `/updateImage` + Module=DCM + Subtype=N 而不是 Module=DMX。
     * 现在先按 `Module: <名字>` 发，被拒会回 result 码，不会写错分区；
     * 真机一旦确认，把这里换成分支即可。 */
    /* Module 头：DMX / ELV / PANEL 都发 DCM（它们是 DCM 家族的芯片），
     * 具体是哪一颗由 Address 头决定 —— 地址表见 fw_ota.h 的 FW_ADDR_*。
     * 外接灯具（FW_MOD_DCM）的地址由调用方从 /fixture 里选，走 req->address。
     * 产品配置可以通过 req->ota_hdr 覆盖（不同产品的模块映射见 prod_cfg）。 */
    const char *hdr_mod = (req->ota_hdr != NULL) ? req->ota_hdr
                                                 : fw_module_ota_header(req->module);
    if (hdr_mod == NULL || hdr_mod[0] == '\0') {
        /* 通道未确认的模块（如 Ventrix 的 sensor/motor）：宁可在这里拒绝，
         * 也不带空 Module 头去撞设备。 */
        ESP_LOGE(TAG, "%s 模块 %s 的 Basic OTA Module 头未确认，拒绝发送",
                 ipstr, fw_module_str(req->module));
        esp_http_client_cleanup(c);
        fclose(f);
        res->err = FW_OTA_ERR_ARG;
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t    addr    = fw_module_ota_addr(req->module);
    if (req->module == FW_MOD_DCM) {
        addr = req->address;
    }

    esp_http_client_set_header(c, "Content-Type", "application/ota-stream");
    esp_http_client_set_header(c, "Module", hdr_mod);
    if (addr != 0) {
        char abuf[16];
        snprintf(abuf, sizeof(abuf), "%u", (unsigned)addr);
        esp_http_client_set_header(c, "Address", abuf);
    }

    if (addr != 0) {
        ESP_LOGI(TAG, "→ %s  %s  %s（Module=%s Address=%u）  %u KB  (%s)", ipstr, req->path,
                 fw_module_str(req->module), hdr_mod, (unsigned)addr,
                 (unsigned)(res->total / 1024u), url);
    } else {
        ESP_LOGI(TAG, "→ %s  %s  Module=%s  %u KB  (%s)", ipstr, req->path,
                 hdr_mod, (unsigned)(res->total / 1024u), url);
    }

    esp_err_t err = esp_http_client_open(c, (int)res->total);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s 连接失败：%s", ipstr, esp_err_to_name(err));
        esp_http_client_cleanup(c);
        fclose(f);
        res->err = FW_OTA_ERR_CONNECT;
        return err;
    }

    /* ---- 发送镜像：一次 fopen 流式读完，不在内存里缓存整包 ---- */
    uint8_t *buf = malloc(FW_OTA_CHUNK);
    if (buf == NULL) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        fclose(f);
        res->err = FW_OTA_ERR_ARG;
        return ESP_ERR_NO_MEM;
    }

    fw_ota_err_t fail = FW_OTA_OK;
    uint32_t sent = 0;

    while (sent < res->total) {
        if (aborted(req)) {
            fail = FW_OTA_ERR_ABORT;
            break;
        }
        uint32_t want = res->total - sent;
        if (want > FW_OTA_CHUNK) {
            want = FW_OTA_CHUNK;
        }
        size_t got = fread(buf, 1, want, f);
        if (got != want) {
            /* 卡被拔 / 文件在扫描后被替换：宁可整次失败，也不发半包给设备 */
            ESP_LOGE(TAG, "读 %s 失败（偏移 %u，期望 %u，实得 %u）", req->path,
                     (unsigned)sent, (unsigned)want, (unsigned)got);
            fail = FW_OTA_ERR_FILE;
            break;
        }

        int off = 0;
        while ((uint32_t)off < want) {
            int w = esp_http_client_write(c, (const char *)buf + off, (int)(want - (uint32_t)off));
            if (w <= 0) {
                ESP_LOGE(TAG, "%s 写入中断（已发 %u/%u B）", ipstr,
                         (unsigned)sent, (unsigned)res->total);
                fail = FW_OTA_ERR_CONNECT;
                break;
            }
            off += w;
        }
        if (fail != FW_OTA_OK) {
            break;
        }

        sent += want;
        res->sent = sent;
        if (req->prog != NULL) {
            req->prog(req->ud, sent, res->total);
        }
    }

    free(buf);
    fclose(f);

    if (fail != FW_OTA_OK) {
        /* 中断 / 读盘失败都要把连接拆掉：半包留在设备那头，
         * 让它按自己的超时收尾，我们这边不再等响应。 */
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        res->err = fail;
        res->ms  = (uint32_t)((esp_timer_get_time() / 1000) - t0);
        ESP_LOGW(TAG, "中止：%s（已发 %u/%u B）", fw_ota_err_str(fail),
                 (unsigned)sent, (unsigned)res->total);
        return ESP_FAIL;
    }

    /* ---- 读响应 ---- */
    /* 从这里开始是"设备在写 flash、准备重启"，跟发镜像的节奏完全不同：
     * 发的时候慢是设备在给目标芯片限速，回的时候慢是它在擦写/复位。
     * 单独放宽到 FW_OTA_RESP_TIMEOUT_MS（timeout_ms 是每次 transport 读写现取的，
     * 发完再改对后续 read/fetch_headers 立刻生效）。 */
    (void)esp_http_client_set_timeout_ms(c, FW_OTA_RESP_TIMEOUT_MS);
    int hdr = esp_http_client_fetch_headers(c);
    if (hdr < 0) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        res->err = FW_OTA_ERR_TIMEOUT;
        return ESP_FAIL;
    }
    res->http_status = esp_http_client_get_status_code(c);

    char body[FW_OTA_RESP_MAX];
    int  off = 0;
    while (off < (int)sizeof(body) - 1) {
        int n = esp_http_client_read(c, body + off, (int)sizeof(body) - 1 - off);
        if (n <= 0) {
            break;
        }
        off += n;
    }
    body[off] = '\0';

    esp_http_client_close(c);
    esp_http_client_cleanup(c);

    res->ms = (uint32_t)((esp_timer_get_time() / 1000) - t0);
    res->result = parse_result(body);

    if (res->http_status != 200) {
        ESP_LOGE(TAG, "%s HTTP %d：%s", ipstr, res->http_status, body);
        res->err = FW_OTA_ERR_HTTP;
        return ESP_FAIL;
    }
    if (res->result == FW_OTA_RESULT_NONE) {
        ESP_LOGE(TAG, "%s 响应里没有 result：%s", ipstr, body);
        res->err = FW_OTA_ERR_HTTP;
        return ESP_FAIL;
    }
    if (res->result != 0) {
        ESP_LOGE(TAG, "%s 设备拒绝：result=%d（%s）", ipstr, res->result,
                 fw_ota_result_str(res->result));
        res->err = FW_OTA_ERR_DEVICE;
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "✓ %s 完成：%u KB，%u ms", ipstr,
             (unsigned)(res->total / 1024u), (unsigned)res->ms);
    res->err = FW_OTA_OK;
    return ESP_OK;
}

/* ---------------- 文案 ---------------- */

uint32_t fw_module_ota_addr(fw_module_t m)
{
    switch (m) {
    case FW_MOD_DMX:   return FW_ADDR_DMX;
    case FW_MOD_ELV:   return FW_ADDR_ELV;
    case FW_MOD_PANEL: return FW_ADDR_PANEL;
    default:           return 0;        /* IOTM/SCM 不带地址；DCM 由调用方传 */
    }
}

const char *fw_module_ota_header(fw_module_t m)
{
    switch (m) {
    /* 三个外挂芯片都是 DCM 家族，靠 Address 区分 */
    case FW_MOD_DMX:
    case FW_MOD_ELV:
    case FW_MOD_PANEL:
        return "DCM";
    case FW_MOD_IOTM:
    case FW_MOD_SCM:
    case FW_MOD_DCM:
        return fw_module_str(m);
    default:
        /* Ventrix 的 dcm2 / CCT / sensor / motor 等：Basic OTA 通道未确认（§9 Q11），
         * 不给默认值；要用时必须由产品配置的 ota_hdr 显式给出已确认的值 */
        return NULL;
    }
}

const char *fw_module_key(fw_module_t m)
{
    switch (m) {
    case FW_MOD_IOTM:   return "iotm";
    case FW_MOD_SCM:    return "scm";
    case FW_MOD_DCM:    return "dcm";
    case FW_MOD_DMX:    return "dmx";
    case FW_MOD_ELV:    return "elv";
    case FW_MOD_PANEL:  return "panel";
    case FW_MOD_DCM2:   return "dcm2";
    case FW_MOD_CCT:    return "dcm2_cct";
    case FW_MOD_SENSOR: return "sensor";
    case FW_MOD_SENSOR2:return "sensor2";
    case FW_MOD_MOTOR:  return "motor";
    case FW_MOD_MOTOR2: return "motor2";
    case FW_MOD_HOST:   return "host";
    case FW_MOD_SLS_HOST:  return "sls_gateway_host";
    case FW_MOD_SLS_LINUX: return "sls_gateway_linux";
    default:            return "iotm";
    }
}

const char *fw_module_str(fw_module_t m)
{
    switch (m) {
    case FW_MOD_IOTM:   return "IOTM";
    case FW_MOD_SCM:    return "SCM";
    case FW_MOD_DCM:    return "DCM";
    case FW_MOD_DMX:    return "DMX";
    case FW_MOD_ELV:    return "ELV";
    case FW_MOD_PANEL:  return "PANEL";
    case FW_MOD_DCM2:   return "DCM2";
    case FW_MOD_CCT:    return "CCT";
    case FW_MOD_SENSOR: return "SENSOR";
    case FW_MOD_SENSOR2:return "SENSOR2";
    case FW_MOD_MOTOR:  return "MOTOR";
    case FW_MOD_MOTOR2: return "MOTOR2";
    case FW_MOD_HOST:   return "HOST";
    case FW_MOD_SLS_HOST:  return "HOST";
    case FW_MOD_SLS_LINUX: return "IOTM";
    default:            return "?";
    }
}

const char *fw_ota_err_str(fw_ota_err_t e)
{
    switch (e) {
    case FW_OTA_OK:          return "成功";
    case FW_OTA_ERR_ARG:     return "参数或文件无效";
    case FW_OTA_ERR_FILE:    return "读文件失败";
    case FW_OTA_ERR_CONNECT: return "连不上设备";
    case FW_OTA_ERR_HTTP:    return "响应异常";
    case FW_OTA_ERR_DEVICE:  return "设备拒绝";
    case FW_OTA_ERR_TIMEOUT: return "等响应超时";
    case FW_OTA_ERR_ABORT:   return "已取消";
    case FW_OTA_ERR_PREP:    return "关闭校验失败";
    default:                 return "未知错误";
    }
}

const char *fw_ota_result_str(int result)
{
    switch (result) {
    case FW_OTA_RESULT_NONE: return "无响应";
    case 0:   return "成功";
    case -1:  return "设备执行失败";
    case -2:  return "更新未启动";
    case -3:  return "镜像校验失败";
    case -4:  return "结束失败";
    case -5:  return "与当前镜像相同";
    case -6:  return "设置启动分区失败";
    case -7:  return "已有升级在进行";
    case -8:  return "找不到升级分区";
    case -9:  return "镜像过大";
    case -10: return "启动更新失败";
    case -11: return "参数无效";
    case -12: return "写入失败";
    default:  return "未知返回码";
    }
}
