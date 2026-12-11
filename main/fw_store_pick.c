/**
 * @file  fw_store_pick.c
 * @brief 固件列表的排序与去重（纯函数，不碰文件系统 —— 宿主机可测）
 *
 * 从 fw_store.c 里单独拆出来的原因：这段规则是"同名文件该留哪一条"的全部判断，
 * 一旦错了表现是"清单有、本地缺文件"这种很难查的现象，而它本身只依赖字符串比较。
 * 拆出来就能用宿主 gcc 跑（tools/test_fw_base/t3.c），不用烧板子。
 *
 * 优先级（从高到低）：
 *   1. TF 卡 > 内部 storage 分区；
 *   2. /sdcard/firmware/<product>/ 里的 > 平铺目录 / 旧目录 / 卡根里的散落副本；
 *   3. 同产品同名只能留一条；不同产品的同名文件是两个固件，必须都留。
 */
#include "fw_store.h"

#include <string.h>
#include <strings.h>

/* 排序键：文件名升序 → 同名时 TF 卡优先 → 再同名时"带产品/模块目录标记"的优先
 * → 同产品的按产品名、模块名稳定下来（纯粹为了输出顺序可复现）。 */
static int item_cmp(const fw_item_t *a, const fw_item_t *b)
{
    int c = strcasecmp(a->name, b->name);
    if (c != 0) {
        return c;
    }
    if (a->src != b->src) {
        return (a->src == FW_SRC_SD) ? -1 : 1;
    }
    const bool pa = (a->product[0] != '\0');
    const bool pb = (b->product[0] != '\0');
    if (pa != pb) {
        return pa ? -1 : 1;
    }
    c = strcasecmp(a->product, b->product);
    if (c != 0) {
        return c;
    }
    const bool ma = (a->module[0] != '\0');
    const bool mb = (b->module[0] != '\0');
    if (ma != mb) {
        return ma ? -1 : 1;
    }
    return strcasecmp(a->module, b->module);
}

/* 插入排序：条目最多 FW_STORE_MAX 条，稳定、无额外内存，比 qsort 更省事 */
static void sort_items(fw_item_t *v, int n)
{
    for (int i = 1; i < n; i++) {
        fw_item_t key = v[i];
        int j = i - 1;
        while (j >= 0 && item_cmp(&v[j], &key) > 0) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = key;
    }
}

/* 排序已经把"该留的那条"排到前面，所以这里只要判断"前面是否已有应该胜出的同类"。
 *
 * 同产品同文件名还要再看模块目录：
 *   colorscaping/iotm/X.bin 与 colorscaping/scm/X.bin 文件名撞了也**都留着**，
 *   让 fw_catalog 按模块认领 —— 一刀切掉一条会变成"清单有、本地缺"。 */
static void dedupe_items(fw_item_t *v, int n, int *out_n)
{
    int out = 0;

    for (int i = 0; i < n; i++) {
        bool dup = false;
        for (int k = 0; k < out; k++) {
            if (strcasecmp(v[k].name, v[i].name) != 0) {
                continue;
            }
            if (v[i].product[0] == '\0') {
                dup = true;             /* 散落副本（卡根/旧目录）：让位给产品目录里的 */
                break;
            }
            if (strcasecmp(v[k].product, v[i].product) != 0) {
                continue;               /* 不同产品：是两个固件 */
            }
            if (strcasecmp(v[k].module, v[i].module) == 0) {
                dup = true;             /* 同产品同模块同文件名：重复了 */
                break;
            }
        }
        if (dup) {
            continue;
        }
        if (out != i) {
            v[out] = v[i];
        }
        out++;
    }
    *out_n = out;
}

int fw_store_sort_pick(fw_item_t *v, int n)
{
    if (v == NULL || n <= 0) {
        return 0;
    }
    sort_items(v, n);

    int out = 0;
    dedupe_items(v, n, &out);
    return out;
}

static bool name_is_module(const char *name, const char *module);

static bool prefix_is(const char *name, const char *pre)
{
    return strncasecmp(name, pre, strlen(pre)) == 0;
}

/* 模块名归一。清单里 panel 模块的 key 叫 `ctrl_panel`，卡上目录和界面选的是
 * `panel`，两者是同一个东西 —— 不归一就会出现"清单里有、一条都没筛出来"
 * （fwget panel → 共 0 条）和"明明有同版本还重复下载"两个问题。
 * 其他名字原样返回，比较时大小写不敏感。 */
static const char *module_norm(const char *m)
{
    return (strcasecmp(m, "ctrl_panel") == 0) ? "panel" : m;
}

/* 目录名 / 清单 key 算不算这个模块。DCM 则是一个家族（dcm / dcm2 / dcm2_cct）。 */
static bool dir_is_module(const char *dir, const char *module)
{
    const char *d = module_norm(dir);
    const char *m = module_norm(module);

    if (strcasecmp(d, m) == 0) {
        return true;
    }
    if (strcasecmp(m, "dcm") == 0) {
        return (strncasecmp(d, "dcm", 3) == 0);
    }
    return false;
}

bool fw_store_module_eq(const char *name, const char *module)
{
    if (name == NULL || module == NULL || name[0] == '\0' || module[0] == '\0') {
        return false;
    }
    return dir_is_module(name, module);
}

/* 文件名前缀算不算这个模块。同一个模块在不同产品/不同命名习惯下前缀不止一个：
 *   DCM  -> DCM / RGBWW（colorscaping） / CCT（双色温变体）
 *   PANEL-> PANEL / CTRL_PANEL
 */
bool fw_store_name_is_module(const char *name, const char *module)
{
    return name_is_module(name, module);
}

static bool name_is_module(const char *name, const char *module)
{
    const char *m = module_norm(module);

    if (prefix_is(name, m)) {
        return true;
    }
    if (strcasecmp(m, "dcm") == 0) {
        return prefix_is(name, "DCM") || prefix_is(name, "RGBWW") || prefix_is(name, "CCT");
    }
    if (strcasecmp(m, "panel") == 0) {
        return prefix_is(name, "CTRL_PANEL");
    }
    return false;
}

int fw_store_module_score(const fw_item_t *it, const char *module)
{
    if (it == NULL || module == NULL || module[0] == '\0') {
        return 0;
    }
    if (it->module[0] != '\0' && dir_is_module(it->module, module)) {
        return 2;
    }
    return name_is_module(it->name, module) ? 1 : 0;
}
