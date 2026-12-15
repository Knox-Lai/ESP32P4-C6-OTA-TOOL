/**
 * @file  dev_rest.c
 * @brief WAC IoT REST 通道：mDNS 发现 + POST /device 读身份
 *
 * 依据 docs/IoT_Interface.docx：
 *   - 发现：mDNS 服务 _easylink._tcp，TXT 里带 Firmware Ver / Protocol /
 *           Protocol Ver / MAC；mDNS 的 SRV 广告端口是 443，但真机
 *           实际只在 80 上提供 REST（实测 80 直接回 200），所以固定打 80。
 *   - 读身份：POST /device，Content-Type: application/json，body {"query":true}
 *   - 响应 200 + 完整设备信息 JSON，result 为字符串 "0" 表示成功。
 *
 * 和私有通道的关系：两个模块都往 dev_table 写，按 MAC/IP 合并。
 * 私有 UDP 4010 由 APP_DISC_LEGACY 控制，本文件由 APP_DISC_REST 控制。
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <fcntl.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_http_client.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"

#include "mdns.h"

#include "app_config.h"
#include "dev_rest.h"
#include "dev_table.h"
#include "net_eth.h"
#include "fw_batch.h"   /* 升级期间暂停 REST 轮询（见 rest_task） */
#include "ota_sched.h"  /* 自动/批量升级跑的时候同样别敲设备（ota_busy） */

static const char *TAG = "dev_rest";

/* 设备表最多 16 槽，mDNS 一次最多取 16 条就够 */
#define REST_MDNS_MAX_RESULT    APP_DEV_MAX

/* 单次 mDNS 查询超时。组播往返在局域网里 <100 ms，
 * 给 2 s 是为了兜住丢包重传（mDNS 不发重传，纯粹等应答窗口）。 */
#define REST_MDNS_TIMEOUT_MS    2000

static bool     s_mdns_ready = false;
static TaskHandle_t s_task = NULL;
static volatile bool s_scan_req = false;
static volatile bool s_probe_req = false;

/* 响应缓冲放静态区：单任务串行使用，避免在 6 KB 任务栈上放 4 KB 数组 */
/* 设备表快照缓冲：一条 ~200 B × 16 = 3.2 KB，放栈上会和 esp_http_client
 * 的调用链抢 6 KB 的 rest_task 栈。只有 rest_task 用，一份静态足够
 * （sweep_task 只用 dev_table_find_ip，不取快照）。 */
static dev_entry_t s_dsnap[APP_DEV_MAX];

static char s_resp[APP_REST_RESP_MAX];

/* 上一轮的发现数量，只在变化时打一行，稳态不刷屏 */
static int s_last_found = -1;

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/* ------------------------------------------------------------------ */
/* 字段解析                                                            */
/* ------------------------------------------------------------------ */

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/* 支持两种写法：mDNS TXT 的 "AABBCCDDEEFF" 和 /device 的 "AA:BB:CC:DD:EE:FF" */
static bool mac_parse(const char *s, uint8_t out[6])
{
    if (s == NULL) {
        return false;
    }

    size_t len = strlen(s);
    if (len == 12) {
        for (int i = 0; i < 6; i++) {
            int hi = hexval(s[i * 2]);
            int lo = hexval(s[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            out[i] = (uint8_t)((hi << 4) | lo);
        }
        return true;
    }

    int idx = 0;
    const char *p = s;
    while (*p != '\0' && idx < 6) {
        while (*p != '\0' && hexval(*p) < 0) {
            p++;                      /* 跳过分隔符 */
        }
        if (*p == '\0') {
            break;
        }
        int hi = hexval(*p++);
        int lo = hexval(*p++);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[idx++] = (uint8_t)((hi << 4) | lo);
    }
    return idx == 6;
}

static uint8_t clamp_u8(unsigned v)
{
    return (uint8_t)(v > 255u ? 255u : v);
}

/**
 * 把 REST 的版本串映射到 fw_ver[4] = major.minor.patch.build。
 *
 * 文档里的格式是 xx.xx.xxxx（IOTM/SCM 都是），语义是 major.minor.build，
 * 没有 patch 这一层。映射规则：
 *   4 段  -> 原样取 v0.v1.v2.v3
 *   3 段  -> v0.v1.0.v2        （把 build 放到第 4 位，UI 显示 1.4.0.192）
 *   2 段  -> v0.v1.0.0
 *   1 段  -> v0.0.0.0
 * build 超过 255 会饱和到 255 —— 这是 4 字节结构的硬限制，
 * 完整字符串仍然会在发现日志里原样打印，用于核对。
 */
static void ver_parse(const char *s, uint8_t out[4])
{
    memset(out, 0, 4);
    if (s == NULL) {
        return;
    }

    unsigned v[4] = {0, 0, 0, 0};
    int n = 0;
    const char *p = s;

    while (*p != '\0' && n < 4) {
        while (*p != '\0' && (*p < '0' || *p > '9')) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        char *end = NULL;
        unsigned long x = strtoul(p, &end, 10);
        if (end == p) {
            break;
        }
        v[n++] = (unsigned)(x > 255u ? 255u : x);
        p = end;
    }

    switch (n) {
    case 0:
        break;
    case 1:
        out[0] = clamp_u8(v[0]);
        break;
    case 2:
        out[0] = clamp_u8(v[0]);
        out[1] = clamp_u8(v[1]);
        break;
    case 3:
        out[0] = clamp_u8(v[0]);
        out[1] = clamp_u8(v[1]);
        out[2] = 0;
        out[3] = clamp_u8(v[2]);
        break;
    default:
        out[0] = clamp_u8(v[0]);
        out[1] = clamp_u8(v[1]);
        out[2] = clamp_u8(v[2]);
        out[3] = clamp_u8(v[3]);
        break;
    }
}

static bool eq_ci(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (ca != cb) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/**
 * systemType -> 界面上显示的名字。一律照文档抄，不自己造名字。
 *
 *   strut        -> "Strut CPU"  （Supported Devices 表里唯一的正式产品名）
 *   colorscaping -> "colorscaping"（原样）
 *   gen3fan      -> "gen3fan"    （原样）
 *
 * 后两个在文档里只作为 systemType 的取值出现（字段表 "Possibilities:
 * strut colorscaping gen3fan"、features 说明里的 "non-colorscaping
 * systems"），没有给产品名，所以直接显示枚举值 —— 屏幕上看到什么，
 * 就能在文档里 grep 到什么。
 *
 * 早先这里映射成 "VENTRIX CPU" / "COLORSCAPING Transformer" /
 * "WAC HOME GATEWAY"，文档里一个都查不到，容易被当成另外的设备。
 *
 * 未列出（含以后新增）的 systemType 原样返回，dev_model_match 走
 * "未知型号"分支，不影响入表，也不会显示成假型号。
 */
static const char *model_from_system(const char *sys)
{
    if (sys == NULL || sys[0] == '\0') {
        return NULL;
    }
    if (eq_ci(sys, "strut")) {
        return "Strut CPU";
    }
    return sys;
}

/* ------------------------------------------------------------------ */
/* 极简 JSON 字段提取                                                   */
/* ------------------------------------------------------------------ */

/* IDF 6.1 已不再内置 cJSON（components/json 被移除），而 /device 响应里
 * 需要的都是顶层标量字段，为几个字符串引入第三方 JSON 库不划算。
 * 这里只做"在顶层对象里按 key 取字符串/整数"，嵌套对象整体跳过
 * （nwkState / systemSpecificParams 里的同名 key 不会被误取）。 */

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

/* p 指向开引号；读完返回闭引号之后的位置。out 可为 NULL */
static const char *read_json_str(const char *p, char *out, size_t cap)
{
    if (*p != '"') {
        return NULL;
    }
    p++;

    size_t n = 0;
    while (*p != '\0' && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p != '\0') {
            char e = *p++;
            switch (e) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u':
                /* 设备名可能含 \\uXXXX，这里不做转码，只跳过 4 位 */
                for (int i = 0; i < 4 && *p != '\0'; i++) {
                    p++;
                }
                c = '?';
                break;
            default: c = e; break;      /* \" \\ \/ */
            }
        }
        if (out != NULL && n + 1 < cap) {
            out[n++] = c;
        }
    }
    if (out != NULL && cap > 0) {
        out[n] = '\0';
    }
    return (*p == '"') ? p + 1 : p;
}

/* 返回顶层 key 对应 value 的起点；没有则 NULL */
static const char *json_value(const char *buf, const char *key)
{
    if (buf == NULL) {
        return NULL;
    }

    const char *p = buf;
    int depth = 0;

    while (*p != '\0') {
        p = skip_ws(p);
        if (*p == '{' || *p == '[') {
            depth++;
            p++;
            continue;
        }
        if (*p == '}' || *p == ']') {
            depth--;
            p++;
            continue;
        }
        if (*p == '"') {
            char kbuf[48];
            const char *after = read_json_str(p, kbuf, sizeof(kbuf));
            if (after == NULL) {
                return NULL;
            }
            if (depth == 1) {
                const char *q = skip_ws(after);
                if (*q == ':') {
                    q = skip_ws(q + 1);
                    if (strcmp(kbuf, key) == 0) {
                        return q;
                    }
                }
            }
            p = after;
            continue;
        }
        p++;
    }
    return NULL;
}

/**
 * 任意深度按 key 找字符串值。
 *
 * json_value() 只认 depth==1 的顶层 key，够不到 /batchOTA 响应里
 * `imageVersion.DCMVer.dmxVer` 这种三层嵌套。这里不加路径解析，
 * 直接全树搜第一个同名 key：这几个字段名（dmxVer / panelVer / ELV_VER）
 * 在同一份响应里只会出现在 DCM 那几个子对象里，第一个就是要的那份
 * （DCMVer 是现行版本，DCMNewMCUVer 排在其后）。
 */
static bool jget_any(const char *buf, const char *key, char *out, size_t cap)
{
    if (buf == NULL || key == NULL || out == NULL || cap == 0) {
        return false;
    }

    const char *p = buf;
    while (*p != '\0') {
        p = skip_ws(p);
        if (*p != '"') {
            p++;
            continue;
        }

        char kbuf[48];
        const char *after = read_json_str(p, kbuf, sizeof(kbuf));
        if (after == NULL) {
            break;
        }

        if (strcmp(kbuf, key) == 0) {
            const char *q = skip_ws(after);
            if (*q != ':') {
                p = after;
                continue;
            }
            q = skip_ws(q + 1);

            if (*q == '"') {
                return read_json_str(q, out, cap) != NULL;
            }
            /* 裸值兜底：个别固件把版本写成不带引号的数字串 */
            size_t n = 0;
            while (*q != '\0' && *q != ',' && *q != '}' && *q != ']' && n + 1 < cap) {
                out[n++] = *q++;
            }
            out[n] = '\0';
            return (n > 0);
        }
        p = after;
    }
    return false;
}

static bool jget_str(const char *buf, const char *key, char *out, size_t cap)
{
    const char *v = json_value(buf, key);    if (v == NULL || *v != '"') {
        return false;
    }
    return read_json_str(v, out, cap) != NULL;
}

static bool jget_int(const char *buf, const char *key, int *out)
{
    const char *v = json_value(buf, key);
    if (v == NULL) {
        return false;
    }
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (end == v) {
        return false;
    }
    *out = (int)x;
    return true;
}

/**
 * 取"标量"：字符串和裸 token（数字 / true / false / null）都接受。
 *
 * 文档自己的字段表就把 systemType 标成 Number，示例里又写成 "strut"；
 * iotmVer 示例是字符串 "01.04.0192"，但同样有固件把它当数字发。
 * 用 jget_str 遇到裸 token 会直接判失败，于是整台设备被当成"非 WAC 设备"
 * 丢掉 —— 而 deviceName / staMac 恰好还是字符串，能读到，看起来就像
 * "名字和 MAC 对了，其他全空"。
 */
static bool jget_scalar(const char *buf, const char *key, char *out, size_t cap)
{
    const char *v = json_value(buf, key);
    if (v == NULL || out == NULL || cap == 0) {
        return false;
    }
    if (*v == '"') {
        return read_json_str(v, out, cap) != NULL;
    }

    size_t n = 0;
    while (*v != '\0' && *v != ',' && *v != '}' && *v != ']'
           && *v != ' ' && *v != '\t' && *v != '\r' && *v != '\n') {
        if (n + 1 < cap) {
            out[n++] = *v;
        }
        v++;
    }
    out[n] = '\0';
    return n > 0;
}

/* ------------------------------------------------------------------ */
/* HTTP                                                                */
/* ------------------------------------------------------------------ */

/* 端口：只用 80（明文）。
 *
 * 文档 §Basic OTA 附近写的是 443，mDNS 的 SRV 广告的也是 443，但真机
 * （colorscaping，WAC_CS_7E2FD0）实测：**80 端口直接回 200**，443 要么 RST
 * 要么干脆不应答。之前保留的 443 回落只会带来两件事：
 *   - 每遇到一台设备多等 3 s TLS 超时；
 *   - 串口刷 4 行 esp-tls / HTTP_CLIENT 的 E 级日志，把我们自己的诊断盖掉。
 * 所以删掉 443 分支，固定 http://<ip>/device。 */
static esp_err_t rest_read_device(const char *ip, char *resp, size_t cap, int *status)
{
    char url[64];
    snprintf(url, sizeof(url), "http://%s/device", ip);

    esp_http_client_config_t cfg = {
        .url                        = url,
        .method                     = HTTP_METHOD_POST,
        .timeout_ms                 = APP_REST_HTTP_TIMEOUT_MS,
        .buffer_size                = 512,
        .buffer_size_tx             = 256,
        .disable_auto_redirect      = true,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        *status = 0;
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Accept", "application/json");

    /* 真机实测（colorscaping, WAC_CS_7E2FD0）：
     *   {"query":1}    -> 200 + {"result":"-100",
     *                            "status":"expect boolean value of [true] as only valid input"}
     *   {"query":true} -> 返回完整设备信息
     * 文档把 query 标成 Any、并说 "the value will not be used"，但固件实际
     * 校验了布尔类型。true 本身也是 "Any" 允许的取值，所以用它最稳。 */
    static const char BODY[] = "{\"query\":true}";
    const int body_len = (int)(sizeof(BODY) - 1);

    esp_err_t err = esp_http_client_open(c, body_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        *status = 0;
        return err;
    }

    if (esp_http_client_write(c, BODY, body_len) != body_len) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        *status = 0;
        return ESP_FAIL;
    }

    (void)esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);

    /* 非 200 也把 body 读出来：设备在 404/400 里往往带一句错误原因，
     * 这是判断"路径不对 / 方法不对 / 需要鉴权"的唯一线索。 */
    int off = 0;
    while (off + 1 < (int)cap) {
        int n = esp_http_client_read(c, resp + off, (int)cap - 1 - off);
        if (n <= 0) {
            break;
        }
        off += n;
    }
    resp[off] = '\0';

    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ESP_OK;
}

