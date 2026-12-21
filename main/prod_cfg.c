/**
 * @file  prod_cfg.c
 * @brief 产品配置表 + 查询函数（详见 prod_cfg.h 的说明）
 */
#include "prod_cfg.h"

#include <string.h>
#include <strings.h>

/* ---------------- ColorScaping controller ----------------
 * 顺序即升级顺序（文档 §5.3）：PANEL(1) → ELV(2) → DMX(3) → SCM(4) → IOTM(5)。
 * 清单里的 dcm(RGBWW) 外接灯具不纳入本工具：固件更新页不再列出/下载，
 * 详情页 5 格只放 controller 自己的芯片。 */
static const prod_mod_t k_cs_mods[] = {
    { FW_MOD_IOTM,  "iotm",       "IOTM",  "IOTM", 0,            5, PROD_VS_IOTM  },
    { FW_MOD_SCM,   "scm",        "SCM",   "SCM",  0,            4, PROD_VS_SCM   },
    { FW_MOD_DMX,   "dmx",        "DMX",   "DCM",  FW_ADDR_DMX,  3, PROD_VS_DMX   },
    { FW_MOD_ELV,   "elv",        "ELV",   "DCM",  FW_ADDR_ELV,  2, PROD_VS_ELV   },
    { FW_MOD_PANEL, "ctrl_panel", "PANEL", "DCM",  FW_ADDR_PANEL,1, PROD_VS_PANEL },
};

/* ---------------- WAC Home（WAC SLS） ----------------
 * 线上清单对应外层 key 是 sls，只取两张网关固件（其余模块不属于本工具范围，
 * 在 fw_catalog / fw_dl 里按本模块表过滤掉）：
 *   sls_gateway_linux  → 界面上的 IOTM（与 /device 的 iotmVer 对应）
 *   sls_gateway_host   → 界面上的 HOST（与 /device 的 hostVer 对应）
 * 顺序与详情页一致：IOTM → HOST。OTA 通道确认后再填 ota_hdr。 */
static const prod_mod_t k_wachome_mods[] = {
    { FW_MOD_SLS_LINUX, "sls_gateway_linux", "IOTM", NULL, 0, 1, PROD_VS_IOTM },
    { FW_MOD_SLS_HOST,  "sls_gateway_host",  "HOST", NULL, 0, 2, PROD_VS_HOST },
};

/* WAC Home / WAC SLS 详情页只显示两颗软件版本：IOTM（iotmVer，对应清单
 * sls_gateway_linux）和 HOST（hostVer，对应清单 sls_gateway_host）。详情页
 * 表与固件更新页的 k_wachome_mods 分开：这里只负责显示这两项。 */
static const prod_mod_t k_wachome_detail[] = {
    { FW_MOD_IOTM, "iotm", "IOTM", NULL, 0, 1, PROD_VS_IOTM },
    { FW_MOD_HOST,  "host", "HOST", NULL, 0, 0, PROD_VS_HOST },
};

/* ---------------- Ventrix ----------------
 * 清单 ventrix 有 10 个模块，本工具固件更新页/详情页只支持 dmx / iotm / scm
 * 三张固件，其余模块在清单过滤阶段裁掉。plan_seq 沿用先外围 → 主控；
 * DMX 的 Basic OTA 接口及版本回读仍未确认（§9 Q11），ota_hdr 留空 = 固定
 * 标"待适配"，不会误发。 */
/* Ventrix（Strut）详情页只显示 IOTM / SCM / DMX 三项软件版本
 * （IOTM、SCM 来自 /device，DMX 来自 /dmx action 6）。其余 DCM2 / CCT /
 * SENSOR / MOTOR 等暂未确认回读链路，不上详情页。 */
static const prod_mod_t k_ventrix_detail[] = {
    { FW_MOD_IOTM, "iotm", "IOTM", "IOTM", 0, 10, PROD_VS_IOTM },
    { FW_MOD_SCM,  "scm",  "SCM",  "SCM",  0,  9, PROD_VS_SCM  },
    { FW_MOD_DMX,  "dmx",  "DMX",  NULL,   0,  1, PROD_VS_DMX  },
};

static const prod_mod_t k_ventrix_mods[] = {
    /* 固件更新页只支持下载/核对这三张清单固件（与详情页一致）。
     * plan_seq 必须从 1 连续编号：prod_plan_order 按 1..nmods 捞，沿用
     * 原 10 模块表的 10/9 会漏掉 IOTM/SCM。 */
    { FW_MOD_DMX,  "dmx",  "DMX",  NULL,   0, 1, PROD_VS_DMX  },
    { FW_MOD_IOTM, "iotm", "IOTM", "IOTM", 0, 2, PROD_VS_IOTM },
    { FW_MOD_SCM,  "scm",  "SCM",  "SCM",  0, 3, PROD_VS_SCM  },
};

static const prod_info_t k_prods[PROD_ID_COUNT] = {
    {
        .id = PROD_ID_COLORSCAPING,
        .key = "colorscaping",
        .name = "ColorScaping",
        .manifest_key = "colorscaping",
        .single_fw = false,
        .ota_ready = true,
        .mods = k_cs_mods,
        .nmods = (int)(sizeof(k_cs_mods) / sizeof(k_cs_mods[0])),
    },
    {
        .id = PROD_ID_WACHOME,
        .key = "wachome",
        .name = "WAC Home",
        .manifest_key = "sls",
        .single_fw = false,
        .ota_ready = false,
        .mods = k_wachome_mods,
        .nmods = (int)(sizeof(k_wachome_mods) / sizeof(k_wachome_mods[0])),
    },
    {
        .id = PROD_ID_VENTRIX,
        .key = "ventrix",
        .name = "Ventrix",
        .manifest_key = "ventrix",
        .single_fw = false,
        .ota_ready = false,
        .mods = k_ventrix_mods,
        .nmods = (int)(sizeof(k_ventrix_mods) / sizeof(k_ventrix_mods[0])),
    },
};

