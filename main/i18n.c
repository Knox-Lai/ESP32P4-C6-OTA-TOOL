/**
 * @file  i18n.c
 * @brief 中英文案表 + 语言持久化 + 字体选择
 *
 * 表是 [I18N_STR_MAX][2]，第一列英文、第二列中文，顺序必须与 i18n.h 里
 * 的枚举逐项对应。加一条文案的做法：i18n.h 枚举里插一行 → 这里插一行，
 * 位置保持一致（编译期有 "excess elements in array initializer" 兜底）。
 *
 * 中文字库是子集：只包含这些字符串里出现过的汉字（见 tools/fontgen）。
 * 所以**改文案后必须重跑 gen_fonts.py 重新生成字库**，否则新加的字会显示成方块。
 */
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"        /* nvs_open / nvs_get_u8 / nvs_set_u8 / nvs_commit */

#include "i18n.h"

static const char *TAG = "i18n";

#define NVS_NS   "ui"
#define NVS_KEY  "lang"

static ui_lang_t s_lang = LANG_EN;

/* clang-format off */
/* 尺寸由初始化列表**自动推导**，下面再用 _Static_assert 和枚举数量对齐：
 * 写成 [I18N_STR_MAX][2] 时，少写一条只会静默补 NULL（运行时 i18n_t 返回
 * NULL 再被 lv_label_set_text 接住就崩），编译器一声不响。 */
