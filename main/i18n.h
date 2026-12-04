/**
 * @file  i18n.h
 * @brief 界面文案与字体：中英双语切换
 *
 * 为什么要单独一层：
 *   LVGL 内置 Montserrat 只有拉丁字形，中文全部画成方块。要让界面出中文，
 *   必须自带一份中文字库（用 tools/fontgen 从 simhei.ttf 子集化生成）。
 *   而"换语言"实际是两件事同时发生 —— 文案换表 + 字体换文件，所以把
 *   这两件事绑在一个模块里，页面上只需要 i18n_t(id) 和 UI_F20 两个宏。
 *
 * 字体选择规则：
 *   英文 → LVGL 自带 Montserrat（字形更规整，体积为 0）
 *   中文 → 生成的 simhei 子集（含 ASCII，所以数字/IP/单位在中文下也能排）
 *
 * 语言选择存在 NVS（namespace "ui"，key "lang"），掉电保持。
 */
#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    LANG_EN = 0,
    LANG_ZH = 1,
} ui_lang_t;

/* ---------------- 文案 ID ----------------
 * 命名：A_ 应用名 / H_ 桌面 widget / D_ 设备页 / DT_ 详情页 /
 *       U_ 升级页 / I_ 信息页 / ST_ OTA 状态 / SET_ 设置页 / S_ 通用 */