/* 清单解析白名单：外层 JSON key（WAC Home 对应 sls，不是 wachome） */
static const char *const k_manifest_keys[PROD_ID_COUNT] = {
    "colorscaping",
    "sls",
    "ventrix",
};

int prod_count(void)
{
    return PROD_ID_COUNT;
}

const prod_info_t *prod_at(int idx)
{
    if (idx < 0 || idx >= PROD_ID_COUNT) {
        return NULL;
    }
    return &k_prods[idx];
}

const prod_info_t *prod_by_key(const char *key)
{
    if (key == NULL || key[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < PROD_ID_COUNT; i++) {
        if (strcasecmp(k_prods[i].key, key) == 0) {
            return &k_prods[i];
        }
    }
    return NULL;
}

const prod_info_t *prod_by_manifest_key(const char *mkey)
{
    if (mkey == NULL || mkey[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < PROD_ID_COUNT; i++) {
        if (strcasecmp(k_prods[i].manifest_key, mkey) == 0) {
            return &k_prods[i];
        }
    }
    return NULL;
}

const prod_info_t *prod_by_model(fw_model_t m)
{
    switch (m) {
    case FW_MODEL_CS_XFMR: return &k_prods[PROD_ID_COLORSCAPING];
    case FW_MODEL_WAC_GW:  return &k_prods[PROD_ID_WACHOME];
    case FW_MODEL_VENTRIX: return &k_prods[PROD_ID_VENTRIX];
    default:               return NULL;
    }
}

const char *prod_canon_key(const char *key)
{
    if (key == NULL) {
        return NULL;
    }
    const prod_info_t *p = prod_by_key(key);
    if (p == NULL) {
        p = prod_by_manifest_key(key);
    }
    return (p != NULL) ? p->key : key;
}

bool prod_is_supported(const char *key)
{
    return (key != NULL) && (prod_by_key(key) != NULL || prod_by_manifest_key(key) != NULL);
}

bool prod_ota_ready(const prod_info_t *p)
{
    return (p != NULL) && p->ota_ready;
}

const char *const *prod_manifest_keys(int *n)
{
    if (n != NULL) {
        *n = PROD_ID_COUNT;
    }
    return k_manifest_keys;
}

const prod_mod_t *prod_find_mod_key(const prod_info_t *p, const char *key)
{
    if (p == NULL || key == NULL || key[0] == '\0') {
        return NULL;
    }
    for (int i = 0; i < p->nmods; i++) {
        if (strcasecmp(p->mods[i].key, key) == 0) {
            return &p->mods[i];
        }
        /* panel / ctrl_panel 同一个模块（与 fw_store_module_eq 的别名规则一致） */
        if ((strcasecmp(p->mods[i].key, "ctrl_panel") == 0 &&
             strcasecmp(key, "panel") == 0) ||
            (strcasecmp(p->mods[i].key, "panel") == 0 &&
             strcasecmp(key, "ctrl_panel") == 0)) {
            return &p->mods[i];
        }
    }
    return NULL;
}

const prod_mod_t *prod_find_mod(const prod_info_t *p, fw_module_t m)
{
    if (p == NULL) {
        return NULL;
    }
    for (int i = 0; i < p->nmods; i++) {
        if (p->mods[i].mod == m) {
            return &p->mods[i];
        }
    }
    return NULL;
}

int prod_plan_order(const prod_info_t *p, const prod_mod_t **out, int max)
{
    if (p == NULL || out == NULL || max <= 0) {
        return 0;
    }
    int n = 0;
    /* plan_seq 从 1 递增；按序号逐个捞，最多 p->nmods 轮 */
    for (int seq = 1; seq <= p->nmods && n < max; seq++) {
        for (int i = 0; i < p->nmods; i++) {
            if (p->mods[i].plan_seq == (uint8_t)seq) {
                out[n++] = &p->mods[i];
                break;
            }
        }
    }
    return n;
}

int prod_detail_slots(const prod_info_t *p, const prod_mod_t **out, int max)
{
    if (p == NULL || out == NULL || max <= 0) {
        return 0;
    }
    if (p->id == PROD_ID_WACHOME || p->id == PROD_ID_VENTRIX) {
        const prod_mod_t *list = (p->id == PROD_ID_WACHOME) ? k_wachome_detail : k_ventrix_detail;
        const int cnt = (p->id == PROD_ID_WACHOME)
                      ? (int)(sizeof(k_wachome_detail) / sizeof(k_wachome_detail[0]))
                      : (int)(sizeof(k_ventrix_detail) / sizeof(k_ventrix_detail[0]));
        int n = 0;
        for (int i = 0; i < cnt && n < max; i++) {
            out[n++] = &list[i];
        }
        return n;
    }
    int n = 0;
    for (int i = 0; i < p->nmods && n < max; i++) {
        out[n++] = &p->mods[i];
    }
    return n;
}
