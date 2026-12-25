/**
 * @file  fw_store.h
 * @brief 固件仓库：TF 卡 + 内部 Flash 双介质，对上层屏蔽路径
 *
 * 扫描范围（先按文档 §2.3 的布局，再兼容旧目录，最后才是卡根）：
 *   `/sdcard/firmware/<product>/<module>/`  文档布局的"按模块分目录"摆法（现场实际用的）
 *   `/sdcard/firmware/<product>/`           产品目录下直接放 .bin
 *   `/sdcard/firmware/`                     直接摊在 firmware/ 下的 .bin
 *   `/sdcard/fw/`                           旧目录（fw_store 第一版用的）
 *   `/sdcard/`                              卡根，多数人直接丢这里
 *   `/storage/fw/<product>/[module/]`        内部 8 MB storage 分区，FAT + 磨损均衡
 *                                            （无 SD 卡时唯一固件来源，只容一款产品）
 *   `/storage/fw/`                          旧平铺布局，仍只读兼容
 *
 * 同名文件在多个目录里都有时只保留一条，优先级：
 *   TF 卡 > 内部仓库，且 文档产品目录 > 平铺/旧目录 > 卡根。
 * 理由：文档目录里的那份是"按清单摆好的"，最可信；卡根常是用户手拖的临时副本。
 *
 * 为什么是裸 `.bin`：
 *   IoT_Interface 文档的 Basic OTA 要求 payload 就是模块镜像本体，
 *   没有包头、没有版本字段、没有校验字段。原来自己定义的 `FWP1` 96 字节包头
 *   只是为了在没有规范时把型号/版本/CRC 带过去；现在设备按 Module 头自己认镜像，
 *   那层包头反而成了必须剥掉的额外格式，直接取消。
 *
 *   代价（已知并接受）：文件名里没有版本语义，版本/MD5 由 fw_catalog 从
 *   manifest.json 合进来；对不上清单的文件照样列出，只是没有版本。
 *
 * 并发约定：
 *   - 扫描与缓存更新受互斥量保护，任务里可以随时 `fw_store_snapshot()`；
 *   - 本模块不持有任何文件句柄，升级时由 fw_ota 自己 fopen；
 *   - 不做长时间持锁（扫描在锁外做，只在最后更新缓存）。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FW_STORE_INT_MOUNT  "/storage"
#define FW_STORE_INT_DIR    "/storage/fw"
#define FW_STORE_FW_ROOT    "/sdcard/firmware"  /* 清单 + 每产品一个子目录（文档 §2.3） */
#define FW_STORE_SPECIAL_DIR "/sdcard/special"  /* 特殊版本固件根目录（仅 TF 卡；只扫这里） */
#define FW_STORE_SD_DIR     "/sdcard/fw"        /* 旧目录，仍兼容 */
#define FW_STORE_MANI_NAME  "manifest.json"
/* 三个产品 × 六模块 = 18，再留旧版本/手拖副本的余量 */
#define FW_STORE_MAX        32          /* 缓存条目上限，超出只列前 N 个 */
#define FW_STORE_PATH_LEN   96
#define FW_STORE_NAME_LEN   56
#define FW_STORE_PROD_LEN   16          /* "colorscaping" / "wachome" / "ventrix" */
#define FW_STORE_MOD_LEN    24          /* "iotm" / "scm" / "dcm" / "sls_gateway_linux"（17 字符） */

typedef enum {
    FW_SRC_SD = 0,      /* TF 卡 */
    FW_SRC_FLASH,       /* 内部 storage 分区 */
    FW_SRC_COUNT,
} fw_src_t;

typedef struct {
    fw_src_t  src;
    char      path[FW_STORE_PATH_LEN];
    char      name[FW_STORE_NAME_LEN];   /* 文件名，列表直接显示 */
    char      product[FW_STORE_PROD_LEN];/* 来自产品子目录时非空，其余为空串 */
    char      module[FW_STORE_MOD_LEN];  /* 来自 <product>/<module>/ 时非空 */
    uint32_t  size;                      /* 字节数 */
    uint32_t  mtime;                     /* 修改时间（epoch 秒），0 = 读不到 */
} fw_item_t;

/**
 * @brief 挂内部仓库（首次挂载会格式化 8 MB 分区）+ 起后台扫描任务。
 * @note  不阻塞启动：挂载失败（分区异常）只打日志，TF 卡侧仍然可用。
 */
esp_err_t fw_store_init(void);

/** @brief 请求下一次后台周期重新扫描（导入/删除/SD 插拔后调用） */
void fw_store_request_scan(void);

/**
 * @brief 切换固件扫描源：false = 正常版本（/sdcard/firmware 等），
 *        true = 特殊版本（只扫 /sdcard/special，不扫卡根 / 内部仓库 / 其他目录）。
 *
 * 切换时清空当前缓存、代次 +1 并置 dirty，后台任务下一拍（≤2 s）重扫。
 * 清缓存是必须的：否则特殊页在重扫完成前会看到正常版本的固件列表。
 */
void fw_store_set_special(bool on);

/** @brief 当前是否处于特殊版本扫描源 */
bool fw_store_is_special(void);