static const char *const k_str[][2] = {
/*                        English                                    中文 */
/* S_BACK            */ { "< Back",                                  "< 返回" },
/* S_DEV_COUNT       */ { "%d device%s",                              "%d 台设备" },
/* S_NO_LINK_HINT    */ { "No link.  Plug the Ethernet cable into the tool.",
                                                                        "网络未连接，请把网线插入本机。" },
/* S_NO_DEVICE_HINT  */ { "No device yet.  Connect a device or run ota_sim.py on the PC.",
                                                                        "暂无设备。请接入设备，或在电脑上运行 ota_sim.py。" },
/* S_UNKNOWN_HOST    */ { "Unknown host",                            "未知主机" },
/* S_LEASES_ONLY     */ { "IP assigned, no discovery reply",          "仅分配到 IP，未应答发现" },
/* S_NO_DEVICE       */ { "No device",                                "暂无设备" },
/* S_UNKNOWN         */ { "Unknown",                                  "未知" },
/* S_DEVICE_GONE     */ { "Device gone",                              "设备已离线" },
/* S_LINK_UP         */ { "UP",                                       "已连接" },
/* S_LINK_DOWN       */ { "DOWN",                                     "未连接" },

/* A_DEVICES         */ { "Devices",                                  "设备" },
/* A_UPGRADE         */ { "Upgrade",                                  "升级" },
/* A_INFO            */ { "Info",                                     "信息" },
/* A_SETTINGS        */ { "Settings",                                 "设置" },

/* H_NETWORK         */ { "ETHERNET",                                 "以太网" },
/* H_LINK            */ { "LINK",                                     "链路" },
/* H_DHCP_LEASE      */ { "ASSIGNED IP",                              "已分配 IP" },
/* H_FREE_HEAP       */ { "FREE HEAP",                                "空闲内存" },
/* H_LAST_SESSION    */ { "LAST SESSION",                             "上次升级" },
/* H_NO_SESSION      */ { "no session yet",                           "尚未开始" },
/* H_TAGLINE         */ { "Ethernet + Wi-Fi",                        "以太网 + WiFi" },

/* D_TITLE           */ { "Devices",                                  "设备" },
/* D_FW              */ { "fw %u.%u.%u.%u",                           "固件 %u.%u.%u.%u" },
/* D_FW_NONE         */ { "fw -",                                     "固件 -" },

/* DT_TITLE          */ { "Device",                                   "设备详情" },
/* DT_MODEL          */ { "MODEL",                                    "型号" },
/* DT_IP             */ { "IP",                                       "IP 地址" },
/* DT_FIRMWARE       */ { "FIRMWARE",                                 "固件版本" },
/* DT_HARDWARE       */ { "HARDWARE",                                 "硬件版本" },
/* DT_FLASH          */ { "FLASH",                                    "闪存容量" },
/* DT_CAPS           */ { "CAPS",                                     "功能位" },
/* DT_UID            */ { "UID",                                      "唯一 ID" },
/* DT_HOST           */ { "HOST",                                     "主机名" },
/* DT_MAC            */ { "MAC",                                      "MAC 地址" },
/* DT_UPGRADE_THIS   */ { "Upgrade this device",                      "升级此设备" },

/* U_TITLE           */ { "Upgrade",                                  "升级" },
/* U_SELECT_DEVICE   */ { "SELECT DEVICE",                            "选择设备" },
/* U_START           */ { "Start upgrade",                            "开始升级" },
/* U_READY           */ { "READY",                                    "就绪" },
/* U_SELECT_HINT     */ { "select a device, then start",              "请先选择设备，再开始升级" },
/* U_SUCCESS_HINT    */ { "device is running the new firmware",       "设备已运行新固件" },
/* U_ERR_FMT         */ { "error 0x%02x  (see serial log)",           "错误码 0x%02x（详见串口日志）" },

/* I_TITLE           */ { "Info",                                     "信息" },
/* I_NETWORK         */ { "NETWORK",                                  "网络" },
/* I_ADDRESS         */ { "ADDRESS",                                  "本机地址" },
/* I_NETMASK         */ { "NETMASK",                                  "子网掩码" },
/* I_GATEWAY         */ { "GATEWAY",                                  "网关" },
/* I_LINK            */ { "LINK",                                     "链路" },
/* I_LEASE           */ { "ASSIGNED IP",                              "已分配 IP" },
/* I_SYSTEM          */ { "SYSTEM",                                   "系统" },
/* I_RAM             */ { "INTERNAL RAM",                             "内部 RAM 占用" },
/* I_RAM_USED_FMT    */ { "used %u",                                   "已用 %u" },
/* I_RAM_SYS_FMT     */ { "sys %u",                                    "系统 %u" },
/* I_RAM_FREE_FMT    */ { "free %u",                                   "空闲 %u" },
/* I_RAM_TOTAL_FMT   */ { "of %u KB",                                  "共 %u KB" },
/* I_PSRAM           */ { "PSRAM",                                    "PSRAM" },
/* I_PSRAM_FMT       */ { "used %u MB / %u MB",                       "已用 %u MB / 共 %u MB" },
/* I_FLASH           */ { "FLASH",                                    "闪存容量" },
/* I_MIN_HEAP        */ { "LOWEST FREE RAM",                          "历史最低空闲" },
/* I_UPTIME          */ { "UPTIME",                                   "运行时间" },
/* I_DEVICES         */ { "DEVICES",                                  "设备数" },
/* I_OTA_STATE       */ { "OTA STATE",                                "升级状态" },

/* ST_IDLE           */ { "IDLE",                                     "空闲" },
/* ST_CONNECT        */ { "CONNECT",                                  "连接中" },
/* ST_HANDSHAKE      */ { "HANDSHAKE",                                "握手中" },
/* ST_STREAMING      */ { "STREAMING",                                "传输中" },
/* ST_VERIFYING      */ { "VERIFYING",                                "校验中" },
/* ST_REBOOTING      */ { "REBOOTING",                                "重启中" },
/* ST_WAIT_ONLINE    */ { "WAIT ONLINE",                              "等待上线" },
/* ST_SUCCESS        */ { "SUCCESS",                                  "成功" },
/* ST_FAILED         */ { "FAILED",                                   "失败" },

/* SET_TITLE         */ { "Settings",                                 "设置" },
/* SET_DISPLAY       */ { "DISPLAY",                                  "显示" },
/* SET_BRIGHTNESS    */ { "BRIGHTNESS",                               "亮度" },
/* SET_GENERAL       */ { "GENERAL",                                  "通用" },
/* SET_LANGUAGE      */ { "LANGUAGE",                                 "语言" },
/* SET_LANG_ZH       */ { "Simplified Chinese",                       "简体中文" },
/* SET_LANG_EN       */ { "English",                                  "English" },
/* SET_ABOUT         */ { "ABOUT",                                    "关于" },
/* SET_ABOUT_HINT    */ { "Serial console: type help for commands.   Swipe from the left third of the screen to go back.",
                                                                        "串口控制台输入 help 查看命令。在屏幕左侧三分之一区域内横滑可返回上一页。" },

/* H_SYS_STATUS      */ { "SYSTEM",                                   "系统状态" },
/* H_CPU             */ { "CPU",                                      "CPU" },
/* H_MEM             */ { "INTERNAL RAM",                              "内部 RAM" },
/* H_TF              */ { "TF CARD",                                  "TF 卡" },
/* H_TF_NONE         */ { "not inserted",                             "未插入" },

/* SET_NETWORK       */ { "NETWORK",                                  "网络" },
/* W_WIFI            */ { "WiFi",                                     "WiFi" },
/* W_AVAILABLE       */ { "AVAILABLE NETWORKS",                       "可用网络" },
/* W_ON              */ { "On",                                       "开启" },
/* W_OFF             */ { "Off",                                      "关闭" },
/* W_SCANNING        */ { "Scanning...",                              "扫描中…" },
/* W_CONNECTING      */ { "Connecting...",                            "连接中…" },
/* W_CONNECTED       */ { "Connected",                                "已连接" },
/* W_NOT_CONNECTED   */ { "Not connected",                            "未连接" },
/* W_FAILED          */ { "Failed",                                   "连接失败" },
/* W_UNAVAILABLE     */ { "Unavailable",                              "不可用" },
/* W_OPEN            */ { "Open",                                     "开放网络" },
/* W_PASSWORD        */ { "PASSWORD",                                 "密码" },
/* W_CONNECT         */ { "Connect",                                  "连接" },
/* W_CANCEL          */ { "Cancel",                                   "取消" },
/* W_DISCONNECT      */ { "Disconnect",                               "断开" },
/* W_FORGET          */ { "Forget",                                   "忘记" },
/* W_HINT            */ { "Tap a network to connect.  Saved networks reconnect at power-on.   Wi-Fi is the uplink for firmware downloads; the Ethernet port keeps running its own DHCP server.",
                                                                        "点击网络名称连接；已保存的网络开机会自动重连。WiFi 用于从服务器下载固件，网口上的 DHCP 服务不受影响。" },
/* W_NO_AP           */ { "No network found.  Scan again.",            "未发现网络，请重新扫描。" },
/* W_SAVED           */ { "saved",                                    "已保存" },
/* W_SCAN            */ { "Scan",                                     "扫描" },
/* W_KNOWN           */ { "KNOWN NETWORKS",                           "已知网络" },
/* W_OTHER           */ { "OTHER NETWORKS",                           "其他网络" },
/* W_RETRYING        */ { "Retrying...",                              "正在重试…" },

/* 桌面右侧"设备"卡片：大字只数「已识别且在线」的 OTA 设备 */
/* H_DEVICES         */ { "DEVICES",                                  "设备" },
/* H_DEV_ONLINE      */ { "ONLINE",                                   "在线" },
/* H_DEV_OFFLINE_FMT */ { "%u offline",                               "%u 台离线" },

/* ---- WiFi 失败原因（net_wifi_err_t → 界面文案，追加在末尾） ----
 * 目标是把"failed"换成用户能据此动手的一句话。文案长度要能塞进
 * WiFi 子页那条 712 px 的状态行（16 px 字号约 40 个汉字位），
 * 所以不写"请检查密码是否输入正确"这种长句，只留结论。 */
/* W_ERR_PASSWORD    */ { "Wrong password",                            "密码错误" },
/* W_ERR_NO_AP       */ { "Network not found",                          "找不到该 AP" },
/* W_ERR_REJECTED    */ { "AP refused",                                 "AP 拒绝连接" },
/* W_ERR_TIMEOUT     */ { "Timed out",                                  "连接超时" },
/* W_ERR_LINK_LOST   */ { "Connection lost",                            "连接中断" },
/* W_RETRY_REASON_FMT*/ { "%s, retrying...",                            "%s，正在重试…" },
/* W_ERR_STOPPED_FMT */ { "%s, stopped retrying",                       "%s，已停止重试" },

/* 长按已知网络 → 确认删除（框里再显示 SSID，所以标题只说"忘记网络"） */
/* W_FORGET_TITLE    */ { "Forget network",                            "忘记网络" },

/* ---- 设置 → 关于 → 本机固件升级 ---- */
/* AB_DEVICE         */ { "DEVICE",                                     "设备信息" },
/* AB_VERSION        */ { "current version",                            "当前版本" },
/* AB_PRODUCT        */ { "product",                                    "产品名称" },
/* AB_SELF_OTA       */ { "LOCAL UPDATE",                               "本机固件升级" },
/* AB_AP_SSID        */ { "hotspot",                                    "无线热点" },
/* AB_AP_PASS        */ { "password",                                   "热点密码" },
/* AB_AP_URL         */ { "web page",                                   "网页地址" },
/* AB_ST_STARTING    */ { "starting hotspot...",                        "正在启动热点…" },
/* AB_ST_WAIT        */ { "waiting for phone...",                       "等待手机连接…" },
/* AB_ST_UPLOAD      */ { "receiving firmware...",                      "正在接收固件…" },
/* AB_ST_VERIFY      */ { "verifying image...",                         "正在校验固件…" },
/* AB_ST_DONE        */ { "done, rebooting...",                         "升级完成，正在重启…" },
/* AB_ST_FAIL        */ { "update failed",                              "升级失败" },
/* AB_ERR_AP         */ { "hotspot failed: WiFi unavailable",           "热点启动失败：WiFi 不可用" },
/* AB_ERR_HTTP       */ { "web server failed",                          "网页服务启动失败" },
/* AB_ERR_NO_PART    */ { "no OTA slot available",                      "没有可用的 OTA 分区" },
/* AB_ERR_BEGIN      */ { "cannot open OTA slot",                       "无法打开 OTA 分区" },
/* AB_ERR_WRITE      */ { "write failed, try again",                    "写入失败，请重试" },
/* AB_ERR_IMAGE      */ { "invalid image, not for this device",         "固件不匹配本机" },
/* AB_TIP            */ { "Join the hotspot, open the address above in a phone browser, pick the .bin file and upload. Do not power off during the update.",
                         "手机连上热点后，用浏览器打开上面的地址，选择 .bin 固件上传。升级过程中请勿断电。" },
/* W_UNNAMED         */ { "(no name)",                                  "(无名称)" },
};
/* clang-format on */