/**
 * 把失败时的原始响应打到串口。
 *
 * 为什么要打：/device 的字段解析一旦对不上，屏幕上的表现是"只有名字和 MAC
 * （这两个来自 DHCP 租约，不是 /device）"，其它全空，光看界面分不清是
 * 「HTTP 没通」「收到 404」「字段名不同」还是「被截断」。
 *
 * 日志等级注意：本项目 CONFIG_LOG_MAXIMUM_LEVEL=3（INFO），
 * 原来的 ESP_LOGD 全部在编译期被删掉，所以之前现场什么也看不到。
 *
 * 同一 IP 5 s 内只打一次：30 s 扫描 + 60 s 兜底探测会反复打到同一台主机。
 */
static void dump_resp(const char *ip_str, const char *why, int status)
{
    static uint32_t last_ms;
    static char     last_ip[16];
    static char     last_why[24];

    /* 限流键带上 why：同一个 IP 先"未拿到 200"、再"首次识别响应"时，
     * 两条是不同事件，不能被前一条吞掉。 */
    const uint32_t t = now_ms();
    if (strcmp(last_ip, ip_str) == 0 && strcmp(last_why, why) == 0 &&
        (uint32_t)(t - last_ms) < 5000u) {
        return;
    }
    snprintf(last_ip, sizeof(last_ip), "%s", ip_str);
    snprintf(last_why, sizeof(last_why), "%s", why);
    last_ms = t;

    const size_t n = strlen(s_resp);
    if (n == 0) {
        ESP_LOGI(TAG, "%s %s（HTTP %d，响应为空）", ip_str, why, status);
        return;
    }
    /* 640 字节：文档的 /device 示例响应带 features 数组、nwkState 对象和 64 字符
     * 证书 ID，320 只够看到前几个字段，dateCode 之后的字段会全部看不见。 */
    ESP_LOGI(TAG, "%s %s（HTTP %d，%u 字节）：%.640s%s",
             ip_str, why, status, (unsigned)n, s_resp, n > 640u ? " …" : "");
}

/**
 * POST /batchOTA {"action":0} → 读设备各模块的镜像版本。
 *
 * 为什么需要这一步：/device 只报 iotmVer 和 scmVer，DCM（RGBWW）/ DMX / ELV /
 * CTRL_PANEL 这四个模块的版本它不给。文档 §3153 的 getImageVersion 是唯一
 * 能拿到全量的接口。
 *
 * 字段名在不同固件版本里写法不完全一致（文档示例里就同时出现过
 * "CCT-LightVer" 和 "CCTLightVer"），所以每个模块都按几个候选依次试。
 *
 * @return true 表示至少取到一项并写进了设备表
 */
/* 把响应体按 16 字节一行打出来（左十六进制、右 ASCII）。
 * 用来证明"日志里那串就是服务器原样返回的字节"，而不是本地拼出来的。 */
static void dump_body_hex(const char *ip, const char *buf, size_t n)
{
    static const char HEX[] = "0123456789ABCDEF";
    char line[80];

    for (size_t off = 0; off < n; off += 16) {
        int p = 0;
        for (size_t i = 0; i < 16; i++) {
            if (off + i < n) {
                const uint8_t b = (uint8_t)buf[off + i];
                line[p++] = HEX[(b >> 4) & 0x0F];
                line[p++] = HEX[b & 0x0F];
            } else {
                line[p++] = ' ';
                line[p++] = ' ';
            }
            line[p++] = ' ';
        }
        line[p++] = '|';
        line[p++] = ' ';
        for (size_t i = 0; i < 16 && off + i < n; i++) {
            const char c = buf[off + i];
            line[p++] = (c >= 0x20 && c < 0x7F) ? c : '.';
        }
        line[p] = '\0';
        ESP_LOGI(TAG, "%s +%04X  %s", ip, (unsigned)off, line);
    }
}

/**
 * 发一个 JSON POST 到 http://<ip><path>，把响应体读进 resp。
 *
 * 为什么抽出来：/fixture 和 /dmx 的流程一模一样，只差 path 和 body。
 * rest_read_device 和 fetch_module_ver 各写了一份，再加两个端点就是四份。
 * （那两个暂不动：各自有"非 200 也要读 body"之类的特殊处理，改动风险大于收益。）
 *
 * @param status  输出 HTTP 状态码；传输层失败时置 0
 * @return        传输层结果。HTTP 非 200 **不算**传输失败，由调用方判断。
 */
static esp_err_t post_json(const char *ip_str, const char *path, const char *body,
                           int *status, char *resp, size_t cap)
{
    char url[80];
    snprintf(url, sizeof(url), "http://%s%s", ip_str, path);

    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = HTTP_METHOD_POST,
        .timeout_ms            = APP_REST_HTTP_TIMEOUT_MS,
        /* 响应头实测要 115 字节，默认 512 够，但接收缓冲给大一点，
         * 避免出现 "Buffer length is small to fit all the headers" 的 E 级日志。 */
        .buffer_size           = 2048,
        .buffer_size_tx        = 512,
        .disable_auto_redirect = true,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        *status = 0;
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Accept", "application/json");

    const int body_len = (int)strlen(body);

    esp_err_t err = esp_http_client_open(c, body_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        *status = 0;
        return err;
    }
    if (esp_http_client_write(c, body, body_len) != body_len) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        *status = 0;
        return ESP_FAIL;
    }

    (void)esp_http_client_fetch_headers(c);
    *status = esp_http_client_get_status_code(c);

    int off = 0;
    while (off + 1 < (int)cap) {
        int n = esp_http_client_read(c, resp + off, (int)cap - 1 - off);
        if (n <= 0) {
            break;
        }
        off += n;
    }
    resp[off] = '\0';

    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return ESP_OK;
}