/** @brief 立即扫描一次并刷新缓存（会做目录 IO，别在 LVGL 任务里调） */
int fw_store_scan(void);

/**
 * @brief 拷贝缓存快照，按文件名升序。
 * @return 条目数
 */
int fw_store_snapshot(fw_item_t *out, int max);

/**
 * @brief 扫描代次：每完成一次扫描就 +1。
 * @note  UI 拿它判断"列表要不要重建"——TF 卡是外部介质，用户随时在电脑上
 *        拷文件进卡，界面不能只在进页面时读一次。
 */
uint32_t fw_store_generation(void);

/**
 * @brief 按路径现查一次大小（.bin 没有内嵌元数据，只能实测）。
 * @param size  输出字节数，可为 NULL
 * @note  给"列表建好之后文件被换掉"这种情况用；打不开返回 ESP_ERR_NOT_FOUND。
 */
esp_err_t fw_store_probe(const char *path, uint32_t *size);

/**
 * @brief 把第 idx 条（必须来自 TF 卡）复制进内部仓库。
 * @param msg/cap  失败原因写入这里，供串口/UI 直接显示
 * @note  先写 `.part`，写完整才 rename，中途断电不留半个文件。
 */
esp_err_t fw_store_import(int idx, char *msg, size_t cap);

/** @brief 删除第 idx 条（只允许删内部仓库的，TF 卡是用户的，不碰） */
esp_err_t fw_store_remove(int idx);

/** @brief 某介质的剩余空间（字节）。介质未挂载返回 false */
bool fw_store_space(fw_src_t src, uint64_t *free_b);

/** @brief 内部仓库是否挂载成功 */
bool fw_store_int_mounted(void);

/**
 * @brief 内部存储当前存放的产品 key（空串 = 只有旧平铺文件或空）
 * @note  返回静态缓冲，只读、读后即用；内部 8 MB 只放一款产品的全部固件。
 */
const char *fw_store_int_product(void);

/**
 * @brief 清除内部存储中除 keep_product 之外的所有固件，为下载另一产品腾空间
 *
 * 只动内部 storage：非 keep_product 的已知产品目录（含其模块子目录）以及
 * 旧平铺布局下无产品归属的 .bin/.jffs2 一并删除；TF 卡一概不碰。
 *
 * @param removed/bytes    输出删除文件数与释放字节数，可为 NULL
 * @param old_product/cap  输出被清掉的产品 key，可为 NULL
 * @return ESP_OK 扫完；内部存储未挂载返回 ESP_ERR_INVALID_STATE
 */
esp_err_t fw_store_int_clear_other(const char *keep_product,
                                   int *removed, uint32_t *bytes,
                                   char *old_product, size_t old_cap);

/** @brief "SD" / "FLASH" */
const char *fw_src_str(fw_src_t s);

/**
 * @brief 排序 + 同名去重，返回保留后的条数（原地压缩 v 的前 n 项）
 *
 * 规则（详见 fw_store_pick.c）：
 *   文件名升序；同名时 TF 卡优先、产品目录里的优先；
 *   同产品同名只留一条，不同产品的同名文件都留；
 *   卡根/旧目录的散落副本只要产品目录里有同名文件就让位。
 *
 * @note  纯字符串操作，不碰文件系统 —— 宿主 gcc 可以直接测。
 */
int fw_store_sort_pick(fw_item_t *v, int n);

/**
 * @brief 这个文件能不能当某个模块的升级包（0 = 不是，1 = 文件名命中，2 = 模块目录命中）
 *
 * 两级判断，目录优先：
 *   1. 文件在 `firmware/<product>/<module>/` 下 —— 目录名就是模块名；
 *   2. 否则看文件名前缀。DCM 这一档在不同产品里叫法不同
 *      （colorscaping 是 `RGBWW-*`、ventrix 是 `DCM-*`、双色温变体是 `CCT-*`），
 *      所以一个模块对应多个前缀；目录名 `dcm` / `dcm2` / `dcm2_cct` 都算 DCM。
 *
 * @param module  "iotm" / "scm" / "dcm"（大小写不敏感）
 * @note  纯字符串判断，宿主机可直接测（tools/test_fw_base/t3.c）。
 */
int fw_store_module_score(const fw_item_t *it, const char *module);

/**
 * @brief 两个模块名是不是同一个（别名归一后比较）
 *
 * 清单里 panel 模块的 key 叫 `ctrl_panel`，界面/命令里叫 `panel`，
 * 下载筛选和判重都要走这里，否则会出现"清单有、一条都筛不出来"。
 * DCM 也认家族（`dcm` / `dcm2` / `dcm2_cct`）。
 *
 * @note 纯字符串判断，宿主机可直接测（tools/test_fw_base/t3.c）。
 */
bool fw_store_module_eq(const char *name, const char *module);

/**
 * @brief 只看文件名的模块归属判断（不看目录）
 * @note  下载时用：清单给的名字是 `CTRL_PANEL-05-23-0000.bin`，而卡上可能是
 *        `PANEL-05-23-0000.bin` —— 同名判断会漏，必须按模块 + 版本比。
 */
bool fw_store_name_is_module(const char *name, const char *module);

#ifdef __cplusplus
}
#endif
