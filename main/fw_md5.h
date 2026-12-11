/**
 * @file  fw_md5.h
 * @brief MD5（RFC 1321），只用于固件文件完整性校验
 *
 * 为什么不引 mbedtls：
 *   IDF 6.x 带的是 mbedtls 4.x，`mbedtls/md5.h` 那套 legacy API 已经删了，
 *   只剩 PSA Crypto。为了算一个文件摘要去初始化 PSA 子系统、还要多一条组件依赖，
 *   不划算 —— MD5 实现只有一百多行，自己写可控。
 *
 * 注意：**MD5 只说明"文件没被改坏"，不代表来源可信**。固件清单里的 MD5
 * 和文件本身来自同一个渠道，能防传输损坏，防不了恶意替换。要防后者得上
 * 签名，那是另一件事。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FW_MD5_LEN      16
#define FW_MD5_HEX_LEN  33      /* 32 个十六进制 + 结尾 0 */

typedef struct {
    uint32_t state[4];
    uint32_t bits[2];           /* 已处理的比特数（低 32 / 高 32） */
    uint8_t  buf[64];
    size_t   buf_len;
} fw_md5_ctx_t;

void fw_md5_init(fw_md5_ctx_t *ctx);
void fw_md5_update(fw_md5_ctx_t *ctx, const void *data, size_t len);
void fw_md5_final(fw_md5_ctx_t *ctx, uint8_t out[FW_MD5_LEN]);

/** @brief 一次性算一段内存的摘要 */
void fw_md5(const void *data, size_t len, uint8_t out[FW_MD5_LEN]);

/**
 * @brief 流式计算文件摘要（4 KB 一块，不把整个文件读进内存）
 * @return false 表示文件打不开或读失败
 * @note  固件几 MB，必须流式；中途读失败返回 false，不要拿半截结果去比对。
 */
bool fw_md5_file(const char *path, uint8_t out[FW_MD5_LEN]);

/** @brief 摘要转 32 位小写十六进制字符串（out 至少 FW_MD5_HEX_LEN 字节） */
void fw_md5_hex(const uint8_t digest[FW_MD5_LEN], char out[FW_MD5_HEX_LEN]);

/**
 * @brief 校验文件 MD5 是否等于期望值
 * @param expect_hex  清单里的 32 位十六进制，大小写都接受
 * @return true = 匹配；false = 不匹配或读失败
 */
bool fw_md5_check_file(const char *path, const char *expect_hex);

#ifdef __cplusplus
}
#endif
