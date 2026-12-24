/**
 * @file  fw_manifest.c
 * @brief 清单解析 + 版本比较
 */
#include "fw_manifest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "prod_cfg.h"   /* 清单外层 key → 工具产品 key（gen3fan → wachome 等） */

static const char *TAG = "fw_manifest";

/* 真实清单（unifiedfirmwares.json）约 9 KB，且会随产品增加而变大。
 * 32 KB 是"够扩到三四十个产品"的上限；超过基本是抓错了地址（比如拿到了 HTML）。 */
#define MANIFEST_MAX_BYTES  (32u * 1024u)

/* ---------------- 极简 JSON 扫描 ---------------- */

static const char *skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

/* p 指向开引号；读进 out，返回闭引号之后的位置。out 可为 NULL */
static const char *rd_str(const char *p, char *out, size_t cap)
{
    if (*p != '"') {
        return NULL;
    }
    p++;

    size_t n = 0;
    while (*p != '\0' && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p != '\0') {
            const char e = *p++;
            switch (e) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'u':
                for (int i = 0; i < 4 && *p != '\0'; i++) {
                    p++;
                }
                c = '?';
                break;
            default: c = e; break;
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

/* p 指向 '{' 或 '['；返回与之匹配的 '}' / ']' 之后。跳过字符串里的括号 */
static const char *skip_block(const char *p)
{
    if (*p != '{' && *p != '[') {
        return NULL;
    }
    const char open  = *p;
    const char close = (open == '{') ? '}' : ']';
    int depth = 0;

    while (*p != '\0') {
        if (*p == '"') {
            p = rd_str(p, NULL, 0);
            if (p == NULL) {
                return NULL;
            }
            continue;
        }
        if (*p == open) {
            depth++;
        } else if (*p == close) {
            depth--;
            if (depth == 0) {
                return p + 1;
            }
        }
        p++;
    }
    return NULL;
}

/* 跳过任意一个值：对象/数组走 skip_block，字符串走 rd_str，其余（数字、
 * true/false/null）扫到分隔符为止。返回 NULL 只在文本被截断时发生。
 *
 * 之前这里直接用 skip_block()，遇到标量就返回 NULL，调用方只能 break ——
 * 一个产品下只要出现"值不是对象"的字段（单固件设备 gen2fan 整段都是这样），
 * 后面的产品就全丢了。 */
static const char *skip_value(const char *p, const char *end)
{
    if (end == NULL) {
        end = p + strlen(p);
    }

    p = skip_ws(p);
    if (*p == '{' || *p == '[') {
        const char *nx = skip_block(p);
        return (nx != NULL) ? nx : end;
    }
    if (*p == '"') {
        const char *nx = rd_str(p, NULL, 0);
        return (nx != NULL) ? nx : end;
    }
    while (p < end && *p != ',' && *p != '}' && *p != ']') {
        p++;
    }
    return p;
}

/* 取字段值的原始文本：字符串去引号，数字/true/false 原样。quoted 回传是否为字符串 */
static bool field_value(const char *begin, const char *end, const char *key,
                        char *out, size_t cap, bool *quoted)
{
    const size_t klen = strlen(key);
    const char *p = begin;

    if (quoted != NULL) {
        *quoted = false;
    }

    while (p < end) {
        p = skip_ws(p);
        if (p >= end || *p != '"') {
            p++;
            continue;
        }

        char kbuf[24];
        const char *after = rd_str(p, kbuf, sizeof(kbuf));
        if (after == NULL || after >= end) {
            return false;
        }
        const char *q = skip_ws(after);
        if (*q != ':') {
            p = after;
            continue;
        }
        q = skip_ws(q + 1);

        if (strncmp(kbuf, key, klen) == 0 && kbuf[klen] == '\0') {
            size_t n = 0;
            if (*q == '"') {
                if (quoted != NULL) {
                    *quoted = true;
                }
                return (rd_str(q, out, cap) != NULL);
            }
            /* 数字 / true / false / null：读到分隔符为止 */
            while (q < end && *q != ',' && *q != '}' && *q != ']' &&
                   *q != ' ' && *q != '\t' && *q != '\r' && *q != '\n') {
                if (out != NULL && n + 1 < cap) {
                    out[n++] = *q;
                }
                q++;
            }
            if (out != NULL && cap > 0) {
                out[n] = '\0';
            }
            return (n > 0);
        }

        /* 跳过这个值，继续找下一个 key */
        p = skip_value(q, end);
    }
    return false;
}

/* 字符串字段。值不是字符串时返回 false（不让裸数字混进 version/link） */
static bool field_str(const char *begin, const char *end, const char *key,
                      char *out, size_t cap)
{
    char tmp[FW_MF_LINK_LEN];
    bool quoted = false;

    if (!field_value(begin, end, key, tmp, sizeof(tmp), &quoted) || !quoted) {
        return false;
    }

    const size_t n = strlen(tmp);
    const size_t k = (n < cap - 1) ? n : cap - 1;
    memcpy(out, tmp, k);
    out[k] = '\0';
    return true;
}

/* 整数字段（sub_type）。值可能是数字，也可能被写成字符串 */
static bool field_int(const char *begin, const char *end, const char *key, int *out)
{
    char tmp[16];

    if (!field_value(begin, end, key, tmp, sizeof(tmp), NULL)) {
        return false;
    }
    if (out != NULL) {
        *out = atoi(tmp);
    }
    return true;
}

/* 定长拷贝：不用 strncpy（源和目标是同尺寸数组时 GCC 会判 stringop-truncation） */
static void copy_field(char *dst, size_t cap, const char *src)
{
    const size_t n = strlen(src);
    const size_t k = (n < cap - 1) ? n : cap - 1;
    memcpy(dst, src, k);
    dst[k] = '\0';
}

static void lower_copy(char *dst, const char *src, size_t cap)
{
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < cap; i++) {
        char c = src[i];
        dst[i] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
    }
    dst[i] = '\0';
}

/* ---------------- 解析 ---------------- */

/* 产品是否在白名单里。list == NULL 表示不过滤 */
static bool want_product(const char *p, const char *const *list, int nlist)
{
    if (list == NULL || nlist <= 0) {
        return true;
    }
    for (int i = 0; i < nlist; i++) {
        if (list[i] != NULL && strcasecmp(p, list[i]) == 0) {
            return true;
        }
    }
    return false;
}

esp_err_t fw_manifest_parse_filter(const char *json, fw_mf_item_t *out, int max, int *n,
                                   const char *const *products, int nprod)
{
    if (json == NULL || out == NULL || n == NULL || max <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    *n = 0;

    const char *p = skip_ws(json);
    if (*p != '{') {
        ESP_LOGE(TAG, "清单不是以 { 开头");
        return ESP_ERR_INVALID_ARG;
    }
    p++;

    /* 外层：product → { module → { ... } } */
    while (*p != '\0') {
        p = skip_ws(p);
        if (*p == '}') {
            break;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"') {
            break;
        }

        char product[FW_MF_PRODUCT_LEN];
        p = rd_str(p, product, sizeof(product));
        if (p == NULL) {
            break;
        }
        p = skip_ws(p);
        if (*p != ':') {
            break;
        }
        p = skip_ws(p + 1);
        if (*p != '{') {
            /* 产品下面不是对象（不该有，但别因此把后面的产品全丢了） */
            p = skip_value(p, NULL);
            continue;
        }

        /* 进入产品对象 */
        const char *prod_end = skip_block(p);
        if (prod_end == NULL) {
            ESP_LOGE(TAG, "%s 的对象没有闭合", product);
            break;
        }

        /* 平坦结构产品（gen2fan / gen3fan / uvcfan）：产品对象下面直接是
         * version/link/md5（还夹着 remotes 数组、nd_remote 对象），没有模块层。
         * 先读顶层标量；只有配置为 single_fw 且受支持的产品才合成条目，
         * 当前三款支持产品都是模块结构，这类产品解析时直接忽略。 */
        char pver[FW_MF_VER_LEN] = "";
        char plink[FW_MF_LINK_LEN] = "";
        char pmd5[FW_MF_MD5_LEN] = "";
        const bool has_pver  = field_str(p, prod_end, "version", pver, sizeof(pver)) &&
                               pver[0] != '\0';
        const bool has_plink = field_str(p, prod_end, "link", plink, sizeof(plink)) &&
                               plink[0] != '\0';
        (void)field_str(p, prod_end, "md5", pmd5, sizeof(pmd5));
        const int n_before = *n;

        const char *q = p + 1;
        while (q < prod_end) {
            q = skip_ws(q);
            if (q >= prod_end || *q == '}') {
                break;
            }
            if (*q == ',') {
                q++;
                continue;
            }
            if (*q != '"') {
                break;
            }

            char key[FW_MF_MODULE_LEN];
            q = rd_str(q, key, sizeof(key));
            if (q == NULL) {
                break;
            }
            q = skip_ws(q);
            if (*q != ':') {
                break;
            }
            q = skip_ws(q + 1);
            if (*q != '{') {
                /* 平坦结构设备（gen2fan / gen3fan / uvcfan）的产品对象里直接是
                 * version/link/md5，还有 remotes 数组和 nd_remote 对象。
                 * 这些产品不走模块 OTA，跳过值即可 —— 但绝不能 break，
                 * 否则同一文件里排在它后面的产品会被整段丢掉。 */
                q = skip_value(q, prod_end);
                continue;
            }

            const char *mod_end = skip_block(q);
            if (mod_end == NULL) {
                ESP_LOGE(TAG, "%s.%s 的对象没有闭合", product, key);
                break;
            }

            char type[FW_MF_MODULE_LEN] = "";
            char desc[FW_MF_DESC_LEN]   = "";
            char ver[FW_MF_VER_LEN]     = "";
            char link[FW_MF_LINK_LEN]   = "";
            char md5[FW_MF_MD5_LEN]     = "";
            int  sub_type = FW_MF_SUB_NONE;

            (void)field_str(q, mod_end, "type", type, sizeof(type));
            (void)field_str(q, mod_end, "description", desc, sizeof(desc));
            (void)field_str(q, mod_end, "version", ver, sizeof(ver));
            (void)field_str(q, mod_end, "link", link, sizeof(link));
            (void)field_str(q, mod_end, "md5", md5, sizeof(md5));
            (void)field_int(q, mod_end, "sub_type", &sub_type);

            if (ver[0] != '\0' && *n < max && want_product(product, products, nprod)) {
                fw_mf_item_t *it = &out[*n];
                memset(it, 0, sizeof(*it));

                copy_field(it->product, sizeof(it->product), prod_canon_key(product));
                /* module 存 JSON 内层 key：ventrix 的 dcm/dcm2 都叫 type=dcm，
                 * 只有 key 能区分是两个不同镜像。 */
                copy_field(it->module, sizeof(it->module), key);
                copy_field(it->type, sizeof(it->type), (type[0] != '\0') ? type : key);
                it->sub_type = sub_type;
                copy_field(it->desc, sizeof(it->desc), desc);
                copy_field(it->version, sizeof(it->version), ver);
                copy_field(it->link, sizeof(it->link), link);
                lower_copy(it->md5, md5, sizeof(it->md5));
                (*n)++;
            }

            q = mod_end;
        }

        /* 单固件设备：没有模块对象，合成 iotm 条目（版本/MD5 来自产品顶层字段）。
         * 数组/嵌套对象（remotes / nd_remote）在 field_str 里已被整体跳过。
         * 只对产品配置里 single_fw=true 且受支持的产品合成；当前支持的
         * 三款产品均为模块结构，flat 产品（gen2fan / gen3fan / uvcfan）跳过。 */
        const prod_info_t *sp = prod_by_manifest_key(product);
        if (*n == n_before && has_pver && has_plink && sp != NULL && sp->single_fw &&
            *n < max && want_product(product, products, nprod)) {
            fw_mf_item_t *it = &out[*n];
            memset(it, 0, sizeof(*it));
            copy_field(it->product, sizeof(it->product), prod_canon_key(product));
            copy_field(it->module, sizeof(it->module), "iotm");
            copy_field(it->type, sizeof(it->type), "iotm");
            it->sub_type = FW_MF_SUB_NONE;
            copy_field(it->desc, sizeof(it->desc), "IOTM");
            copy_field(it->version, sizeof(it->version), pver);
            copy_field(it->link, sizeof(it->link), plink);
            lower_copy(it->md5, pmd5, sizeof(it->md5));
            (*n)++;
        }

        p = prod_end;
    }

    ESP_LOGI(TAG, "清单解析：%d 条", *n);
    return ESP_OK;
}

esp_err_t fw_manifest_parse(const char *json, fw_mf_item_t *out, int max, int *n)
{
    return fw_manifest_parse_filter(json, out, max, n, NULL, 0);
}

esp_err_t fw_manifest_load_filter(const char *path, fw_mf_item_t *out, int max, int *n,
                                  const char *const *products, int nprod)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        ESP_LOGW(TAG, "打不开清单 %s", path);
        return ESP_ERR_NOT_FOUND;
    }
    if (st.st_size <= 0 || (uint64_t)st.st_size > MANIFEST_MAX_BYTES) {
        ESP_LOGE(TAG, "%s 大小 %ld 不合理（上限 %u 字节）", path, (long)st.st_size,
                 (unsigned)MANIFEST_MAX_BYTES);
        return ESP_ERR_INVALID_SIZE;
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "打不开清单 %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    /* 按实际大小堆分配：这份清单会随产品增加而变大，用固定静态缓冲要么浪费
     * 几十 KB 常驻 RAM，要么哪天超了就直接失败。只在刷新时短暂占用。 */
    const size_t want = (size_t)st.st_size;
    /* 清单最大 32 KB，只在解析这一瞬间活着；fread + JSON 解析都是纯拷贝，
     * 不喂 DMA，放 PSRAM 把内部 RAM 留给 UI / 网络缓冲。 */
    char *buf = heap_caps_malloc(want + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = malloc(want + 1);
    }
    if (buf == NULL) {
        fclose(f);
        ESP_LOGE(TAG, "清单 %u 字节，内存不够", (unsigned)want);
        return ESP_ERR_NO_MEM;
    }

    const size_t got = fread(buf, 1, want, f);
    fclose(f);
    if (got != want) {
        free(buf);
        ESP_LOGE(TAG, "%s 只读到 %u/%u 字节", path, (unsigned)got, (unsigned)want);
        return ESP_FAIL;
    }
    buf[got] = '\0';

    const esp_err_t err = fw_manifest_parse_filter(buf, out, max, n, products, nprod);
    free(buf);
    return err;
}

esp_err_t fw_manifest_load(const char *path, fw_mf_item_t *out, int max, int *n)
{
    return fw_manifest_load_filter(path, out, max, n, NULL, 0);
}

/* ---------------- 版本比较 ---------------- */

int fw_ver_cmp(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return 0;
    }

    const char *pa = a;
    const char *pb = b;

    /* 按 '.' 分段逐段比数值；段数不同时缺的段按 0，所以 07.73 == 07.73.0000 */
    for (int guard = 0; guard < 16; guard++) {
        uint32_t va = 0;
        uint32_t vb = 0;

        while (*pa >= '0' && *pa <= '9') {
            va = va * 10u + (uint32_t)(*pa - '0');
            pa++;
        }
        while (*pb >= '0' && *pb <= '9') {
            vb = vb * 10u + (uint32_t)(*pb - '0');
            pb++;
        }

        if (va != vb) {
            return (va < vb) ? -1 : 1;
        }

        if (*pa == '.') {
            pa++;
        }
        if (*pb == '.') {
            pb++;
        }

        if (*pa == '\0' && *pb == '\0') {
            break;
        }
    }
    return 0;
}

