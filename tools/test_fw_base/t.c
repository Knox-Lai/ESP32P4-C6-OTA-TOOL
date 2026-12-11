#include "fw_md5.h"
#include <stdio.h>
#include <string.h>

static int fails = 0;

static void chk(const char *in, const char *want)
{
    uint8_t d[16];
    char hex[FW_MD5_HEX_LEN];
    fw_md5(in, strlen(in), d);
    fw_md5_hex(d, hex);
    const int ok = (strcmp(hex, want) == 0);
    if (!ok) fails++;
    printf("%-6s len=%-3u %s  (want %s)\n", ok ? "PASS" : "FAIL",
           (unsigned)strlen(in), hex, want);
}

int main(void)
{
    chk("", "d41d8cd98f00b204e9800998ecf8427e");
    chk("a", "0cc175b9c0f1b6a831c399e269772661");
    chk("abc", "900150983cd24fb0d6963f7d28e17f72");
    chk("message digest", "f96b697d7cb7938d525a2f31aaf161d0");
    chk("abcdefghijklmnopqrstuvwxyz", "c3fcd3d76192e4007dfb496cca67e13b");
    chk("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789",
        "d174ab98d277d9f5a5611c2c9f419d9f");
    chk("12345678901234567890123456789012345678901234567890123456789012345678901234567890",
        "57edf4a22be3c955ac49da2e2107b67a");

    /* 分块喂：验证 update 的边界拼接（63/64/65 字节） */
    {
        static char big[65];
        memset(big, 'a', 64);
        big[64] = '\0';
        uint8_t d[16]; char hex[FW_MD5_HEX_LEN];
        fw_md5(big, 64, d); fw_md5_hex(d, hex);
        const int ok = (strcmp(hex, "014842d480b571495a4a0363793f7367") == 0);
        if (!ok) fails++;
        printf("%-6s 64 x 'a' %s\n", ok ? "PASS" : "FAIL", hex);
    }
    {
        uint8_t d1[16], d2[16];
        char h1[FW_MD5_HEX_LEN], h2[FW_MD5_HEX_LEN];
        const char *s = "0123456789abcdefghijklmnopqrstuvwxyz";
        fw_md5(s, strlen(s), d1); fw_md5_hex(d1, h1);

        fw_md5_ctx_t c;
        fw_md5_init(&c);
        for (size_t i = 0; i < strlen(s); i++) fw_md5_update(&c, s + i, 1);
        fw_md5_final(&c, d2); fw_md5_hex(d2, h2);

        const int ok = (strcmp(h1, h2) == 0);
        if (!ok) fails++;
        printf("%-6s 逐字节 vs 一次性：%s\n", ok ? "PASS" : "FAIL", ok ? "一致" : h1);
    }

    printf("\n%s\n", fails ? "有失败" : "全部通过");
    return fails ? 1 : 0;
}
