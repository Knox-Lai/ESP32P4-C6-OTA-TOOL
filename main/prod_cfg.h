/**
 * @file  prod_cfg.h
 * @brief 产品配置：三款支持产品（文档 §2.1）的清单映射、模块表与升级顺序
 *
 * 为什么要有这一层：
 *   - ColorScaping / WAC Home / Ventrix 三款产品的清单 key、模块集合、模块显示名、
 *     Basic OTA 映射和升级顺序都不一样，而这些差异散在 fw_store / fw_catalog /
 *     fw_dl / ota_plan / ui_app 里各写一份，加一款产品就要改五处，漏一处就是
 *     "清单有、界面缺"或者拿错产品的地址去刷机。
 *   - 文档 §2.2 也明确要求"不同产品……需要通过产品配置进行区分"。
 *
 * 当前确认程度（文档 §2.1 / §9）：
 *   ColorScaping  ota_ready = true   五颗 controller 芯片的 Basic OTA 报文已真机确认
 *   WAC Home      ota_ready = true   线上清单对应 sls，只取 sls_gateway_host
 *                                    （HOST，对应 hostVer）与 sls_gateway_linux
 *                                    （IOTM，对应 iotmVer）两张网关固件；
 *                                    自动升级顺序 HOST → linux，Module 头分别为
 *                                    SCM / IOTM（HOST 芯片实际走 SCM 通道）；
 *                                    整机重启约 60 s，复核预算单独放宽到 100 s
 *   Ventrix       ota_ready = true   线上清单只取 dmx / iotm / scm 三张固件；
 *                                    自动升级顺序 SCM → IOTM（Module: SCM / IOTM，
 *                                    POST /ota + application/ota-stream），版本回读
 *                                    走 /device 的 scmVer / iotmVer；DMX 暂不升级
 *
 * 适配规则：
 *   - 新产品 / 新模块只改 prod_cfg.c 的表；fw_store / fw_catalog / fw_dl / ota_plan
 *     都从这张表取产品 key、清单 key、模块 key 与显示名。
 *   - 某产品要开始自动升级：把该产品的 ota_ready 置 true，并给对应模块填上
 *     已确认的 ota_hdr（+ ota_addr）。没填 ota_hdr 的模块在计划里固定是
 *     "待适配"，永远不会进 PENDING，不会误发。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dev_model.h"
#include "fw_ota.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 单产品最多几个可管理模块：Ventrix = 10（ColorScaping 6 / WAC Home 1） */
#define PROD_MOD_MAX  10

typedef enum {
    PROD_ID_COLORSCAPING = 0,
    PROD_ID_VENTRIX,
    PROD_ID_WACHOME,
    PROD_ID_COUNT
} prod_id_t;

/* 运行版本从设备的哪条只读链路读（§5.2 表第一列）。NONE = 还没确认怎么读。 */
typedef enum {
    PROD_VS_NONE = 0,
    PROD_VS_IOTM,       /* /device 的 iotmVer（原串 + 解析后的 4 字节） */
    PROD_VS_SCM,        /* /device 的 scmVer */
    PROD_VS_DMX,        /* POST /dmx {"action":6} 的 fwVer */
    PROD_VS_ELV,        /* POST /fixture {"action":3,"addr":...} 的 fwVer */
    PROD_VS_PANEL,      /* 同上，PANEL 地址 */
    PROD_VS_HOST,       /* /device 的 hostVer（WAC SLS 的 HOST 侧固件，详情页标 HOST） */
} prod_ver_src_t;

typedef struct {
    fw_module_t mod;        /* 逻辑模块枚举（fw_ota.h） */
    const char *key;        /* 清单内层 key / TF 卡目录名（panel 与 ctrl_panel 走别名归一） */
    const char *label;      /* 界面上的模块显示名（RGBWW / CCT / SENSOR2 …） */
    /**
     * Basic OTA 的 Module 头（IOTM / SCM / DCM …）；NULL = 该模块的升级通道
     * 还没确认，自动升级计划里标"待适配"，绝不进 PENDING。
     */
    const char *ota_hdr;
    /**
     * Address 头：DCM 家族用固定地址（FW_ADDR_*）；0 = 不带，或由设备现场读出
     * （Ventrix 的 DMX 地址不固定，从 /dmx action 6 读，见 dev_entry_t.dmx_addr）。
     */
    uint32_t    ota_addr;
    uint8_t     plan_seq;   /* 自动升级顺序 1..n；0 = 不进自动升级（如外接灯具 RGBWW） */
    uint8_t     ver_src;    /* prod_ver_src_t：运行版本来源 */
} prod_mod_t;