static bool fetch_module_ver(const char *ip, uint32_t ip_net, int dump)
{
    char *resp = malloc(APP_REST_RESP_MAX);
    if (resp == NULL) {
        return false;
    }

    char url[64];
    snprintf(url, sizeof(url), "http://%s/batchOTA", ip);

    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = HTTP_METHOD_POST,
        .timeout_ms            = APP_REST_HTTP_TIMEOUT_MS,
        /* 响应头实测要 115 字节，默认 512 够，但接收缓冲给大一点，
         * 避免出现 "Buffer length is small to fit all the headers" 的 E 级日志。 */
        .buffer_size           = 2048,
        .buffer_size_tx        = 512,
        .disable_auto_redirect = true,
    };

    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c == NULL) {
        free(resp);
        return false;
    }

    esp_http_client_set_header(c, "Content-Type", "application/json");
    esp_http_client_set_header(c, "Accept", "application/json");

    static const char BODY[] = "{\"action\":0}";
    const int body_len = (int)(sizeof(BODY) - 1);

    esp_err_t err = esp_http_client_open(c, body_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(c);
        free(resp);
        return false;
    }
    if (esp_http_client_write(c, BODY, body_len) != body_len) {
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
        free(resp);
        return false;
    }

    (void)esp_http_client_fetch_headers(c);
    const int status = esp_http_client_get_status_code(c);

    int off = 0;
    while (off + 1 < APP_REST_RESP_MAX) {
        int n = esp_http_client_read(c, resp + off, APP_REST_RESP_MAX - 1 - off);
        if (n <= 0) {
            break;
        }
        off += n;
    }
    resp[off] = '\0';

    esp_http_client_close(c);
    esp_http_client_cleanup(c);

    if (dump >= 1) {
        ESP_LOGI(TAG, "%s /batchOTA HTTP %d，响应体 %u 字节，原文如下（^ 起 v 止）：",
                 ip, status, (unsigned)strlen(resp));
        ESP_LOGI(TAG, "%s ^%.*s^", ip, 900, resp);
    }
    if (dump >= 2) {
        dump_body_hex(ip, resp, strlen(resp));
    }

    if (status != 200) {
        ESP_LOGW(TAG, "%s /batchOTA 不可用（HTTP %d），四个扩展模块版本留空",
                 ip, status);
        free(resp);
        return false;
    }

    char v_rgb[20] = "", v_dmx[20] = "", v_elv[20] = "", v_pan[20] = "";

    const bool ok_rgb = jget_any(resp, "RGBLightVer", v_rgb, sizeof(v_rgb))
                        || jget_any(resp, "MixRGBLightVer", v_rgb, sizeof(v_rgb))
                        || jget_any(resp, "RGBWWVer", v_rgb, sizeof(v_rgb));
    const bool ok_dmx = jget_any(resp, "dmxVer", v_dmx, sizeof(v_dmx));
    const bool ok_elv = jget_any(resp, "ELV_VER", v_elv, sizeof(v_elv))
                        || jget_any(resp, "elvVer", v_elv, sizeof(v_elv));
    const bool ok_pan = jget_any(resp, "panelVer", v_pan, sizeof(v_pan))
                        || jget_any(resp, "ctrlPanelVer", v_pan, sizeof(v_pan));

    if (!ok_rgb && !ok_dmx && !ok_elv && !ok_pan) {
        /* 出厂设备常见：imageVersion 里 DCMVer / DCMNewMCUVer 都是空对象 {}。
         * 文档说这份表是"IOTM flash 里缓存的镜像版本"，只有走过 /updateImage
         * 上传过镜像的设备才有内容；没上传过就只剩 IOTMVer。
         * 这是设备状态，不是解析失败，别升到 W 级刷日志。 */
        ESP_LOGD(TAG, "%s /batchOTA 没有扩展模块版本（镜像表为空）：%.200s", ip, resp);
        free(resp);
        return false;
    }

    dev_mod_ver_t v = {
        .rgbww = ok_rgb ? v_rgb : NULL,
        .dmx   = ok_dmx ? v_dmx : NULL,
        .elv   = ok_elv ? v_elv : NULL,
        .panel = ok_pan ? v_pan : NULL,
    };

    dev_entry_t *e = dev_table_find_ip(ip_net);
    if (e != NULL) {
        dev_table_apply_mod_ver(e, &v);
    }

    ESP_LOGI(TAG, "%s 模块版本：RGBWW=%s DMX=%s ELV=%s PANEL=%s", ip,
             ok_rgb ? v_rgb : "-", ok_dmx ? v_dmx : "-",
             ok_elv ? v_elv : "-", ok_pan ? v_pan : "-");
    free(resp);
    return true;
}

/* ------------------------------------------------------------------ */
/* /fixture：灯具（DCM）自报的版本                                      */
/* ------------------------------------------------------------------ */

/* 键清单最多列这么多个：一盏灯的 detail 也就十来个键，加上 state 的
 * colormode / online 之类，20 个够覆盖；更多说明响应结构比预期复杂，
 * 该看原文了，继续列只会刷屏。 */
#define FIXTURE_PAIR_MAX   20

/**
 * 把响应里出现的键按"名字 = 第一个值"逐行打出来（同名只打一次）。
 *
 * 只列键和值，**不做语义判断**：真机到底把 DCM 版本叫 fwVer、dcmVer 还是
 * version，只有看到原文才能定。写死一个猜测，读不到时会表现得像"设备没报"，
 * 比直接打印原文更难排查。
 */
static void dump_json_pairs(const char *ip, const char *buf)
{
    char seen[FIXTURE_PAIR_MAX][24];
    int  nseen = 0;
    bool full  = false;

    ESP_LOGI(TAG, "%s   响应里的键（同名只列第一个值，完整内容看上面原文）：", ip);

    const char *p = buf;
    while (*p != '\0') {
        p = skip_ws(p);
        if (*p != '"') {
            p++;
            continue;
        }

        char kbuf[24];
        const char *after = read_json_str(p, kbuf, sizeof(kbuf));
        if (after == NULL) {
            break;
        }

        const char *q = skip_ws(after);
        if (*q == ':') {
            q = skip_ws(q + 1);

            char vbuf[32] = "";
            if (*q == '{') {
                snprintf(vbuf, sizeof(vbuf), "(对象)");
            } else if (*q == '[') {
                snprintf(vbuf, sizeof(vbuf), "(数组)");
            } else if (*q == '"') {
                read_json_str(q, vbuf, sizeof(vbuf));
            } else {
                size_t n = 0;
                while (*q != '\0' && *q != ',' && *q != '}' && *q != ']'
                       && n + 1 < sizeof(vbuf)) {
                    vbuf[n++] = *q++;
                }
                vbuf[n] = '\0';
            }

            /* 多盏灯时 addr / fwVer 会重复几十次，只留第一份 */
            bool dup = false;
            for (int i = 0; i < nseen; i++) {
                if (strcmp(seen[i], kbuf) == 0) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                if (nseen < FIXTURE_PAIR_MAX) {
                    snprintf(seen[nseen++], sizeof(seen[0]), "%s", kbuf);
                    /* 不带"键"前缀：中文占 3 字节，会把 %-18s 的列对齐搞乱 */
                    ESP_LOGI(TAG, "%s     %-16s = %s", ip, kbuf, vbuf);
                } else {
                    full = true;
                }
            }
        }
        p = after;
    }

    if (nseen == 0) {
        ESP_LOGW(TAG, "%s   响应里一个 \"key\":value 都没解析出来（可能不是 JSON）", ip);
    } else if (full) {
        ESP_LOGI(TAG, "%s   （键多于 %d 个，后面的没列）", ip, FIXTURE_PAIR_MAX);
    }
}

/* 不分大小写的子串查找。newlib 有 strcasestr，但它不在默认可见符号里，
 * 为一个字符串函数去定义 _GNU_SOURCE 不值得。 */
static bool has_ci(const char *hay, const char *needle)
{
    if (hay == NULL || needle == NULL || *needle == '\0') {
        return false;
    }
    for (const char *p = hay; *p != '\0'; p++) {
        const char *a = p;
        const char *b = needle;
        while (*a != '\0' && *b != '\0') {
            const char ca = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
            const char cb = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
            if (ca != cb) {
                break;
            }
            a++;
            b++;
        }
        if (*b == '\0') {
            return true;
        }
    }
    return false;
}

/**
 * 把所有"名字里带 ver"的键打成一行一个。
 *
 * 为什么不写死 fwVer / dcmVer：真机到底叫哪个还没确认，而 /batchOTA 那边
 * 已经同时出现过 "CCT-LightVer" 和 "CCTLightVer" 两种写法。按"名字含 ver"
 * 筛，dmxVer / ELV_VER / panelVer / fwVer / version 全都命中，又不像全键
 * 清单那样刷屏。
 *
 * @return 命中的字段数（0 = 响应里一个版本字段都没有）
 */
static int dump_ver_like(const char *ip, const char *buf)
{
    int n = 0;
    const char *p = buf;

    while (*p != '\0') {
        p = skip_ws(p);
        if (*p != '"') {
            p++;
            continue;
        }

        char kbuf[24];
        const char *after = read_json_str(p, kbuf, sizeof(kbuf));
        if (after == NULL) {
            break;
        }

        const char *q = skip_ws(after);
        if (*q == ':' && has_ci(kbuf, "ver")) {
            q = skip_ws(q + 1);
            /* 版本一定是标量；对象/数组是同名嵌套，跳过 */
            if (*q != '{' && *q != '[') {
                char vbuf[32] = "";
                if (*q == '"') {
                    read_json_str(q, vbuf, sizeof(vbuf));
                } else {
                    size_t m = 0;
                    while (*q != '\0' && *q != ',' && *q != '}' && *q != ']'
                           && m + 1 < sizeof(vbuf)) {
                        vbuf[m++] = *q++;
                    }
                    vbuf[m] = '\0';
                }
                ESP_LOGI(TAG, "%s     %-16s = %s", ip, kbuf, vbuf);
                n++;
            }
        }
        p = after;
    }
    return n;
}

