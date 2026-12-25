/**
 * @file  dev_rest.c
 * @brief WAC IoT REST 通道：mDNS 发现（主）+ IP Scan（回退）+ POST /device 读身份
 *
 * 依据 docs/IoT_Interface.docx 与 docs/mdns_device_discovery_development_plan.md：
 *   - 发现方式由 设置 → 设备发现 选择：mDNS（默认）或 IP Scan；
 *   - mDNS 在以太网接口查询 _easylink._tcp.local，解析 PTR/SRV/TXT/A，
 *     取实例名、主机名、IP、SRV 端口与 TXT（Firmware Ver / Protocol /
 *     Protocol Ver / MAC），按 MAC 去重，再 POST /device 读完整信息；
 *   - SRV 广告端口是 443，但真机实测 REST/OTA 实际只在 80 上提供，本文件
 *     仍按已验证规则连 80；SRV 端口保存在设备表（service_port）并打日志；
 *   - mDNS 不可用且本机未从 DHCP 获得地址时可切 IP Scan：工具自配静态地址
 *     （IP Scan 地址，默认 192.168.1.100/24）并在以太网上启动 DHCP Server
 *     给直连设备分配地址，再对该 /24 做受控并发的 TCP 80 探测 + REST 确认；
 *     本机已被路由器分配 IP 时 IP Scan 不可用（避免和路由器 DHCP 冲突）；
 *   - 多网卡时 REST 请求通过 if_name / SO_BINDTODEVICE 固定走以太网，
 *     互联网出口（manifest/固件下载）仍走 WiFi。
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
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps：常驻 REST 任务栈放 PSRAM */
#include "freertos/task.h"

#include "esp_attr.h"       /* EXT_RAM_BSS_ATTR：设备快照/响应缓冲放 PSRAM */
#include "esp_heap_caps.h"  /* MALLOC_CAP_SPIRAM */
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
#include "disc_cfg.h"
#include "net_eth.h"
#include "net_iface.h"  /* 发现/升级出口选择：ETH 优先、WiFi STA 兜底 */
#include "fw_batch.h"   /* 升级期间暂停 REST 轮询（见 rest_task） */
#include "ota_sched.h"  /* 自动/批量升级跑的时候同样别敲设备（ota_busy） */

static const char *TAG = "dev_rest";

/* 设备表最多 16 槽，mDNS 一次最多取 16 条就够 */
#define REST_MDNS_MAX_RESULT    APP_DEV_MAX
/* PTR 应答里没带 A 记录时按 hostname 单独查 A 的超时（单播查询，1 s 足够） */
#define REST_MDNS_A_TIMEOUT_MS  1000

static bool     s_mdns_ready = false;
static TaskHandle_t s_task = NULL;
static volatile bool s_scan_req = false;
/* 详情页"刷新"：指定 IP 立刻重读全部版本（跨任务只置标志，rest_task 串行执行） */
static volatile bool     s_refresh_req = false;
static volatile uint32_t s_refresh_ip  = 0;
/* 发现方式切换后要清一次 IP Scan 判空缓存（跨任务只置标志，由 rest_task 清） */
static volatile bool s_miss_clear_req = false;
/* 宽限期截止时刻：切换模式 / 刚收到租约后的一小段时间内，探测失败的地址
 * 不进 60 s 判空缓存 —— 否则第一轮扫描往往跑在设备拿到地址之前，整段 /24
 * 被缓存 60 s，后面设备就绪了也一直被跳过（现场表现：切 IP Scan 要重启才搜到）。 */
static volatile uint32_t s_fresh_until_ms = 0;

/* 响应缓冲放静态区：单任务串行使用，避免在 6 KB 任务栈上放 4 KB 数组 */
/* 设备表快照缓冲：一条 ~200 B × 16 = 3.2 KB，放栈上会和 esp_http_client
 * 的调用链抢 6 KB 的 rest_task 栈。只有 rest_task 用，一份静态足够。 */
EXT_RAM_BSS_ATTR static dev_entry_t s_dsnap[APP_DEV_MAX];

EXT_RAM_BSS_ATTR static char s_resp[APP_REST_RESP_MAX];

/* 上一轮的发现数量，只在变化时打一行，稳态不刷屏 */
static int s_last_found = -1;

/* 最近一次扫描状态（UI 轮询读；单字节/32 位对齐字段，足够原子） */
static volatile bool     s_scanning = false;
static volatile bool     s_scanned = false;
static volatile bool     s_answered = false;
static volatile bool     s_no_ip = false;
static volatile int      s_status_found = 0;
static volatile uint8_t  s_status_mode = DISC_MODE_MDNS;
static volatile uint32_t s_status_scan_ms = 0;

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

/* 设备没报 deviceName、也没有 mDNS 实例名/DHCP 主机名可兜底时，按设备自报的
 * systemType 拼默认名：ColorScaping=WAC_CS_、WAC Home=WAC_WH_、Strut/Ventrix=STRUT_
 * （与设备自己的 mDNS 主机名规则一致；原来写死 WAC_CS_，WAC Home 会被错标成 CS）。 */
static const char *model_name_prefix(const char *sys)
{
    if (sys == NULL || sys[0] == '\0') {
        return "WAC_";
    }
    switch (dev_model_match(sys)) {
    case FW_MODEL_CS_XFMR: return "WAC_CS_";
    case FW_MODEL_WAC_GW:  return "WAC_WH_";
    case FW_MODEL_VENTRIX: return "STRUT_";
    default: break;
    }
    if (eq_ci(sys, "WAC_SLS") || eq_ci(sys, "sls")) {
        return "WAC_WH_";
    }
    if (eq_ci(sys, "colorscaping") || eq_ci(sys, "cs")) {
        return "WAC_CS_";
    }
    return "WAC_";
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

/* "a.b.c.d" -> 网络字节序 uint32（与 dev_entry_t.ip / sockaddr 同口径）。
 * 解析失败返回 0：此时不按目标网段选接口，退回"有 IP 的接口"兜底。 */
static uint32_t ip_str_to_net(const char *s)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (s == NULL || sscanf(s, "%u.%u.%u.%u", &a, &b, &c, &d) != 4 ||
        a > 255u || b > 255u || c > 255u || d > 255u) {
        return 0;
    }
    return (uint32_t)(a | (b << 8) | (c << 16) | (d << 24));
}

/* 端口：只用 80（明文）。
 *
 * 文档 §Basic OTA 附近写的是 443，mDNS 的 SRV 广告的也是 443，但真机
 * （colorscaping，WAC_CS_7E2FD0）实测：**80 端口直接回 200**，443 要么 RST
 * 要么干脆不应答。之前保留的 443 回落只会带来两件事：
 *   - 每遇到一台设备多等 3 s TLS 超时；
 *   - 串口刷 4 行 esp-tls / HTTP_CLIENT 的 E 级日志，把我们自己的诊断盖掉。
 * 所以删掉 443 分支，固定 http://<ip>/device。 */
