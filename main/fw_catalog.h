/**
 * @file  fw_catalog.h
 * @brief 固件目录：把 manifest.json 和本地 .bin 合并成一张表（文档 §3.5）
 *
 * 为什么要有这一层：
 *   fw_store 只认文件（path/size/src），fw_manifest 只认清单（version/link/md5），
 *   而 OTA 需要的是"这条固件属于哪个产品的哪个模块、什么版本、文件在哪、能不能用"。
 *   合并逻辑只写一遍，UI / 串口 / 以后的 Batch OTA 都读同一份结果，
 *   升级执行侧就不必再碰 JSON 或目录扫描（文档 §3.5 最后一段的要求）。
 *
 * 合并规则：
 *   1. 清单里的每一条 → 一个条目；按 fw_mf_file_name() 推应文件名，
 *      到固件库里找同名文件（不区分大小写）。找到就有 path/size，否则 has_file=false。
 *   2. 清单里没有、库里有文件的 → 追加成条目（in_manifest=false，版本为空），
 *      这样用户手拖进来的裸 .bin 不会在界面上"消失"。
 *   3. 同一模块只留一条；清单为主（清单才是"最新版本"的真值）。
 *
 * **只合并本工具支持的三个产品**（文档 §2.1：colorscaping / wachome / ventrix）。
 * 线上清单 unifiedfirmwares.json 里有 11 个产品（gen2fan、fan_g4、sls……），
 * 全塞进来既超出协议适配范围，也会把 FW_CAT_MAX 撑爆。加产品改 k_products 一行。
 *
 * MD5 状态是**按需**算的：几 MB 的镜像在本机算一遍要几百毫秒，
 * 每次刷新都算会让界面卡住。`fw_catalog_verify()` 才算，结果缓存在条目里，
 * 刷新（refresh）会把它清回 UNKNOWN。
 *
 * 内存：条目 24 × 约 250 B ≈ 6 KB，加解析/扫描各一份暂存区共约 17 KB 静态 RAM。
 * 都放静态区，任何任务里调都不会顶栈；代价是这份内存常驻。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "fw_manifest.h"
#include "fw_store.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 三个产品 × 六模块 = 18，再留几条手拖副本的余量 */
#define FW_CAT_MAX  24

typedef enum {
    FW_MD5_UNKNOWN = 0,     /* 还没算过（或清单没给 MD5，无法判定） */
    FW_MD5_OK,              /* 算过，和清单一致 */
    FW_MD5_BAD,             /* 算过，和清单不一致 —— 这份文件不可用于升级 */
} fw_md5_state_t;

typedef struct {
    char     product[FW_MF_PRODUCT_LEN];   /* 清单外层 key；手拖文件取其目录名，可能空 */
    char     module[FW_MF_MODULE_LEN];     /* 清单内层 key：iotm/scm/dcm/dcm2/ctrl_panel… */
    char     type[FW_MF_MODULE_LEN];       /* 镜像类型，Basic OTA 的 Module 头取它 */
    int      sub_type;                     /* /updateImage 的 Subtype，FW_MF_SUB_NONE = 没给 */
    char     desc[FW_MF_DESC_LEN];         /* IOTM / RGBWW / CTRL_PANEL */
    char     version[FW_MF_VER_LEN];       /* 清单版本；手拖文件为空串 */
    char     md5[FW_MF_MD5_LEN];           /* 清单期望值（小写），空 = 清单没给 */
    char     link[FW_MF_LINK_LEN];         /* 清单原样的下载地址（无 scheme），空 = 手拖的文件 */
    char     name[FW_STORE_NAME_LEN];      /* 实际文件名；has_file=false 时是"应有的名字" */
    char     path[FW_STORE_PATH_LEN];      /* 实际路径；has_file=false 时为空串 */
    uint32_t size;                         /* 字节数；has_file=false 时为 0 */
    fw_src_t src;                          /* SD / FLASH */
    bool     in_manifest;                  /* 清单里有这一条 */
    bool     has_file;                     /* 本地找到了对应文件 */
    fw_md5_state_t md5_state;              /* 见上 */
} fw_cat_entry_t;

