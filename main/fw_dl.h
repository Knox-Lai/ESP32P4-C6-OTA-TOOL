/**
 * @file  fw_dl.h
 * @brief 从清单下载固件到 TF 卡（"卡里没有就自己拉"）
 *
 * 文档 §3.1/§3.4 的那半截：清单能拉了，但 BIN 还得靠电脑拷 —— 这里补上。
 *
 * 流程（每条固件）：
 *   清单里的 link → 补 https:// → 流式写 `<name>.tmp`（边写边算 MD5）
 *   → 校验字节数 + 与清单 md5 比对 → 都对才 rename 成正式文件名
 *   任何一步失败：删 tmp，**旧的可用固件原样保留**。
 *
 * 跳过规则：目标文件名已存在就算"已是这个版本"（文件名里就带版本号），
 * 不重复下载；要强制重下就先把文件删掉。
 *
 * 为什么单独开任务：HTTPS + 1~2 MB 流式写盘要几秒到几十秒，
 * 放在 LVGL 或串口任务里会卡界面；任务栈 8 KB（TLS 约 2~3 KB，数据走 4 KB 堆缓冲）。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "fw_manifest.h"
#include "fw_store.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FW_DL_IDLE = 0,
    FW_DL_RUNNING,
    FW_DL_DONE,
} fw_dl_state_t;

typedef struct {
    fw_dl_state_t st;
    char     product[FW_STORE_PROD_LEN];
    char     module[FW_MF_MODULE_LEN];      /* 空 = 该产品所有缺的 */
    int      n;                             /* 本批要处理的条数 */
    int      cur;                           /* 正在下第几条（0 起），-1 = 没有 */
    char     cur_name[FW_STORE_NAME_LEN];
    uint32_t sent;
    uint32_t total;                         /* 0 = 还不知道（没拿到 Content-Length） */
    int      ok;                            /* 下载 + MD5 校验通过 */
    int      skip;                          /* 本地已有同名文件，跳过 */
    int      fail;
    char     last_err[96];                  /* 最近一次失败的原因 */
} fw_dl_status_t;

esp_err_t fw_dl_init(void);

/**
 * @brief 开始下载（异步，立刻返回）
 * @param product  产品 key，如 "colorscaping"（NULL 或空 = 清单里所有产品）
 * @param module   模块 key，如 "iotm" / "panel"（NULL 或空 = 该产品所有缺失的）
 * @note  会先看网络；没有出口直接失败并给出原因（和 fw_sync 同一套判定）。
 *        需要先在卡上有一份可用的清单（`fwsync` 或手工拷）。
 */
esp_err_t fw_dl_start(const char *product, const char *module);

/** @brief 取消正在进行的一批（正在传的那条会中断，tmp 删掉） */
void fw_dl_cancel(void);

bool fw_dl_busy(void);

/** @brief 读一份状态快照 */
void fw_dl_get(fw_dl_status_t *out);

#ifdef __cplusplus
}
#endif