const fw_mf_item_t *fw_manifest_find(const fw_mf_item_t *v, int n,
                                     const char *product, const char *module)
{
    if (v == NULL || product == NULL) {
        return NULL;
    }
    const char *want = prod_canon_key(product);
    for (int i = 0; i < n; i++) {
        if (strcasecmp(v[i].product, want) != 0) {
            continue;
        }
        if (module == NULL || strcasecmp(v[i].module, module) == 0) {
            return &v[i];
        }
    }
    return NULL;
}

const char *fw_manifest_ota_module(const char *type)
{
    if (type == NULL) {
        return NULL;
    }
    /* Basic OTA 只认这三个 Module 头（文档 §4.2）。
     * dmx / elv / ctrl_panel / sensor / motor 走哪个接口还没确认（文档 §9.4），先返回 NULL。 */
    if (strcasecmp(type, "iotm") == 0) {
        return "IOTM";
    }
    if (strcasecmp(type, "scm") == 0) {
        return "SCM";
    }
    if (strcasecmp(type, "dcm") == 0) {
        return "DCM";
    }
    return NULL;
}

void fw_manifest_log(const fw_mf_item_t *v, int n)
{
    if (v == NULL) {
        return;
    }
    for (int i = 0; i < n; i++) {
        ESP_LOGI(TAG, "  %-12s %-10s %-4s %-10s %-11s md5=%.8s",
                 v[i].product, v[i].module,
                 (v[i].sub_type == FW_MF_SUB_NONE) ? "-" : "s",
                 v[i].desc, v[i].version, v[i].md5);
    }
}