/**
 * @brief 建互斥量。app_main 里和 fw_store_init() 一起调。
 * @note  不扫盘、不读清单（TF 卡这时可能还没挂上），只做初始化。
 */
esp_err_t fw_catalog_init(void);

/**
 * @brief 强制重建：重扫固件库 + 重读清单 + 合并
 * @return ESP_OK 至少有一条（文件或清单条目）；ESP_ERR_NOT_FOUND 两边都空
 * @note  会做目录 IO 与读盘，别在 LVGL 任务里直接调（用 fw_catalog_ensure 的后台用法）。
 */
esp_err_t fw_catalog_refresh(void);

/**
 * @brief 需要时才重建：固件库换代（fw_store_generation 变了）、
 *        manifest.json 被改过（mtime 变了）、或从没建过。
 * @return 同 fw_catalog_refresh
 */
esp_err_t fw_catalog_ensure(void);

/** @brief 每次重建 +1，UI 靠它判断表格要不要重画 */
uint32_t fw_catalog_generation(void);

/** @brief 条目总数（不过滤产品） */
int fw_catalog_count(void);

/**
 * @brief 拷贝快照
 * @param product  非空时只返回该产品的条目（另加手拖的无产品条目？不——严格匹配）
 * @return 实际条数
 */
int fw_catalog_snapshot(fw_cat_entry_t *out, int max, const char *product);

/** @brief 清单里有、本地没文件的条数（= 待下载数，给 UI/同步模块用） */
int fw_catalog_pending(void);

/**
 * @brief 指定产品的"待下载数"（清单里有、本地没文件）
 * @param product  产品 key；NULL/空 = 全部产品
 * @return 0 = 这个产品的清单固件已全部在卡上（逐条版本匹配），可直接跳过下载
 * @note  纯内存查表；用前先 fw_catalog_ensure() 保证目录是最新。
 */
int fw_catalog_pending_product(const char *product);

/**
 * @brief 清单里这个模块的"最新版本"（不关心本地有没有文件）
 * @param product  产品 key（NULL/空 = 不限产品）
 * @param module   模块 key，如 "iotm" / "panel"（内部按别名归一，`ctrl_panel` 也认）
 * @param out/cap  输出版本串（建议 FW_MF_VER_LEN）
 * @return false = 没有清单 / 这个模块不在清单里 → out 置空串
 * @note  给升级页判断"卡上这个包是不是已经是最新"用；纯内存查表，不发请求、不读盘。
 */
bool fw_catalog_latest_ver(const char *product, const char *module,
                           char *out, size_t cap);

/**
 * @brief 卡上这个模块是不是已经有指定版本的文件（实际文件名校验）
 * @param product  产品 key（工具 key 或清单 key，内部归一）
 * @param module   模块 key（按别名归一，如 panel / host / LINUX）
 * @param version  期望版本串（清单版本，如 "01.02.0029"）
 * @return true = 卡上有该模块、且文件名解析出的版本就是 version
 * @note  与 fw_catalog_pending_product() 的缺件判断同一口径：下载前用它把
 *        "卡上已是最新"的模块剔掉，点击下载只真正下需要更新的那几份。
 */
bool fw_catalog_has_ver(const char *product, const char *module,
                        const char *version);

/**
 * @brief 卡上这个模块的本地固件版本（取版本最高的那份文件）
 *
 * 和 fw_catalog_latest_ver() 配对给"线上 vs 卡上"对比表用：
 *   - 版本优先从实际文件名推（fw_ver_from_name），这样模块目录里留着的旧版本
 *     文件不会被清单版本号冒充（fw_catalog_refresh 会把同目录旧文件认领给
 *     清单条目，条目的 version 是清单最新版，但 name/path 是旧文件）；
 *   - 所有有文件的条目都看（包括清单没收录的手拖副本、卡根散落副本），
 *     只按产品（空产品条目也认）与模块归一后过滤；
 *   - 都没有文件时返回 false 且 out 置空串。
 * @note  纯内存查表、带锁，可在 LVGL 刷新里调用。
 */
