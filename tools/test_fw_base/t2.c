#include "fw_manifest.h"
#include <stdio.h>
#include <string.h>

static const char *JSON =
"{"
"  \"colorscaping\": {"
"    \"iotm\": {\"type\":\"iotm\",\"description\":\"IOTM\",\"version\":\"01.04.0196\","
"      \"link\":\"colorscapingfirmware.s3.amazonaws.com/IOTM-01-04-0196.bin\","
"      \"md5\":\"DB854AB135B7A46F269B7348BE293510\"},"
"    \"scm\": {\"type\":\"scm\",\"description\":\"SCM\",\"version\":\"07.73.0000\","
"      \"link\":\"colorscapingfirmware.s3.amazonaws.com/SCM-07-73-0000.bin\","
"      \"md5\":\"BC5B41A73AA2F601FC5247378B4999D1\"},"
"    \"dcm\": {\"version\":\"05.78.0000\",\"type\":\"dcm\",\"description\":\"RGBWW\","
"      \"link\":\"colorscapingfirmware.s3.amazonaws.com/RGBWW-05-78-0000.bin\","
"      \"md5\":\"C2EE3B84BB1D1203FCFF879A6085296C\"},"
"    \"dmx\": {\"type\":\"dmx\",\"description\":\"DMX\",\"version\":\"01.30.0000\","
"      \"link\":\"x/DMX-01-30-0000.bin\",\"md5\":\"3A188DA1513CCFE1F5F9334BA0B60402\"},"
"    \"elv\": {\"version\":\"05.84.0000\",\"type\":\"elv\",\"description\":\"ELV\","
"      \"link\":\"x/ELV-05-84-0000.bin\",\"md5\":\"D367142E063A5F6B1834BF6966D7F533\"},"
"    \"ctrl_panel\": {\"version\":\"05.23.0000\",\"type\":\"ctrl_panel\",\"description\":\"CTRL_PANEL\","
"      \"link\":\"x/CTRL-05-23-0000.bin\",\"md5\":\"83C328ADA53A4BA522F827FDD3EA5A84\"}"
"  }"
"}";

static int fails = 0;
static void ck(const char *what, int cond) { if (!cond) fails++; printf("%-6s %s\n", cond ? "PASS" : "FAIL", what); }