/**
 * POST /fixture {"action":3,"addr":N} → 读一盏灯（或一条 track）的 detail。
 *
 * 为什么要这条通道：DCM 的固件版本有两个来源 ——
 *   ① /batchOTA {"action":0} 的 imageVersion.DCMVer。那是 IOTM flash 里
 *      缓存的镜像表，出厂设备这一段是空对象 {}，实测拿不到值；
 *   ② 灯具自己报的 detail，是灯上真在跑的那份 DCM 固件版本。
 * ②更直接，也不要求设备先走过 /updateImage。
 *
 * 本函数**只诊断、不落表**：先把原始响应和键清单打到串口，确认字段名和
 * 数组形态（单对象 / fixture 数组 / count+fixture）之后再写解析。
 *
 * @param addr  灯具地址，原样当 number 发出去。高 8 位像段/总线号，
 *              一律视为不透明 ID，不做字节序处理。
 * @param dump  1 = 原文 + 键清单；2 = 再加十六进制转储
 */
esp_err_t dev_rest_probe_fixture(uint32_t ip_net, uint32_t addr, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    char body[64];
    snprintf(body, sizeof(body), "{\"action\":3,\"addr\":%lu}",
             (unsigned long)addr);

    int status = 0;
    const esp_err_t err = post_json(ip_str, "/fixture", body, &status,
                                    s_resp, sizeof(s_resp));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s POST /fixture %s 发送失败：%s",
                 ip_str, body, esp_err_to_name(err));
        return err;
    }

    const int off = (int)strlen(s_resp);

    ESP_LOGI(TAG, "%s POST /fixture %s -> HTTP %d，响应体 %d 字节",
             ip_str, body, status, off);

    /* 摘要永远打：日常读版本只关心这一行，不需要每次翻原文。
     * 一个都没命中就说清楚，别让人以为"读到了但没有版本"。 */
    if (off > 0 && dump_ver_like(ip_str, s_resp) == 0) {
        ESP_LOGW(TAG, "%s   响应里没有名字含 ver 的字段（加 raw 看原文）", ip_str);
    }

    if (dump >= 1) {
        /* 900 字符一段：单条日志太长会被串口驱动截断，
         * 分段后每行都带偏移，能拼回原文。 */
        for (int o = 0; o < off; o += 900) {
            ESP_LOGI(TAG, "%s +%04X |%.900s|", ip_str, o, s_resp + o);
        }
        dump_json_pairs(ip_str, s_resp);
    }
    if (dump >= 2) {
        dump_body_hex(ip_str, s_resp, (size_t)off);
    }

    if (off >= (int)sizeof(s_resp) - 1) {
        ESP_LOGW(TAG, "%s 响应被 %d 字节的缓冲截断，后面还有内容",
                 ip_str, APP_REST_RESP_MAX);
    }
    return (status == 200) ? ESP_OK : ESP_FAIL;
}

/**
 * POST /dmx {"action":N} → 读 DMX 模组。
 *
 * 为什么 DMX 不走 /fixture：真机实测（2026-12-09，192.168.1.200）
 *   /fixture {"action":3,"addr":100720179} → HTTP 200 但只有 55 字节，
 *                                            一个版本字段都没有。
 * DMX 是挂在 controller 后面的总线模组，不是"一盏灯"，版本和配置由
 * /dmx 这个独立端点管。文档里 action 的取值没写全，实测 6 能读到版本。
 *
 * @param action  原样写进 body，这里不做范围校验 —— 先让设备自己回话
 * @param dump    0 = 标题 + 版本摘要；1 = 再 + 原文和键清单；2 = 再 + hex
 */
esp_err_t dev_rest_probe_dmx(uint32_t ip_net, int action, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    char body[48];
    snprintf(body, sizeof(body), "{\"action\":%d}", action);

    int status = 0;
    const esp_err_t err = post_json(ip_str, "/dmx", body, &status,
                                    s_resp, sizeof(s_resp));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s POST /dmx %s 发送失败：%s",
                 ip_str, body, esp_err_to_name(err));
        return err;
    }

    const int off = (int)strlen(s_resp);

    ESP_LOGI(TAG, "%s POST /dmx %s -> HTTP %d，响应体 %d 字节",
             ip_str, body, status, off);

    if (off > 0 && dump_ver_like(ip_str, s_resp) == 0) {
        ESP_LOGW(TAG, "%s   响应里没有名字含 ver 的字段（加 raw 看原文）", ip_str);
    }

    if (dump >= 1) {
        for (int o = 0; o < off; o += 900) {
            ESP_LOGI(TAG, "%s +%04X |%.900s|", ip_str, o, s_resp + o);
        }
        dump_json_pairs(ip_str, s_resp);
    }
    if (dump >= 2) {
        dump_body_hex(ip_str, s_resp, (size_t)off);
    }

    if (off >= (int)sizeof(s_resp) - 1) {
        ESP_LOGW(TAG, "%s 响应被 %d 字节的缓冲截断，后面还有内容",
                 ip_str, APP_REST_RESP_MAX);
    }
    return (status == 200) ? ESP_OK : ESP_FAIL;
}

/**
 * 把字符串转义成能塞进 JSON 双引号里的形式。
 *
 * 调试参数都是 ASCII 单词 + 空格 + 数字（"ota_ver_verify_en 0"），正常一个
 * 字符都不用改；这里只是防止手输时带 `"` / `\` 把 body 拼坏 —— 拼坏了设备
 * 只回 400，串口看不出是哪个字符导致的。
 */
static void json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;

    for (const char *p = in; *p != '\0' && o + 7 < cap; p++) {
        const unsigned char c = (unsigned char)*p;

        if (c == '"' || c == '\\') {
            out[o++] = '\\';
            out[o++] = (char)c;
        } else if (c < 0x20) {
            const int m = snprintf(out + o, cap - o, "\\u%04X", (unsigned)c);
            if (m < 0) {
                break;
            }
            o += (size_t)m;
        } else {
            out[o++] = (char)c;
        }
    }
    out[o] = '\0';
}

/**
 * POST /scmDebug → 把一条 SCM 调试命令交给子板。
 *
 * 文档（IoT_Interface.docx → SCM Debug Parameter，第 4228 行起）只写了两
 * 种 action：
 *   3 = 读回：payload 传 ""，响应里带回 payload
 *   4 = 设置：payload 是参数字符串，如 "09 01 23"
 * 真机还认 6：同样把 payload 原样交给 SCM，差别只在 IOTM 内部走调试通道
 * （Postman 里"关闭固件校验"那条就是 6），由调用方给，本函数不校验范围。
 *
 * addr 高 8 位是模块段号（0x04 = SCM 段），低 24 位是模组/设备序号。
 * 整体当**不透明 ID** 原样发，不拼、不换字节序 —— 和 /fixture 的处理一致。
 * Postman 里 SCM 用的是 67115845 = 0x04001B45，只作参考 ——
 * 地址每台可能不同，由命令行填，不给默认值。
 *
 * 典型一条（关掉 SCM 的固件版本校验，让降级包能写进去）：
 *   {"action":6,"addr":67115845,"payload":"ota_ver_verify_en 0"}
 *
 * @param action   3 读 / 4 设 / 6 真机调试通道
 * @param addr     SCM 地址，原样写进 body
 * @param payload  参数字符串；读回时传 ""
 * @param dump     0 = 一行摘要；1 = 再 + 原文和键清单；2 = 再 + hex
 */
esp_err_t dev_rest_probe_scm(uint32_t ip_net, int action, uint32_t addr,
                             const char *payload, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    char esc[128];
    json_escape((payload != NULL) ? payload : "", esc, sizeof(esc));

    char body[192];
    snprintf(body, sizeof(body),
             "{\"action\":%d,\"addr\":%lu,\"payload\":\"%s\"}",
             action, (unsigned long)addr, esc);

    int status = 0;
    const esp_err_t err = post_json(ip_str, "/scmDebug", body, &status,
                                    s_resp, sizeof(s_resp));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s POST /scmDebug %s 发送失败：%s",
                 ip_str, body, esp_err_to_name(err));
        return err;
    }

    const int off = (int)strlen(s_resp);

    ESP_LOGI(TAG, "%s POST /scmDebug %s -> HTTP %d，响应体 %d 字节",
             ip_str, body, status, off);

    /* 摘要永远打：/scmDebug 的答案就在 result 和 payload 两个字段里，
     * 日常不需要翻原文。payload 可能是长串（读回的 "09 01 03"），截断打印。 */
    char res[24] = "";
    char pl[80]  = "";
    const bool has_res = jget_scalar(s_resp, "result", res, sizeof(res));
    const bool has_pl  = jget_scalar(s_resp, "payload", pl, sizeof(pl));

    ESP_LOGI(TAG, "%s   action %d / addr %lu (0x%08lX) -> result %s%s%s",
             ip_str, action, (unsigned long)addr, (unsigned long)addr,
             has_res ? res : "(没报)",
             has_pl ? "，payload " : "",
             has_pl ? pl : "");

    if (!has_res) {
        ESP_LOGW(TAG, "%s   响应里没有 result（加 raw 看原文）", ip_str);
    }

    if (dump >= 1) {
        for (int o = 0; o < off; o += 900) {
            ESP_LOGI(TAG, "%s +%04X |%.900s|", ip_str, o, s_resp + o);
        }
        dump_json_pairs(ip_str, s_resp);
    }
    if (dump >= 2) {
        dump_body_hex(ip_str, s_resp, (size_t)off);
    }

    if (off >= (int)sizeof(s_resp) - 1) {
        ESP_LOGW(TAG, "%s 响应被 %d 字节的缓冲截断，后面还有内容",
                 ip_str, APP_REST_RESP_MAX);
    }
    return (status == 200) ? ESP_OK : ESP_FAIL;
}

/* ------------------------------------------------------------------ */
/* 一次读齐 controller 三个模组的版本                                    */
/* ------------------------------------------------------------------ */

/* 模组地址（真机实测，高字节是模块段号）：
 *   elv   167772157 = 0x09FFFFFD
 *   panel 134217729 = 0x08000001
 *   dmx   100720179 = 0x0600DE33 —— 这个地址 /fixture 读不到版本，
 *         DMX 走 POST /dmx，地址只在 OTA 的 Address 头里用得到。 */