bool fw_catalog_card_ver(const char *product, const char *module,
                         char *out, size_t cap);

/**
 * @brief 卡上清单缓存里这个（清单产品 key, 模块, 版本）条目的期望 MD5
 * @param manifest_product  清单外层 key（如 "colorscaping"；不是工具 key）
 * @param module            模块 key（内部按别名归一，`panel` / `ctrl_panel` 互认）
 * @param version           版本串（按 '.' 分段数值比较，"03.43" == "03.43.0000"）
 * @param out/cap           输出 32 位小写十六进制（建议 FW_MF_MD5_LEN）
 * @return false = 本地没有可用清单 / 没这个版本 / 清单没给 md5（out 置空串）
 * @note  特殊版本判断"卡上这颗包和设备正在跑的那份是否同一份"用：设备 REST
 *        接口只报运行版本串、不报运行镜像 MD5，只能拿清单里该版本的 md5 当参照。
 *        只读本地缓存（不联网、不扫盘）；查不到时调用方应照常升级，不能当作相同。
 */
bool fw_catalog_manifest_md5(const char *manifest_product, const char *module,
                             const char *version, char *out, size_t cap);

/** @brief 最后一次尝试读取的清单路径（读失败也有值，便于现场排查放错位置） */
const char *fw_catalog_manifest_path(void);

/** @brief 清单是否解析成功 */
bool fw_catalog_manifest_ok(void);

/**
 * @brief 当前生效清单的文件 mtime（epoch 秒），0 = 没有清单
 * @note  用来告诉现场"这份清单是多久以前的缓存"——离线时它就是数据的新鲜度。
 */
uint32_t fw_catalog_manifest_mtime(void);

/**
 * @brief 算第 idx 条的 MD5 并与清单比对（阻塞，几 MB 量级几百毫秒）
 * @param hex/hex_cap  输出 32 位小写十六进制，可传 NULL/0
 * @param state        输出比对结果，可传 NULL
 * @return ESP_OK 算完（state 说明是否一致）；ESP_ERR_NOT_FOUND 这条没有本地文件
 * @note  结果同时写回条目缓存，后续 snapshot 直接能看到 FW_MD5_OK / FW_MD5_BAD。
 */
esp_err_t fw_catalog_verify(int idx, char *hex, size_t hex_cap, fw_md5_state_t *state);

/** @brief 打一份落到日志的摘要（开机自检用） */
void fw_catalog_log(void);

/** @brief 清理旧固件的结果 */
typedef struct {
    int      removed;   /* 已删除的旧 .bin 个数 */
    int      failed;    /* unlink 失败的个数 */
    uint32_t bytes;     /* 删除释放的字节数 */
} fw_prune_res_t;

/**
 * @brief 删除指定产品目录下已被清单新版本取代的旧固件（.bin）
 *
 * 范围（故意收窄，避免误删）：
 *   - 只动 TF 卡 `firmware/<product>/<module>/` 下的文件（下载目录），
 *     内部仓库、卡根、平铺/旧目录、其他产品一概不碰；
 *   - 只删目录归属模块已被清单认领的条目（清单里该模块本地已有文件才算数，
 *     新包还没下成功时旧包不动）；
 *   - 文件名版本与清单最新版本相同的不删（同版本改名的副本保留）。
 *
 * @param product  产品 key，如 "colorscaping"
 * @param res      结果输出，可为 NULL
 * @return ESP_OK 扫完（逐条失败记在 res->failed）；参数/内存错误返回错误码
 * @note  调用前先 `fw_store_scan()` + `fw_catalog_ensure()`，保证目录是下载后的
 *        新状态；调用方需自行保证此时没有 OTA / 下载在读写这些文件。
 */
esp_err_t fw_catalog_prune_old(const char *product, fw_prune_res_t *res);

#ifdef __cplusplus
}
#endif