int main(void)
{
    fw_mf_item_t v[FW_MF_MAX];
    int n = 0;
    esp_err_t e = fw_manifest_parse(JSON, v, FW_MF_MAX, &n);

    ck("解析成功", e == ESP_OK);
    ck("条目数 = 6", n == 6);
    fw_manifest_log(v, n);

    const fw_mf_item_t *iotm = fw_manifest_find(v, n, "colorscaping", "iotm");
    ck("找到 iotm", iotm != NULL);
    if (iotm) {
        ck("iotm.version", strcmp(iotm->version, "01.04.0196") == 0);
        ck("iotm.desc", strcmp(iotm->desc, "IOTM") == 0);
        ck("iotm.md5 小写化", strcmp(iotm->md5, "db854ab135b7a46f269b7348be293510") == 0);
    }
    const fw_mf_item_t *dcm = fw_manifest_find(v, n, "colorscaping", "dcm");
    ck("dcm.description=RGBWW", dcm && strcmp(dcm->desc, "RGBWW") == 0);
    ck("dcm.version", dcm && strcmp(dcm->version, "05.78.0000") == 0);
    ck("ctrl_panel 存在", fw_manifest_find(v, n, "colorscaping", "ctrl_panel") != NULL);
    ck("不存在的产品返回 NULL", fw_manifest_find(v, n, "ventrix", "iotm") == NULL);

    printf("\n-- 版本比较 --\n");
    ck("01.04.0196 < 01.04.0200", fw_ver_cmp("01.04.0196", "01.04.0200") < 0);
    ck("01.04.0200 > 01.04.0196", fw_ver_cmp("01.04.0200", "01.04.0196") > 0);
    ck("01.04.0196 == 01.04.0196", fw_ver_cmp("01.04.0196", "01.04.0196") == 0);
    ck("07.73 == 07.73.0000", fw_ver_cmp("07.73", "07.73.0000") == 0);
    ck("01.04 < 01.04.0001", fw_ver_cmp("01.04", "01.04.0001") < 0);
    ck("02.00 > 01.99", fw_ver_cmp("02.00", "01.99") > 0);
    ck("数值比较而非字符串(9<10)", fw_ver_cmp("01.00.0009", "01.00.0010") < 0);
    ck("段数不同也能比(1.0 < 1.0.0.1)", fw_ver_cmp("1.0", "1.0.0.1") < 0);

    printf("\n-- Module 映射 --\n");
    ck("iotm -> IOTM", fw_manifest_ota_module("iotm") && !strcmp(fw_manifest_ota_module("iotm"), "IOTM"));
    ck("dcm -> DCM", fw_manifest_ota_module("dcm") && !strcmp(fw_manifest_ota_module("dcm"), "DCM"));
    ck("dmx -> NULL（待确认）", fw_manifest_ota_module("dmx") == NULL);
    ck("elv -> NULL", fw_manifest_ota_module("elv") == NULL);
    ck("ctrl_panel -> NULL", fw_manifest_ota_module("ctrl_panel") == NULL);

    printf("\n-- 清单条目 -> 本地文件名 --\n");
    {
        char fn[56];

        fw_mf_file_name(iotm, fn, sizeof(fn));
        ck("link basename", !strcmp(fn, "IOTM-01-04-0196.bin"));
        fw_mf_file_name(dcm, fn, sizeof(fn));
        ck("link basename（RGBWW）", !strcmp(fn, "RGBWW-05-78-0000.bin"));

        /* 没有 link 时按 <DESC>-<VV-VV-VVVV>.bin 推 */
        fw_mf_item_t bare;
        memset(&bare, 0, sizeof(bare));
        strcpy(bare.desc, "ctrl_panel");
        strcpy(bare.module, "ctrl_panel");
        strcpy(bare.version, "05.23.0000");
        fw_mf_file_name(&bare, fn, sizeof(fn));
        ck("无 link 按约定拼（desc 大写 + 点换横）",
           !strcmp(fn, "CTRL_PANEL-05-23-0000.bin"));

        strcpy(bare.desc, "");
        fw_mf_file_name(&bare, fn, sizeof(fn));
        ck("desc 为空时退回 module", !strcmp(fn, "CTRL_PANEL-05-23-0000.bin"));

        fw_mf_file_name(NULL, fn, sizeof(fn));
        ck("NULL 不崩且输出空串", fn[0] == '\0');

        /* 截断：cap 小于全长时必须是合法 C 串 */
        char tiny[12];
        fw_mf_file_name(iotm, tiny, sizeof(tiny));
        ck("超长截断仍是 C 串", strlen(tiny) == sizeof(tiny) - 1);
    }

    printf("\n-- 真实 unifiedfirmwares.json 的两种意外形状 --\n");
    {
        /* 1) gen2fan / gen3fan：产品下面**直接是字段**，没有模块这一层，
         *    还夹着 remotes 数组和 nd_remote 对象；
         * 2) ventrix：dcm 与 dcm2 两个 key 的 type 都是 "dcm"，靠 sub_type 和
         *    版本区分，必须都解析出来。 */
        static const char *REAL =
            "{"
            "\"gen2fan\":{\"version\":\"01.03.0028\","
            "  \"link\":\"windermier-firmware.s3.amazonaws.com/AppMK3166_V0028.bin\","
            "  \"md5\":\"84B192D11B890F84A90CF0D5103040CA\"},"
            "\"gen3fan\":{\"version\":\"02.00.0043\",\"link\":\"x/Gen3Fan-V0243.bin\","
            "  \"md5\":\"CF5D7A4D06D4D7FC6E6E4CB18E9D4142\","
            "  \"remotes\":[{\"hardwareVersion\":\"02.01\",\"firmwareVersion\":\"01.13\","
            "                \"url\":\"x/BLE/remote.bin\"},"
            "               {\"hardwareVersion\":\"04.01\",\"firmwareVersion\":\"01.13\","
            "                \"url\":\"x/BLE/remote.bin\"}],"
            "  \"nd_remote\":{\"firmwareVersion\":\"01.01\",\"url\":\"x/BLE/nd.zip\","
            "                \"md5\":\"DF90AAD9DE1B3127EBEE2497D15A5D30\"}},"
            "\"ventrix\":{"
            "  \"dcm\":{\"version\":\"03.72.0000\",\"sub_type\":4,\"type\":\"dcm\","
            "    \"description\":\"DCM-Dimmable\","
            "    \"link\":\"strut-firmware.s3.us-east-2.amazonaws.com/DCM-03-72-0000.bin\","
            "    \"md5\":\"3F14C2D2ED6160251F2564E351F42FCD\",\"x\":{\"a\":[1,2]}},"
            "  \"dcm2\":{\"sub_type\":4,\"type\":\"dcm\",\"description\":\"DCM2\","
            "    \"version\":\"05.02.0000\","
            "    \"link\":\"strut-firmware.s3.us-east-2.amazonaws.com/DCM-05-02-0000.bin\","
            "    \"md5\":\"D61D6C20969DA83BF34FAAB554DA3260\"},"
            "  \"iotm\":{\"sub_type\":0,\"type\":\"iotm\",\"description\":\"IOTM\","
            "    \"version\":\"01.04.0196\","
            "    \"link\":\"strut-firmware.s3.us-east-2.amazonaws.com/IOTM-01-04-0196.bin\","
            "    \"md5\":\"DB854AB135B7A46F269B7348BE293510\"}},"
            "\"colorscaping\":{\"iotm\":{\"type\":\"iotm\",\"description\":\"IOTM\","
            "  \"version\":\"01.04.0196\","
            "  \"link\":\"colorscapingfirmware.s3.amazonaws.com/IOTM-01-04-0196.bin\","
            "  \"md5\":\"DB854AB135B7A46F269B7348BE293510\"}}"
            "}";

        fw_mf_item_t r[FW_MF_MAX];
        int rn = 0;
        esp_err_t e2 = fw_manifest_parse(REAL, r, FW_MF_MAX, &rn);

        ck("整体解析成功", e2 == ESP_OK);
        /* ventrix 3 条 + colorscaping 1 条；gen2fan / gen3fan 等平坦结构产品
         * 不在支持范围，跳过且不合成条目。 */
        ck("条目数 = 4（ventrix 3 + colorscaping 1）", rn == 4);
        ck("flat 产品没把后面的产品吞掉",
           fw_manifest_find(r, rn, "colorscaping", "iotm") != NULL);
        ck("gen3fan 未适配，不合成 wachome 条目",
           fw_manifest_find(r, rn, "gen3fan", "iotm") == NULL &&
           fw_manifest_find(r, rn, "wachome", "iotm") == NULL);

        const fw_mf_item_t *vd = fw_manifest_find(r, rn, "ventrix", "dcm");
        const fw_mf_item_t *vd2 = fw_manifest_find(r, rn, "ventrix", "dcm2");
        ck("ventrix.dcm 在", vd != NULL);
        ck("ventrix.dcm2 在（key 不是 type）", vd2 != NULL);
        ck("dcm.version=03.72.0000", vd && !strcmp(vd->version, "03.72.0000"));
        ck("dcm2.version=05.02.0000", vd2 && !strcmp(vd2->version, "05.02.0000"));
        ck("两者 type 都是 dcm", vd && vd2 && !strcmp(vd->type, "dcm") && !strcmp(vd2->type, "dcm"));
        ck("dcm.sub_type=4", vd && vd->sub_type == 4);
        ck("iotm.sub_type=0", fw_manifest_find(r, rn, "ventrix", "iotm")->sub_type == 0);

        char fn[56];
        fw_mf_file_name(vd2, fn, sizeof(fn));
        ck("dcm2 文件名取 link 而不是 DCM2-*", !strcmp(fn, "DCM-05-02-0000.bin"));
        ck("dcm2 走 DCM 头", fw_manifest_ota_module(vd2->type) &&
                             !strcmp(fw_manifest_ota_module(vd2->type), "DCM"));

        /* WAC Home：清单外层 key 是 sls，产品 key 归一为 wachome */
        static const char *SLS_JSON =
            "{\"sls\":{"
            "\"sls_gateway_host\":{\"type\":\"sls_gateway_host\","
            "  \"version\":\"01.02.0029\",\"link\":\"x/SLS-GATEWAY-HOST-01-02-0029.bin\"},"
            "\"sls_gateway_linux\":{\"type\":\"sls_gateway_linux\","
            "  \"version\":\"02.01.0001\",\"link\":\"x/SLS-GATEWAY-LINUX-02-01-0001.jffs2\"}}}";
        fw_mf_item_t s2[FW_MF_MAX];
        int sn = 0;
        ck("sls 解析成功", fw_manifest_parse(SLS_JSON, s2, FW_MF_MAX, &sn) == ESP_OK);
        const fw_mf_item_t *sh = fw_manifest_find(s2, sn, "sls", "sls_gateway_host");
        const fw_mf_item_t *sl = fw_manifest_find(s2, sn, "wachome", "sls_gateway_linux");
        ck("sls_gateway_host 归一到 wachome", sh != NULL && !strcmp(sh->product, "wachome"));
        ck("sls_gateway_linux 可用 wachome / sls 找到", sl != NULL && !strcmp(sl->version, "02.01.0001"));
    }

    printf("\n-- 文件名 -> 版本（升级后回读比对用） --\n");
    {
        char v[16];

        ck("IOTM-01-04-0196.bin",
           fw_ver_from_name("IOTM-01-04-0196.bin", v, sizeof(v)) &&
           !strcmp(v, "01.04.0196"));
        ck("RGBWW-05-78-0000.bin",
           fw_ver_from_name("RGBWW-05-78-0000.bin", v, sizeof(v)) &&
           !strcmp(v, "05.78.0000"));
        ck("CTRL_PANEL-05-23-0000.bin",
           fw_ver_from_name("CTRL_PANEL-05-23-0000.bin", v, sizeof(v)) &&
           !strcmp(v, "05.23.0000"));
        ck("没有版本号的文件 -> false",
           !fw_ver_from_name("firmware.bin", v, sizeof(v)));
        ck("只有两组数字 -> false",
           !fw_ver_from_name("SCM-07-73.bin", v, sizeof(v)));
        ck("长数字组（日期）被跳过",
           fw_ver_from_name("IOTM-20261209-01-04-0196.bin", v, sizeof(v)) &&
           !strcmp(v, "01.04.0196"));
        ck("jffs2 扩展名里的 2 不算版本段",
           fw_ver_from_name("SLS-GATEWAY-LINUX-02-01-0001.jffs2", v, sizeof(v)) &&
           !strcmp(v, "02.01.0001"));
        ck("SLS host 包",
           fw_ver_from_name("SLS-GATEWAY-HOST-01-02-0029.bin", v, sizeof(v)) &&
           !strcmp(v, "01.02.0029"));

        unsigned t[4] = {9, 9, 9, 9};
        ck("01.04.0196 -> 1,4,0,196",
           fw_ver_to_tuple("01.04.0196", t) &&
           t[0] == 1 && t[1] == 4 && t[2] == 0 && t[3] == 196);
        ck("03.43 -> 3,43,0,0",
           fw_ver_to_tuple("03.43", t) && t[0] == 3 && t[1] == 43 &&
           t[2] == 0 && t[3] == 0);
        ck("07.73.0000 -> 7,73,0,0",
           fw_ver_to_tuple("07.73.0000", t) && t[0] == 7 && t[1] == 73 &&
           t[2] == 0 && t[3] == 0);
        ck("四段写法与设备字节同构",
           fw_ver_to_tuple("01.04.00.0196", t) &&
           t[0] == 1 && t[1] == 4 && t[2] == 0 && t[3] == 196);
        ck("少于两段 -> false", !fw_ver_to_tuple("12", t));
    }

    printf("\n-- link -> 完整 URL（下载用） --\n");
    {
        char u[192];

        ck("无 scheme 补 https",
           fw_link_to_url("colorscapingfirmware.s3.amazonaws.com/IOTM-01-04-0196.bin",
                          u, sizeof(u)) &&
           !strcmp(u, "https://colorscapingfirmware.s3.amazonaws.com/IOTM-01-04-0196.bin"));

        ck("已有 https 原样",
           fw_link_to_url("https://a.b/c.bin", u, sizeof(u)) &&
           !strcmp(u, "https://a.b/c.bin"));

        ck("已有 http 不升级成 https",
           fw_link_to_url("http://a.b/c.bin", u, sizeof(u)) &&
           !strcmp(u, "http://a.b/c.bin"));

        ck("前后空白会被去掉",
           fw_link_to_url("  a.b/c.bin \r\n", u, sizeof(u)) &&
           !strcmp(u, "https://a.b/c.bin"));

        ck("空串 -> false", !fw_link_to_url("", u, sizeof(u)));
        ck("过长 -> false",
           !fw_link_to_url("a.b/" , u, 4));   /* cap 太小 */
    }

    printf("\n-- 容错 --\n");
    int n2 = 0;
    ck("空对象 = 0 条", fw_manifest_parse("{}", v, FW_MF_MAX, &n2) == ESP_OK && n2 == 0);
    ck("非 JSON 报错", fw_manifest_parse("hello", v, FW_MF_MAX, &n2) != ESP_OK);
    ck("缺 version 的条目被跳过",
       fw_manifest_parse("{\"p\":{\"m\":{\"type\":\"m\",\"md5\":\"aa\"}}}", v, FW_MF_MAX, &n2) == ESP_OK && n2 == 0);

    printf("\n%s\n", fails ? "有失败" : "全部通过");
    return fails ? 1 : 0;
}