typedef enum {
    /* 通用 */
    S_BACK = 0,
    S_DEV_COUNT,          /* "%d device(s)" */
    S_NO_LINK_HINT,       /* 网线没插 */
    S_NO_DEVICE_HINT,     /* 链路在但没有设备 */
    S_UNKNOWN_HOST,
    S_LEASES_ONLY,        /* 只有 DHCP 租约，没有发现应答 */
    S_NO_DEVICE,
    S_UNKNOWN,
    S_DEVICE_GONE,
    S_LINK_UP,
    S_LINK_DOWN,

    /* 应用名 */
    A_DEVICES,
    A_UPGRADE,
    A_INFO,
    A_SETTINGS,

    /* 桌面 */
    H_NETWORK,
    H_LINK,
    H_DHCP_LEASE,
    H_FREE_HEAP,
    H_LAST_SESSION,
    H_NO_SESSION,
    H_TAGLINE,            /* 浮条上的工具副标题 */

    /* 设备列表 */
    D_TITLE,
    D_FW,                 /* "fw %u.%u.%u.%u" */
    D_FW_NONE,

    /* 设备详情 */
    DT_TITLE,
    DT_MODEL,
    DT_IP,
    DT_FIRMWARE,
    DT_HARDWARE,
    DT_FLASH,
    DT_CAPS,
    DT_UID,
    DT_HOST,
    DT_MAC,
    DT_UPGRADE_THIS,

    /* 升级 */
    U_TITLE,
    U_SELECT_DEVICE,
    U_START,
    U_READY,
    U_SELECT_HINT,
    U_SUCCESS_HINT,
    U_ERR_FMT,            /* "error 0x%02x ..." */

    /* 信息 */
    I_TITLE,
    I_NETWORK,
    I_ADDRESS,
    I_NETMASK,
    I_GATEWAY,
    I_LINK,
    I_LEASE,
    I_SYSTEM,
    I_RAM,                /* 内部 RAM（配 768 KB 三段条） */
    /* 内部 RAM 条下方的分段说明：一段一个数，颜色由 ui_app 用 recolor 上，
     * 和条上三段一一对应，等于把图例直接写在数上。
     * 英文一律走 ASCII —— 英文字库是 SF Pro Text 的 0x20-0x7E 子集，
     * 没有 U+00B7（·），之前 "free %u · sys %u" 里那两个点会画成方框。 */
    I_RAM_USED_FMT,       /* "已用 %u"：堆已用，条上彩色段 */
    I_RAM_SYS_FMT,        /* "系统 %u"：静态段 + 启动预留，条上灰段 */
    I_RAM_FREE_FMT,       /* "空闲 %u"：堆空闲，条上留白 */
    I_RAM_TOTAL_FMT,      /* "共 %u KB" */
    I_PSRAM,
    I_PSRAM_FMT,          /* "已用 %u MB / 共 %u MB"：与 INTERNAL RAM 同为已用口径 */
    I_FLASH,              /* 本机 SPI Flash 容量 */
    I_MIN_HEAP,
    I_UPTIME,
    I_DEVICES,
    I_OTA_STATE,

    /* OTA 状态词 */
    ST_IDLE,
    ST_CONNECT,
    ST_HANDSHAKE,
    ST_STREAMING,
    ST_VERIFYING,
    ST_REBOOTING,
    ST_WAIT_ONLINE,
    ST_SUCCESS,
    ST_FAILED,

    /* 设置页 */
    SET_TITLE,
    SET_DISPLAY,          /* "显示"分组标题（当前已并入"通用"，先留着备用） */
    SET_BRIGHTNESS,       /* 亮度（行标题 / 子页标题共用） */
    SET_GENERAL,          /* "通用"分组标题 */
    SET_LANGUAGE,
    SET_LANG_ZH,
    SET_LANG_EN,
    SET_ABOUT,
    SET_ABOUT_HINT,

    /* 桌面"系统状态"卡（CPU 折线 / 内存 / TF 卡）
     * 追加在末尾而不是插进"桌面"那一段：枚举整体后移会让 i18n.c 的
     * 顺序表全部错位，而这些 ID 没有顺序上的意义。 */
    H_SYS_STATUS,
    H_CPU,
    H_MEM,
    H_TF,
    H_TF_NONE,

    /* 设置 → WiFi 子页（同样追加在末尾，避免整表错位）
     * 这些字符串里的汉字会被 gen_fonts.py 收进中文字库子集。 */
    SET_NETWORK,          /* "网络"分组标题 */
    W_WIFI,               /* 行标题 / 子页标题，内容就是 "WiFi" */
    W_AVAILABLE,          /* "可用网络"列表标题 */
    W_ON,
    W_OFF,
    W_SCANNING,
    W_CONNECTING,
    W_CONNECTED,
    W_NOT_CONNECTED,
    W_FAILED,
    W_UNAVAILABLE,
    W_OPEN,               /* 开放网络（无密码） */
    W_PASSWORD,
    W_CONNECT,
    W_CANCEL,
    W_DISCONNECT,
    W_FORGET,
    W_HINT,
    W_NO_AP,
    W_SAVED,              /* 已保存标记 */
    W_SCAN,               /* 扫描按钮 */
    W_KNOWN,              /* 列表分组"已知网络" */
    W_OTHER,              /* 列表分组"其他网络" */
    W_RETRYING,           /* 失败后自动重连中的提示 */

    /* 桌面右侧"设备"卡片（追加在末尾，保持前面的枚举不移位） */
    H_DEVICES,            /* 卡片标题 */
    H_DEV_ONLINE,         /* 大号数字下面的说明 */
    H_DEV_OFFLINE_FMT,    /* "N 台离线"（没有离线设备时整条隐藏） */

    /* WiFi 失败原因（对应 net_wifi_err_t，追加在末尾不打乱前面的索引）。
     * 只有 OTHER 才退回 W_FAILED 那句通用"连接失败"。 */
    W_ERR_PASSWORD,       /* 密码错（含四次握手超时） */
    W_ERR_NO_AP,          /* 找不到该 AP */
    W_ERR_REJECTED,       /* AP 拒绝连接 */
    W_ERR_TIMEOUT,        /* 驱动无响应，本地超时 */
    W_ERR_LINK_LOST,      /* 连上之后链路断开 */
    W_RETRY_REASON_FMT,   /* "%s，正在重试…" —— 保留原因，别退回一句 retrying */
    W_ERR_STOPPED_FMT,    /* "%s，已停止重试" —— 重连预算用尽（对应 net_wifi_retry_pending） */

    /* 忘记单个已知网络的确认框（长按列表行触发） */
    W_FORGET_TITLE,       /* "忘记网络" */

    /* 设置 → 关于 → 本机固件升级（ota_server）。
     * 追加在末尾：枚举前面任何一条移动都会让 i18n.c 的顺序表整体错位。 */
    AB_DEVICE,            /* 卡片标题"设备信息"（本机升级页没用到，留着给以后的设备页） */
    AB_VERSION,           /* "当前版本" —— 关于页最重要的一行 */
    AB_PRODUCT,           /* "产品名称"（右侧是 APP_NAME）；MAC 那行复用 DT_MAC */
    AB_SELF_OTA,          /* 卡片标题"本机固件升级" */
    AB_AP_SSID,           /* "无线热点" */
    AB_AP_PASS,           /* "热点密码" */
    AB_AP_URL,            /* "网页地址" */
    AB_ST_STARTING,       /* 正在启动热点… */
    AB_ST_WAIT,           /* 等待手机连接… */
    AB_ST_UPLOAD,         /* 正在接收固件… */
    AB_ST_VERIFY,         /* 正在校验固件… */
    AB_ST_DONE,           /* 升级完成，正在重启… */
    AB_ST_FAIL,           /* 升级失败 */
    AB_ERR_AP,            /* 热点起不来（WiFi 硬件不可用） */
    AB_ERR_HTTP,          /* 网页服务起不来 */
    AB_ERR_NO_PART,       /* 没有可用的 OTA 分区 */
    AB_ERR_BEGIN,         /* 无法打开 OTA 分区 */
    AB_ERR_WRITE,         /* 写入失败 */
    AB_ERR_IMAGE,         /* 镜像校验失败 */
    AB_TIP,               /* 底部操作提示（两行） */

    /* SSID 显示兜底：网络名是任意字节串，字库画不出来时折叠成 '?'，
     * 整串都画不出来或是空串时用这一条，别让界面留一片空白。 */
    W_UNNAMED,            /* "(no name)" / "(无名称)" */

    I18N_STR_MAX
} i18n_str_t;

