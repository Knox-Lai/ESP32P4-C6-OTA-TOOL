/**
 * @file  err_log.h
 * @brief 升级失败日志：SD 卡 /sdcard/log/YYYY-MM-DD.txt，一天一个 txt，保留 3 个月
 *
 * 设计要点：
 *   - **中英双语**：表头、阶段、失败原因均为中英文并列（原因中文原文 + 英文对照，
 *     版本号与错误码原样保留），一条记录仍只占一行；
 *   - **不改 UI**：完全后台运行，失败点调用 err_log_fail() 即返回，不阻塞升级；
 *   - **按本地日期分文件**：文件名即日期，写入行首也带「YYYY-MM-DD HH:MM:SS」
 *     时间戳（时间取自 sys_clock，即 RTC / SNTP 校准后的本地时区时间）；
 *   - **保留三个月**：每天（及开机首次挂载 SD 后）清理 /sdcard/log 下
 *     日期早于「今天减 3 个自然月」的 YYYY-MM-DD.txt，其它文件一律不动；
 *   - **掉电安全**：每条记录写完立刻 fclose，不依赖长驻 FILE* 缓冲；
 *   - **无卡容错**：SD 卡未挂载时日志在队列里暂存（队列满则丢弃最旧的写入请求），
 *     插卡后自动恢复，绝不影响升级流程。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 失败发生的阶段（写进日志的「阶段」列，便于现场按类排查） */
typedef enum {
    ERR_LOG_STAGE_SEND    = 0,  /* 发送失败（连接/HTTP/设备拒绝/前置动作失败） */
    ERR_LOG_STAGE_VERIFY  = 1,  /* 复核失败（设备没上线/版本不一致/读不到版本） */
    ERR_LOG_STAGE_ANALYZE = 2,  /* 判版失败（设备不在表里等） */
    ERR_LOG_STAGE_BLOCKED = 3,  /* 升级受阻（缺有效固件/版本未知/未适配/禁止降级） */
} err_log_stage_t;

/** @brief 初始化：建队列并起后台写日志任务（app_main 早期调用一次，立即返回） */
esp_err_t err_log_init(void);

/**
 * @brief 记录一条设备升级失败/受阻原因（异步，绝不阻塞调用方）
 *
 * @param stage    失败阶段
 * @param ip       设备 IP（网络字节序，与 dev_entry_t.ip 同口径；0 打 "-")
 * @param mac      设备 MAC/稳定身份；NULL 或全 0 打 "-"
 * @param dev_name 设备名；NULL/空打 "-"
 * @param model    型号；NULL/空打 "-"
 * @param product  产品 key；NULL/空打 "-"
 * @param module   模块名（如 IOTM / SCM / ELV）；NULL/空打 "-"
 * @param reason   失败原因（如 ota_task_t.note）；NULL/空打 "-"
 */
void err_log_fail(err_log_stage_t stage, uint32_t ip, const uint8_t mac[6],
                  const char *dev_name, const char *model, const char *product,
                  const char *module, const char *reason);

/**
 * @brief 串口诊断：打印当天失败日志文件路径、保留截止日期及最后 n 行
 * @param lines 打印最后几行；<=0 只打状态
 * @note  仅供串口命令使用（会同步读 SD 卡，别在 LVGL 回调里调）
 */
void err_log_dump(int lines);

#ifdef __cplusplus
}
#endif