/* 条目数必须和 i18n.h 里的枚举一一对应。漏一条 → 编译期就报，
 * 而不是等到运行时 lv_label_set_text(NULL)。 */
_Static_assert(sizeof(k_str) / sizeof(k_str[0]) == I18N_STR_MAX,
               "i18n 表条目数与 i18n_str_t 不一致（加文案时漏了某一条）");
/* clang-format on */

void i18n_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "无语言记录，默认英文");
        return;
    }

    uint8_t v = 0;
    if (nvs_get_u8(h, NVS_KEY, &v) == ESP_OK && v <= (uint8_t)LANG_ZH) {
        s_lang = (ui_lang_t)v;
    }
    nvs_close(h);

    ESP_LOGI(TAG, "语言：%s", s_lang == LANG_ZH ? "中文" : "English");
}

ui_lang_t i18n_lang(void)
{
    return s_lang;
}

void i18n_set_mem(ui_lang_t lang)
{
    if (lang == LANG_EN || lang == LANG_ZH) {
        s_lang = lang;
    }
}

esp_err_t i18n_save(ui_lang_t lang)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "打开 NVS 失败，语言仅本次生效：%s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u8(h, NVS_KEY, (uint8_t)lang);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    ESP_LOGI(TAG, "语言已保存为 %s%s", lang == LANG_ZH ? "中文" : "English",
             err == ESP_OK ? "" : "（写入失败）");
    return err;
}