static esp_err_t rest_read_device(const char *ip, char *resp, size_t cap, int *status,
                                  int timeout_ms)
{
    char url[64];
    snprintf(url, sizeof(url), "http://%s/device", ip);

    /* 多网卡（ETH + WiFi STA）按目标 IP 选出口：
     *   - 设备挂在工具以太网下 -> 绑 ETH，避免同网段时从 WiFi 出去；
     *   - 工具只连路由器 WiFi、设备也挂在路由器上 -> 绑 WiFi STA。
     * ifr 在本次调用栈上，esp_http_client_init/open 期间有效。 */
    struct ifreq ifr;
    const bool bind = net_iface_fill_ifreq_for_ip(ip_str_to_net(ip), &ifr);

    esp_http_client_config_t cfg = {
        .url                        = url,
        .method                     = HTTP_METHOD_POST,
        /* 心跳/完整扫描用默认 3 s；mDNS 快速轮传短超时，别让一台慢 httpd
         * （典型是刚启动的 Linux 网关 WAC Home）把整条发现循环卡住 */
        .timeout_ms                 = (timeout_ms > 0) ? timeout_ms : APP_REST_HTTP_TIMEOUT_MS,
        .buffer_size                = 512,
        .buffer_size_tx             = 256,
        .disable_auto_redirect      = true,
        .if_name                    = bind ? &ifr : NULL,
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
 * 同一 IP 5 s 内只打一次：30 s mDNS 扫描 + 未识别槽直探会反复打到同一台主机。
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

    struct ifreq ifr;
    const bool bind = net_iface_fill_ifreq_for_ip(ip_str_to_net(ip_str), &ifr);

    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = HTTP_METHOD_POST,
        .timeout_ms            = APP_REST_HTTP_TIMEOUT_MS,
        /* 响应头实测要 115 字节，默认 512 够，但接收缓冲给大一点，
         * 避免出现 "Buffer length is small to fit all the headers" 的 E 级日志。 */
        .buffer_size           = 2048,
        .buffer_size_tx        = 512,
        .disable_auto_redirect = true,
        .if_name               = bind ? &ifr : NULL,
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

    struct ifreq ifr;
    const bool bind = net_iface_fill_ifreq_for_ip(ip_net, &ifr);

    esp_http_client_config_t cfg = {
        .url                   = url,
        .method                = HTTP_METHOD_POST,
        .timeout_ms            = APP_REST_HTTP_TIMEOUT_MS,
        /* 响应头实测要 115 字节，默认 512 够，但接收缓冲给大一点，
         * 避免出现 "Buffer length is small to fit all the headers" 的 E 级日志。 */
        .buffer_size           = 2048,
        .buffer_size_tx        = 512,
        .disable_auto_redirect = true,
        .if_name               = bind ? &ifr : NULL,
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
 * /dmx 这个独立端点管。文档里 action 的取值没写全，实测 6 能读到版本与
 * addr（Ventrix 的 DMX 升级地址不固定，就用这里读到的 addr）。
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

/**
 * 特殊版本刷写前关闭固件校验。
 *
 * 与 dev_rest_probe_scm 的区别：
 *   - payload / action 固定为 "ota_ver_verify_en 0" / 6；
 *   - 不仅看 HTTP 200，还要响应里的 result == "0" 才算成功（result 非 0 说明
 *     设备没有接受这条调试参数，带着版本校验去刷非预期版本会被拒）；
 *   - 失败原因按 ERROR 级别打出来，调用方（fw_batch）据此中止本次推送。
 */
esp_err_t dev_rest_disable_ota_verify(uint32_t ip_net, uint32_t addr)
{
    if (ip_net == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_ip4_addr_t a = {.addr = ip_net};
    char ip_str[16];
    esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

    char body[128];
    snprintf(body, sizeof(body),
             "{\"action\":6,\"addr\":%lu,\"payload\":\"ota_ver_verify_en 0\"}",
             (unsigned long)addr);

    int status = 0;
    const esp_err_t err = post_json(ip_str, "/scmDebug", body, &status,
                                    s_resp, sizeof(s_resp));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s 关闭固件校验失败：POST /scmDebug 发送失败（addr=%lu）：%s",
                 ip_str, (unsigned long)addr, esp_err_to_name(err));
        return err;
    }
    if (status != 200) {
        ESP_LOGE(TAG, "%s 关闭固件校验失败：POST /scmDebug HTTP %d（addr=%lu）",
                 ip_str, status, (unsigned long)addr);
        return ESP_FAIL;
    }

    char res[24] = "";
    const bool has_res = jget_scalar(s_resp, "result", res, sizeof(res));
    if (!has_res || strcmp(res, "0") != 0) {
        ESP_LOGE(TAG, "%s 关闭固件校验失败：/scmDebug result=%s（addr=%lu）",
                 ip_str, has_res ? res : "(没报)", (unsigned long)addr);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "%s 已关闭固件校验：addr=%lu (0x%08lX) result=0",
             ip_str, (unsigned long)addr, (unsigned long)addr);
    return ESP_OK;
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

/** 从 `POST /dmx {"action":6}` 的响应里取 DMX 模组地址。
 *  不同批次固件的 JSON 键名可能不同（addr / dmxAddr / address …），逐个试；
 *  支持十进制与 0x 十六进制，解析不出来返回 0。 */
static uint32_t parse_dmx_addr(const char *json)
{
    static const char *const keys[] = {
        "dmxAddr", "dmx_addr", "dmxAddress", "dmxaddr",
        "addr", "address", "Address",
    };
    char v[24];
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        if (!jget_any(json, keys[i], v, sizeof(v))) {
            continue;
        }
        char *end = NULL;
        const unsigned long n = strtoul(v, &end, 0);
        while (*end == ' ' || *end == '\t') {
            end++;
        }
        if (end != v && *end == '\0' && n != 0 && n <= 0xFFFFFFFFul) {
            return (uint32_t)n;
        }
    }
    return 0;
}

/**
 * 读 ELV / PANEL（/fixture，仅 ColorScaping）和 DMX（/dmx，ColorScaping 与
 * Ventrix 都读）的版本，写进设备表；Ventrix 同时读 DMX 的动态地址。
 *
 * 版本字段：真机上 ELV 和 PANEL 都是 detail.fwVer（"05.84" / "05.23"）。
 * DMX 按 fwVer → dmxVer → version 依次试，addr 按 parse_dmx_addr() 试。
 *
 * 三个请求串行，最坏 3 × 3 s。只在识别成功/判版前调，不放进心跳循环 ——
 * 版本不会自己变，设备升级后由 fw_batch 清标记再取；没插 DMX 模块时
 * mod_ver_tries 最多试 DEV_MOD_VER_MAX_TRIES 轮就收手，不会每 8 s 白打。
 *
 * @return true 表示至少读到一项
 */
static bool read_controller_ver(const char *ip_str, uint32_t ip_net)
{
    /* ColorScaping 有外挂三颗（ELV / PANEL / DMX），走 /fixture action 3
     * 与 /dmx action 6；Ventrix 只走 /dmx action 6（绝不发 /fixture，
     * 那个端点会把设备 httpd 挂到 3 s 超时，连带拖挂心跳与 TCP 判活）；
     * WAC Home 不认这两个端点，一个请求都不发。 */
    dev_entry_t *e0 = dev_table_find_ip(ip_net);
    const fw_model_t mid = (e0 != NULL) ? e0->model_id : FW_MODEL_UNKNOWN;
    const bool is_cs = (mid == FW_MODEL_CS_XFMR);
    const bool is_vt = (mid == FW_MODEL_VENTRIX);
    if (!is_cs && !is_vt) {
        if (e0 != NULL) {
            dev_table_mark_mod_ver_asked(e0);
        }
        return false;
    }

    char     v_elv[16]   = "";
    char     v_panel[16] = "";
    char     v_dmx[16]   = "";
    uint32_t dmx_addr    = 0;

    /* ---- ELV / PANEL：/fixture action 3（仅 ColorScaping） ---- */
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

    for (int i = 0; is_cs && i < 2; i++) {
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

    /* ---- DMX：/dmx action 6（ColorScaping 与 Ventrix 共用） ----
     * ColorScaping 的 DMX 升级地址固定（prod_cfg.FW_ADDR_DMX），这里只用版本；
     * Ventrix 的 DMX 地址不固定，必须把响应里的 addr 存下来，后续 Basic OTA
     * POST /ota 的 Address 头要用它；没插模块时两个字段都读不到，判版会跳过 DMX。 */
    {
        char body[48];
        snprintf(body, sizeof(body), "{\"action\":%d}", DMX_VER_ACTION);

        int status = 0;
        if (post_json(ip_str, "/dmx", body, &status,
                      s_resp, sizeof(s_resp)) != ESP_OK || status != 200) {
            ESP_LOGD(TAG, "%s DMX 读不到（HTTP %d，可能没插 DMX 模块）", ip_str, status);
        } else {
            if (!jget_any(s_resp, "fwVer", v_dmx, sizeof(v_dmx)) &&
                !jget_any(s_resp, "dmxVer", v_dmx, sizeof(v_dmx)) &&
                !jget_any(s_resp, "version", v_dmx, sizeof(v_dmx))) {
                ESP_LOGD(TAG, "%s DMX 响应里没有版本字段：%.120s", ip_str, s_resp);
            }
            dmx_addr = is_vt ? parse_dmx_addr(s_resp) : 0;
            if (is_vt) {
                ESP_LOGI(TAG, "%s Ventrix DMX：fwVer=%s addr=%lu (0x%08lX)",
                         ip_str, v_dmx[0] ? v_dmx : "-",
                         (unsigned long)dmx_addr, (unsigned long)dmx_addr);
            }
        }
    }

    if (v_elv[0] == '\0' && v_panel[0] == '\0' && v_dmx[0] == '\0') {
        /* 未插模块 / 出厂设备常见状态，不是解析失败，别升到 W 级刷日志 */
        ESP_LOGD(TAG, "%s controller 模组都没读到版本", ip_str);
        return false;
    }

    dev_entry_t *e = dev_table_find_ip(ip_net);
    if (e != NULL) {
        const dev_mod_ver_t v = {
            .rgbww    = NULL,       /* 外接灯具，不属于 controller，不取 */
            .dmx      = v_dmx[0]   ? v_dmx   : NULL,
            .elv      = v_elv[0]   ? v_elv   : NULL,
            .panel    = v_panel[0] ? v_panel : NULL,
            .dmx_addr = dmx_addr,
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
static bool read_and_apply(const char *ip, int timeout_ms)
{
    int status = 0;
    esp_err_t err = rest_read_device(ip, s_resp, sizeof(s_resp), &status, timeout_ms);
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

static bool apply_device(uint32_t ip_net, const char *ip_str, const char *json,
                         const char *fallback_name)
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
    const bool has_sys = jget_scalar(json, "systemType", sys, sizeof(sys)) && sys[0] != '\0';
    char built[24] = {0};
    const bool has_built = jget_scalar(json, "builtFor", built, sizeof(built)) && built[0] != '\0';
    /* 有的 Ventrix(Strut) 固件 /device 的 systemType 是空串（builtFor="strutHw"），
     * 不能因此把设备判成 UNKNOWN：依次用 builtFor、mDNS 实例名（fallback_name，
     * 如 STRUT_FA1CDC）兜底识别型号。 */
    const char *model_raw = has_sys ? sys
                          : (has_built ? built
                          : ((fallback_name != NULL && fallback_name[0] != '\0') ? fallback_name : NULL));
    const char *model = (model_raw != NULL) ? model_from_system(model_raw) : NULL;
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

    /* WAC SLS（systemType=WAC_SLS）只报 iotmVer 和 hostVer，HOST 版本原串
     * 直接存设备表供详情页显示，不参与版本数值解析。 */
    char host_str[24] = {0};
    const bool has_host = jget_scalar(json, "hostVer", host_str, sizeof(host_str));

    /* 兜底探测会把 POST /device 发给同网段的所有主机（含 PC）。
     * 普通 PC 的 80 端口如果开着，返回的多半是 HTML 或 404 JSON，
     * 靠 WAC 独有的字段判断"这确实是 WAC 设备"，避免把 PC 标成 UNKNOWN。
     * 不能只看 systemType + iotmVer：文档自己的字段表把 systemType 标成
     * Number，真机也可能只回 nwkState / systemSpecificParams 里的东西，
     * 卡太死会把真设备一起丢掉。 */
    const bool wac_like = has_sys || has_built || has_ver || has_scm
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
    /* /device 没报 deviceName（或报空串）时用 mDNS 实例名兜底：
     * 没有 DHCP Server 之后没人再给设备表塞租约主机名，不兜底列表就只剩 "-"。 */
    if ((name[0] == '\0' || strcmp(name, "-") == 0) &&
        fallback_name != NULL && fallback_name[0] != '\0') {
        snprintf(name, sizeof(name), "%s", fallback_name);
    }
    /* 设备没报 deviceName（或报空串/"-"）时，已有名字优先保留：
     * mDNS 实例名 / DHCP 主机名 / 上次识别写入的名字都在 e->hostname 里。
     * 心跳每 8 s 调一次且 fallback_name=NULL，原来这里会直接拿默认名覆盖，
     * 界面上的名字就会在 WAC_WH_xxxxxx 和默认名之间来回跳。 */
    if ((name[0] == '\0' || strcmp(name, "-") == 0) && e != NULL &&
        e->hostname[0] != '\0' && strcmp(e->hostname, "-") != 0) {
        snprintf(name, sizeof(name), "%s", e->hostname);
    }
    /* 仍没有名字（IP Scan 没有 mDNS 实例名、DHCP 也没主机名）才用设备自报的
     * STA MAC 生成与设备 mDNS 主机名同规则的默认名，前缀按 systemType 区分产品：
     * ColorScaping=WAC_CS_、WAC Home=WAC_WH_、Strut/Ventrix=STRUT_。 */
    if ((name[0] == '\0' || strcmp(name, "-") == 0) && mac_ok) {
        snprintf(name, sizeof(name), "%s%02X%02X%02X",
                 model_name_prefix(model_raw), mac[3], mac[4], mac[5]);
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
        .host_ver    = (has_host && host_str[0] != '\0') ? host_str : NULL,
        .ap_mac    = ap_ok ? ap_mac : NULL,
        .ble_mac   = ble_ok ? ble_mac : NULL,
        .date_code = date_ok ? date_str : NULL,
        .rest_ver  = rest_ok ? rest_str : NULL,
    };
    dev_table_apply_rest_extra(e, &extra);
    dev_table_mark_rest_full(e);   /* 完整 /device 已读到：快速轮不用再补 */

    if (first) {
        /* 详情页每个字段的来源都在这一行里，缺哪个一眼能看出是设备没报
         * 还是解析没命中（后者会和下面的原始响应体对不上）。 */
        ESP_LOGI(TAG, "识别到设备 %s  model='%s' iotm=%s scm=%s host=%s rest=%s acc=%d "
                      "name='%s' date='%s' ap='%s' ble='%s'",
                 ip_str, id.model,
                 has_ver && ver[0] != '\0' ? ver : "-",
                 has_scm ? scm_str : "-",
                 has_host && host_str[0] != '\0' ? host_str : "-",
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
    if (mdns_query_a(h, REST_MDNS_A_TIMEOUT_MS, &ip) != ESP_OK) {
        return false;
    }
    *out_net = ip.addr;
    return ip.addr != 0;
}

/* 优先用 PTR 应答里已经带回来的 A 记录，省一次单播查询；没有 IPv4 再按
 * hostname 单独查 A。SRV 应答里只有 hostname，很多固件会把它和 A 一起回。 */
static bool result_ipv4(const mdns_result_t *r, uint32_t *out_net)
{
    for (const mdns_ip_addr_t *a = r->addr; a != NULL; a = a->next) {
        if (a->addr.type == ESP_IPADDR_TYPE_V4 && a->addr.u_addr.ip4.addr != 0) {
            *out_net = a->addr.u_addr.ip4.addr;
            return true;
        }
    }
    return resolve_ip(r->hostname, out_net);
}

/* TXT key 按不区分大小写匹配：文档写 "Firmware Ver"/"Protocol Ver"，不同固件
 * 的大小写不一定完全一致。 */
static const char *txt_get(const mdns_result_t *r, const char *key)
{
    if (r->txt == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < r->txt_count; i++) {
        if (r->txt[i].key != NULL && eq_ci(r->txt[i].key, key)) {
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
        /* 已有完整/兜底身份：不覆盖 REST 字段，但 mDNS 应答说明设备此刻在线。
         * 若条目还处在离线态（刚插回来、httpd 还没起），先拉回在线并给启动宽限，
         * 让界面立刻恢复而不是等下一次 2 s 复探；在线时只刷新 last_seen。 */
        dev_table_mdns_present(e, now_ms(), false);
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
    char p6[8] = {0};
    snprintf(p6, sizeof(p6), "%.6s", inst);
    if (eq_ci(prefix, "STRUT")) {
        snprintf(model, sizeof(model), "Strut CPU");
    } else if (eq_ci(prefix, "COLORSCAPING") || eq_ci(prefix, "CS") ||
               eq_ci(p6, "WAC_CS")) {
        /* colorscaping 实例名/主机名实测是 WAC_CS_XXXXXX；只认前缀 "WAC"
         * 会落到 UNKNOWN，被"非支持产品不进升级列表"过滤掉，所以单独兜一下。 */
        snprintf(model, sizeof(model), "colorscaping");
    } else if (eq_ci(prefix, "WACHOME") || eq_ci(prefix, "GEN3FAN") ||
               eq_ci(prefix, "WAC_SLS") || eq_ci(p6, "WAC_WH")) {
        /* WAC Home 实例名/主机名实测是 WAC_WH_XXXXXX，同样兜到 gen3fan */
        snprintf(model, sizeof(model), "gen3fan");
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
    /* mDNS 只有实例名、SRV 端口和 TXT 里的版本，/device 的其余字段都没拿到。
     * 设备刚上电时 mDNS 往往比 httpd 先起来：apply_identity 已把 online 置 true，
     * 这里再给一次启动宽限，等 httpd 就绪期间 TCP 判活失败不会把设备反复打成离线。 */
    dev_table_mdns_present(e, now_ms(), true);
    /* mDNS 只有实例名、SRV 端口和 TXT 里的版本，/device 的其余字段都没拿到 */
    const dev_rest_extra_t extra = {
        .name = inst,
        .service_port = (r->port > 0) ? (int)r->port : 0,
    };
    dev_table_apply_rest_extra(e, &extra);

    ESP_LOGW(TAG, "%s /device 读不到，按 mDNS 认定：instance='%s' model='%s' fw=%s",
             ip_str, inst, model, fw != NULL ? fw : "-");
    return true;
}

/**
 * mDNS TXT 里的 MAC 和 /device 自报的 staMac 交叉校验。
 *
 * 文档要求：MAC 是设备唯一标识，mDNS 的 MAC 与 /device 的 staMac 不一致时
 * 记录异常，不要直接合并。两个都解析成功且不同才判冲突；任一方缺失
 * （老固件 TXT 不带 MAC、/device 没回 staMac）按不冲突处理，继续走正常流程。
 */
static bool mdns_mac_conflict(const mdns_result_t *r, const char *json, const char *ip_str)
{
    const char *mtxt = txt_get(r, "MAC");
    uint8_t m1[6];
    if (mtxt == NULL || !mac_parse(mtxt, m1)) {
        return false;
    }
    char sta[24] = "";
    uint8_t m2[6];
    if (!jget_str(json, "staMac", sta, sizeof(sta)) || !mac_parse(sta, m2)) {
        return false;
    }
    if (memcmp(m1, m2, 6) == 0) {
        return false;
    }
    ESP_LOGW(TAG, "%s mDNS TXT MAC=%s 与 /device staMac=%s 不一致，本轮不合并该结果",
             ip_str, mtxt, sta);
    return true;
}

/* mDNS TXT 的 MAC 与表里已知的 MAC/身份 MAC 是否一致。
 * 表里没有可比 MAC（未识别槽 / 静态 IP 无 MAC）时按一致处理，不误判换机。
 * 用于快速轮跳过 HTTP 前的一道保险：同一 IP 换了设备（DHCP 复用）时
 * 不能因为旧槽 rest_full 还亮着就一直跳过 /device。 */
static bool known_mac_matches(const dev_entry_t *e, const uint8_t mac[6])
{
    static const uint8_t zero6[6] = {0};
    static const uint8_t zero_tail[DEV_UID_LEN - 6] = {0};
    if (e == NULL) {
        return true;
    }
    if (e->identified && memcmp(e->id.uid + 6, zero_tail, sizeof(zero_tail)) == 0 &&
        memcmp(e->id.uid, zero6, 6) != 0) {
        return memcmp(e->id.uid, mac, 6) == 0;   /* REST：staMac 在 uid 前 6 字节 */
    }
    if (memcmp(e->mac, zero6, 6) != 0) {
        return memcmp(e->mac, mac, 6) == 0;
    }
    return true;
}

/* 扫描状态收尾：rest_task 单线程调用，s_scanning 置 true 期间 UI 能看到"扫描中" */
static void scan_finish(int found, bool answered, bool no_ip)
{
    s_status_found   = found;
    s_answered       = answered;
    s_no_ip          = no_ip;
    s_scanned        = true;
    s_status_scan_ms = now_ms();
    s_scanning       = false;
}

static bool tcp_alive(uint32_t ip_net, uint16_t port, int timeout_ms);

/* mDNS 多轮查询的累计器：同一台设备可能多轮都应答，按 IP/MAC 去重合并。
 * 放静态区（scan_mdns_once 仅在 rest_task 调用），避免占 rest_task 栈。 */
typedef struct {
    uint32_t seen_ip[APP_DEV_MAX];
    int      nseen_ip;
    uint8_t  seen_mac[APP_DEV_MAX][6];
    int      nseen_mac;
    char     seen[APP_DEV_MAX][96];
    int      nseen;
    int      found;
    int      with_ip;
} mdns_scan_acc_t;

static void mdns_scan_process(mdns_scan_acc_t *acc, mdns_result_t *res, bool background)
{
    for (mdns_result_t *r = res; r != NULL; r = r->next) {
        uint32_t ip_net = 0;
        if (!result_ipv4(r, &ip_net)) {
            ESP_LOGW(TAG, "服务 '%s' 解析不到 IPv4，跳过",
                     r->hostname ? r->hostname : "(无主机名)");
            continue;
        }

        /* 同一 IP 只处理一次 */
        bool dup = false;
        for (int i = 0; i < acc->nseen_ip; i++) {
            if (acc->seen_ip[i] == ip_net) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (acc->nseen_ip < APP_DEV_MAX) {
            acc->seen_ip[acc->nseen_ip++] = ip_net;
        }

        /* 同一个 MAC 只处理一次（多网口/多实例广告） */
        const char *mtxt = txt_get(r, "MAC");
        uint8_t mac[6];
        const bool mac_ok = (mtxt != NULL && mac_parse(mtxt, mac));
        if (mac_ok) {
            for (int i = 0; i < acc->nseen_mac; i++) {
                if (memcmp(acc->seen_mac[i], mac, 6) == 0) {
                    dup = true;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            if (acc->nseen_mac < APP_DEV_MAX) {
                memcpy(acc->seen_mac[acc->nseen_mac++], mac, 6);
            }
        }
        acc->with_ip++;

        esp_ip4_addr_t a = {.addr = ip_net};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        if (!net_iface_ip_in_local_subnet(ip_net)) {
            static uint32_t last_warn_ms;
            static char     last_warn_ip[16];
            const uint32_t t = now_ms();
            if (strcmp(last_warn_ip, ip_str) != 0 ||
                (uint32_t)(t - last_warn_ms) >= 30000u) {
                snprintf(last_warn_ip, sizeof(last_warn_ip), "%s", ip_str);
                last_warn_ms = t;
                ESP_LOGW(TAG, "%s 不在本机任一网段，忽略该 mDNS 结果（旧接口/跨网段 A 记录）",
                         ip_str);
            }
            continue;
        }

        const char *proto = txt_get(r, "Protocol");
        const char *fw    = txt_get(r, "Firmware Ver");
        const char *pver  = txt_get(r, "Protocol Ver");

        if (acc->nseen < APP_DEV_MAX) {
            snprintf(acc->seen[acc->nseen++], sizeof(acc->seen[0]),
                     "%s inst='%s' port=%u fw='%s' proto='%s'/%s",
                     ip_str,
                     r->instance_name ? r->instance_name : "-",
                     (unsigned)r->port,
                     fw ? fw : "-",
                     proto ? proto : "-",
                     pver ? pver : "-");
        }

        /* 文档只写了 com.waclighting.strut，但同一套 easylink 服务也用在
         * colorscaping 上，Protocol 会不同。只要还是 com.waclighting.*
         * 就继续问 /device，别把真设备挡在门外。 */
        if (proto != NULL && strncmp(proto, "com.waclighting", 15) != 0) {
            ESP_LOGW(TAG, "%s 的 Protocol='%s' 不是 WAC，跳过", ip_str, proto);
            continue;
        }

        bool ok = false;
        bool conflict = false;
        dev_entry_t *known = dev_table_find_ip(ip_net);
        const bool same_dev = !mac_ok || known_mac_matches(known, mac);
        if (known != NULL && known->identified && known->online &&
            known->rest_full && same_dev) {
            /* 表里已在线且已拿到 /device 完整信息：快速轮里不再重复 POST，
             * 既避免每次发现都被 N 台 HTTP 拖慢，也把带宽/时延留给新插入的设备。
             * 设备版本的刷新由 8 s 心跳（poll_identified）负责。
             * 判据用 rest_full 而不是 rest_ver：WAC Home 等型号的 /device 不
             * 一定报 restVer，按 restVer 判会让快速轮每拍都对它重发 /device，
             * 连续请求把 Linux 网关的 httpd 拖慢，也占住整条发现循环。
             * rest_full=false 说明上次只是 mDNS 兜底识别，还要补全 /device。 */
            /* 应答本身也是存活证据：刷新 last_seen 并清 miss。Ventrix 偶发
             * /device 慢超时后，紧随的 TCP 80 判活会连吃失败，不靠这条真实的
             * mDNS 应答清 miss 就会被判离线 → 1.5 s 后移出表 → 反复掉线。 */
            dev_table_mdns_present(known, now_ms(), false);
            ok = true;
        } else if (tcp_alive(ip_net, 80, 120) &&
                   read_and_apply(ip_str, background ? APP_REST_QUICK_HTTP_TIMEOUT_MS : 0)) {
            /* 先用 120 ms TCP 判活挡一道：设备刚上电时 mDNS 可能先起来、httpd
             * 还没就绪，直接 POST 会卡满 3 s，既拖慢整条发现循环（拔线判活的
             * probe_alive 排在后面），也把其它新设备挡在门外。80 没开时先按
             * mDNS 兜底入表，下一轮快探（约 700 ms 一轮）端口一通就立刻补全 /device ——
             * 和 IP Scan 的 1 s 快探节奏一致。 */
            if (mdns_mac_conflict(r, s_resp, ip_str)) {
                conflict = true;
            } else {
                ok = apply_device(ip_net, ip_str, s_resp, r->instance_name);
                if (ok && r->port > 0) {
                    /* SRV 端口只存档：真机实测 REST/OTA 只在 80，
                     * 实际通信固定 http://<ip>/...（见 rest_read_device 说明）。 */
                    dev_entry_t *e = dev_table_find_ip(ip_net);
                    const dev_rest_extra_t pe = {
                        .acc_type = -1,          /* 不动其他字段 */
                        .service_port = (int)r->port,
                    };
                    dev_table_apply_rest_extra(e, &pe);
                }
            }
        }
        if (conflict) {
            continue;
        }
        if (!ok) {
            /* /device 没走通（或 80 还没开），但服务名和 Protocol 已经证明是 WAC 设备 */
            ok = apply_mdns_only(ip_net, r, ip_str);
        }
        if (ok) {
            acc->found++;
        }
    }
}

/**
 * 一轮 mDNS 发现：查询 _easylink._tcp.local，解析 PTR/SRV/TXT/A。
 *
 * 文档要求单轮留 3~5 s 窗口把同一网段所有应答收齐，不能收到第一条就结束；
 * APP_DISC_MDNS_TIMEOUT_MS 就是 mdns_query_ptr 的收集窗口。
 * 每条服务：
 *   1) 取 IPv4（优先 PTR 应答里的 A 记录，没有再用 hostname 查 A）；
 *   2) 读 TXT：Protocol / Firmware Ver / Protocol Ver / MAC；
 *   3) 按 IP 与 MAC 去重（文档：同一设备按 MAC 合并）；
 *   4) Protocol 必须是 com.waclighting.* 才继续；
 *   5) POST /device 读完整信息并落表；MAC 与 TXT 不一致时记异常、不合并；
 *   6) /device 读不到时用 TXT + 实例名兜底（apply_mdns_only）。
 *
 * timeout_ms：完整扫描传 APP_DISC_MDNS_TIMEOUT_MS（3 s）；快速探测传
 * APP_DISC_MDNS_FAST_TIMEOUT_MS（500 ms）。background=true 时只更新设备表，
 * 不改扫描状态/统计、也不动 s_last_found 的日志节流（避免 UI 状态闪烁）。
 */
static void scan_mdns_once(uint32_t timeout_ms, bool background)
{
    if (!background) {
        s_scanning = true;
        s_status_mode = DISC_MODE_MDNS;
    }

    /* mDNS 结果里的 IP 必须和本机某个可用接口（以太网或 WiFi STA）在同一网段
     * 才去直连 HTTP。现场日志：设备表里混进一个 192.168.1.121 的 iotGW，而本机是
     * 192.168.5.48/24 —— 它是别的网段/旧接口留下的 A 记录，每次扫描都让
     * /device 白等 3 s 超时，把真正插上来的设备挡在后面。 */
    if (!net_iface_discovery_ready()) {
        /* 以太网和 WiFi 都没有可用地址时组播发不出去，不白等 */
        if (!background) {
            scan_finish(0, false, true);
            if (s_last_found != 0) {
                ESP_LOGI(TAG, "mDNS 扫描跳过：以太网和 WiFi 都没有可用 IP");
                s_last_found = 0;
            }
        }
        return;
    }

    static mdns_scan_acc_t acc;   /* 单任务使用；约 1.7 KB，不占 rest_task 栈 */
    memset(&acc, 0, sizeof(acc));

    /* 完整扫描拆成 3 轮 × 1 s：单次 mdns_query_ptr 只发一个 PTR 查询，
     * 设备侧偶发漏答（WAC Home 的 Avahi 应答延迟/限速、组播丢包）就会少数。
     * 多轮查询合并去重，轮间隔 ≥1 s 也避开响应方 1 s 的重复应答抑制。 */
    const int rounds = background ? 1 : 3;
    const uint32_t round_ms = background
        ? timeout_ms
        : ((timeout_ms + (uint32_t)rounds - 1u) / (uint32_t)rounds);
    bool      answered = false;
    esp_err_t last_err = ESP_OK;

    for (int rd = 0; rd < rounds; rd++) {
        mdns_result_t *res = NULL;
        esp_err_t err = mdns_query_ptr("_easylink", "_tcp",
                                       round_ms, REST_MDNS_MAX_RESULT, &res);
        if (err != ESP_OK) {
            last_err = err;
            continue;
        }
        if (res == NULL) {
            continue;
        }
        answered = true;
        mdns_scan_process(&acc, res, background);
        mdns_query_results_free(res);
    }

    if (!answered) {
        /* 交换机开 IGMP snooping / AP 隔离时组播可能整轮不通。
         * 每 30 s 命中一次，只在状态变化时打一行，避免刷屏。
         * 快速探测没应答不记日志（可能只是窗口内没赶上），交给完整扫描判定。 */
        if (!background) {
            if (last_err != ESP_OK) {
                ESP_LOGI(TAG, "mDNS 查询失败：%s", esp_err_to_name(last_err));
                scan_finish(0, false, false);
                s_last_found = 0;
                return;
            }
            if (s_last_found != 0) {
                ESP_LOGI(TAG, "mDNS 扫描：没有 _easylink._tcp 应答（可切 IP Scan）");
                s_last_found = 0;
            }
            scan_finish(0, false, false);
        }
        return;
    }

    if (background) {
        return;   /* 快速探测只更新设备表，状态/统计留给完整扫描 */
    }

    const int found   = acc.found;
    const int with_ip = acc.with_ip;

    if (found != s_last_found) {
        s_last_found = found;
        if (found == 0) {
            ESP_LOGI(TAG, "mDNS 扫描完成：0 台 WAC 设备（%d 个应答，%d 个有 IPv4）",
                     acc.nseen, with_ip);
        } else {
            ESP_LOGI(TAG, "mDNS 扫描完成：%d 台 WAC 设备", found);
        }
        for (int i = 0; i < acc.nseen; i++) {
            ESP_LOGI(TAG, "  mDNS 服务 %s", acc.seen[i]);
        }
    }

    scan_finish(found, true, with_ip == 0);
}

/* ------------------------------------------------------------------ */
/* 心跳：已识别设备定期重读 /device                                     */
/* ------------------------------------------------------------------ */

static bool tcp_alive(uint32_t ip_net, uint16_t port, int timeout_ms);   /* 定义在下面的扫描节 */

/*
 * 拔线后要多久才能显示"离线"，取决于这里的三件事：
 *   1. APP_REST_POLL_MS —— 每轮心跳的间隔（现在 8 s）
 *   2. APP_DEV_OFFLINE_MISS —— 连续几次失败判离线（现在 2 次）
 *   3. 单台失败要多久 —— 这是关键：直接调 read_and_apply 的话，设备拔了线
 *      TCP 连不上要等满 3 s 超时，8 台全拔就是 24 s 才轮完一圈。
 *
 * 所以每台先做一次短超时 TCP 判活：不通直接记 miss，不再走 HTTP；
 * TCP 通了但 /device 读失败只说明设备 HTTP 忙，不记离线（否则 IP Scan
 * 刚认出来的设备会因为一次 /device 超时被判掉）。判灰后再过
 * APP_DEV_OFFLINE_TTL_MS（1.5 s）条目才被 dev_table 删掉。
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

        /* 已判离线的按 next_poll_ms 复探（2 s 一次），别占着每轮 8 s 的节拍 */
        if (!snap[i].online && (int32_t)(t - snap[i].next_poll_ms) < 0) {
            continue;
        }

        esp_ip4_addr_t a = {.addr = snap[i].ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        /* 超时给 400 ms：IP Scan 扫过 /24 后本机 ARP 表可能刚被冲刷，
         * 150~200 ms 来不及完成 ARP + TCP 握手，会把在线设备误判成无应答。 */
        if (!tcp_alive(snap[i].ip, 80, 400)) {
            dev_table_note_miss(dev_table_find_ip(snap[i].ip), now_ms());
            continue;
        }
        dev_table_note_alive(dev_table_find_ip(snap[i].ip), now_ms());

        bool ok = read_and_apply(ip_str, 0);

        if (ok) {
            (void)apply_device(snap[i].ip, ip_str, s_resp, NULL);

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
                dev_entry_t *me = dev_table_find_ip(snap[i].ip);
                const fw_model_t mid = (me != NULL) ? me->model_id : FW_MODEL_UNKNOWN;
                if (mid == FW_MODEL_CS_XFMR) {
                    (void)read_controller_ver(ip_str, snap[i].ip);
                    me = dev_table_find_ip(snap[i].ip);
                    const bool got_all = (me != NULL) && me->mod_elv[0] != '\0' &&
                                         me->mod_dmx[0] != '\0' && me->mod_panel[0] != '\0';
                    (void)dev_table_mod_ver_tried(me, got_all);
                } else if (mid == FW_MODEL_VENTRIX) {
                    /* Ventrix 只敲 /dmx action 6（绝不发 /fixture）：插了 DMX 模块
                     * 才能读到版本和动态 addr，没插就试满次数后收手，不每轮白打。 */
                    (void)read_controller_ver(ip_str, snap[i].ip);
                    me = dev_table_find_ip(snap[i].ip);
                    const bool got_dmx = (me != NULL) &&
                                         me->mod_dmx[0] != '\0' && me->dmx_addr != 0;
                    (void)dev_table_mod_ver_tried(me, got_dmx);
                } else if (me != NULL) {
                    /* WAC Home 没有可读的外挂 controller，别去敲 /fixture /dmx：
                     * 请求挂在设备 httpd 上会把 /device 心跳和 TCP 判活一起拖挂。 */
                    dev_table_mark_mod_ver_asked(me);
                }
            }
        }
        /* else：TCP 判活已通过，说明设备在线；/device 这次只是忙/超时，
         * 不计 miss，下一轮心跳再刷新即可。给一段 HTTP 忙宽限，避免设备
         * 还在处理上一次慢请求时，紧随其后的 TCP 判活失败把它级联判离线。 */
        dev_table_note_http_slow(dev_table_find_ip(snap[i].ip), now_ms());
    }
}

/* 轻量在线判活：每 APP_REST_ALIVE_MS（800 ms）做一次 TCP 80 判活，不读 /device。
 *
 * poll_identified 每 8 s 才一轮。把"活着没"单独拆成 800 ms 一拍后：
 *   - 连续 APP_DEV_OFFLINE_MISS(2) 次失败约 1.6~2 s 判离线，一次成功即清零 miss；
 *   - 超时放宽到 500 ms，容忍 IP Scan 后的 ARP 解析延迟；
 *   - 已离线设备按 next_poll_ms（2 s）复探，但晚于 1.5 s 的淘汰 TTL；
 *     TTL 内主要靠 mDNS 应答、DHCP 租约或心跳把 online 拉回。 */
static void probe_alive(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    const uint32_t t = now_ms();

    for (int i = 0; i < n; i++) {
        if (!snap[i].identified || snap[i].ip == 0) {
            continue;
        }

        if (snap[i].online) {
            if (tcp_alive(snap[i].ip, 80, 500)) {
                dev_table_note_alive(dev_table_find_ip(snap[i].ip), now_ms());
            } else {
                dev_table_note_miss(dev_table_find_ip(snap[i].ip), now_ms());
            }
            continue;
        }

        /* 已离线：没到复探时刻就跳过（next_poll_ms 由 note_miss/note_identify_miss 排） */
        if ((int32_t)(t - snap[i].next_poll_ms) < 0) {
            continue;
        }

        esp_ip4_addr_t a = {.addr = snap[i].ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        if (!tcp_alive(snap[i].ip, 80, 500)) {
            dev_table_note_identify_miss(dev_table_find_ip(snap[i].ip), now_ms());
            continue;
        }
        if (read_and_apply(ip_str, 0) &&
            apply_device(snap[i].ip, ip_str, s_resp, NULL)) {
            dev_table_invalidate_mod_ver(dev_table_find_ip(snap[i].ip));
        } else {
            dev_table_note_identify_miss(dev_table_find_ip(snap[i].ip), now_ms());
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
 *
 * 每拍由 rest_task 调一次（见主循环末尾 200 ms 休眠与 500 ms 快探窗口），
 * 但**按每个槽自己的 next_poll_ms 到点才发**：
 *   - 租约入表时 next_poll_ms=0 → 下一拍立刻探（不再排在 scan_once 的 2 s
 *     mDNS 超时后面，也不受原 60 s 全局周期约束）；
 *   - 失败后 dev_table_note_identify_miss 排期：1 s 快档 × 15 → 10 s 慢档，
 *     判离线后 2 s 复活复探（晚于 1.5 s TTL）。设备"先 DHCP、几秒后 httpd 才起"的窗口
 *     就靠这几次快探兜住，不再干等一分钟。
 */
static void probe_unknown(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    const uint32_t now = now_ms();

    for (int i = 0; i < n; i++) {
        if (snap[i].identified || snap[i].ip == 0) {
            continue;
        }
        /* 还没到重探时刻（无符号差值兼容回绕） */
        if ((int32_t)(now - snap[i].next_poll_ms) < 0) {
            continue;
        }

        esp_ip4_addr_t a = {.addr = snap[i].ip};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        int status = 0;
        esp_err_t e = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status, 0);
        if (e != ESP_OK || status != 200) {
            /* 记一次 miss（可能判离线）+ 排下一次重探时刻。未识别条目原来
             * 没人更新 online，会永远以"在线"留在表里；排期交给 dev_table，
             * 这里不用自己算档位。 */
            dev_table_note_identify_miss(dev_table_find_ip(snap[i].ip), now_ms());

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
        (void)apply_device(snap[i].ip, ip_str, s_resp, NULL);
    }
}

/* ------------------------------------------------------------------ */
/* IP Scan（回退发现方式）                                             */
/* ------------------------------------------------------------------ */
/*
 * IP Scan 是 mDNS 不可用时的回退发现方式，任何时候都可选：
 *   - 本机有 DHCP 地址（接路由器）：保持 DHCP Client，按本机 DHCP IP/Netmask
 *     推导网段扫描（最多 /24），不启 DHCP Server、不改本机地址；
 *   - 本机没有 DHCP 地址（直连设备）：net_eth_ipscan_enter 停 DHCP Client、
 *     自配静态 IP（IP Scan 地址 /24）并启动 lwIP DHCP Server（net_dhcps.c）
 *     给直连设备发地址；
 *   - IP Scan 自建 DHCP Server 的新租约回调入表并踢一轮扫描
 *     （dev_discovery_handle_lease）；
 *   - 扫描目标：按本机地址所在 /24，逐个非阻塞 TCP 80 并发探测
 *     （每批 APP_DISC_IPSCAN_BATCH 个 socket，超时 APP_DISC_IPSCAN_CONN_MS），
 *     通了的再做 POST /device，响应字段符合 WAC 设备特征才入表；
 *   - 探过没开 80 的地址缓存 60 s 不再重复探，稳态下开销很小。 */

#define IPSCAN_MISS_HOLD_MS   60000u

static uint32_t s_ipscan_base = 0;              /* 本轮网段基址（主机序） */
static uint32_t s_ipscan_self = 0;              /* 本机 IP（主机序） */
EXT_RAM_BSS_ATTR static uint32_t s_ipscan_miss[256]; /* 上次判空时刻，0 = 没试过 */
static int      s_last_ipscan_found = -1;       /* 日志节流 */

/* 单地址 TCP 存活判断（心跳轮询用；连接超时短，避免拔线后等满 HTTP 超时） */
static bool tcp_alive(uint32_t ip_net, uint16_t port, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }

    /* 多网卡按目标 IP 选出口：设备在以太网侧走 ETH，设备在路由器侧走 WiFi STA */
    struct ifreq ifr;
    if (net_iface_fill_ifreq_for_ip(ip_net, &ifr)) {
        (void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr));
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

/* 一批候选地址并发非阻塞 connect(SYN) 探测 TCP 80。
 * 单批最多 APP_DISC_IPSCAN_BATCH 个 socket，避免占满 lwIP socket 表。 */
static void tcp_probe_batch(const uint32_t *ips, int n, uint16_t port,
                            int timeout_ms, bool *alive)
{
    int fds[APP_DISC_IPSCAN_BATCH];
    if (n > APP_DISC_IPSCAN_BATCH) {
        n = APP_DISC_IPSCAN_BATCH;
    }

    /* 探测 socket 同样绑定以太网接口：手动目标地址可能与本机不在同一网段，
     * 不绑接口时若 WiFi 已连接，SYN 会从默认路由（WiFi）出去 */
    struct ifreq ifr;
    const bool bind_eth = net_eth_fill_ifreq(&ifr);

    for (int i = 0; i < n; i++) {
        alive[i] = false;
        fds[i] = -1;

        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            continue;
        }
        if (bind_eth) {
            (void)setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, &ifr, sizeof(ifr));
        }
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) {
            (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }

        struct sockaddr_in a;
        memset(&a, 0, sizeof(a));
        a.sin_family      = AF_INET;
        a.sin_port        = htons(port);
        a.sin_addr.s_addr = ips[i];

        int r = connect(fd, (struct sockaddr *)&a, sizeof(a));
        if (r == 0) {
            alive[i] = true;
            close(fd);
        } else if (errno == EINPROGRESS) {
            fds[i] = fd;
        } else {
            close(fd);
        }
    }

    fd_set wf;
    FD_ZERO(&wf);
    int maxfd = -1;
    for (int i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            FD_SET(fds[i], &wf);
            if (fds[i] > maxfd) {
                maxfd = fds[i];
            }
        }
    }

    if (maxfd >= 0) {
        struct timeval tv;
        tv.tv_sec  = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        int r = select(maxfd + 1, NULL, &wf, NULL, &tv);
        if (r > 0) {
            for (int i = 0; i < n; i++) {
                if (fds[i] >= 0 && FD_ISSET(fds[i], &wf)) {
                    int so_err = 0;
                    socklen_t len = sizeof(so_err);
                    if (getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 &&
                        so_err == 0) {
                        alive[i] = true;
                    }
                }
            }
        }
    }

    for (int i = 0; i < n; i++) {
        if (fds[i] >= 0) {
            close(fds[i]);
        }
    }
}

/* 一批探测完后对存活主机做 POST /device 确认；alive_n 累加 TCP 80 存活数。
 * cache_miss=false（切换模式/新租约后的宽限期）时失败的地址只跳过本轮、
 * 不写入 60 s 判空缓存，让后续扫描可以立刻重试。 */
static void ipscan_flush(const uint32_t *ips, const int *hosts, int n,
                         int *found, int *alive_n, bool cache_miss)
{
    bool alive[APP_DISC_IPSCAN_BATCH];
    tcp_probe_batch(ips, n, 80, APP_DISC_IPSCAN_CONN_MS, alive);

    for (int i = 0; i < n; i++) {
        const uint32_t now = now_ms();
        if (!alive[i]) {
            if (cache_miss) {
                s_ipscan_miss[hosts[i]] = now;
            }
            continue;
        }
        (*alive_n)++;

        esp_ip4_addr_t a = {.addr = ips[i]};
        char ip_str[16];
        esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));

        int status = 0;
        esp_err_t e = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status, 0);
        if (e == ESP_OK && status == 200 && apply_device(ips[i], ip_str, s_resp, NULL)) {
            s_ipscan_miss[hosts[i]] = 0;
            (*found)++;
            ESP_LOGI(TAG, "IP Scan 命中：%s", ip_str);
        } else {
            /* 80 端口通但不是 WAC 设备（PC / NAS / 路由器等），60 s 内不重复敲 */
            if (cache_miss) {
                s_ipscan_miss[hosts[i]] = now;
            }
        }
    }
}

/**
 * 一轮 IP Scan：按本机 Ethernet DHCP 的 IP/Netmask 推导网段，逐批探测 TCP 80
 * 并对命中的主机做 POST /device 确认。
 * cache_miss=false 表示本轮处于切换后的宽限期，失败地址不缓存 60 s。
 */
static void scan_ip_once(bool cache_miss)
{
    s_scanning = true;
    s_status_mode = DISC_MODE_IP_SCAN;

    esp_netif_ip_info_t info;
    if (!net_eth_get_ip_info(&info) || info.ip.addr == 0) {
        scan_finish(0, false, true);
        if (s_last_ipscan_found != 0) {
            ESP_LOGI(TAG, "IP Scan 跳过：以太网还没有可用地址");
            s_last_ipscan_found = 0;
        }
        return;
    }

    /* 在主机序下推导网段，避免字节序把掩码算反 */
    const uint32_t self_h = ntohl(info.ip.addr);
    uint32_t base_h;
    uint32_t host_bits;
    /* 手动地址只在"无 DHCP 地址 -> 静态 IP Scan"形态下有意义：
     * 有 DHCP 地址时本机就在路由器网段里，必须扫当前 DHCP 网段，
     * 不能去扫设置里那个静态地址所在 /24（除非用户恰好配成同一网段）。 */
    const char *manual = net_eth_ipscan_active() ? disc_cfg_ipscan_addr() : "";
    uint32_t manual_h = 0;
    const bool use_manual = (manual[0] != '\0' && disc_cfg_ipv4_parse(manual, &manual_h));

    if (use_manual) {
        /* 手动指定 IP Scan 地址：按该地址所在 /24 扫描（不扫更宽的掩码） */
        base_h = manual_h & 0xFFFFFF00u;
        host_bits = 0xFFu;
    } else {
        const uint32_t mask_h = ntohl(info.netmask.addr);
        base_h = self_h & mask_h;
        host_bits = ~mask_h;
        /* 最多按 /24：掩码比 /24 宽（如 /16）时只扫本机所在 /24 */
        if (host_bits > 0xFFu) {
            base_h = self_h & 0xFFFFFF00u;
            host_bits = 0xFFu;
        }
    }

    if (s_ipscan_base != base_h || s_ipscan_self != self_h) {
        s_ipscan_base = base_h;
        s_ipscan_self = self_h;
        memset(s_ipscan_miss, 0, sizeof(s_ipscan_miss));
        ESP_LOGI(TAG, "IP Scan 网段（%s）：%u.%u.%u.%u（主机号 1~%u），本机 .%u",
                 use_manual ? "手动" : "DHCP 自动",
                 (unsigned)(base_h >> 24) & 0xFF, (unsigned)(base_h >> 16) & 0xFF,
                 (unsigned)(base_h >> 8) & 0xFF, (unsigned)base_h & 0xFF,
                 (unsigned)(host_bits - 1), (unsigned)(self_h & 0xFF));
    }

    uint32_t batch_ip[APP_DISC_IPSCAN_BATCH];
    int      batch_host[APP_DISC_IPSCAN_BATCH];
    int      bn = 0;
    int      found = 0;
    int      alive_n = 0;

    for (uint32_t h = 1; h < host_bits && h < 255u; h++) {
        const uint32_t ip_h = base_h + h;
        if (ip_h == self_h) {
            continue;
        }
        const uint32_t ip = htonl(ip_h);

        /* 已经在设备表里的不用再扫：在线判断交给 poll_identified，
         * 未识别的交给 probe_unknown */
        if (dev_table_find_ip(ip) != NULL) {
            continue;
        }
        const uint32_t t = now_ms();
        if (s_ipscan_miss[h] != 0 &&
            (uint32_t)(t - s_ipscan_miss[h]) < IPSCAN_MISS_HOLD_MS) {
            continue;
        }

        batch_ip[bn]   = ip;
        batch_host[bn] = (int)h;
        bn++;
        if (bn >= APP_DISC_IPSCAN_BATCH) {
            ipscan_flush(batch_ip, batch_host, bn, &found, &alive_n, cache_miss);
            bn = 0;
        }
    }
    if (bn > 0) {
        ipscan_flush(batch_ip, batch_host, bn, &found, &alive_n, cache_miss);
    }

    if (found != s_last_ipscan_found) {
        s_last_ipscan_found = found;
        ESP_LOGI(TAG, "IP Scan 完成：新识别 %d 台（TCP 80 存活 %d 个）", found, alive_n);
    }

    scan_finish(found, alive_n > 0, false);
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
    uint32_t last_quick = 0;
    uint32_t last_poll  = 0;
    uint32_t last_alive = 0;
    disc_mode_t last_mode = (disc_mode_t)0xFF;   /* 非法初值：首轮一定按当前设置扫描 */

    /* 两个 last_* 都先退回一个周期，让首轮循环立刻各跑一次。
     * 原来初值写 0，而 now_ms() 是开机毫秒数（起任务时已经 8 s 多），
     * 于是首次 mDNS 扫描要等开机满 30 s —— 表现就是插上设备后半分钟界面上
     * 什么都没有，像没工作。
     * 无符号回绕减法是对的：now - last 仍恰好等于一个周期。 */
    {
        const uint32_t t0 = now_ms();
        last_scan  = t0 - APP_REST_SCAN_MS;
        last_quick = t0 - APP_DISC_MDNS_FAST_MS;
        last_poll  = t0 - APP_REST_POLL_MS;
        last_alive = t0 - APP_REST_ALIVE_MS;
    }

    while (true) {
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
         * 不更新 last_poll：批次一结束就到点，立刻补一轮，
         * 界面不用再等 8 s 才看到最新状态。
         *
         * ota_plan 也要算进来：Phase 4A 的自动升级走自己的任务，
         * fw_batch_busy() 一直是 false，不挡的话心跳会去敲正在收固件的设备，
         * 连续超时还会把设备判成离线 —— 那颗 90 s 的回读窗口就白等了。 */
        const bool ota_busy = fw_batch_busy() || ota_sched_busy();
        /* 复核等待阶段没有设备在收固件，但要等它重启换 IP 上线。放行轻量
         * mDNS 快探（只更新设备表 / 收应答，不碰 UI 扫描状态），让新 IP 及时
         * 回填设备表，否则复核按 MAC 追不到新 IP、只能干等预算超时。
         * 判版/发送阶段 ota_sched_discovery_allowed() 为 false，仍全部挡住。 */
        const bool ota_disc_block = ota_busy && !ota_sched_discovery_allowed();

        /* 详情页"刷新"：只敲这一台，不触发整轮发现扫描。
         * 先读 /device 落表，成功后再清 mod_ver_asked 并重读外挂三颗，
         * 免得 /device 失败时把界面上已有的版本号清成 "-"。
         * 升级进行中先攒着请求，等 ota_busy 结束再执行，不抢设备 httpd。 */
        if (!ota_busy && s_refresh_req) {
            const uint32_t rip = s_refresh_ip;
            s_refresh_req = false;
            s_refresh_ip  = 0;
            if (rip != 0) {
                esp_ip4_addr_t a = {.addr = rip};
                char ip_str[16];
                esp_ip4addr_ntoa(&a, ip_str, sizeof(ip_str));
                ESP_LOGI(TAG, "%s 手动刷新版本", ip_str);
                if (read_and_apply(ip_str, 0)) {
                    (void)apply_device(rip, ip_str, s_resp, NULL);
                    dev_table_invalidate_mod_ver(dev_table_find_ip(rip));
                    dev_entry_t *me = dev_table_find_ip(rip);
                    if (me != NULL &&
                        (me->model_id == FW_MODEL_CS_XFMR || me->model_id == FW_MODEL_VENTRIX)) {
                        (void)read_controller_ver(ip_str, rip);
                        me = dev_table_find_ip(rip);
                        bool got_all = false;
                        if (me != NULL && me->model_id == FW_MODEL_VENTRIX) {
                            got_all = (me->mod_dmx[0] != '\0' && me->dmx_addr != 0);
                        } else if (me != NULL) {
                            got_all = (me->mod_elv[0] != '\0' &&
                                       me->mod_dmx[0] != '\0' && me->mod_panel[0] != '\0');
                        }
                        (void)dev_table_mod_ver_tried(me, got_all);
                    }
                    ESP_LOGI(TAG, "%s 手动刷新完成", ip_str);
                } else {
                    ESP_LOGW(TAG, "%s 手动刷新失败（/device 未读到）", ip_str);
                }
            }
        }

        /* 未识别槽直探：内部按每槽自己的 next_poll_ms 判到期，所以每拍
         * 调一次即可，不再受原来的 60 s 全局周期约束。
         * 必须排在 scan_once **之前**：mDNS 查询会阻塞一个窗口，排在后面会把
         * 租约入表后的第一次直探推后 —— 那时设备 httpd 通常还没起来，这一枪
         * 打空，识别就要再等下一轮重探。 */
        if (!ota_busy) {
            probe_unknown();
        }

        /* 轻量 TCP 判活：优先于 mDNS 扫描，保证拔线后 2 s 左右就能判离线，
         * 不被查询窗口和 HTTP 请求拖住。 */
        if (!ota_busy && (uint32_t)(now_ms() - last_alive) >= APP_REST_ALIVE_MS) {
            probe_alive();
            last_alive = now_ms();
        }

        /* 判离线后 TTL 到点立刻清槽（与 IP Scan 同一节奏）：
         * 紧跟探测之后做，不会被后面的 mDNS 扫描窗口再拖一拍。 */
        (void)dev_table_expire(now_ms());

        const uint32_t tscan = now_ms();

        /* 发现扫描：按 设置 → 设备发现 的模式跑 mDNS 或 IP Scan。
         *   - 模式切换（mode_changed）与设置页"立即扫描"（s_scan_req）立刻整轮扫；
         *   - Auto Scan 打开时每 APP_REST_SCAN_MS（30 s）整轮重扫一次；
         *   - mDNS + Auto Scan 时，两轮完整扫描之间按 APP_DISC_MDNS_FAST_MS（200 ms）
         *     间隔阈值做一次短窗口（APP_DISC_MDNS_FAST_TIMEOUT_MS = 500 ms）快速探测，
         *     加上循环末尾 200 ms 休眠，实际约 700 ms 一轮：设备拔插/重新上线后能
         *     及时应答；快速探测只更新设备表，不碰 UI 的扫描状态与统计。
         *     IP Scan 是整网段 TCP 探测，不做快速轮。
         *   - Auto Scan 关闭时只有上面两种情况才扫，不自动碰网络。 */
        const disc_mode_t mode_now = disc_cfg_mode();
        const bool mode_changed = (mode_now != last_mode);
        const bool auto_on = disc_cfg_auto_scan();
        const uint32_t tnow = now_ms();
        const bool fresh = ((int32_t)(s_fresh_until_ms - tnow) > 0);
        if (s_miss_clear_req) {
            s_miss_clear_req = false;
            memset(s_ipscan_miss, 0, sizeof(s_ipscan_miss));
        }
        if (!ota_busy && (mode_changed || s_scan_req ||
                          (auto_on && (uint32_t)(tscan - last_scan) >= APP_REST_SCAN_MS))) {
            const bool user_req = s_scan_req;
            s_scan_req = false;
            last_mode = mode_now;
            if (mode_now == DISC_MODE_IP_SCAN) {
                /* 切模式 / 设置页"立即扫描"时清掉 60 s miss 缓存：
                 * 否则上一次扫过但不在线的地址被跳过，刚插上的设备要等满 60 s 才认。
                 * fresh 宽限期内失败也不写缓存（设备可能还在拿 DHCP 地址）。 */
                if (mode_changed || user_req) {
                    memset(s_ipscan_miss, 0, sizeof(s_ipscan_miss));
                }
                scan_ip_once(fresh);
            } else {
                scan_mdns_once(APP_DISC_MDNS_TIMEOUT_MS, false);
            }
            last_scan = now_ms();
            last_quick = last_scan;
            /* 扫描（尤其 IP Scan 敲完整个 /24）结束后先静一拍再判活：
             * 扫描会冲刷本机 ARP 表、设备 httpd 也可能刚接完一轮 /device，
             * 立刻做 TCP 判活容易出现瞬时失败，累积成"假离线"。 */
            last_alive = last_scan;
        } else if (!ota_disc_block && mode_now == DISC_MODE_MDNS && auto_on &&
                   (uint32_t)(tscan - last_quick) >= APP_DISC_MDNS_FAST_MS) {
            scan_mdns_once(APP_DISC_MDNS_FAST_TIMEOUT_MS, true);
            last_quick = now_ms();
        }

        if (!ota_busy && (uint32_t)(now_ms() - last_poll) >= APP_REST_POLL_MS) {
            poll_identified();
            last_poll = now_ms();
        }

        /* 淘汰离线超过 TTL 的槽（统一 APP_DEV_OFFLINE_TTL_MS = 1.5 s）。
         * 私有发现通道默认是关的（APP_DISC_LEGACY=0），poll_pass 不编译，
         * 所以这一拍必须由 REST 这边驱动，否则设备页会一直挂着已关机的设备。
         * 不放在 ota_busy 里挡：升级期间同样要清掉早就离线的其它设备。
         * 必须用此刻的 now_ms()：上面 poll/scan 可能阻塞数秒，沿用循环开头
         * 的旧 now 会算出巨大无符号差，把刚判离线的条目立刻删掉。 */
        (void)dev_table_expire(now_ms());

        /* 200 ms 间隔阈值 + 快速 mDNS 探测（500 ms 窗口）+ 200 ms 休眠 ≈ 700 ms 一拍：
         * 插上/拔掉设备后状态更新更快；probe_alive 仍按 APP_REST_ALIVE_MS（800 ms）
         * 独立到点执行，probe_unknown 每拍都会按各槽 next_poll_ms 检查到期。 */
        vTaskDelay(pdMS_TO_TICKS(200));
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
    ESP_LOGI(TAG, "mDNS 就绪，查询服务 _easylink._tcp.local，窗口 %d ms，重扫周期 %d s（mDNS / IP Scan 可在设置里切换）",
             APP_DISC_MDNS_TIMEOUT_MS, APP_REST_SCAN_MS / 1000);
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

    /* 6 KB：HTTP 客户端 + TLS 握手（历史遗留）+ mDNS 结果解析都在这个任务里，
     * 4 KB 会踩栈。常驻任务、只做网络请求，栈放 PSRAM 省内部 RAM。 */
    if (xTaskCreateWithCaps(rest_task, "dev_rest", 6144, NULL,
                            tskIDLE_PRIORITY + 3, &s_task,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void dev_rest_get_status(dev_rest_status_t *out)
{
    if (out == NULL) {
        return;
    }
    out->scanning     = s_scanning;
    out->scanned      = s_scanned;
    out->answered     = s_answered;
    out->no_ip        = s_no_ip;
    out->last_found   = s_status_found;
    out->last_mode    = s_status_mode;
    out->last_scan_ms = s_status_scan_ms;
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
    esp_err_t err = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status, 0);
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
    return apply_device(ip_net, ip_str, s_resp, NULL) ? ESP_OK : ESP_FAIL;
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
    esp_err_t err = rest_read_device(ip_str, s_resp, sizeof(s_resp), &status, 0);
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
    char host[24] = "";
    const bool ok_i = jget_scalar(s_resp, "iotmVer", iotm, sizeof(iotm));
    const bool ok_s = jget_scalar(s_resp, "scmVer", scm, sizeof(scm));
    const bool ok_h = jget_scalar(s_resp, "hostVer", host, sizeof(host));

    ESP_LOGI(TAG, "%s IOTM = %-12s SCM = %-8s HOST = %s", ip_str,
             ok_i ? iotm : "(没报)", ok_s ? scm : "(没报)",
             ok_h ? host : "(没报)");

    if (!ok_i && !ok_s) {
        ESP_LOGW(TAG, "%s /device 里既没有 iotmVer 也没有 scmVer（加 raw 看原文）", ip_str);
    }

    if (dump >= 1) {
        for (size_t o = 0; o < strlen(s_resp); o += 900) {
            ESP_LOGI(TAG, "%s +%04X |%.900s|", ip_str, (unsigned)o, s_resp + o);
        }
    }

    (void)apply_device(ip_net, ip_str, s_resp, NULL);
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
    /* 踢一轮发现扫描：rest_task 下一拍按当前 disc_cfg_mode() 跑 mDNS 或
     * IP Scan；设置页"立即扫描"、切换模式/开关自动扫描时调用。 */
    s_scan_req = true;
}

void dev_rest_refresh_ver(uint32_t ip_net)
{
    /* 跨任务只置标志，实际 HTTP 由 rest_task 串行执行（共享 s_resp） */
    if (ip_net == 0) {
        return;
    }
    s_refresh_ip  = ip_net;
    s_refresh_req = true;
}

void dev_rest_on_mode_change(void)
{
    /* 切发现方式（mDNS ↔ IP Scan）或改了 IP Scan 地址：旧模式留下的状态
     * 一律作废，立刻按新模式完整重扫，不需要重启工具。
     *
     * 关键点是两件事一起做：
     *   1) 清掉 IP Scan 的 60 s 判空缓存（request 标志，rest_task 里清）；
     *   2) 开 20 s 宽限期：刚切过去那一轮扫描经常跑在交换机/设备拿到地址之前，
     *      旧逻辑会把整段 /24 全部记成"没开 80"缓存 60 s，之后设备就绪了
     *      也一直被跳过 —— 现场就是"切到 IP Scan 搜不到，重启才好"。 */
    const uint32_t now = now_ms();
    s_fresh_until_ms = now + 20000u;
    s_miss_clear_req = true;
    s_scan_req = true;
    /* 旧模式的结果不再代表当前模式：状态先回到"尚未扫描""不扫描中"，
     * 由下一个完整扫描重新给出（避免 UI 一直挂着 mDNS 的"未收到应答"）。 */
    s_scanned = false;
    s_scanning = false;
    s_status_mode = (uint8_t)disc_cfg_mode();
}

void dev_rest_lease_kick(void)
{
    /* 租约入表后 probe_unknown 下一拍（next_poll_ms=0）就会直接读 /device；
     * 这里只续宽限期：让该地址/同网段其它刚上线的设备不被旧的判空缓存挡住。
     * 不置 s_scan_req —— 整 /24 扫描单轮要十几秒，租约不该再触发一轮。 */
    const uint32_t now = now_ms();
    const uint32_t until = now + 12000u;
    if ((int32_t)(until - s_fresh_until_ms) > 0) {
        s_fresh_until_ms = until;
    }
}