/* ---------------- 字体 ---------------- */

/* 生成的中文字库（tools/fontgen/gen_fonts.py 产出，PingFang SC Regular 子集） */
extern const lv_font_t ui_font_zh_16;
extern const lv_font_t ui_font_zh_22;
extern const lv_font_t ui_font_zh_30;

/* 生成的英文字库（同上脚本产出，SF Pro Text Regular 的 ASCII 子集）。
 * 只含 0x20-0x7E，没有 ° • · 之类，也没有 LV_SYMBOL_* —— 英文文案已经
 * 清成纯 ASCII，图标全部走 ui_icon_*，这两类字形不需要。 */
extern const lv_font_t ui_font_en_14;
extern const lv_font_t ui_font_en_20;
extern const lv_font_t ui_font_en_28;

/* iconfont 子集：桌面 App 图标（40 px，字形已做视觉归一化）
 * 与状态栏/列表小图标（24 px） */
extern const lv_font_t ui_icon_40;
extern const lv_font_t ui_icon_24;

/**
 * 三档界面字号。中文和英文各取适合自己字面的号数：
 *   英文 SF Pro Text      14 / 20 / 28
 *   中文 PingFang SC Regular 16 / 22 / 30
 * 汉字的字面比拉丁小、笔画密，和拉丁用同一个 px 会显小，所以中文抬 2 px。
 */
typedef enum {
    UI_TXT_SMALL = 0,   /* 标签、副文字 */
    UI_TXT_BASE,        /* 行值、按钮文字 */
    UI_TXT_LARGE,       /* 大数值、进度百分比 */
} ui_txt_size_t;

#define UI_F_SMALL  i18n_font(UI_TXT_SMALL)
#define UI_F_BASE   i18n_font(UI_TXT_BASE)
#define UI_F_LARGE  i18n_font(UI_TXT_LARGE)

