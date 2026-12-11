/**
 * @file  fw_md5.c
 * @brief MD5 实现（RFC 1321）
 */
#include "fw_md5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 每轮的加法常数：floor(2^32 × |sin(i+1)|)，标准表 */
static const uint32_t K[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
    0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
    0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
    0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
    0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
    0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
    0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
    0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
    0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

/* 每轮的循环左移位数 */
static const uint8_t S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static inline uint32_t rotl32(uint32_t x, int c)
{
    return (x << c) | (x >> (32 - c));
}

void fw_md5_init(fw_md5_ctx_t *ctx)
{
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu;
    ctx->state[3] = 0x10325476u;
    ctx->bits[0]  = 0;
    ctx->bits[1]  = 0;
    ctx->buf_len  = 0;
}

static void md5_block(fw_md5_ctx_t *ctx, const uint8_t *p)
{
    uint32_t m[16];
    for (int i = 0; i < 16; i++) {
        m[i] = (uint32_t)p[i * 4]
               | ((uint32_t)p[i * 4 + 1] << 8)
               | ((uint32_t)p[i * 4 + 2] << 16)
               | ((uint32_t)p[i * 4 + 3] << 24);
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];

    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;

        if (i < 16) {
            f = (b & c) | (~b & d);
            g = i;
        } else if (i < 32) {
            f = (d & b) | (~d & c);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            f = b ^ c ^ d;
            g = (3 * i + 5) & 15;
        } else {
            f = c ^ (b | ~d);
            g = (7 * i) & 15;
        }

        const uint32_t tmp = d;
        d = c;
        c = b;
        b = b + rotl32(a + f + K[i] + m[g], S[i]);
        a = tmp;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
}

void fw_md5_update(fw_md5_ctx_t *ctx, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;

    /* 比特计数：先按原始长度累加，再决定要不要补块。
     * bits[0] 是低 32 位，进位时抬 bits[1]；长度 >> 29 是高位的比特数。 */
    const uint32_t add_lo = (uint32_t)(len << 3);
    if (ctx->bits[0] + add_lo < ctx->bits[0]) {
        ctx->bits[1]++;
    }
    ctx->bits[0] += add_lo;
    ctx->bits[1] += (uint32_t)((uint64_t)len >> 29);

    /* 先补满上一次剩下的块 */
    if (ctx->buf_len > 0) {
        const size_t need = 64 - ctx->buf_len;
        const size_t take = (len < need) ? len : need;
        memcpy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += take;
        p   += take;
        len -= take;

        if (ctx->buf_len == 64) {
            md5_block(ctx, ctx->buf);
            ctx->buf_len = 0;
        }
    }

    while (len >= 64) {
        md5_block(ctx, p);
        p   += 64;
        len -= 64;
    }

    if (len > 0) {
        memcpy(ctx->buf, p, len);
        ctx->buf_len = len;
    }
}

void fw_md5_final(fw_md5_ctx_t *ctx, uint8_t out[FW_MD5_LEN])
{
    /* 先把原始长度存下来：后面补位用的是一串假数据，不能再算进 bits */
    const uint32_t bits_lo = ctx->bits[0];
    const uint32_t bits_hi = ctx->bits[1];

    uint8_t pad[128];
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;

    /* 补到 56 (mod 64)，剩下 8 字节放长度 */
    const size_t rem    = ctx->buf_len;                       /* 0..63 */
    const size_t padlen = (rem < 56) ? (56 - rem) : (120 - rem);

    fw_md5_update(ctx, pad, padlen);

    uint8_t lenbuf[8];
    for (int i = 0; i < 4; i++) {
        lenbuf[i]     = (uint8_t)(bits_lo >> (8 * i));
        lenbuf[i + 4] = (uint8_t)(bits_hi >> (8 * i));
    }
    fw_md5_update(ctx, lenbuf, sizeof(lenbuf));

    for (int i = 0; i < 4; i++) {
        out[i * 4]     = (uint8_t)(ctx->state[i]);
        out[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4 + 2] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4 + 3] = (uint8_t)(ctx->state[i] >> 24);
    }
}

void fw_md5(const void *data, size_t len, uint8_t out[FW_MD5_LEN])
{
    fw_md5_ctx_t ctx;
    fw_md5_init(&ctx);
    fw_md5_update(&ctx, data, len);
    fw_md5_final(&ctx, out);
}

bool fw_md5_file(const char *path, uint8_t out[FW_MD5_LEN])
{
    if (path == NULL || out == NULL) {
        return false;
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return false;
    }

    /* 分块缓冲临时申请：internal RAM 已经紧张（整机 .bss 143 KB），
     * 4 KB 常驻只为算一次摘要不值当。失败就退回 512 B 的小块慢慢算。 */
    uint8_t small[512];
    uint8_t *buf = malloc(4096);
    size_t cap = 4096;
    if (buf == NULL) {
        buf = small;
        cap = sizeof(small);
    }

    fw_md5_ctx_t ctx;
    fw_md5_init(&ctx);

    size_t n;
    while ((n = fread(buf, 1, cap, f)) > 0) {
        fw_md5_update(&ctx, buf, n);
    }

    const bool eof_ok = (ferror(f) == 0);
    fclose(f);
    if (buf != small) {
        free(buf);
    }
    if (!eof_ok) {
        return false;
    }

    fw_md5_final(&ctx, out);
    return true;
}

void fw_md5_hex(const uint8_t digest[FW_MD5_LEN], char out[FW_MD5_HEX_LEN])
{
    static const char HEX[] = "0123456789abcdef";
    for (int i = 0; i < FW_MD5_LEN; i++) {
        out[i * 2]     = HEX[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = HEX[digest[i] & 0x0F];
    }
    out[FW_MD5_HEX_LEN - 1] = '\0';
}

bool fw_md5_check_file(const char *path, const char *expect_hex)
{
    if (path == NULL || expect_hex == NULL || strlen(expect_hex) != 32) {
        return false;
    }

    uint8_t digest[FW_MD5_LEN];
    if (!fw_md5_file(path, digest)) {
        return false;
    }

    char hex[FW_MD5_HEX_LEN];
    fw_md5_hex(digest, hex);

    for (int i = 0; i < 32; i++) {
        char a = hex[i];
        char b = expect_hex[i];
        if (b >= 'A' && b <= 'F') {
            b = (char)(b - 'A' + 'a');
        }
        if (a != b) {
            return false;
        }
    }
    return true;
}