void fw_mf_file_name(const fw_mf_item_t *it, char *out, size_t cap)
{
    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    if (it == NULL) {
        return;
    }

    /* 有 link 就用它的文件名：TF 卡上就是按这个名拷进来的 */
    if (it->link[0] != '\0') {
        const char *s = strrchr(it->link, '/');
        copy_field(out, cap, (s != NULL) ? s + 1 : it->link);
        return;
    }

    /* 没 link：按文档命名约定拼。desc 为空时退回 module，两者都空就只剩版本段 */
    const char *base = (it->desc[0] != '\0') ? it->desc : it->module;
    size_t n = 0;

    for (size_t i = 0; base[i] != '\0' && n + 1 < cap; i++) {
        const char c = base[i];
        out[n++] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    if (n + 1 < cap) {
        out[n++] = '-';
    }
    for (size_t i = 0; it->version[i] != '\0' && n + 1 < cap; i++) {
        const char c = it->version[i];
        out[n++] = (c == '.') ? '-' : c;
    }

    static const char ext[] = ".bin";
    for (size_t i = 0; ext[i] != '\0' && n + 1 < cap; i++) {
        out[n++] = ext[i];
    }
    out[n] = '\0';
}

bool fw_ver_from_name(const char *name, char *out, size_t cap)
{
    if (name == NULL || out == NULL || cap < 9) {
        return false;
    }
    out[0] = '\0';

    /* 只取文件扩展名之前的文件名段：Linux 侧固件扩展名 `.jffs2` 自带数字 2，
     * 不剥掉会被当成第 4 段版本号，把 SLS-GATEWAY-LINUX-02-01-0001.jffs2
     * 错解析成 01.01.0002（界面显示卡上版本错误、又以为缺件反复下载）。
     * 仅当最后一个 '.' 后面是短扩展名（含字母、无分隔符）时才当作扩展名，
     * 避免误伤 `IOTM-01.04.0196` 这种用 '.' 分隔版本段的名字。 */
    size_t len = strlen(name);
    const char *dot = strrchr(name, '.');
    if (dot != NULL && dot[1] != '\0') {
        const char *q = dot + 1;
        bool has_alpha = false;
        bool ext_ok = true;
        for (; *q != '\0'; q++) {
            const char c = *q;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                has_alpha = true;
            } else if (c < '0' || c > '9') {
                ext_ok = false;
                break;
            }
        }
        if (ext_ok && has_alpha && (size_t)(q - (dot + 1)) <= 8) {
            len = (size_t)(dot - name);
        }
    }
    const char *end = name + len;

    unsigned g[4] = {0};
    int n = 0;
    const char *p = name;

    while (p < end && n < 4) {
        if (*p < '0' || *p > '9') {
            p++;
            continue;
        }
        unsigned x = 0;
        int digits = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            if (digits < 5) {
                x = x * 10u + (unsigned)(*p - '0');
            }
            p++;
            digits++;
        }
        if (digits > 4) {
            continue;                   /* 太长，不像版本段（多半是日期/序列号） */
        }
        g[n++] = x;
    }

    if (n < 3) {
        return false;
    }
    snprintf(out, cap, "%02u.%02u.%04u", g[n - 3] % 100u, g[n - 2] % 100u, g[n - 1]);
    return true;
}