typedef struct {
    prod_id_t     id;
    const char   *key;          /* 工具内部产品 key，也是 TF 目录 firmware/<product>/ 名 */
    const char   *name;         /* 展示名：ColorScaping / WAC Home / Ventrix */
    const char   *manifest_key; /* 线上 unifiedfirmwares.json 的外层 key */
    bool          single_fw;    /* 清单里该产品下面直接是 version/link/md5（无模块层） */
    bool          ota_ready;    /* 该产品是否已确认可进自动升级任务队列（§9） */
    const prod_mod_t *mods;     /* 按界面/清单展示顺序 */
    int           nmods;
} prod_info_t;

/** @brief 产品总数 / 按下标取（0 .. prod_count()-1，顺序：ColorScaping / Ventrix / WAC Home） */
int prod_count(void);
const prod_info_t *prod_at(int idx);

/** @brief 按工具产品 key（"colorscaping" / "wachome" / "ventrix"）查；大小写不敏感 */
const prod_info_t *prod_by_key(const char *key);

/** @brief 按线上清单外层 key 查（"colorscaping" / "gen3fan" / "ventrix"） */
const prod_info_t *prod_by_manifest_key(const char *mkey);

/** @brief 按设备型号查（FW_MODEL_UNKNOWN -> NULL） */
const prod_info_t *prod_by_model(fw_model_t m);

/**
 * @brief 把任意产品 key（工具 key 或清单 key）归一到工具 key
 * @return 静态字符串；认不出返回入参本身（可能为 NULL）
 */
const char *prod_canon_key(const char *key);

/** @brief 这个 product 字符串是不是受支持的三个产品之一（按工具 key 或清单 key 都认） */
bool prod_is_supported(const char *key);

/** @brief 该产品是否已确认可自动升级（prod->ota_ready） */
bool prod_ota_ready(const prod_info_t *p);

/** @brief 清单过滤用的外层 key 白名单（由 prod_cfg 表生成，固定 3 个） */
const char *const *prod_manifest_keys(int *n);

/** @brief 在产品的模块表里按清单 key 找（每产品内唯一） */
const prod_mod_t *prod_find_mod_key(const prod_info_t *p, const char *key);

/** @brief 在产品的模块表里按模块枚举找（返回第一条） */
const prod_mod_t *prod_find_mod(const prod_info_t *p, fw_module_t m);

/** @brief 按模块枚举查已确认的 Basic OTA Module 头（跨产品，NULL = 未确认） */
const char *prod_default_ota_hdr(fw_module_t m);

/**
 * @brief 取自动升级任务的模块顺序（plan_seq 1..n 升序）
 * @param out/max  输出模块条目指针
 * @return 实际条数（只含 plan_seq > 0 的模块）
 */
int prod_plan_order(const prod_info_t *p, const prod_mod_t **out, int max);

/**
 * @brief 详情页 5 格固件槽要显示的模块（按槽位顺序）
 * @return 槽位数（<= max），没填的槽为 NULL
 * @note  ColorScaping = IOTM / SCM / DMX / ELV / PANEL（去掉外接灯具 RGBWW）；
 *        WAC Home（含 WAC SLS）= IOTM / HOST（hostVer，OTA 时 Module=SCM）；
 *        Ventrix = IOTM / SCM / DMX。
 *        固件更新页按产品 mods 表展示/下载（WAC Home = IOTM(sls_gateway_linux) /
 *        HOST(sls_gateway_host)，Ventrix = IOTM/SCM/DMX）。
 */
int prod_detail_slots(const prod_info_t *p, const prod_mod_t **out, int max);

#ifdef __cplusplus
}
#endif
