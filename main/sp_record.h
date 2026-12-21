/**
 * @file  sp_record.h
 * @brief 特殊版本：记录某台设备某模块上次已成功刷写的固件包（NVS 持久化）
 *
 * 为什么需要：特殊版本的包常带与当前固件相同甚至更低的版本号（也有文件名
 * 里根本没有版本号的情况），设备侧只报运行版本串，不报运行镜像 MD5；
 * 因此"包还在卡上"不等于"还要再刷一次"。单靠版本号比对会误判——同号包
 * 第一次就刷不进去。改为记住上次"已发送并复核成功"的结果：
 *
 *   - 刷写复核成功时记下：设备 MAC + 模块 + 卡上包的 MD5/大小 +
 *     复核时设备上报的运行版本；
 *   - 再次生成特殊版本计划时，若当前设备 MAC/模块/运行版本与记录一致，
 *     且卡上待发的包内容 MD5 也一致 → 判定"已刷过这份包"，直接跳过，
 *     不再发一次 OTA；
 *   - 换新包（MD5 变）、设备被刷成别的版本（运行版本变）、记录里没有的
 *     设备/模块 → 照常下发。
 *
 * 记录存放在本工具自己的 NVS（ns "spflash", key "recs"），不占 SD 卡，
 * 重启/重新插卡不会丢。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "fw_ota.h"     /* fw_module_t */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 记录"这台设备的这个模块已成功刷写该包并复核通过"。
 * @param mac      设备 MAC（6 字节），全 0 时直接忽略
 * @param module   模块
 * @param path     卡上固件包路径（用来算内容 MD5；需当前可读）
 * @param size     包大小（字节）
 * @param ver_run  复核通过时设备上报的运行版本串（非空）
 * @note  会读文件算 MD5 并写一次 NVS，不要在持锁或 LVGL 回调里调用。
 */
esp_err_t sp_record_note(const uint8_t mac[6], fw_module_t module,
                         const char *path, uint32_t size, const char *ver_run);

/**
 * @brief 判断"卡上这份包是否已经给这台设备刷过且仍生效"。
 * @param ver_run 设备当前上报的运行版本串；空 = 无法判断，返回 false
 * @return true = 已有记录且 设备当前版本一致 + 包大小/MD5 一致，可跳过下发
 */
bool sp_record_is_done(const uint8_t mac[6], fw_module_t module,
                       const char *path, uint32_t size, const char *ver_run);

#ifdef __cplusplus
}
#endif