#define DCM_ADDR_ELV     167772157u
#define DCM_ADDR_PANEL   134217729u
#define DMX_VER_ACTION   6

/**
 * 读 ELV / PANEL（/fixture）和 DMX（/dmx）三个模组的版本，写进设备表。
 *
 * 版本字段：真机上 ELV 和 PANEL 都是 detail.fwVer（"05.84" / "05.23"）。
 * DMX 的字段名还没实测过，按 fwVer → dmxVer → version 依次试。
 *
 * 三个请求串行，最坏 3 × 3 s。只在识别成功时调一次（见 poll_identified），
 * 不放进心跳循环 —— 版本不会自己变，设备升级后由 fw_batch 清标记再取。
 *
 * @return true 表示至少读到一项
 */
static bool read_controller_ver(const char *ip_str, uint32_t ip_net)
{
    char v_elv[16]   = "";
    char v_panel[16] = "";
    char v_dmx[16]   = "";

    /* ---- ELV / PANEL：/fixture action 3 ---- */
    /* 不能加 static：初始化器里有 v_elv / v_panel 的地址，那不是常量表达式，
     * static 存储期会直接报 "initializer element is not constant"。 */
    const struct {
        const char *what;
        uint32_t    addr;
        char       *out;
        size_t      cap;
    } FX[2] = {
        {"ELV",   DCM_ADDR_ELV,   v_elv,   sizeof(v_elv)},
        {"PANEL", DCM_ADDR_PANEL, v_panel, sizeof(v_panel)},
    };

    for (int i = 0; i < 2; i++) {
        char body[64];
        snprintf(body, sizeof(body), "{\"action\":3,\"addr\":%lu}",
                 (unsigned long)FX[i].addr);

        int status = 0;
        if (post_json(ip_str, "/fixture", body, &status,
                      s_resp, sizeof(s_resp)) != ESP_OK || status != 200) {
            ESP_LOGD(TAG, "%s %s 版本读不到（HTTP %d）", ip_str, FX[i].what, status);
            continue;
        }
        if (!jget_any(s_resp, "fwVer", FX[i].out, FX[i].cap)) {
            ESP_LOGD(TAG, "%s %s 响应里没有 fwVer：%.120s", ip_str, FX[i].what, s_resp);
        }
    }

    /* ---- DMX：/dmx action 6 ---- */
    {
        char body[48];
        snprintf(body, sizeof(body), "{\"action\":%d}", DMX_VER_ACTION);

        int status = 0;
        if (post_json(ip_str, "/dmx", body, &status,
                      s_resp, sizeof(s_resp)) != ESP_OK || status != 200) {
            ESP_LOGD(TAG, "%s DMX 版本读不到（HTTP %d）", ip_str, status);
        } else if (!jget_any(s_resp, "fwVer", v_dmx, sizeof(v_dmx)) &&
                   !jget_any(s_resp, "dmxVer", v_dmx, sizeof(v_dmx)) &&
                   !jget_any(s_resp, "version", v_dmx, sizeof(v_dmx))) {
            ESP_LOGD(TAG, "%s DMX 响应里没有版本字段：%.120s", ip_str, s_resp);
        }
    }

    if (v_elv[0] == '\0' && v_panel[0] == '\0' && v_dmx[0] == '\0') {
        /* 出厂设备常见状态，不是解析失败，别升到 W 级刷日志 */
        ESP_LOGD(TAG, "%s 三个 controller 模组都没读到版本", ip_str);
        return false;
    }

    dev_entry_t *e = dev_table_find_ip(ip_net);
    if (e != NULL) {
        const dev_mod_ver_t v = {
            .rgbww = NULL,          /* 外接灯具，不属于 controller，不取 */
            .dmx   = v_dmx[0]   ? v_dmx   : NULL,
            .elv   = v_elv[0]   ? v_elv   : NULL,
            .panel = v_panel[0] ? v_panel : NULL,
        };
        dev_table_apply_mod_ver(e, &v);
    }

    ESP_LOGI(TAG, "%s controller 版本：ELV=%s DMX=%s PANEL=%s", ip_str,
             v_elv[0] ? v_elv : "-", v_dmx[0] ? v_dmx : "-",
             v_panel[0] ? v_panel : "-");
    return true;
}

esp_err_t dev_rest_probe_controller_ver(uint32_t ip_net)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    return read_controller_ver(ip_str, ip_net) ? ESP_OK : ESP_FAIL;
}

/**
 * 读一台设备并落表。端口固定 80，不再按 mDNS 广告的 443 去试（见
 * rest_read_device 上面的说明）。
 */
