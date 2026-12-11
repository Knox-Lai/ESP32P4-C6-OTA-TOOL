/**
 * @file  fw_manifest.h
 * @brief 固件清单（unifiedfirmwares.json）解析与版本比较
 *
 * 清单**不是**本地固定文件，而是这个地址上的内容（有人维护、随时更新）：
 *   https://strut-firmware.s3.us-east-2.amazonaws.com/firmwareDetails/prod/unifiedfirmwares.json
 * TF 卡上的 `/sdcard/firmware/manifest.json` 只是它的缓存，由 fw_sync.c 负责拉取。
 *
 * 结构（真实文件，比文档 §2.2 的示例大得多 —— 顶层有 11 个产品，
 * 我们只用其中 colorscaping / ventrix 等受支持的产品）：
 *
 * {
 *   "colorscaping": { "iotm": {"type":"iotm","description":"IOTM","version":"01.04.0196",
 *                             "link":"colorscapingfirmware.s3.amazonaws.com/IOTM-01-04-0196.bin",
 *                             "md5":"DB854AB1..."}, ... },
 *   "ventrix":      { "dcm":  {"sub_type":4,"type":"dcm","version":"03.72.0000", ...},
 *                     "dcm2": {"sub_type":4,"type":"dcm","version":"05.02.0000", ...}, ... },
 *   "gen3fan":      { "version":"02.00.0043", "link":"...", "md5":"...",   // 单固件设备：
 *                     "remotes":[{"hardwareVersion":"02.01",...}],        // 产品下面直接是字段，
 *                     "nd_remote":{"firmwareVersion":"01.01",...} }       // 没有模块这一层
 * }
 *
 * 因此这里记三件事：
 *   - `module` 是 **JSON 内层 key**（ventrix 的 `dcm` 和 `dcm2` 是两个不同镜像，
 *     但 `type` 都叫 "dcm"，只有 key 能区分）；
 *   - `type` 是镜像类型，Basic OTA 的 Module 头取它（见 fw_manifest_ota_module）；
 *   - `sub_type` 是 `/updateImage` 的 Subtype，清单没给时为 -1。
 *
 * 为什么不用 cJSON：IDF 6.1 已经把内置 json 组件移除了，为这一层固定结构
 * 引第三方库不划算；这里只做"两层对象 + 标量"，含数组/嵌套对象的跳过。
 *
 * 注意 link 里没有 scheme（`colorscapingfirmware.s3.amazonaws.com/...`），
 * 而且不同产品指向**不同的 S3 桶**，所以下载时只能补 `https://` 到原串前面，
 * 不能假定统一主机名。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_MF_PRODUCT_LEN   16      /* "colorscaping" / "ventrix" / "fan_g4" */
/* 24 而不是 16：清单里有 sls_wallstation_mesh（20 字符）这种长 key，
 * 截断会让两个不同模块撞成同一个名字。 */
#define FW_MF_MODULE_LEN    24      /* "iotm" / "dcm2" / "sls_wallstation_mesh" */
#define FW_MF_DESC_LEN      24      /* "IOTM" / "RGBWW" / "CTRL_PANEL" */
#define FW_MF_VER_LEN       12      /* "01.04.0196" */
#define FW_MF_LINK_LEN      96
#define FW_MF_MD5_LEN       33      /* 32 位十六进制 + 0 */
#define FW_MF_MAX           48      /* 真实清单 11 个产品约 36 条，留余量 */
#define FW_MF_SUB_NONE      (-1)    /* 清单没给 sub_type */

typedef struct {
    char product[FW_MF_PRODUCT_LEN];    /* 外层 key，如 colorscaping */
    char module[FW_MF_MODULE_LEN];      /* 内层 key，如 dcm2（产品内唯一） */
    char type[FW_MF_MODULE_LEN];        /* type 字段，如 dcm；缺省等于 module */
    int  sub_type;                      /* sub_type 字段，FW_MF_SUB_NONE = 没给 */
    char desc[FW_MF_DESC_LEN];          /* description，如 RGBWW */
    char version[FW_MF_VER_LEN];
    char link[FW_MF_LINK_LEN];          /* 原样，没有 scheme */
    char md5[FW_MF_MD5_LEN];            /* 小写化后的 32 位十六进制，空串 = 清单没给 */
} fw_mf_item_t;

/**
 * @brief 解析一段 JSON 文本
 * @param out/max  输出表与容量
 * @param n        实际条目数
 * @note  容错很窄：只认"产品对象 → 模块对象 → 标量字段"。缺 version 的条目跳过
 *        （没有版本就无法比较）。产品下面直接是字段的单固件设备（gen2fan 等）
 *        解析出 0 条 —— 它们不走模块 OTA，跳过即可，但**不能因此中断后面的产品**。
 */
