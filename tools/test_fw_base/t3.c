#include "fw_store.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* 固件列表排序/去重（fw_store_pick.c）的宿主机回归。
 *
 * 这段规则的失效表现很隐蔽：清单里有、界面显示"本地缺文件"，
 * 或者两台产品的同名固件被合成一条、升级时刷错产品的包。 */

static int fails = 0;
static void ck(const char *what, int cond) { if (!cond) fails++; printf("%-6s %s\n", cond ? "PASS" : "FAIL", what); }

static void mk(fw_item_t *it, fw_src_t src, const char *product, const char *name)
{
    memset(it, 0, sizeof(*it));
    it->src = src;
    it->size = 1024;
    snprintf(it->product, sizeof(it->product), "%s", product);
    snprintf(it->name, sizeof(it->name), "%s", name);
    snprintf(it->path, sizeof(it->path), "/x/%s%s%s", product, product[0] ? "/" : "", name);
}

/* 带模块目录的条目：firmware/<product>/<module>/<name> */
static void mkmod(fw_item_t *it, fw_src_t src, const char *product,
                  const char *module, const char *name)
{
    mk(it, src, product, name);
    snprintf(it->module, sizeof(it->module), "%s", module);
    snprintf(it->path, sizeof(it->path), "/x/%s/%s/%s", product, module, name);
}