/* ---------------- 图标码位（iconfont.ttf 的 UTF-8 编码） ---------------- */
#define ICO_LINK        "\xEE\x98\xB1"   /* e631 网络接口（以太网口） */
#define ICO_DISCONNECT  "\xEE\x9F\xA1"   /* e7e1 disconnect  */
#define ICO_DEVICES     "\xEE\xAE\xB7"   /* ebb7 设备管理     */
#define ICO_UPLOAD      "\xEE\x9F\x99"   /* e7d9 cloud-upload（底部浮条的工具图标） */
#define ICO_UPGRADE     "\xEE\x9C\xA7"   /* e727 云端同步（云 + 向下箭头，桌面升级 App） */
#define ICO_INFO        "\xEE\x9A\x9E"   /* e69e information */
#define ICO_SETTINGS    "\xEE\xAE\x8D"   /* eb8d 设置        */
#define ICO_LANG        "\xEE\x99\x94"   /* e654 多语言（设置里的"语言"行） */
#define ICO_LANG_EN     "\xEE\xAF\xA0"   /* ebe0 英文        */
#define ICO_LANG_ZH     "\xEE\xAF\xA2"   /* ebe2 中文        */
#define ICO_BRIGHT      "\xEE\x9A\x9B"   /* e69b brightness1（太阳左半填充，24 px 下比空心的 e698 更有分量） */
#define ICO_WIFI        "\xEE\x9F\xA0"   /* e7e0 wifi（状态栏 / 设置里的 WiFi 行） */
#define ICO_LOCK        "\xF3\xB0\x83\x89"   /* f00c9 suoding（锁定，加密网络标记）
                                              * 注意是 4 字节 UTF-8：这个码位在**补充私有区**
                                              * （U+F00C9），超出 BMP，不在 e6xx-ecxx 那一段。
                                              * gen_fonts.py 里要单独 --range 0xF00C9 补进字库。 */

/* e6a1-e6a4：状态栏用的 4 档信号强度字形，由设计稿的 4 个 SVG
 * （design/icon/a-wifixinhaoqiangdu1..4.svg）生成，见 tools/fontgen/gen_fonts.py。
 *
 * 为什么不直接用下载来的 signal-1..4（e646-e649）：那些 SVG 确实分了层
 * （点亮部分彩色、未点亮 #DDDCDC），但**iconfont.ttf 把四个变体压成了
 * 同一个轮廓**（bbox 全等、逐像素 diff=0），从 ttf 里取只能拿到满格图形。
 * 所以生成脚本直接读 SVG，按 fill 滤掉 #DDDCDC 取点亮部分，再写成
 * e6a1-e6a4 四个字形。
 *
 * 四档分别是只有点 / 点+1 弧 / 点+2 弧 / 全部，底边对齐、水平居中。 */
#define ICO_SIG1        "\xEE\x9A\xA1"   /* e6a1 一格：只有中心点 */
#define ICO_SIG2        "\xEE\x9A\xA2"   /* e6a2 两格：点 + 内弧     */
#define ICO_SIG3        "\xEE\x9A\xA3"   /* e6a3 三格：点 + 两条弧   */
#define ICO_SIG4        "\xEE\x9A\xA4"   /* e6a4 四格：完整 wifi     */

/* ---------------- API ---------------- */

/** @brief 从 NVS 读语言设置（没有记录时默认英文）。需在 nvs_flash_init 之后调用。 */
void i18n_init(void);

/** @brief 当前语言 */
ui_lang_t i18n_lang(void);

/**
 * @brief 切换语言并写 NVS（内存 + 持久化一起做）。
 *
 * 注意：nvs_commit 有几百字节的栈需求，如果在 LVGL 任务里调用要把栈算进去。
 * 界面侧推荐用 i18n_set_mem() + 独立任务调用 i18n_save()。
 */
esp_err_t i18n_set(ui_lang_t lang);

/** @brief 只切换内存中的语言（不写 NVS），供 LVGL 任务里立即重建界面用 */
void i18n_set_mem(ui_lang_t lang);

/** @brief 只把语言写进 NVS（不切内存），供独立任务调用 */
esp_err_t i18n_save(ui_lang_t lang);

/** @brief 取文案。id 越界返回 "-" */
const char *i18n_t(i18n_str_t id);

/** @brief 取指定档位的界面字体（小/中/大三档，越界回落到小号） */
const lv_font_t *i18n_font(ui_txt_size_t size);

/**
 * @brief 设备数量文案（英文区分单复数，中文不加量词后缀）
 * @param buf  输出缓冲
 * @param sz   缓冲大小
 * @param n    设备数
 */
void i18n_dev_count(char *buf, size_t sz, int n);

#ifdef __cplusplus
}
#endif