esp_err_t fw_manifest_parse(const char *json, fw_mf_item_t *out, int max, int *n);

/**
 * @brief 只解析指定产品的条目（其余直接跳过，不占输出表）
 * @param products/nprod  产品 key 白名单（大小写不敏感）；NULL 表示不过滤，等同 parse
 * @note  线上清单有 11 个产品、36 条，而本工具只用 3 个产品。
 *        过滤后输出表只需要 24 条（FW_CAT_MAX），能把 11 KB 的静态表压到 5.8 KB。
 */
esp_err_t fw_manifest_parse_filter(const char *json, fw_mf_item_t *out, int max, int *n,
                                   const char *const *products, int nprod);

/**
 * @brief 从文件读并解析（通常是 /sdcard/firmware/manifest.json 缓存）
 * @note  文件上限 32 KB（真实清单约 9 KB，且会随产品增加而变大）；按实际大小堆分配。
 */
esp_err_t fw_manifest_load(const char *path, fw_mf_item_t *out, int max, int *n);

/** @brief 同 fw_manifest_load，带产品过滤 */
esp_err_t fw_manifest_load_filter(const char *path, fw_mf_item_t *out, int max, int *n,
                                  const char *const *products, int nprod);

/**
 * @brief 版本比较：按 '.' 分段逐段做数值比较
 * @return a<b 返回 -1，相等 0，a>b 返回 1
 * @note  "01.04.0196" < "01.04.0200"；段数不同时缺的段按 0 处理，
 *        所以 "07.73" == "07.73.0000"。
 */
int fw_ver_cmp(const char *a, const char *b);

/** @brief 在表里按 product + module(key) 找；module 为 NULL 时只按 product 找第一条 */
const fw_mf_item_t *fw_manifest_find(const fw_mf_item_t *v, int n,
                                     const char *product, const char *module);

/**
 * @brief 清单里的 type → Basic OTA 的 Module 头（IOTM/SCM/DCM）
 * @param type  传 `fw_mf_item_t.type`，不是 module key（dcm2 的 key 是 dcm2、type 才是 dcm）
 * @return NULL 表示这个类型走不了 Basic OTA（dmx/elv/ctrl_panel/sensor/motor 等待确认）
 * @note  文档 §9.4 明确列了这条待确认：DMX/ELV/CTRL_PANEL 用哪个接口升级还没定。
 */
const char *fw_manifest_ota_module(const char *type);

/**
 * @brief 从文件名推版本：`IOTM-01-04-0196.bin` → `"01.04.0196"`
 * @note  取**最后三个**数字组，前面型号里的数字、日期会自动忽略；
 *        不足三组返回 false（这种包没有可比的版本，别硬凑）。
 *        升级后回读 /device 比对版本就靠它。
 */
bool fw_ver_from_name(const char *name, char *out, size_t cap);

/**
 * @brief 版本串 → 4 段数字（major.minor.patch.build）
 * @note  文档的三段写法（`01.04.0196`）第三段是 build、patch 补 0；
 *        设备 /device 报的就是这四个字节（fw_ver[4] / scm_ver[4]）。
 * @return false = 段数少于 2，无法比较
 */
bool fw_ver_to_tuple(const char *s, unsigned v[4]);

/** @brief 打印一行摘要（型号 / 模块 / 版本 / MD5 前 8 位） */
void fw_manifest_log(const fw_mf_item_t *v, int n);

/**
 * @brief 清单条目应落在 TF 卡上的文件名
 *
 * 文档 §2.3 的目录布局是按 link 的文件名摆的（`IOTM-01-04-0196.bin`），
 * 所以优先取 link 的 basename；link 为空时按同一套约定拼：
 * `<DESC>-<VV-VV-VVVV>.bin`，即 `01.04.0196` → `IOTM-01-04-0196.bin`。
 *
 * @param out/cap  建议 FW_STORE_NAME_LEN（56）；超长截断
 * @note  只负责"该叫什么"，不判断文件在不在（那是 fw_catalog 的事）。
 */
void fw_mf_file_name(const fw_mf_item_t *it, char *out, size_t cap);

/**
 * @brief 把清单里的 `link` 补成完整 URL
 *
 * 清单里的 link **没有 scheme**，而且分布在多个 S3 桶里（colorscapingfirmware /
 * strut-firmware.s3.us-east-2 / windermier-firmware），所以只能补前缀、
 * 不能假定主机名。已经带 http(s):// 的原样返回。
 *
 * @return false = link 为空或结果超长
 */
bool fw_link_to_url(const char *link, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