/* 有一项是 name(+product) 吗 */
static int has(const fw_item_t *v, int n, const char *product, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (!strcasecmp(v[i].name, name) && !strcasecmp(v[i].product, product)) {
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    fw_item_t v[8];
    int n;

    printf("-- 产品目录 vs 卡根散落副本 --\n");
    mk(&v[0], FW_SRC_SD, "", "IOTM-01-04-0196.bin");            /* 卡根先扫到 */
    mk(&v[1], FW_SRC_SD, "colorscaping", "IOTM-01-04-0196.bin");/* 文档目录 */
    n = fw_store_sort_pick(v, 2);
    ck("同名只留一条", n == 1);
    ck("留的是产品目录那份", n == 1 && !strcmp(v[0].product, "colorscaping"));

    printf("\n-- 两个产品里的同名固件 --\n");
    mk(&v[0], FW_SRC_SD, "colorscaping", "IOTM-01-04-0196.bin");
    mk(&v[1], FW_SRC_SD, "wachome", "IOTM-01-04-0196.bin");
    n = fw_store_sort_pick(v, 2);
    ck("都保留（是两个固件）", n == 2);
    ck("colorscaping 在", has(v, n, "colorscaping", "IOTM-01-04-0196.bin"));
    ck("wachome 在", has(v, n, "wachome", "IOTM-01-04-0196.bin"));

    printf("\n-- TF 卡 vs 内部仓库 --\n");
    mk(&v[0], FW_SRC_FLASH, "", "SCM-07-73-0000.bin");
    mk(&v[1], FW_SRC_SD, "", "SCM-07-73-0000.bin");
    n = fw_store_sort_pick(v, 2);
    ck("同名只留一条", n == 1);
    ck("留的是 TF 卡那份", n == 1 && v[0].src == FW_SRC_SD);

    printf("\n-- 三个位置同名：产品目录 > 旧目录 > 卡根 --\n");
    mk(&v[0], FW_SRC_SD, "", "DMX-01-30-0000.bin");             /* 卡根 */
    mk(&v[1], FW_SRC_SD, "colorscaping", "DMX-01-30-0000.bin"); /* 文档目录 */
    n = fw_store_sort_pick(v, 2);
    ck("留产品目录那份", n == 1 && !strcmp(v[0].product, "colorscaping"));

    printf("\n-- 同产品、不同模块目录里文件名撞了 --\n");
    mkmod(&v[0], FW_SRC_SD, "colorscaping", "iotm", "SAME.bin");
    mkmod(&v[1], FW_SRC_SD, "colorscaping", "scm", "SAME.bin");
    n = fw_store_sort_pick(v, 2);
    ck("都留着（模块不同 = 两个文件）", n == 2);

    mkmod(&v[0], FW_SRC_SD, "colorscaping", "iotm", "SAME.bin");
    mkmod(&v[1], FW_SRC_SD, "colorscaping", "iotm", "SAME.bin");
    n = fw_store_sort_pick(v, 2);
    ck("同模块同文件名只留一条", n == 1);

    printf("\n-- 不同文件名按字典序（不区分大小写）--\n");
    mk(&v[0], FW_SRC_SD, "", "b.bin");
    mk(&v[1], FW_SRC_SD, "", "A.bin");
    mk(&v[2], FW_SRC_SD, "", "c.bin");
    n = fw_store_sort_pick(v, 3);
    ck("三条都在", n == 3);
    ck("A 在最前", !strcmp(v[0].name, "A.bin"));
    ck("b 中间", !strcmp(v[1].name, "b.bin"));
    ck("c 最后", !strcmp(v[2].name, "c.bin"));

    printf("\n-- 按模块挑包（升级页选 SCM 却刷 IOTM 就是这里错了） --\n");
    {
        fw_item_t a, b, c, d, e;

        mkmod(&a, FW_SRC_SD, "colorscaping", "iotm", "IOTM-01-04-0196.bin");
        mkmod(&b, FW_SRC_SD, "colorscaping", "scm", "SCM-07-73-0000.bin");
        mkmod(&c, FW_SRC_SD, "ventrix", "dcm2", "DCM-05-02-0000.bin");
        mk(&d, FW_SRC_SD, "", "RGBWW-05-78-0000.bin");            /* 卡根、无目录 */
        mkmod(&e, FW_SRC_SD, "colorscaping", "ctrl_panel", "CTRL_PANEL-05-23-0000.bin");

        ck("iotm 文件 -> IOTM 命中", fw_store_module_score(&a, "IOTM") == 2);
        ck("iotm 文件 -> SCM 不命中", fw_store_module_score(&a, "SCM") == 0);
        ck("iotm 文件 -> DCM 不命中", fw_store_module_score(&a, "DCM") == 0);

        ck("scm 文件 -> SCM 命中", fw_store_module_score(&b, "SCM") == 2);
        ck("scm 文件 -> IOTM 不命中", fw_store_module_score(&b, "IOTM") == 0);

        /* Ventrix 的 dcm2 不是 colorscaping 的 dcm：同芯片家族但镜像不同，
         * 模块身份必须精确（目录 dcm2 按目录名 score=2 归 dcm2；按文件名前缀只能退化成 1）。 */
        ck("dcm2 目录自己的模块归 dcm2", fw_store_module_score(&c, "dcm2") == 2);
        ck("dcm2 目录不按目录归 dcm（镜像不同，只按文件前缀退化 1）",
           fw_store_module_score(&c, "dcm") == 1);
        ck("dcm2 目录不算 SCM", fw_store_module_score(&c, "SCM") == 0);

        ck("没目录时按 RGBWW 前缀认 DCM", fw_store_module_score(&d, "DCM") == 1);
        ck("RGBWW 不算 IOTM", fw_store_module_score(&d, "IOTM") == 0);

        ck("CTRL_PANEL 三个模块都不算",
           fw_store_module_score(&e, "IOTM") == 0 &&
           fw_store_module_score(&e, "SCM") == 0 &&
           fw_store_module_score(&e, "DCM") == 0);

        ck("module 传 NULL 返回 0", fw_store_module_score(&a, NULL) == 0);

        /* controller 里另外三颗芯片：DMX / ELV / PANEL，目录名就是模块名 */
        fw_item_t m1, m2, m3, m4, m5;
        mkmod(&m1, FW_SRC_SD, "colorscaping", "dmx", "DMX-01-30-0000.bin");
        mkmod(&m2, FW_SRC_SD, "colorscaping", "elv", "ELV-05-84-0000.bin");
        mkmod(&m3, FW_SRC_SD, "colorscaping", "panel", "PANEL-05-23-0000.bin");
        mk(&m4, FW_SRC_SD, "", "CTRL_PANEL-05-23-0000.bin");   /* 卡根、清单里的叫法 */

        ck("dmx 目录 -> DMX 命中", fw_store_module_score(&m1, "dmx") == 2);
        ck("dmx 目录 -> ELV 不命中", fw_store_module_score(&m1, "elv") == 0);
        ck("elv 目录 -> ELV 命中", fw_store_module_score(&m2, "elv") == 2);
        ck("panel 目录 -> PANEL 命中", fw_store_module_score(&m3, "panel") == 2);
        ck("CTRL_PANEL 前缀也算 PANEL", fw_store_module_score(&m4, "panel") == 1);
        ck("CTRL_PANEL 不算 DMX", fw_store_module_score(&m4, "dmx") == 0);

        /* 清单里 panel 模块的内层 key 是 ctrl_panel，目录也可能这么命名 */
        mkmod(&m5, FW_SRC_SD, "colorscaping", "ctrl_panel", "CTRL_PANEL-05-23-0000.bin");
        ck("ctrl_panel 目录也算 PANEL", fw_store_module_score(&m5, "panel") == 2);

        ck("iotm 目录不算 DMX", fw_store_module_score(&a, "dmx") == 0);

        /* 只看文件名（下载判重用）：清单叫 CTRL_PANEL-…，卡上可能是 PANEL-… */
        ck("PANEL-… 算 panel", fw_store_name_is_module("PANEL-05-23-0000.bin", "panel"));
        ck("CTRL_PANEL-… 也算 panel",
           fw_store_name_is_module("CTRL_PANEL-05-23-0000.bin", "panel"));
        ck("PANEL-… 不算 dmx", !fw_store_name_is_module("PANEL-05-23-0000.bin", "dmx"));
        ck("ELV-… 算 elv", fw_store_name_is_module("ELV-05-84-0000.bin", "elv"));
        ck("DMX-… 算 dmx", fw_store_name_is_module("DMX-01-30-0000.bin", "dmx"));
        ck("IOTM-… 不算 scm",
           !fw_store_name_is_module("IOTM-01-04-0196.bin", "scm"));

        /* 清单里 panel 的 key 是 ctrl_panel，命令/界面传 panel —— 必须互认，
         * 否则 fwget panel 会"共 0 条"（2026-12-10 现场踩到）。 */
        ck("清单 key ctrl_panel == panel", fw_store_module_eq("ctrl_panel", "panel"));
        ck("panel == 清单 key ctrl_panel", fw_store_module_eq("panel", "ctrl_panel"));
        ck("大小写不敏感 CTRL_PANEL == panel", fw_store_module_eq("CTRL_PANEL", "panel"));
        ck("dcm2 != dcm", !fw_store_module_eq("dcm2", "dcm"));
        ck("dcm2_cct != dcm", !fw_store_module_eq("dcm2_cct", "dcm"));
        ck("dcm2 == dcm2", fw_store_module_eq("dcm2", "dcm2"));
        ck("dcm2_cct == dcm2_cct", fw_store_module_eq("dcm2_cct", "dcm2_cct"));
        ck("iotm != panel", !fw_store_module_eq("iotm", "panel"));
        ck("elv != panel", !fw_store_module_eq("elv", "panel"));
        ck("dmx != dcm", !fw_store_module_eq("dmx", "dcm"));
        ck("空串返回 false", !fw_store_module_eq("", "panel"));

        /* 卡上叫 PANEL-…，清单 key 叫 ctrl_panel：判重也要认出来 */
        ck("PANEL-… 归 ctrl_panel",
           fw_store_name_is_module("PANEL-05-23-0000.bin", "ctrl_panel"));
    }

    printf("\n-- 边界 --\n");
    ck("n=0 返回 0", fw_store_sort_pick(v, 0) == 0);
    ck("NULL 返回 0", fw_store_sort_pick(NULL, 5) == 0);

    printf("\n%s\n", fails ? "有失败" : "全部通过");
    return fails ? 1 : 0;
}