bool fw_ver_to_tuple(const char *s, unsigned v[4])
{
    if (s == NULL || v == NULL) {
        return false;
    }
    unsigned t[4] = {0, 0, 0, 0};
    int n = 0;
    const char *p = s;

    while (*p != '\0' && n < 4) {
        if (*p < '0' || *p > '9') {
            p++;
            continue;
        }
        unsigned x = 0;
        while (*p >= '0' && *p <= '9') {
            x = x * 10u + (unsigned)(*p - '0');
            p++;
        }
        t[n++] = x;
    }

    if (n < 2) {
        return false;
    }
    if (n == 3) {
        v[0] = t[0];
        v[1] = t[1];
        v[2] = 0;               /* 三段写法的第三段是 build */
        v[3] = t[2];
    } else {
        for (int i = 0; i < 4; i++) {
            v[i] = t[i];
        }
    }
    return true;
}

bool fw_link_to_url(const char *link, char *out, size_t cap)
{
    if (link == NULL || out == NULL || cap < 16) {
        return false;
    }

    /* 去掉前后空白，清单里偶尔带空格 */
    while (*link == ' ' || *link == '\t') {
        link++;
    }
    size_t n = strlen(link);
    while (n > 0 && (link[n - 1] == ' ' || link[n - 1] == '\t' ||
                     link[n - 1] == '\r' || link[n - 1] == '\n')) {
        n--;
    }
    if (n == 0) {
        return false;
    }

    const bool has_scheme = (n >= 7 && strncasecmp(link, "http://", 7) == 0) ||
                            (n >= 8 && strncasecmp(link, "https://", 8) == 0);

    const int m = has_scheme
                  ? snprintf(out, cap, "%.*s", (int)n, link)
                  : snprintf(out, cap, "https://%.*s", (int)n, link);
    return (m > 0 && (size_t)m < cap);
}