static bool read_and_apply(const char *ip)
{
    int status = 0;
    esp_err_t err = rest_read_device(ip, s_resp, sizeof(s_resp), &status);
    if (err != ESP_OK || status != 200) {
        /* mDNS 都已经找到 _easylink 了，说明这确实是 WAC 设备 —— 这时候连不上
         * 或非 200 必须打出来，不能再藏在 DEBUG 里。 */
        if (status != 0) {
            dump_resp(ip, "未拿到 200", status);
        } else {
            ESP_LOGW(TAG, "%s 的 /device 连不上（%s）", ip, esp_err_to_name(err));
        }
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* 解析 /device 响应并写入设备表                                        */
/* ------------------------------------------------------------------ */

static bool apply_device(uint32_t ip_net, const char *ip_str, const char *json)
{
    char tmp[48] = {0};

    /* result 是字符串枚举，"0" 才算成功。
     * 字段缺失时按成功处理 —— 早期固件不一定回这个字段。
     * 用 jget_scalar：有的固件把 result 发成数字 0。 */
    if (jget_scalar(json, "result", tmp, sizeof(tmp)) && strcmp(tmp, "0") != 0) {
        ESP_LOGW(TAG, "%s /device 返回 result=%s，按失败处理", ip_str, tmp);
        dump_resp(ip_str, "result 非 0", 200);
        return false;
    }

    dev_identity_t id;
    memset(&id, 0, sizeof(id));

    uint8_t mac[6] = {0};
    const bool mac_ok = jget_str(json, "staMac", tmp, sizeof(tmp)) && mac_parse(tmp, mac);
    if (mac_ok) {
        /* REST 没有 UID 字段。用 STA MAC 占前 6 字节，其余保持 0：
         * 真设备不会同时跑私有协议，所以不会和 16 字节随机 UID 撞车。 */
        memcpy(id.uid, mac, sizeof(mac));
    }

    char sys[24] = {0};
    const bool has_sys = jget_scalar(json, "systemType", sys, sizeof(sys));
    const char *model = has_sys ? model_from_system(sys) : NULL;
    snprintf(id.model, sizeof(id.model), "%s",
             (model != NULL && model[0] != '\0') ? model : "UNKNOWN");

    /* /device 没有硬件版本、Flash 容量、能力位，留 0。
     * 这三个字段只在私有协议的 44 字节身份包里，REST 通道用不到；
     * UI 也不显示它们（只画 /device 真能返回的字段）。 */
    id.hw_ver = 0;
    id.flash_size = 0;
    id.caps = 0;

    /* 一台设备可能同时有 IOTM（主控）和 SCM（子板）两套固件，两个版本都要读：
     * 主控进 id.fw_ver，子板进 e->scm_ver。scmVer 是只读字段，格式同 iotmVer。 */
    char ver[24] = {0};
    const bool has_ver = jget_scalar(json, "iotmVer", ver, sizeof(ver));
    if (has_ver) {
        ver_parse(ver, id.fw_ver);
    }

    char scm_str[24] = {0};
    uint8_t scm_ver[4] = {0};
    const bool has_scm = jget_scalar(json, "scmVer", scm_str, sizeof(scm_str));
    if (has_scm) {
        ver_parse(scm_str, scm_ver);
    }

    /* 兜底探测会把 POST /device 发给同网段的所有主机（含 PC）。
     * 普通 PC 的 80 端口如果开着，返回的多半是 HTML 或 404 JSON，
     * 靠 WAC 独有的字段判断"这确实是 WAC 设备"，避免把 PC 标成 UNKNOWN。
     * 不能只看 systemType + iotmVer：文档自己的字段表把 systemType 标成
     * Number，真机也可能只回 nwkState / systemSpecificParams 里的东西，
     * 卡太死会把真设备一起丢掉。 */
    const bool wac_like = has_sys || has_ver || has_scm
                          || json_value(json, "nwkState") != NULL
                          || json_value(json, "systemSpecificParams") != NULL
                          || json_value(json, "restVer") != NULL;
    if (!wac_like) {
        /* 这里是"看得见名字和 MAC（来自 DHCP）、其它全空"的现场根因，
         * 必须把原始响应打出来，否则没法判断到底缺什么。 */
        dump_resp(ip_str, "响应里没有 WAC 字段", 200);
        return false;
    }

    dev_entry_t *e = dev_table_find_ip(ip_net);
    if (e == NULL && mac_ok) {
        e = dev_table_upsert_lease(mac, ip_net, NULL);
    }
    if (e == NULL) {
        e = dev_table_claim_ip(ip_net, "REST /device（mDNS 发现）");
    }
    if (e == NULL) {
        ESP_LOGW(TAG, "%s 无法入表（16 槽已满且无可回收）", ip_str);
        return false;
    }

    const bool first = !e->identified;
    dev_table_apply_identity(e, &id, now_ms());

    /* deviceName 是设备自报的名字，比 DHCP 主机名可信，写进 hostname 供 UI 显示。
     * accessoryType 文档字段表列在顶层，响应示例却放在 systemSpecificParams 里，
     * 两处都试一遍，避免被文档自相矛盾坑到。
     *
     * 用 jget_any 而不是 jget_str：顶层搜不到就往里找。
     * 真机的 deviceName 不一定在 depth 1（systemType 在，deviceName 未必），
     * 只搜顶层的结果就是设备页那一列一直是 "-"。 */
    char name[40] = {0};
    if (!jget_any(json, "deviceName", name, sizeof(name))) {
        (void)jget_any(json, "name", name, sizeof(name));   /* 个别固件只给 name */
    }

    int acc = -1;
    if (!jget_int(json, "accessoryType", &acc)) {
        const char *ssp = json_value(json, "systemSpecificParams");
        if (ssp != NULL && *ssp == '{') {
            (void)jget_int(ssp, "accessoryType", &acc);
        }
    }

    /* 详情页要按文档字段名逐条显示，所以这几个原值都留在设备表里。
     * 解析失败（字段缺失或格式不对）就传 NULL，表里保持"没报"。 */
    char ap_str[24]  = {0};
    char ble_str[24] = {0};
    char date_str[16] = {0};
    char rest_str[8]  = {0};
    uint8_t ap_mac[6]  = {0};
    uint8_t ble_mac[6] = {0};

    const bool ap_ok   = jget_str(json, "apMac", ap_str, sizeof(ap_str)) && mac_parse(ap_str, ap_mac);
    const bool ble_ok  = jget_str(json, "bleMac", ble_str, sizeof(ble_str)) && mac_parse(ble_str, ble_mac);
    const bool date_ok = jget_str(json, "dateCode", date_str, sizeof(date_str));
    const bool rest_ok = jget_scalar(json, "restVer", rest_str, sizeof(rest_str));

    const dev_rest_extra_t extra = {
        .name      = name[0] != '\0' ? name : NULL,
        .acc_type  = acc,
        .scm_ver   = has_scm ? scm_ver : NULL,
        /* 原串另存一份给界面：数字版本用来比大小，显示必须用设备自己写的那串 */
        .iotm_ver    = (has_ver && ver[0] != '\0') ? ver : NULL,
        .scm_ver_raw = (has_scm && scm_str[0] != '\0') ? scm_str : NULL,
        .ap_mac    = ap_ok ? ap_mac : NULL,
        .ble_mac   = ble_ok ? ble_mac : NULL,
        .date_code = date_ok ? date_str : NULL,
        .rest_ver  = rest_ok ? rest_str : NULL,
    };
    dev_table_apply_rest_extra(e, &extra);

    if (first) {
        /* 详情页每个字段的来源都在这一行里，缺哪个一眼能看出是设备没报
         * 还是解析没命中（后者会和下面的原始响应体对不上）。 */
        ESP_LOGI(TAG, "识别到设备 %s  model='%s' iotm=%s scm=%s rest=%s acc=%d "
                      "name='%s' date='%s' ap='%s' ble='%s'",
                 ip_str, id.model,
                 has_ver && ver[0] != '\0' ? ver : "-",
                 has_scm ? scm_str : "-",
                 rest_ok && rest_str[0] != '\0' ? rest_str : "-",
                 acc,
                 name[0] != '\0' ? name : "-",
                 date_ok && date_str[0] != '\0' ? date_str : "-",
                 ap_ok ? ap_str : "-",
                 ble_ok ? ble_str : "-");

        /* 首次识别把响应体原样打一份。像 dateCode 显示 "-" 这种情况，
         * 只有原始 JSON 能区分"设备没这个字段"和"字段名/类型对不上"。 */
        dump_resp(ip_str, "首次识别响应", 200);
    } else {
        ESP_LOGD(TAG, "心跳正常 %s model='%s'", ip_str, id.model);
    }

    return true;
}

/* ------------------------------------------------------------------ */
/* mDNS                                                                */
/* ------------------------------------------------------------------ */

/* 把 "STRUT_ABC123.local" 去掉 .local 再查 A 记录 */
static bool resolve_ip(const char *host, uint32_t *out_net)
{
    if (host == NULL || host[0] == '\0') {
        return false;
    }

    char h[64];
    snprintf(h, sizeof(h), "%s", host);
    size_t n = strlen(h);
    if (n > 6 && eq_ci(h + n - 6, ".local")) {
        h[n - 6] = '\0';
    }

    esp_ip4_addr_t ip;
    memset(&ip, 0, sizeof(ip));
    if (mdns_query_a(h, REST_MDNS_TIMEOUT_MS, &ip) != ESP_OK) {
        return false;
    }
    *out_net = ip.addr;
    return ip.addr != 0;
}

static const char *txt_get(const mdns_result_t *r, const char *key)
{
    if (r->txt == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key != NULL && strcmp(r->txt[i].key, key) == 0) {
            return r->txt[i].value;
        }
    }
    return NULL;
}

/**
 * /device 读不出来时的退路：用 mDNS 服务自己带的信息认设备。
 *
 * 能走到这里说明 _easylink._tcp 应答了、Protocol 也是 com.waclighting.*，
 * 设备身份已经确定，只是 HTTPS 那条路没通（端口不对、握手失败、字段不全）。
 * 这时候界面上至少要能看见型号和 IOTM 版本，而不是一片 "-"：
 *   - 实例名 "STRUT_ABC123" 的前缀 -> 型号
 *   - TXT "Firmware Ver"           -> IOTM 版本
 *   - TXT "MAC"                    -> MAC（12 位十六进制）
 * 已经识别过的条目不动，避免 /device 偶尔超时之后把 REST 的详细数据冲掉。
 */
static bool apply_mdns_only(uint32_t ip_net, const mdns_result_t *r, const char *ip_str)
{
    dev_entry_t *e = dev_table_find_ip(ip_net);
    if (e != NULL && e->identified) {
        return true;
    }

    char inst[40] = {0};
    snprintf(inst, sizeof(inst), "%s",
             (r->instance_name != NULL) ? r->instance_name
                                        : (r->hostname != NULL ? r->hostname : "WAC"));

    /* 型号：实例名前缀（下划线之前）。名字和 model_from_system 保持同一套：
     * STRUT -> "Strut CPU"（文档 Supported Devices 表），其余按 systemType
     * 原值显示。 */
    char prefix[20] = {0};
    size_t k = 0;
    for (const char *p = inst; *p != '\0' && *p != '_' && *p != '.' && k + 1 < sizeof(prefix); p++) {
        prefix[k++] = *p;
    }
    prefix[k] = '\0';

    char model[DEV_MODEL_LEN + 1] = {0};
    if (eq_ci(prefix, "STRUT")) {
        snprintf(model, sizeof(model), "Strut CPU");
    } else if (eq_ci(prefix, "COLORSCAPING") || eq_ci(prefix, "CS")) {
        snprintf(model, sizeof(model), "colorscaping");
    } else {
        snprintf(model, sizeof(model), "%s", prefix);
    }

    dev_identity_t id;
    memset(&id, 0, sizeof(id));
    snprintf(id.model, sizeof(id.model), "%s", model);

    const char *fw = txt_get(r, "Firmware Ver");
    if (fw != NULL) {
        ver_parse(fw, id.fw_ver);
    }

    uint8_t mac[6] = {0};
    const char *mtxt = txt_get(r, "MAC");
    const bool mac_ok = (mtxt != NULL && mac_parse(mtxt, mac));
    if (mac_ok) {
        memcpy(id.uid, mac, sizeof(mac));
    }

    if (e == NULL && mac_ok) {
        e = dev_table_upsert_lease(mac, ip_net, inst);
    }
    if (e == NULL) {
        e = dev_table_claim_ip(ip_net, "mDNS（/device 读不到）");
    }
    if (e == NULL) {
        ESP_LOGW(TAG, "%s mDNS 识别失败（16 槽已满）", ip_str);
        return false;
    }

    dev_table_apply_identity(e, &id, now_ms());
    /* mDNS 只有实例名和 TXT 里的版本，/device 的其余字段都没拿到 */
    const dev_rest_extra_t extra = { .name = inst };
    dev_table_apply_rest_extra(e, &extra);

    ESP_LOGW(TAG, "%s /device 读不到，按 mDNS 认定：instance='%s' model='%s' fw=%s",
             ip_str, inst, model, fw != NULL ? fw : "-");
    return true;
}

static void scan_once(void)
{
    mdns_result_t *res = NULL;
    esp_err_t err = mdns_query_ptr("_easylink", "_tcp",
                                   REST_MDNS_TIMEOUT_MS, REST_MDNS_MAX_RESULT, &res);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "mDNS 查询失败：%s", esp_err_to_name(err));
        return;
    }
    if (res == NULL) {
        /* 直连设备（网线点对点）大概率不广播 mDNS —— 文档里的 mDNS 是给
         * App 在 WiFi 局域网里找设备用的，以太网口不一定注册这个服务。
         * 这会每 30 s 命中一次，只在状态变化时打一行，否则串口被它刷满，
         * 真正的识别日志反而看不见。 */
        if (s_last_found != 0) {
            ESP_LOGI(TAG, "mDNS 扫描：没有 _easylink._tcp 应答（改为直连探测，不影响识别）");
        }
        s_last_found = 0;
        return;
    }

    int found = 0;
    char seen[4][56];
    int  nseen = 0;

    for (mdns_result_t *r = res; r != NULL; r = r->next) {
        uint32_t ip_net = 0;
        if (!resolve_ip(r->hostname, &ip_net)) {
            ESP_LOGW(TAG, "服务 '%s' 解析不到 IPv4，跳过",
                     r->hostname ? r->hostname : "(无主机名)");
            continue;
        }

        esp_ip4_addr_t a = {.addr = ip_net};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        const char *proto = txt_get(r, "Protocol");
        const char *fw    = txt_get(r, "Firmware Ver");

        if (nseen < 4) {
            snprintf(seen[nseen++], sizeof(seen[0]), "%s '%s' fw '%s'",
                     ip_str, proto ? proto : "-", fw ? fw : "-");
        }

        /* 文档只写了 com.waclighting.strut，但同一套 easylink 服务也用在
         * colorscaping 上，Protocol 会不同。只要还是 com.waclighting.*
         * 就继续问 /device，别把真设备挡在门外。 */
        if (proto != NULL && strncmp(proto, "com.waclighting", 15) != 0) {
            ESP_LOGW(TAG, "%s 的 Protocol='%s' 不是 WAC，跳过", ip_str, proto);
            continue;
        }

        bool ok = false;
        if (read_and_apply(ip_str)) {
            ok = apply_device(ip_net, ip_str, s_resp);
        }
        if (!ok) {
            /* /device 没走通，但服务名和 Protocol 已经证明是 WAC 设备 */
            ok = apply_mdns_only(ip_net, r, ip_str);
        }
        if (ok) {
            found++;
        }
    }

    mdns_query_results_free(res);

    if (found != s_last_found) {
        s_last_found = found;
        if (found == 0) {
            ESP_LOGI(TAG, "mDNS 扫描完成：0 台应答 /device（服务见下）");
        } else {
            ESP_LOGI(TAG, "mDNS 扫描完成：%d 台 WAC 设备", found);
        }
        for (int i = 0; i < nseen; i++) {
            ESP_LOGI(TAG, "  mDNS 服务 %s", seen[i]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 心跳：已识别设备定期重读 /device                                     */
/* ------------------------------------------------------------------ */

static bool tcp_alive(uint32_t ip_net, uint16_t port, int timeout_ms);   /* 定义在下面的扫描节 */

/*
 * 拔线后要多久才能显示"离线"，取决于这里的三件事：
 *   1. APP_REST_POLL_MS —— 每轮心跳的间隔（现在 8 s）
 *   2. APP_DEV_OFFLINE_MISS —— 连续几次失败判离线（现在 1 次）
 *   3. 单台失败要多久 —— 这是关键：直接调 read_and_apply 的话，设备拔了线
 *      TCP 连不上要等满 3 s 超时，8 台全拔就是 24 s 才轮完一圈，
 *      实际表现是"拔线后好几十秒才变灰"。
 *
 * 所以每台先做一次 200 ms 的 TCP 判活：不通直接记 miss，不再走 HTTP。
 * 全拔 8 台 ≈ 1.6 s 一轮，下一轮（8 s）就变灰；在线设备照常读 /device。
 * 判灰后再过 APP_DEV_OFFLINE_TTL_MS（20 s）条目被 dev_table 删掉。
 */
static void poll_identified(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    const uint32_t t = now_ms();

    for (int i = 0; i < n; i++) {
        if (!snap[i].identified || snap[i].ip == 0) {
            continue;
        }

        /* 已判离线的降频复探（30 s 一次），别让它占着每轮 8 s 的节拍 */
        if (!snap[i].online && (int32_t)(t - snap[i].next_poll_ms) < 0) {
            continue;
        }

        esp_ip4_addr_t a = {.addr = snap[i].ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        if (!tcp_alive(snap[i].ip, 80, 200)) {
            dev_table_note_miss(dev_table_find_ip(snap[i].ip), now_ms());
            continue;
        }

        bool ok = read_and_apply(ip_str);

        if (ok) {
            (void)apply_device(snap[i].ip, ip_str, s_resp);

            /* 刚"离线 → 在线" = 中间重启过（OTA 写入生效、掉电、手动重启都算）。
             * 设备重启后三颗外挂芯片的版本可能已经变了，而 mod_ver_asked 还记着
             * "问过了"，界面就一直挂着旧版本 —— 之前 ELV 刷完非得再刷一次 SCM
             * 才"变成最新"，就是这次重读被拖到了那一刻。清掉标记，这一轮就重读。 */
            if (!snap[i].online) {
                dev_table_invalidate_mod_ver(dev_table_find_ip(snap[i].ip));
            }

            /* controller 的三个模组（ELV / DMX / PANEL）版本 /device 不报：
             * ELV、PANEL 走 /fixture action 3（模组地址），DMX 走 /dmx action 6。
             * 识别成功、心跳也通的时候读一次，之后不再读 ——
             * 设备升级过会由 fw_batch 把标记清掉，下一轮重新取。
             *
             * 但"读一次"不能是无条件的：设备刚重启时 httpd 先起来，controller
             * 跟模组握手要晚几秒，这一刻 /fixture 回 200 却没有 fwVer。原来这里
             * 一问就置 mod_ver_asked，于是 ELV 被永久钉成 "-"，非得等下一次
             * "离线→在线"或再刷一次机才恢复。改成三颗都读到才收手，最多试
             * DEV_MOD_VER_MAX_TRIES 轮。 */
            if (!snap[i].mod_ver_asked) {
                (void)read_controller_ver(ip_str, snap[i].ip);
                dev_entry_t *me = dev_table_find_ip(snap[i].ip);
                const bool got_all = (me != NULL) && me->mod_elv[0] != '\0' &&
                                     me->mod_dmx[0] != '\0' && me->mod_panel[0] != '\0';
                (void)dev_table_mod_ver_tried(me, got_all);
            }
        } else {
            dev_entry_t *e = dev_table_find_ip(snap[i].ip);
            dev_table_note_miss(e, now_ms());
        }
    }
}

/**
 * 兜底：mDNS 完全收不到时的备用路径。
 *
 * mDNS 依赖组播，在 WiFi(C6 远程) 或开了 IGMP snooping 的交换机上可能不通。
 * 但 DHCP 租约事件是单播送达的，表里会有"有 IP、未识别"的槽 —— 对它们直接
 * 打一次 /device，能绕开 mDNS 把设备认出来。
 *
 * 只打 80：真机 REST 就在 80（见 rest_read_device 上面的说明），
 * 443 那条分支删掉之后这一层失败的代价也从 3 s 降到一次 RST 的时间。
 */
static void probe_unknown(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);

    for (int i = 0; i < n; i++) {
        if (snap[i].identified || snap[i].ip == 0) {
            continue;
        }

        esp_ip4_addr_t a = {.addr = snap[i].ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        int status = 0;
        esp_err_t e = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status);
        if (e != ESP_OK || status != 200) {
            /* 记一次 miss：未识别条目原来没人更新 online，会永远以"在线"留在
             * 表里（PC 拔了半个月也还在设备页上）。连续 2 次失败置 offline 之后，
             * dev_table 的 TTL 淘汰才能把它清掉。 */
            dev_table_note_miss(dev_table_find_ip(snap[i].ip), now_ms());

            /* 每台未识别 IP 每轮都失败的情况很常见（PC 就在表里）。
             * 全局限流 10 s，既能看见"到底连不上还是 404"，又不刷屏。 */
            static uint32_t last_miss_ms;
            const uint32_t t = now_ms();
            if ((uint32_t)(t - last_miss_ms) >= 10000u) {
                last_miss_ms = t;
                ESP_LOGI(TAG, "%s 兜底探测失败：http %s，status %d",
                         ip_str, esp_err_to_name(e), status);
            }
            continue;
        }
        (void)apply_device(snap[i].ip, ip_str, s_resp);
    }
}

/* ------------------------------------------------------------------ */
/* 地址池主动扫描                                                      */
/* ------------------------------------------------------------------ */
/*
 * 为什么必须有这一层：
 *
 *   原来的唯一发现入口是 DHCP 租约事件（dev_discovery 的 on_dhcp_lease）。
 *   但设备**上电时如果还持有一份未过期的租约，就不会发 DISCOVER** ——
 *   它安静地等到租期过半（T1）才单播续租。工具这边重新上电/重新烧录后，
 *   DHCPS 没有任何租约记录，于是：
 *     设备：我有 IP，我等着
 *     工具：我没收到 DISCOVER，我不知道有设备
 *   表一直是空的，直到把设备的网线拔插一次，逼它链路 down/up 重新 DHCP。
 *
 *   实测三台设备挂在交换机上、开机后 lease=0 / dev=0，就是这个状态。
 *
 * 做法：直接按地址池扫一遍，先做 120 ms 的 TCP 80 连通性判断（不占用
 *       esp_http_client 的 3 s 超时），通了再走正常的 /device 读取。
 *       探过没东西的地址记一笔，1 分钟内不重试 —— 稳态下几乎零开销。
 */
#define SWEEP_ADDR_COUNT       (APP_POOL_END - APP_POOL_START + 1)
#define SWEEP_MISS_HOLD_MS     60000u    /* 探过是空地址，1 分钟内不再试 */
#define SWEEP_TCP_TIMEOUT_MS   120      /* 局域网里 SYN-ACK <1 ms，120 ms 足够 */
#define SWEEP_PERIOD_MS        15000

static uint32_t s_sweep_miss[SWEEP_ADDR_COUNT];   /* 上次判空时刻，0 = 没试过 */

/* 非阻塞 connect + select 判"这台活没活"。
 * 不能用 esp_http_client 直接试：它对不可达地址要等满 3 s，
 * 31 个地址一轮就是 90 s，任务会被拖死。 */
static bool tcp_alive(uint32_t ip_net, uint16_t port, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }

    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }

    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family      = AF_INET;
    a.sin_port        = htons(port);
    a.sin_addr.s_addr = ip_net;

    bool ok = false;
    int r = connect(fd, (struct sockaddr *)&a, sizeof(a));
    if (r == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wf;
        FD_ZERO(&wf);
        FD_SET(fd, &wf);

        struct timeval tv;
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;

        r = select(fd + 1, NULL, &wf, NULL, &tv);
        if (r > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0) {
                ok = (so_err == 0);
            }
        }
    }

    close(fd);
    return ok;
}