esp_err_t i18n_set(ui_lang_t lang)
{
    if (lang != LANG_EN && lang != LANG_ZH) {
        return ESP_ERR_INVALID_ARG;
    }
    if (lang == s_lang) {
        return ESP_OK;
    }
    s_lang = lang;
    return i18n_save(lang);
}

const char *i18n_t(i18n_str_t id)
{
    if ((int)id < 0 || id >= I18N_STR_MAX) {
        return "-";
    }
    return k_str[id][s_lang == LANG_ZH ? 1 : 0];
}

const lv_font_t *i18n_font(ui_txt_size_t size)
{
    if (s_lang == LANG_ZH) {
        switch (size) {
        case UI_TXT_LARGE: return &ui_font_zh_30;
        case UI_TXT_BASE:  return &ui_font_zh_22;
        default:           return &ui_font_zh_16;
        }
    }

    /* 英文：SF Pro Text Regular 子集（tools/fontgen 产出）。
     * 不用 LVGL 内置 Montserrat 的原因：字面更宽、笔画端点更圆，和设计稿
     * 的 iOS 观感差一截；换成 SF 之后中英两套都是"苹果风"，切语言时字形
     * 气质一致（只剩字号 14/20/28 与 16/22/30 的差别）。
     *
     * 用 Text 而不是 Display：苹果的分工是 20 px 以下 Text、以上 Display。
     * 本界面主力是 14 / 20 两档，Display 那版实测发虚发小，Text 的
     * x-height 更高、小字 hinting 更好。28 px 只有百分比在用，松一点无所谓。
     *
     * 注意这套字体**只有 ASCII**：没有 · ° • 这类符号，也没有 LV_SYMBOL_*。
     * 英文文案里出现任何非 ASCII 都会画成方框，改文案时只能写纯 ASCII。 */
    switch (size) {
    case UI_TXT_LARGE: return &ui_font_en_28;
    case UI_TXT_BASE:  return &ui_font_en_20;
    default:           return &ui_font_en_14;
    }
}

void i18n_dev_count(char *buf, size_t sz, int n)
{
    if (s_lang == LANG_ZH) {
        snprintf(buf, sz, i18n_t(S_DEV_COUNT), n);
    } else {
        snprintf(buf, sz, i18n_t(S_DEV_COUNT), n, n == 1 ? "" : "s");
    }
}
