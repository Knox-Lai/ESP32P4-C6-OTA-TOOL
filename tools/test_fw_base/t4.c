#include "fw_manifest.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* 用**真实** unifiedfirmwares.json 跑一遍解析（不是手写样例）。
 *
 * 文件由 tools/test_fw_base/fetch_real.sh 解压到 build/_mani_real_plain.json；
 * 没有就 SKIP（不联网也要能跑这个回归）。
 *
 * 真实清单定期会变（维护方随时发布新版本），所以只断言与版本无关的结构事实：
 * 条目总数、各产品模块数、ventrix 的 dcm/dcm2 是两个条目。 */

static int fails = 0;
static void ck(const char *what, int cond) { if (!cond) fails++; printf("%-6s %s\n", cond ? "PASS" : "FAIL", what); }

static int count_product(const fw_mf_item_t *v, int n, const char *p)
{
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!strcasecmp(v[i].product, p)) {
            k++;
        }
    }
    return k;
}

int main(int argc, char **argv)
{
    const char *path = (argc > 1) ? argv[1] : "build/_mani_real_plain.json";

    fw_mf_item_t v[FW_MF_MAX];
    int n = 0;
    esp_err_t e = fw_manifest_load(path, v, FW_MF_MAX, &n);

    if (e != ESP_OK) {
        printf("SKIP  读不到 %s（err=%d）—— 先跑 tools/test_fw_base/fetch_real.sh\n",
               path, (int)e);
        return 0;
    }

    printf("真实清单：%d 条\n", n);
    fw_manifest_log(v, n);

    ck("条目数 36（11 个产品里带 version 的模块对象）", n == 36);
    ck("colorscaping = 6 个模块", count_product(v, n, "colorscaping") == 6);
    ck("ventrix = 10 个模块", count_product(v, n, "ventrix") == 10);
    ck("fan_g4 = 3 个（另一个 S3 桶的产品也解析）", count_product(v, n, "fan_g4") == 3);
    ck("gen2fan 出 0 条（产品下直接是字段）", count_product(v, n, "gen2fan") == 0);
    ck("gen3fan 出 0 条（flat + remotes 数组）", count_product(v, n, "gen3fan") == 0);
    ck("uvcfan 出 0 条", count_product(v, n, "uvcfan") == 0);

    const fw_mf_item_t *d  = fw_manifest_find(v, n, "ventrix", "dcm");
    const fw_mf_item_t *d2 = fw_manifest_find(v, n, "ventrix", "dcm2");
    ck("ventrix.dcm 与 dcm2 都在", d != NULL && d2 != NULL);
    ck("两者版本不同", d && d2 && strcmp(d->version, d2->version) != 0);
    ck("两者 type 都是 dcm", d && d2 && !strcmp(d->type, "dcm") && !strcmp(d2->type, "dcm"));
    ck("sub_type 解析出来（不是 -1）", d && d->sub_type == 4);

    const fw_mf_item_t *cs = fw_manifest_find(v, n, "colorscaping", "dcm");
    ck("colorscaping.dcm 的 description = RGBWW", cs && !strcmp(cs->desc, "RGBWW"));

    char fn[56];
    fw_mf_file_name(cs, fn, sizeof(fn));
    ck("colorscaping.dcm 文件名 = RGBWW-05-78-0000.bin", !strcmp(fn, "RGBWW-05-78-0000.bin"));

    printf("\n%s\n", fails ? "有失败" : "全部通过");
    return fails ? 1 : 0;
}