static uint32_t pool_ip(int host)
{
    const uint32_t host_order = ((uint32_t)APP_NET_A << 24) | ((uint32_t)APP_NET_B << 16)
                                | ((uint32_t)APP_NET_C << 8) | (uint32_t)host;
    return htonl(host_order);
}

static void sweep_pool_once(void)
{
    /* 按需申请（仅当地址池内发现未入表且 80 端口可达的主机时），省掉 4 KB 常驻 .bss */
    char *resp = NULL;

    int found = 0;

    for (int h = APP_POOL_START; h <= APP_POOL_END; h++) {
        const uint32_t ip = pool_ip(h);

        /* 已经在表里的不用再扫：识别与否交给 poll_identified / probe_unknown */
        if (dev_table_find_ip(ip) != NULL) {
            continue;
        }

        const int k = h - APP_POOL_START;
        const uint32_t t = now_ms();
        if (s_sweep_miss[k] != 0 && (uint32_t)(t - s_sweep_miss[k]) < SWEEP_MISS_HOLD_MS) {
            continue;
        }

        if (!tcp_alive(ip, 80, SWEEP_TCP_TIMEOUT_MS)) {
            s_sweep_miss[k] = now_ms();
            continue;
        }

        if (resp == NULL) {
            resp = malloc(APP_REST_RESP_MAX);
            if (resp == NULL) {
                break;
            }
        }

        esp_ip4_addr_t a = {.addr = ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        int status = 0;
        esp_err_t e = rest_read_device(ip_str, resp, APP_REST_RESP_MAX, &status);
        if (e == ESP_OK && status == 200 && apply_device(ip, ip_str, resp)) {
            s_sweep_miss[k] = 0;
            found++;
            ESP_LOGI(TAG, "地址池扫描命中：%s", ip_str);
        } else {
            s_sweep_miss[k] = now_ms();
        }
    }

    free(resp);

    if (found > 0) {
        ESP_LOGI(TAG, "地址池扫描：本轮新识别 %d 台", found);
    }
}

static void sweep_task(void *arg)
{
    (void)arg;

    /* 开机先等 DHCP 与链路稳定：设备如果正常发 DISCOVER，
     * 租约事件会先把它带进来，扫描只是兜底。 */
    vTaskDelay(pdMS_TO_TICKS(3000));

    while (true) {
        if (net_eth_link_up()) {
            sweep_pool_once();
        }
        vTaskDelay(pdMS_TO_TICKS(SWEEP_PERIOD_MS));
    }
}

static esp_err_t sweep_start(void)
{
    /* esp_http_client 的调用链要几 KB 栈，4 KB 会在读响应时溢出 */
    if (xTaskCreate(sweep_task, "dev_sweep", 6144, NULL,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        ESP_LOGE(TAG, "地址池扫描任务创建失败");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "地址池扫描已启动：%d.%d.%d.%d ~ %d.%d.%d.%d，每 %d s 一轮",
             APP_NET_A, APP_NET_B, APP_NET_C, APP_POOL_START,
             APP_NET_A, APP_NET_B, APP_NET_C, APP_POOL_END, SWEEP_PERIOD_MS / 1000);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* 任务与对外接口                                                      */
/* ------------------------------------------------------------------ */

static void rest_task(void *arg)
{
    (void)arg;

    /* 首次扫描稍等一下：app_main 在 netif 起来后立刻调 start，
     * 但 mDNS 的组播加入是异步的，立刻发查询有概率发不出去。 */
    vTaskDelay(pdMS_TO_TICKS(1000));

    uint32_t last_scan  = 0;
    uint32_t last_poll  = 0;
    uint32_t last_probe = 0;

    /* 三个 last_* 都先退回一个周期，让首轮循环立刻各跑一次。
     * 原来初值写 0，而 now_ms() 是开机毫秒数（起任务时已经 8 s 多），
     * 于是首次 mDNS 扫描要等开机满 30 s、首次兜底探测要等满 60 s ——
     * 表现就是插上设备后半分钟界面上什么都没有，像没工作。
     * 无符号回绕减法是对的：now - last 仍恰好等于一个周期。 */
    {
        const uint32_t t0 = now_ms();
        last_scan  = t0 - APP_REST_SCAN_MS;
        last_poll  = t0 - APP_REST_POLL_MS;
        last_probe = t0 - APP_REST_PROBE_MS;
    }

    while (true) {
        uint32_t now = now_ms();

        /* 本机正在往设备推 1~2 MB 镜像时，别再去敲同一台设备的 /device。
         * 现场日志（2026-12-10 09:47:20）：
         *   W HTTP_CLIENT: Connection timed out before data was ready!
         *   I dev_rest: 192.168.1.201 未拿到 200（HTTP -1，响应为空）
         * 设备端的 httpd 此时在收 ota-stream，/device 排队到超时；这条请求本身
         * 既刷红字、又和 OTA 抢那点带宽，还会让 dev_table 误判"设备离线"。
         *
         * 三个分支都要挡：scan_once 不只是查 mDNS，它对着每个应答还会再发一次
         * POST /device（见 read_and_apply），所以扫描在升级期间同样会去敲设备。
         * UDP 心跳（dev_discovery）不受影响 —— 在另一条任务里、且不占设备的
         * HTTP 处理时间，设备表的版本号靠它照样能刷新。
         *
         * 不更新 last_poll / last_probe：批次一结束就到点，立刻补一轮，
         * 界面不用再等 8 s 才看到最新状态。
         *
         * ota_plan 也要算进来：Phase 4A 的自动升级走自己的任务，
         * fw_batch_busy() 一直是 false，不挡的话心跳会去敲正在收固件的设备，
         * 连续超时还会把设备判成离线 —— 那颗 90 s 的回读窗口就白等了。 */
        const bool ota_busy = fw_batch_busy() || ota_sched_busy();

        if (!ota_busy && (s_scan_req || now - last_scan >= APP_REST_SCAN_MS)) {
            s_scan_req = false;
            scan_once();
            last_scan = now_ms();
        }

        if (!ota_busy && now - last_poll >= APP_REST_POLL_MS) {
            poll_identified();
            last_poll = now_ms();
        }

        /* 租约刚下来时会被踢一次（dev_rest_scan_now），除了扫 mDNS
         * 还要立刻探一遍这个新 IP —— mDNS 查不到时它就是唯一出路。 */
        if (!ota_busy && (s_probe_req || now - last_probe >= APP_REST_PROBE_MS)) {
            s_probe_req = false;
            probe_unknown();
            last_probe = now_ms();
        }

        /* 淘汰离线超过 TTL 的槽（已识别 10 分钟 / 未识别 5 分钟）。
         * 私有发现通道默认是关的（APP_DISC_LEGACY=0），poll_pass 不编译，
         * 所以这一拍必须由 REST 这边驱动，否则设备页会一直挂着已关机的设备。
         * 不放在 ota_busy 里挡：升级期间同样要清掉早就离线的其它设备。 */
        (void)dev_table_expire(now);

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

esp_err_t dev_rest_init(void)
{
    if (s_mdns_ready) {
        return ESP_OK;
    }

    esp_err_t err = mdns_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "mdns_init 失败：%s", esp_err_to_name(err));
        return err;
    }

    /* 本机不是被发现的设备，hostname 只是为了避免 mDNS 组件用默认名 */
    (void)mdns_hostname_set("afut-tool");

    s_mdns_ready = true;
    ESP_LOGI(TAG, "mDNS 就绪，查询服务 _easylink._tcp，重扫周期 %d s",
             APP_REST_SCAN_MS / 1000);
    return ESP_OK;
}

esp_err_t dev_rest_start(void)
{
    if (!s_mdns_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_task != NULL) {
        return ESP_OK;
    }

    /* 6 KB：HTTP 客户端 + TLS 握手 + cJSON 递归都在这个任务里，
     * 4 KB 会因为 cJSON 的递归解析直接踩栈。 */
    if (xTaskCreate(rest_task, "dev_rest", 6144, NULL, tskIDLE_PRIORITY + 3, &s_task) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    /* 起不来说明内存不够，但 mDNS 通道仍然可用，不要因此让整个发现失败 */
    (void)sweep_start();
    return ESP_OK;
}

/**
 * 诊断：现发一次 POST /device，把原始响应体打出来。
 *
 * 用来回答"某个字段到底有没有"——比如 deviceName：设备页那一列显示的
 * 可能只是 DHCP 主机名，而不是设备自报的名字，两者来源完全不同，
 * 只看界面分不清。
 */
esp_err_t dev_rest_probe_device(uint32_t ip_net, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    int status = 0;
    esp_err_t err = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s /device 请求失败：%s", ip_str, esp_err_to_name(err));
        return err;
    }

    if (dump >= 1) {
        ESP_LOGI(TAG, "%s /device HTTP %d，响应体 %u 字节，原文如下（^ 起 v 止）：",
                 ip_str, status, (unsigned)strlen(s_resp));
        ESP_LOGI(TAG, "%s ^%.*s^", ip_str, 2000, s_resp);
    }
    if (dump >= 2) {
        dump_body_hex(ip_str, s_resp, strlen(s_resp));
    }

    if (status != 200) {
        return ESP_FAIL;
    }
    return apply_device(ip_net, ip_str, s_resp) ? ESP_OK : ESP_FAIL;
}

/**
 * POST /device {"query":true} → 只取 IOTM / SCM 两个版本。
 *
 * 为什么不直接用 dev_rest_probe_device：那条会把整份 /device 原文打 2000 字节，
 * 而日常"读版本"只关心两个字段。这里打完仍然交给 apply_device 落表，
 * 所以详情页的 IOTM / SCM 两格会和命令输出同步刷新 —— 看到什么，界面就是什么。
 *
 * 用 jget_scalar 取原串而不是 fw_ver[4]：设备发的就是 "01.04.0192" 这种
 * 四段串，转成字节再拼回去会丢掉"设备原本怎么写的"这个信息。
 *
 * @param dump  0 = 只打 IOTM / SCM 两行；1 = 再打 /device 原文
 */
esp_err_t dev_rest_probe_ver(uint32_t ip_net, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    int status = 0;
    esp_err_t err = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s /device 请求失败：%s", ip_str, esp_err_to_name(err));
        return err;
    }
    if (status != 200) {
        ESP_LOGW(TAG, "%s /device HTTP %d，读不到版本", ip_str, status);
        return ESP_FAIL;
    }

    char iotm[24] = "";
    char scm[24]  = "";
    const bool ok_i = jget_scalar(s_resp, "iotmVer", iotm, sizeof(iotm));
    const bool ok_s = jget_scalar(s_resp, "scmVer", scm, sizeof(scm));

    ESP_LOGI(TAG, "%s IOTM = %-12s SCM = %s", ip_str,
             ok_i ? iotm : "(没报)", ok_s ? scm : "(没报)");

    if (!ok_i && !ok_s) {
        ESP_LOGW(TAG, "%s /device 里既没有 iotmVer 也没有 scmVer（加 raw 看原文）", ip_str);
    }

    if (dump >= 1) {
        for (size_t o = 0; o < strlen(s_resp); o += 900) {
            ESP_LOGI(TAG, "%s +%04X |%.900s|", ip_str, (unsigned)o, s_resp + o);
        }
    }

    (void)apply_device(ip_net, ip_str, s_resp);
    return ESP_OK;
}

esp_err_t dev_rest_probe_mod_ver(uint32_t ip_net, int dump)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    const bool ok = fetch_module_ver(ip_str, ip_net, dump);
    dev_table_mark_mod_ver_asked(dev_table_find_ip(ip_net));
    return ok ? ESP_OK : ESP_FAIL;
}

void dev_rest_scan_now(void)
{
    s_scan_req  = true;
    s_probe_req = true;   /* mDNS 不通时立刻改走直连探测 */
}
