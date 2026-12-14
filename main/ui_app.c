/**
 * @file  ui_app.c
 * @brief iPadOS 风格界面：桌面（widget + 图标网格 + 底部浮条）+ 四个应用页
 *
 * 视觉规则（照 iPadOS 的观感提炼，不追求逐像素复刻）：
 *   - 桌面是渐变壁纸，内容浮在上面：两张白色半透明 widget 卡 + 圆角图标 + 底部浮条
 *   - 应用页是浅灰底（#F2F2F7）+ 白色圆角卡，深色文字，和桌面的彩色形成层次
 *   - 一切圆角：卡片 18~24，图标 24，胶囊按钮全圆
 *   - 进入应用用"自下而上滑入 260 ms"，返回时反向滑出 —— 这是 iPadOS 最标志性的动效
 *
 * 四条硬约束（踩过就知道）：
 *   1. 文字走 i18n_t()，字体走 UI_F_SMALL/UI_F_BASE/UI_F_LARGE。
 *      英文用 LVGL 自带 Montserrat，中文用 tools/fontgen 生成的 simhei 子集；
 *      直接写字面量 + 固定字体会让另一种语言显示成方块。
 *   2. 所有 lv_* 调用必须在 LVGL 上下文中：build 时持 bsp_display_lock，
 *      定时器回调本身就在 LVGL 任务里（端口已持锁），**不要**在里面再加锁，否则自死锁。
 *   3. 图标用 iconfont 字形（ICO_*），不用 LV_SYMBOL_*：内置 Montserrat 里
 *      只有 HOME/DOWNLOAD/TINT/SHUFFLE 四个符号，其余都会画成方块。
 *   4. 在事件回调里**不能**直接重建界面（会删掉正在派发事件的对象）。
 *      切换语言走 lv_async_call(rebuild_async) 推到下一轮再重建。
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_flash.h"      /* 本机 Flash 容量（信息页显示） */
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"        /* 关于页显示 MAC（也是热点名后缀的来源） */
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"            /* 亮度偏好持久化（命名空间 "ui"，与语言同一个） */
#include "soc/soc.h"        /* SOC_DRAM_LOW/HIGH：信息页内存条的 768 KB 全长 */

#include "lvgl.h"

#include "app_config.h"
#include "app_info.h"       /* APP_NAME / APP_VERSION：界面和网页共用一份 */
#include "bsp_display.h"
#include "bsp_sdcard.h"
#include "dev_table.h"
#include "fw_batch.h"
#include "fw_catalog.h"
#include "fw_dl.h"
#include "fw_manifest.h"    /* fw_ver_from_name / fw_ver_cmp：升级页的版本对比 */
#include "fw_store.h"
#include "i18n.h"
#include "net_dhcps.h"
#include "net_eth.h"
#include "net_wifi.h"
#include "ota_server.h"     /* 本机 OTA：设置 → 关于 → 固件升级 */
#include "ui_app.h"

static const char *TAG = "ui";

/* 工具名/版本在 app_info.h 里（网页 ota_server.c 也用同一份，见那里的注释）。
 * 名字本身是产品名不翻译；tagline 走 i18n（内容是"以太网 + WiFi"两条通道）。 */

/* ---------------- 配色（取自 iOS 系统色） ---------------- */
/* 壁纸：淡蓝紫渐变（原版是 0x5B8DEF → 0x9B6FE0，偏浓；这里整体提亮降饱和，
 * 走"淡"的路线）。底色偏浅，所以桌面上的文字/图标标签一律用深色 C_TXT，
 * 白字在浅底上直接糊掉。 */
#define C_WALL_TOP   0x9FC0F2      /* 壁纸渐变上：淡天蓝 */
#define C_WALL_BOT   0xC6B4EC      /* 壁纸渐变下：淡丁香紫 */
#define C_CARD       0xFFFFFF
#define C_PAGE_BG    0xF2F2F7      /* 应用页浅灰底 */
#define C_TXT        0x1C1C1E
#define C_TXT2       0x5C5C61      /* 次主文字：比 C_SUB 深、比 C_TXT 浅。
                                    * 用在 deviceName 这种"要读得清、但不能压过型号"的位置。
                                    * 直接用 C_SUB 会和下一行的 IP/MAC 混成同一层。 */
#define C_SUB        0x8E8E93
#define C_LINE       0xE3E3E8
#define C_BLUE       0x0A84FF
#define C_GREEN      0x30D158
#define C_RED        0xFF453A
#define C_ORANGE     0xFF9F0A

#define CONTENT_Y    92            /* 应用页内容起始 y */

/* 信息页内存条的全长。取硬件 SRAM 窗（P4 是 0x4ff00000~0x4ffc0000 = 768 KB），
 * 而不是 heap_caps 统计到的堆总量（约 462 KB）：两者差的那 300 KB 是
 * 静态段 + 启动预留，它确实占着内存、也确实不能给应用用 —— 按 768 画全长
 * 才能把这一段单独涂成灰色显示出来，而不是让它凭空消失。 */
#define UI_RAM_HW_KB  ((unsigned)((SOC_DRAM_HIGH - SOC_DRAM_LOW) / 1024))
#define UI_MEM_BAR_W  436         /* 卡片内宽 484 - 左右各 24 */

/* ---------------- 状态 ---------------- */
typedef enum {
    APP_HOME = 0,
    APP_DEVICES,
    APP_DETAIL,
    APP_UPGRADE,
    APP_INFO,
    APP_SETTINGS,
    APP_LANG,          /* 设置 → 语言（子页，不是桌面 App） */
    APP_BRIGHT,        /* 设置 → 亮度（子页，滑块） */
    APP_WIFI,          /* 设置 → WiFi（子页，扫描 + 密码键盘） */
    APP_ABOUT,         /* 设置 → 关于（设备信息 + 本机固件升级） */
    APP_COUNT,
} app_id_t;

static app_id_t  s_cur = APP_HOME;
static lv_obj_t *s_page[APP_COUNT];

/* 页面栈：栈底固定是桌面，返回时弹一页而不是直接跳桌面。
 * 例：HOME -> Devices -> Device 详情 -> Upgrade，返回依次回退。 */
#define NAV_MAX  8
static app_id_t s_stack[NAV_MAX];
static int      s_depth = 0;

/* 顶部状态栏（全局，浮在所有页之上）
 *
 * 现在只剩右侧两个网络接口图标（WiFi + 网线）。
 * 左上角的设备数已去掉 —— 那个数字放在右上角太远、又只是"表里有几台"，
 * 挪到桌面"设备"卡片里做成主信息更合适；右上角的帧率同理去掉，
 * 它本来就是开发期看"到底是谁在乱重绘"的诊断量，不该占用户界面的位置。 */
static lv_obj_t *s_sb = NULL;

/* 桌面上那张"以太网"卡里的 IP 是否已经写过（重建后需重置） */
static lv_obj_t *s_home_ip   = NULL;
static lv_obj_t *s_home_link = NULL;
static lv_obj_t *s_home_lease = NULL;
static lv_obj_t *s_home_heap = NULL;

/* 桌面右侧卡片：在线设备台数 + 内存条 + TF 卡
 *
 * 这里原来是 CPU 折线（60 点，每秒推一个点）。折线撤掉的原因有两个：
 *   1) 每秒钟必然产生一次整块卡片的重绘，是"主页一直闪"的直接来源；
 *   2) 对一个"刷固件"的工具来说，用户在主页想看的是"有几台设备能升"，
 *      CPU 占用率属于开发期数据，要看可以进信息页（那里仍有百分比）。
 */
static lv_obj_t *s_home_online      = NULL;   /* 在线台数（大号数字） */
static lv_obj_t *s_home_dev_off     = NULL;   /* 右上角"N 台离线"，0 台时隐藏 */
static int       s_home_online_shown = -1;    /* 上次写入的在线台数 */
static int       s_home_devoff_shown = -1;    /* 上次写入的离线台数 */
static lv_obj_t *s_home_mem_pct = NULL;
static lv_obj_t *s_home_mem_bar = NULL;
static lv_obj_t *s_home_tf      = NULL;

/* 设备列表 */
static lv_obj_t *s_dev_list  = NULL;
static lv_obj_t *s_dev_count = NULL;
static uint32_t  s_dev_sig   = 0;
static bool      s_dev_have_sig  = false;
static bool      s_dev_last_link = false;   /* 链路断/通时空态文案不同，需要重建 */

/* 设备详情 */
static int       s_detail_idx = -1;

/* 设备表快照缓冲。
 *
 * dev_entry_t 一条约 200 B，16 槽就是 3.2 KB。原来每个函数各开一份**栈上**数组，
 * refresh_cb 调 build_dev_list 时两份同时存在 —— 字段加到 6 个模块版本之后
 * 峰值接近 7 KB，会顶穿 LVGL 的 8 KB 任务栈。
 *
 * 整个 UI 只有 LVGL 任务读它，一份静态缓冲就够。使用约定：
 * 拿到指针后**不要再调用任何会取快照的函数**。现有调用都是单向的
 * （refresh_cb 算完 sig 再往下建列表，之后不再用自己的快照），满足这条。
 */
static dev_entry_t s_dsnap[APP_DEV_MAX];

static lv_obj_t *s_dt_ip    = NULL;   /* nwkState.ipAddr */
/* 这里只放 controller 自己的东西：主控 IOTM、子板 SCM、三个外挂模组。
 * RGBWW 那列已经去掉 —— 它是 controller 后面接的灯具，不属于这台设备。 */
#define FW_SLOT_NUM  5

static lv_obj_t *s_fw_slot[FW_SLOT_NUM] = {NULL};  /* IOTM / SCM / ELV / DMX / PANEL */
static int       s_fw_has[FW_SLOT_NUM]  = {-1, -1, -1, -1, -1};  /* 该格是否有值，颜色只在翻转时改 */
static lv_obj_t *s_dt_rest  = NULL;   /* restVer：REST 接口版本 */
static lv_obj_t *s_dt_date  = NULL;   /* dateCode：生产日期 */
static lv_obj_t *s_dt_acc   = NULL;   /* accessoryType：外接模块类型 */
static lv_obj_t *s_dt_host  = NULL;   /* deviceName 的值（左上角大字） */
static lv_obj_t *s_dt_model = NULL;   /* systemType 的值 */
static lv_obj_t *s_dt_mac   = NULL;   /* staMac */
static lv_obj_t *s_dt_apmac = NULL;   /* apMac */
static lv_obj_t *s_dt_blemac = NULL;  /* bleMac */

/* 升级页
 *
 * 交互回到"选一台 → 点升级"：多选设备和固件选择器都撤掉了（用户 2026-12-08 决定）。
 * 固件目前取 TF 卡里排序第一的 .bin（见 upg_pick_fw）—— 还没有匹配规则，
 * 以后要做"按型号/模块自动匹配固件"时只改那一个函数，界面和会话引擎都不用动。
 *
 * 选中态按 **IP** 记不按下标：设备表是槽位快照，掉线、新设备补空槽都会让
 * 同一台换位置；只记下标会刷错设备，而刷错固件是不可逆的。
 */
static uint32_t    s_upg_sel_ip = 0;
static int         s_upg_sel    = -1;
static fw_module_t s_upg_module = FW_MOD_SCM;

static fw_item_t   s_upg_fw;                 /* 自动选中的固件 */
static bool        s_upg_fw_ok  = false;
static char        s_upg_fw_ver[16];         /* 这个包的版本（从文件名推，空 = 推不出来） */

static lv_obj_t *s_upg_hdr     = NULL;
static lv_obj_t *s_upg_sep     = NULL;
static lv_obj_t *s_upg_cnt     = NULL;
static lv_obj_t *s_upg_list    = NULL;
static lv_obj_t *s_upg_tgt     = NULL;
static lv_obj_t *s_upg_ver_cur = NULL;       /* 设备当前运行的版本（值，右对齐） */
static lv_obj_t *s_upg_ver_card = NULL;      /* TF 卡上这个包的版本（值，右对齐） */
static lv_obj_t *s_upg_card_tag = NULL;      /* "卡上"那行的角标：最新 / 非最新（第一级结论） */
static lv_obj_t *s_upg_ver_online = NULL;    /* 清单里这个模块的最新版本（值，右对齐） */
static lv_obj_t *s_upg_ver_tag = NULL;       /* 结论：可升级 / 已是最新 / 版本更低（第二级） */
static lv_obj_t *s_upg_dl_btn   = NULL;      /* 版本块右下角"下载最新"（卡上更旧时才出现） */
static lv_obj_t *s_upg_dl_lbl   = NULL;
static lv_obj_t *s_upg_hint     = NULL;      /* 降级提示行（说明"再点一次"确认的是什么） */
static lv_obj_t *s_upg_bar     = NULL;
static lv_obj_t *s_upg_pct     = NULL;
static lv_obj_t *s_upg_state   = NULL;
static lv_obj_t *s_upg_sub     = NULL;
static lv_obj_t *s_upg_btn     = NULL;
static lv_obj_t *s_upg_btn_lbl = NULL;
static lv_obj_t *s_upg_mod_chip[FW_MOD_COUNT] = {NULL};
static lv_obj_t *s_upg_mod_lbl[FW_MOD_COUNT]  = {NULL};

/* 升级页上能选的模块 = controller 里的五颗芯片，顺序和详情页那五列一致：
 * 主控 IOTM、子板 SCM，再三个外挂模组 DMX / ELV / PANEL。
 * （DCM 是 controller 后面接的灯具驱动，不在这台设备里，所以不出现在这排按钮上。） */
/* 目前只处理 colorscaping 这一个产品（其余产品的固件不在这台工具的范围内）。
 * 以后要支持多产品，就把这里换成界面上的产品选择。 */
#define UPG_PRODUCT  "colorscaping"

static const fw_module_t UPG_MODS[] = {
    FW_MOD_IOTM, FW_MOD_SCM, FW_MOD_DMX, FW_MOD_ELV, FW_MOD_PANEL,
};
#define UPG_MOD_N   ((int)(sizeof(UPG_MODS) / sizeof(UPG_MODS[0])))

static uint32_t  s_upg_sig       = 0;
static bool      s_upg_have_sig  = false;
static uint32_t  s_upg_fw_gen    = 0;          /* 上次取固件时的扫描代次 */
static bool      s_dl_was        = false;      /* 上一拍下载任务是否在跑（用于"下完就重扫"） */
static bool      s_upg_scanned   = false;      /* 进页面后有没有主动扫过卡 */
static int       s_pct_shown     = -1;         /* 上次画的百分比 */
static uint32_t  s_upg_col_shown = 0xFFFFFFFFu;/* 上次画的状态文字色 */
static uint32_t  s_upg_tag_col   = 0xFFFFFFFFu;/* 上次画的版本结论色 */
static uint32_t  s_upg_card_tag_col = 0xFFFFFFFFu; /* 上次画的"卡上"角标色 */
static uint32_t  s_upg_btn_key   = 0xFFFFFFFFu;/* 按钮样式判重 */
static int       s_upg_hint_key  = -1;         /* 0=不显示 1=降级警告 2=待确认 */
static bool      s_upg_dl_vis    = false;      /* "下载最新"当前是否显示 */
static char      s_upg_latest[16];             /* 清单里这个模块的最新版本（空=没有清单） */
static bool      s_upg_has_latest = false;

/**
 * 卡上这个包和设备当前版本的比较结论。
 *
 * -2 = 至少一边不知道（没挑到包 / 设备没报这个模块的版本）→ 不拦、不提示；
 *  1 = 卡上更新（正常升级）；
 *  0 = 一样（设备会回 result=-5，界面显示"已是最新"）；
 * -1 = 卡上更**旧**（降级）→ 按钮要按第二次才真发。
 */
static int       s_upg_vcmp      = -2;
static bool      s_upg_confirm   = false;      /* 降级二次确认已武装 */
static uint32_t  s_upg_confirm_ms = 0;

/* 批次结论（成功 / 失败 / 已是最新 / 已取消）的展示窗口。
 * 为什么要有窗口：fw_batch 结束后状态快照里仍留着 DONE + 每台的终态，
 * 界面照读就会把"成功"永远挂在右卡上；用户切回来看不出这是本次的结论
 * 还是半小时前那批的残留，而且按钮一直是"开始升级"却顶着绿字，很怪。
 * 到点后当作没有结果，界面自己回到"就绪 / 文件名"。
 * 失败给更长窗口：原因那一行（result 码 / 连不上）需要时间看清。 */
#define UPG_RES_HOLD_MS       9000u
#define UPG_RES_HOLD_FAIL_MS  20000u
static bool      s_upg_busy_was  = false;      /* 上一拍批次是否在跑（判下降沿） */
static uint32_t  s_upg_res_ms    = 0;          /* 批次结束的时刻（ms），0 = 还没有 */

/* 信息页 */
static lv_obj_t *s_in_ip, *s_in_mask, *s_in_gw, *s_in_link, *s_in_lease;
static lv_obj_t *s_in_mem_pct, *s_in_mem_sub, *s_in_psram;
static lv_obj_t *s_in_mem_res, *s_in_mem_used;   /* 768 KB 条里的"系统预留"/"堆已用"两段 */
static lv_obj_t *s_in_flash, *s_in_min, *s_in_up;

/* ---- 背光亮度 ----
 * 0~100 (%)，写在 NVS（命名空间 "ui"，key "bright"，和语言同一个命名空间）。
 * 滑块下限不是 0 而是 BRIGHT_MIN：拖到 0 就是全黑，用户既看不见界面也
 * 找不到滑块，只能串口救回来 —— 留一点底线光更安全。 */
#define BRIGHT_MIN   5
#define BRIGHT_NS    "ui"
#define BRIGHT_KEY   "bright"

static int       s_bright     = 100;    /* 当前亮度，掉电从上一次的值恢复 */
static lv_obj_t *s_br_slider  = NULL;   /* 亮度子页的滑块（手势判命中带要用） */
static lv_obj_t *s_br_pct     = NULL;   /* 亮度子页的大号百分比 */
static lv_obj_t *s_set_br_val = NULL;   /* 设置页"亮度"行右侧的数值 */

/* ---- 设置 → WiFi ----
 * 列表行只带索引，详情从这份快照里取：把 SSID 字符串挂在 user_data 上
 * 会牵扯到何时 free（行被 lv_obj_clean 删掉时没有回调），索引最省事，
 * 前提是快照和行永远同一次刷新生成 —— 所以两者都在 wifi_fill_list() 里一起动。 */
static lv_obj_t *s_w_sw         = NULL;  /* 总开关 */
/* 用户刚拨过开关的时刻（ms）。开关是异步生效的：拨到"开"之后要等一次性任务
 * 跑完 net_wifi_set_enabled()，s_enabled 才真的变 true。这中间的几百毫秒里，
 * 下面的"反向同步"会把开关又拨回去 —— 表现为"手指一松开关自己弹回原位"。
 * 所以用户操作后 1.5 s 内不做反向同步。 */
static int64_t   s_sw_touch_ms  = 0;
static lv_obj_t *s_w_state      = NULL;  /* 状态行（已连接 SSID / IP / 信号） */
static lv_obj_t *s_w_scan_lbl   = NULL;  /* "扫描"按钮上的字，扫描中改成"扫描中…" */
static lv_obj_t *s_w_disc       = NULL;  /* "断开"按钮：已连/连接中/失败时显示 */
static lv_obj_t *s_w_list       = NULL;  /* 网络列表容器 */
static lv_obj_t *s_w_spin       = NULL;  /* 扫描转圈（列表区中心，扫描时顶掉列表） */
static lv_obj_t *s_set_wifi_val = NULL;  /* 设置页"WiFi"行右侧的状态 */

/* 设置 → 关于：设备信息 + 本机固件升级（ota_server） */
static lv_obj_t *s_ab_ssid  = NULL;      /* 热点名 */
static lv_obj_t *s_ab_url   = NULL;      /* 网页地址 */
static lv_obj_t *s_ab_state = NULL;      /* "等待手机连接…" 这类状态行 */
static lv_obj_t *s_ab_bar   = NULL;      /* 上传进度条 */
static lv_obj_t *s_ab_mask  = NULL;      /* "正在重启"全屏遮罩，只建一次 */
static uint32_t  s_ab_col   = 0xFFFFFFFFu; /* 状态行当前色，避免每 1% 重设一次 */
static int       s_ab_shown = -1;        /* 判重签名：state | err | progress */
/* 升级写 flash 期间是否由我们接管了背光（熄屏中）。
 * 熄屏的原因见 OTA 刷新段里的长注释：framebuffer 在 PSRAM，写 flash 时
 * DSI 取不到帧，屏幕必闪，只能靠关背光遮住。 */
static bool      s_ab_blank = false;

/* 关于页里不会变的 MAC。build 时读一次写进静态区，之后每 400 ms 的刷新
 * 不再碰 —— 它跟着芯片走，运行期不可能改变。 */
static char      s_ab_mac[18];           /* "AA:BB:CC:DD:EE:FF" */

static net_wifi_ap_t s_w_aps[NET_WIFI_SCAN_MAX];
static int       s_w_apn        = 0;
static int       s_w_drawn_apn  = -1;    /* 列表是按多少条画的 */
static int       s_w_drawn_st   = -1;    /* 画列表时的 WiFi 状态 */
static bool      s_w_drawn_scan = false; /* 画列表时是否在扫描 */
static int       s_w_drawn_sv   = -1;    /* 画列表时已知网络有几条 */

/* 长按已知网络弹"忘记"框之后，松开时 LVGL 仍会给行发一次 CLICKED
 * （长按不清 last_obj），那会顺手触发连接。这个标志把紧随其后的
 * 那一次点击吞掉 —— 定义放在这里是因为 wifi_row_cb 比确认框先出现。 */
static bool      s_row_long     = false;

/* 密码浮层（模态：遮罩 + 卡片 + 软键盘），NULL = 没打开。
 * 浮层挂在 lv_layer_top() 上，不是挂在页面上 —— 页面有入场动画、隐藏标志和
 * 裁剪，浮层跟着页面走会出现"卡片在、键盘不在"这类 z 序问题。 */
static lv_obj_t *s_pw_modal = NULL;
static lv_obj_t *s_pw_ta    = NULL;
static lv_obj_t *s_pw_kb    = NULL;
static char      s_pw_ssid[NET_WIFI_SSID_MAX];

/* 连接反馈浮层（点行/点"连接"之后压在最上层的那层白雾）。
 *
 * 参考 esp_brookesia 的 Setting 应用（apps/setting/Setting.cpp 的
 * processWifiConnect + wifiConnectTask）：按下之后先盖一层半透明遮罩转圈，
 * 拿到结果再换成对勾/叉，停 1 s 收掉。差别在于它是**同步等**结果
 * （xEventGroupWaitBits 阻塞任务），本工程 net_wifi 是异步状态机
 * （退避重连、密码错停试都在里面），所以这里改成 100 ms 轮询状态：
 * 只观测，不参与决策，也不改 net_wifi 的任何行为。 */
static lv_obj_t *s_cn_mask   = NULL;   /* 全屏遮罩，NULL = 没开 */
static lv_obj_t *s_cn_spin   = NULL;   /* 转圈（结果未出时可见） */
static lv_obj_t *s_cn_glyph  = NULL;   /* 结果图标：对勾 / 叉（自绘） */
static lv_obj_t *s_cn_msg    = NULL;   /* 图标下方一句话 */
static lv_timer_t *s_cn_timer = NULL;  /* 100 ms 状态轮询 */
static int      s_cn_result  = 0;      /* 0 = 还在连，1 = 成功，2 = 失败 */
static bool     s_cn_from_pw = false;  /* 从密码浮层发起的：成功要顺手关掉它 */
static int64_t  s_cn_t0_us   = 0;      /* 按下时刻（超时兜底用） */
static int64_t  s_cn_hold_us = 0;      /* 结果已亮出，到这个时刻收掉 */

/* ------------------------------------------------------------------
 * 刷新判重缓存。
 * 原来是 refresh_cb 里的函数内 static，切换语言重建界面后这些值还留着，
 * 会出现"重建完文字不刷新"的假象，因此统一提到文件作用域，由
 * ui_app_rebuild() 一并复位。
 * ------------------------------------------------------------------ */
static int      s_heap_shown     = -1;          /* 桌面空闲内存（8 KB 死区） */
static int      s_in_mem_shown   = -1;          /* 信息页内部 RAM 占用率 % */
static int      s_flash_shown    = -1;          /* 信息页 Flash 容量（-1 未读，只读一次） */
static int      s_home_mem_shown = -1;          /* 桌面内存条百分比 */
static int      s_tf_shown       = -2;          /* 桌面 TF 行：-2 未画，-1 无卡，1 有卡 */
static int      s_busy_shown     = -1;          /* 升级按钮显隐 */
static int      s_lan_key        = -1;          /* 网线图标 (up|dark) */
static int      s_lan_drawn      = -1;          /* 图标实际画出的状态（-1 未画） */
static uint32_t s_lan_fg_drawn   = 0;           /* 图标实际画出的颜色 */

/* ---------------- 基础控件 ---------------- */

/* LVGL 9 的基类构造函数给**每个**对象默认加了 LV_OBJ_FLAG_CLICKABLE
 * （core/lv_obj.c: obj->flags = LV_OBJ_FLAG_CLICKABLE）。
 * 结果就是：图标方块、卡片里的装饰容器、甚至文字标签都会"吞掉"点击——
 * lv_indev_search_obj 命中到最里层的可点对象就返回，事件不会冒泡到父级，
 * 于是父容器上挂的回调永远收不到，表现为"点了没反应"。
 *
 * 所以约定：装饰性对象（容器 / 标签 / 折线 / 进度条）一律去掉 CLICKABLE，
 * 只有真正要响应点击的对象（图标、列表行、按钮、返回胶囊）显式加回来。 */
static lv_obj_t *plain(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

/* 标签一律不可点（否则压在按钮/行上的文字会把点击吃掉） */
static lv_obj_t *mk_label(lv_obj_t *parent)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}

static lv_obj_t *card(lv_obj_t *parent, int x, int y, int w, int h, int r)
{
    lv_obj_t *o = plain(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(o, r, LV_PART_MAIN);
    lv_obj_set_style_border_width(o, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(o, lv_color_hex(C_LINE), LV_PART_MAIN);
    return o;
}

static lv_obj_t *text(lv_obj_t *parent, const char *s, const lv_font_t *f,
                      uint32_t color, int x, int y)
{
    lv_obj_t *l = mk_label(parent);
    lv_label_set_text(l, s);
    lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_pos(l, x, y);
    return l;
}

/* 圆角胶囊底（标签放进去自己居中） */
static lv_obj_t *pill(lv_obj_t *parent, int x, int y, int w, int h, uint32_t bg, lv_opa_t opa)
{
    lv_obj_t *o = plain(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, h / 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(o, lv_color_hex(bg), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(o, opa, LV_PART_MAIN);
    return o;
}

/* 一段文字排出来有多宽（像素）。不设 letter_space，和 text() 一致。
 * 不能用固定列宽代替：UI_F_BASE 是 i18n_font() 的运行时返回值，中文
 * ui_font_zh_22 和英文 ui_font_en_20 两套字库对同一串字符的宽度不一样，
 * 型号本身的长短也差一倍（"colorscaping" 12 字符 vs "Strut CPU" 9 字符），
 * 写死像素会在其中一种语言/型号下错位。 */
static int text_w(const char *s, const lv_font_t *f)
{
    lv_point_t sz;
    lv_text_get_size(&sz, s, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    return sz.x;
}

/* ---------------- 只在内容真的变了才写 label ---------------- */
/*
 * 为什么必须判重：lv_label_set_text* 每次调用都会 free 旧文本缓冲、重新分配、
 * 重新排版并 invalidate 所在区域 —— **内容一样也照样重绘**。
 * refresh_cb 每 400 ms 把整页字段无条件刷一遍，桌面两张卡片又是半透明的
 * 半透明（重绘要连带下面的渐变壁纸一起重新合成），
 * 在 1024x600 + PSRAM 单 framebuffer 上肉眼看到的就是"主页一直在闪"。
 * 加了判重之后稳态下一个字都不写，屏幕完全静止，只有数值真变时才重绘。
 */
static void set_txt(lv_obj_t *l, const char *s)
{
    if (l == NULL || s == NULL) {
        return;
    }
    const char *old = lv_label_get_text(l);
    if (old != NULL && strcmp(old, s) == 0) {
        return;
    }
    lv_label_set_text(l, s);
}

static void set_txt_fmt(lv_obj_t *l, const char *fmt, ...)
{
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    set_txt(l, buf);
}

/* ---------------- 图标（iconfont 字形） ---------------- */

/* 之前三个 App 图标是矩形 + 折线手绘（因为 LVGL 自带字体没有这些符号）。
 * 现在 font/ 里有一套 iconfont，转成了 ui_icon_40 / ui_icon_24 两个字号的子集，
 * 直接用字形：笔画统一、缩放一致、加图标不用再写绘图代码。
 * 码位宏（ICO_*）在 i18n.h，改图标只改那里的转义串。
 * 这里不居中：调用方一般要用 align / set_pos 定位，居中会让后续 align 失效。 */
static lv_obj_t *icon_glyph(lv_obj_t *parent, const char *utf8, uint32_t color,
                            const lv_font_t *f)
{
    lv_obj_t *l = mk_label(parent);
    lv_label_set_text(l, utf8);
    lv_obj_set_style_text_font(l, f, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(color), LV_PART_MAIN);
    return l;
}

/* ---------------- 状态栏 ---------------- */

/* 状态栏右侧的网络接口图标（e631）。
 * 断线时不再换字形，而是**在同一个图标上划一道斜杠**：
 * 换成 iconfont 自带的 disconnect 字形时，断线/连线切换会让字形宽度变化，
 * 图标位置跟着横跳一下；叠斜杠则底图始终是 e631，位置完全不动。 */
static lv_obj_t *s_lan   = NULL;
static lv_obj_t *s_slash = NULL;    /* 断开时压上去的斜杠（旋转 45° 的细条） */

/* 斜杠本体：3 x 26 的圆角竖条，绕自身中心顺时针转 45° 就是 "/"。
 * 转 45° 后对角跨度 ≈ (26 + 3) × 0.707 ≈ 20.5 px，比 18 px 的图标 ink
 * 长出一点，两端才都露出纸面，看起来是"划掉"而不是"图标上贴了个点"。
 * 26 而不是 24：24 时左下那端刚好卡在 ink 边缘上，视觉上像被切掉一截。
 *
 * pivot 必须显式设成对象中心：LVGL 的 transform 默认绕**左上角**转，
 * 3×26 的条绕 (0,0) 转 45° 后几何中心会跑到 (-8.1, 10.3)，
 * 也就是左偏 9 px、上移 2.5 px —— 这就是"斜杠没经过图标正中间"的原因，
 * 跟布局和字体都无关。 */
static lv_obj_t *lan_slash(lv_obj_t *parent)
{
    lv_obj_t *o = plain(parent);
    lv_obj_set_size(o, 3, 26);
    lv_obj_set_style_radius(o, 2, LV_PART_MAIN);
    lv_obj_set_style_bg_color(o, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_x(o, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_pivot_y(o, lv_pct(50), LV_PART_MAIN);
    lv_obj_set_style_transform_rotation(o, 450, LV_PART_MAIN);   /* 单位 0.1° */
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    return o;
}

static void lan_icon_create(lv_obj_t *parent)
{
    s_lan = icon_glyph(parent, ICO_LINK, C_TXT, &ui_icon_24);
    lv_obj_align(s_lan, LV_ALIGN_TOP_RIGHT, -18, 2);

    /* 斜杠压在图标中心：底图 24 px 字形，ink 约 18 px，
     * 斜杠转 45° 后跨度约 20.5 px，横穿整个图标。
     * 中心故意下移 1 px：条长 26、两端已经对称多出 1 px，再整体下移 1 px
     * 就变成"右上端维持原位、左下端多伸 2 px"，斜杠左下那截才划得出去。 */
    s_slash = lan_slash(parent);
    lv_obj_align_to(s_slash, s_lan, LV_ALIGN_CENTER, 0, 1);
}

static void lan_icon_update(bool up, uint32_t fg)
{
    /* 状态没变就不动：一次多余的 set_style 就是一次无效区的重绘 */
    if ((int)up == s_lan_drawn && fg == s_lan_fg_drawn) {
        return;
    }
    s_lan_drawn    = (int)up;
    s_lan_fg_drawn = fg;

    /* 底图永远是 e631：连线用正文色，断线转灰（斜杠同色，只是把图标划掉） */
    lv_obj_set_style_text_color(s_lan, lv_color_hex(up ? fg : C_SUB), LV_PART_MAIN);

    if (up) {
        lv_obj_add_flag(s_slash, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_slash, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 状态栏右上角的 WiFi 图标，排在网线图标左侧。
 *
 * 语义和网线图标一致（没连上就被划掉，而不是整个消失）：
 *   已连接（拿到 IP） → 按信号档位点亮弧线，无斜杠；
 *   关闭 / 未连 / 连接中 / 失败 / 硬件不可用 → 全灰 + 斜杠。
 *
 * 信号强度用**自绘的同心弧**表达：档位 1 只有底部圆点，2/3/4 依次多点亮
 * 一段弧（内 → 外），一共 4 个可亮单元，正好对应 4 档。
 *
 * 画法演变（前三版都否决过，记下来免得再绕回去）：
 *   ① 图标左侧加四段竖条 —— 否（"这样不好"）；
 *   ② lv_arc 控件叠三层 —— 否（"太丑了"）：控件自带背景/指示器/knob，
 *      每层都要单独关，三层半径还得互相对齐，参数一多就调不动；
 *   ③ 换成设计稿导出的四档字形（e6a1-e6a4）—— 效果可以，但每加一档就要
 *      重新生成字库，且强弱只能离散到 4 挡。
 *   现在：直接在 layer 上画 lv_draw_arc。只有"圆心 / 半径 / 线宽"三个量，
 *   圆头和抗锯齿是现成的，改档位只需改一个整数。 */

static lv_obj_t *s_wifi       = NULL;
static lv_obj_t *s_wifi_slash = NULL;
static int       s_wifi_lvl   = -1;   /* 档位：0 = 未连接，1..4 = 亮几个单元，-1 = 没画过 */

/* 尺寸与网线图标同占 24×24；圆心在底部中点，三段弧同心、最外一段撑满宽度。 */
#define WIFI_ICO_W      24
#define WIFI_ICO_H      24
#define WIFI_ICO_CX     12     /* 圆心 x（对象内坐标） */
#define WIFI_ICO_CY     19     /* 圆心 y：圆点在底部，弧往上长 */
#define WIFI_ICO_LW     2      /* 线宽：设计稿 1024 网格里是 70.3，换算到 24 px = 1.65，
                                * 只能用整数，取 2 —— 1 px 在屏上会被抗锯齿吃掉。 */
/* 圆点相对圆心（三段弧的同心点）的纵向偏移。
 * 设计稿里圆点是和弧同心的，但 24 px 等比缩放后，圆点底边离图标下沿只剩
 * 4 px、离内弧内缘（cy - 5）却有 3 px，看起来"点掉在下面、和弧脱开"。
 * 上移 1 px 让间隙变 2 px，四档整体的视觉重心更紧凑。
 * 不要再往上（2 px 起）：圆点 3 px 高、弧 2 px 宽，间隙缩到 1 px 后抗锯齿
 * 会把两者糊成一根，档位 1（只有圆点）就和档位 2（圆点 + 内弧）分不开了。 */
#define WIFI_ICO_DOT_DY (-1)

/* 三段弧半径（lv_draw_arc 的 radius 是**外**半径，线往里长）。
 * 设计稿 a-wifixinhaoqiangdu*.svg 以 (512, 815.9) 为心，三段内缘半径
 * 267.8 / 468.4 / 609.2，按 24/1024 缩放并加一个线宽，得到 7 / 11 / 15，
 * 内缘正好 5 / 9 / 13，弧间距均匀。不要随手改成等距的小半径：
 * 半径越小，弧顶越平，四档的层次就越分不出来。 */
static const uint16_t s_wifi_arc_r[3] = { 7, 11, 15 };

/* 自绘回调：三段同心弧 + 底部圆点。
 *
 * 不用 lv_draw_line 折线：24 px 的图标上，三个点连成的"弧"在转折处会露出
 * 明显棱角，半径越小越像尖顶房子；把采样点加密又变成几十次绘制调用。
 * lv_draw_arc 一次调用就是一段真弧，边缘自带抗锯齿。 */
static void wifi_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t   c;
    lv_obj_get_coords(lv_event_get_target(e), &c);

    const int32_t cx = c.x1 + WIFI_ICO_CX;
    const int32_t cy = c.y1 + WIFI_ICO_CY;

    const bool linked = (s_wifi_lvl > 0);
    /* 亮段用正文色、暗段浅灰；未连接时整体转灰，由斜杠表达"断开"。
     * 已连接却画成灰的会被当成没连，所以这两者不能共用一套颜色。 */
    const uint32_t on  = linked ? C_TXT : C_SUB;
    const uint32_t off = linked ? 0xC7C7CE : C_SUB;

    lv_draw_arc_dsc_t ad;
    lv_draw_arc_dsc_init(&ad);
    ad.width   = WIFI_ICO_LW;
    ad.center  = (lv_point_t){ .x = cx, .y = cy };
    /* 端头用平切（rounded = 0）：设计稿的弧端就是沿径向 45° 切平的，
     * 圆头会在端点鼓出一个和线宽同直径的球，24 px 上像"糖葫芦"。 */
    ad.rounded = 0;
    /* 顶部 90° 弧：0° 在 3 点钟、90° 在 6 点钟（顺时针为正，
     * 见 lv_draw_arc.h 里 start_angle 的注释），所以 12 点钟是 270°，
     * 左右各张 45° 就是 225° → 315°。
     *
     * 千万别写成 -135 / -45：lv_draw_sw_mask_angle_init() 会把负角度
     * 直接钳成 0（`if(start_angle < 0) start_angle = 0;`），两个都变 0 之后
     * start == end，角度掩码退化成全放行，画出来是一整圈同心圆环。 */
    ad.start_angle = 225;
    ad.end_angle   = 315;

    for (int i = 0; i < 3; i++) {          /* i=0 内弧，i=2 外弧 */
        ad.radius = s_wifi_arc_r[i];
        /* 档位 1 只亮圆点；2/3/4 依次多点一段弧 */
        ad.color = lv_color_hex(s_wifi_lvl >= i + 2 ? on : off);
        lv_draw_arc(layer, &ad);
    }

    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = lv_color_hex(linked ? on : off);
    rd.bg_opa   = LV_OPA_COVER;
    rd.radius   = LV_RADIUS_CIRCLE;
    /* 圆点 3×3：设计稿半径 70.3/1024 → 1.65 px，直径 3.3，取 3 最接近
     * （原来 4×4 的实心方块面积是它的两倍，看着像颗痣） */
    const int32_t dy = cy + WIFI_ICO_DOT_DY;
    const lv_area_t dot = { cx - 1, dy - 1, cx + 1, dy + 1 };
    lv_draw_rect(layer, &rd, &dot);
}

/* 信号档位定义在 WiFi 列表那段（同一套阈值两处共用），
 * 状态栏的档数必须和列表里的格数一致，否则同一个信号两块地方说不同的话。 */
static int wifi_sig_level(int8_t rssi);

static void wifi_icon_create(lv_obj_t *parent)
{
    /* 自绘对象：本体只当画布用，背景/边框/内边距全部清零，尺寸就是纯坐标系。
     * 不用 lv_obj_remove_style_all()：那样对象连"主部件样式"都没有了，
     * invalidate 时会不会被当成完全透明、跳过 DRAW_MAIN 取决于 LVGL 版本；
     * 显式设成透明背景更稳，代价只有三条样式设置。 */
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(o, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(o, 0, LV_PART_MAIN);
    lv_obj_set_size(o, WIFI_ICO_W, WIFI_ICO_H);
    lv_obj_align(o, LV_ALIGN_TOP_RIGHT, -46, 2);
    lv_obj_add_event_cb(o, wifi_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    s_wifi = o;

    /* 斜杠：开机那几秒本来就没连上，先按"未连接"画，不会闪出一个已连接的样子。
     * 尺寸/圆角/颜色/角度全部沿用 lan_slash() 的默认值，一个都不覆盖：
     * 网口和 WiFi 两个图标的斜杠必须长得完全一样，否则并排放在状态栏里，
     * 一眼就能看出"两根斜杠不是一套"。 */
    s_wifi_slash = lan_slash(parent);
    lv_obj_align_to(s_wifi_slash, s_wifi, LV_ALIGN_CENTER, 0, 1);   /* 与网口同一偏移 */
    /* lan_slash() 建出来默认隐藏（给网线用），这里一开始就要划掉 */
    lv_obj_remove_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN);

    s_wifi_lvl = 0;
}

static void wifi_icon_update(void)
{
    if (s_wifi == NULL) {
        return;
    }

    bool   linked = (net_wifi_state() == NET_WIFI_CONNECTED);
    int8_t rssi   = net_wifi_rssi();
    int    lvl;

    if (!linked) {
        lvl = 0;
    } else if (rssi > -120) {
        lvl = wifi_sig_level(rssi);
    } else {
        /* 刚拿到 IP 的那几秒还没有 RSSI（5 s 才问一次）：保持上一次的档位，
         * 一次都没取到就按满格 —— 已连接却只画一个点，看着像"信号为零"。 */
        lvl = (s_wifi_lvl > 0) ? s_wifi_lvl : 4;
    }

    if (lvl == s_wifi_lvl) {
        return;                     /* 档位没变就不碰对象，避免每 400 ms 触发重绘 */
    }
    s_wifi_lvl = lvl;

    /* 颜色由回调按 s_wifi_lvl 现算，这里只让这一小块区域重画。
     * invalidate 之后 LVGL 会调一次 DRAW_MAIN，等于把整只图标重画一遍。 */
    lv_obj_invalidate(s_wifi);

    if (linked) {
        lv_obj_add_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(s_wifi_slash, LV_OBJ_FLAG_HIDDEN);
    }
}

/* 状态栏：左边设备数，右边帧率 + WiFi + 网线图标。
 * 它是屏幕直属子对象、最后创建，所以永远压在页面之上；
 * 透明且不可点，不会挡住下面的图标和列表。
 * 时间/日期先不做：本机没有 RTC 也没有 NTP，显示一个需要手动 time set
 * 才准的时钟意义不大，先留空位，等有对时来源再加回来。 */
static void build_status_bar(lv_obj_t *scr)
{
    s_sb = plain(scr);
    lv_obj_set_pos(s_sb, 0, 0);
    lv_obj_set_size(s_sb, BSP_LCD_H_RES, 30);

    /* 左右两侧都不放文字了：右边依次是 WiFi 和网线两个 24 px 图标
     * （-18 网线、-46 WiFi，各占 24 px），左边空着。 */
    lan_icon_create(s_sb);
    wifi_icon_create(s_sb);
    lv_obj_move_to_index(s_sb, -1);
}

/* ---- 刷新统计（诊断"到底是谁在闪"） ----
 * 每 10 s 往串口打一行：这段时间 flush 了多少次、最近一次刷的是哪块区域。
 * 判据很直接：
 *   静止时一行应该是 "0 次"        → LVGL 没在画，闪就不是软件重绘引起的；
 *   静止时持续非 0，区域又是整屏   → 有对象在周期性 invalidate，看区域就能定位到是谁；
 *   区域只有一小块（状态栏那块）    → 只是数字更新，配合 VSYNC 对齐后不该看得见。
 *
 * 这个统计仍然留着（只写串口、不上屏）：CPU 折线撤掉之后，静止的主页
 * 刷新次数应该接近 0，一旦又开始周期性刷新，日志能第一时间指出来。 */
static uint32_t s_flush_cnt = 0;
static int32_t  s_flush_x1, s_flush_y1, s_flush_x2, s_flush_y2;

static void disp_flush_stat_cb(lv_event_t *e)
{
    const lv_area_t *a = (const lv_area_t *)lv_event_get_param(e);

    s_flush_cnt++;
    if (a != NULL) {
        s_flush_x1 = a->x1;
        s_flush_y1 = a->y1;
        s_flush_x2 = a->x2;
        s_flush_y2 = a->y2;
    }
}

/* ---------------- 导航 ---------------- */

static void anim_set_y(void *obj, int32_t v)
{
    lv_obj_set_y((lv_obj_t *)obj, v);
}

static void anim_hide_done(lv_anim_t *a)
{
    lv_obj_add_flag((lv_obj_t *)a->var, LV_OBJ_FLAG_HIDDEN);
}

/* 把状态栏重新压到最上层（页面前后移动会改变 z 序） */
static void sb_to_front(void)
{
    if (s_sb != NULL) {
        lv_obj_move_to_index(s_sb, -1);
    }
}

/* 切页时立刻重刷状态栏配色（桌面深底白字 / 应用页浅底深字）。
 * 不走 refresh_cb：那个会重建设备列表，在点击回调里删对象不安全。 */
static void sb_restyle(void)
{
    if (s_sb == NULL) {
        return;
    }

    /* 状态栏只剩两个图标：换页时按当前链路状态把网线图标重刷一次即可
     * （WiFi 图标不走这里，它自己有状态判重）。 */
    lan_icon_update(net_eth_link_up(), C_TXT);
}

static void page_show(app_id_t id, bool animate)
{
    if (s_page[id] == NULL) {
        return;
    }

    /* 本机升级页：进页面才开热点（"点进这里才走流程"），切到别的页就关 ——
     * 热点不该在后台白开着，而且 AP 会占着 C6 的射频资源。
     * start/stop 都由 ota_server 自己异步做，这里不会阻塞翻页动画。
     * 上传/校验进行中时 stop 会被 ota_server 拒绝，那是故意的：别把写到
     * 一半的镜像留在槽里。 */
    if (id != s_cur) {
        if (id == APP_ABOUT) {
            ota_server_start();
        } else if (s_cur == APP_ABOUT) {
            ota_server_stop();
        }
    }

    /* 入栈：只有和栈顶不同才压入，避免重复打开同一页把栈撑爆 */
    if (s_depth + 1 < NAV_MAX && (s_depth == 0 || s_stack[s_depth] != id)) {
        s_stack[++s_depth] = id;
    }

    /* 先把其它页藏掉，避免两页叠在一起闪一帧 */
    for (int i = 0; i < APP_COUNT; i++) {
        if (i != (int)id && s_page[i] != NULL) {
            lv_obj_add_flag(s_page[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    lv_obj_remove_flag(s_page[id], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_y(s_page[id], 0);
    lv_obj_move_to_index(s_page[id], -1);

    if (animate) {
        lv_obj_set_y(s_page[id], BSP_LCD_V_RES);

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, s_page[id]);
        lv_anim_set_values(&a, BSP_LCD_V_RES, 0);
        lv_anim_set_duration(&a, 260);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_set_exec_cb(&a, anim_set_y);
        lv_anim_start(&a);
    }

    s_cur = id;
    sb_to_front();
    sb_restyle();           /* 状态栏配色随页面立刻切换（桌面白字 / 应用页深字） */
}

static void page_back(void)
{
    if (s_cur == APP_HOME || s_depth <= 0) {
        return;
    }

    /* 本机升级正在写 flash：返回键/侧滑一律不放行。
     * ota_server_stop() 本身也会拒绝，但页面一旦切走，用户就看不到进度和
     * 失败原因了，等于把升级扔在后台 —— 那种"滑走了但设备在偷偷重启"
     * 的状态比"滑不动"更让人困惑。写完/校验完立刻恢复。 */
    if (s_cur == APP_ABOUT) {
        const ota_srv_state_t os = ota_server_state();
        if (os == OTA_SRV_UPLOAD || os == OTA_SRV_VERIFY) {
            return;
        }
    }

    app_id_t prev = s_stack[s_depth - 1];
    s_depth--;

    const app_id_t leaving = s_cur;

    lv_obj_t *cur = s_page[s_cur];

    /* 目标页先显示出来，再把当前页从它上面滑下去 */
    lv_obj_remove_flag(s_page[prev], LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_y(s_page[prev], 0);
    lv_obj_move_to_index(cur, -1);      /* 当前页必须在最上层，才有"盖着滑走"的效果 */

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, cur);
    lv_anim_set_values(&a, lv_obj_get_y(cur), BSP_LCD_V_RES);
    lv_anim_set_duration(&a, 220);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&a, anim_set_y);
    lv_anim_set_completed_cb(&a, anim_hide_done);   /* 动画结束才把当前页藏起来 */
    lv_anim_start(&a);

    s_cur = prev;
    sb_to_front();
    sb_restyle();

    /* 从"关于"退回设置页：关掉热点（返回不走 page_show，单独处理） */
    if (leaving == APP_ABOUT && prev != APP_ABOUT) {
        ota_server_stop();
    }
}

/* ---------------- 滑动返回 ---------------- */

/* 水平滑动超过这个像素就返回上一页（左右方向都算，方便单手） */
#define SWIPE_BACK_PX   110

/* 只有从屏幕左侧 1/3 起手才算返回手势。
 * 整屏都能滑的话，在列表/卡片上横向拖一下就误触发返回；
 * 限定左边缘后，中间和右侧区域随便滑都不会退出当前页。 */
#define SWIPE_EDGE_W    (BSP_LCD_H_RES / 3)

static bool       s_sw_tracking = false;
static bool       s_sw_fired    = false;
static bool       s_sw_edge     = false;    /* 本次按下是否落在左 1/3 */
static lv_point_t s_sw_start;

/* 亮度页：按下点落在滑块（含余量）的命中带里时，本次按下不判返回手势。
 *
 * 为什么用几何判定而不是 lv_indev_get_active_obj()：
 * 滑块对象只有 28 px 高，LVGL 内建的扩展点击区也只有 LV_DPX(8)。
 * 手指压在轨道上方/下方几像素时，视觉上就是在"抓滑块"，但 active_obj
 * 可能还是页面或卡片；30 ms 轮询正好读到那一刻，就误判成横滑返回。
 * 直接按矩形加余量判断：按下瞬间就能定，不依赖 LVGL 的输入状态机。 */
#define BR_HIT_PAD_X   24
#define BR_HIT_PAD_Y   26

static bool point_on_bright_slider(lv_point_t p)
{
    if (s_cur != APP_BRIGHT || s_br_slider == NULL || !lv_obj_is_valid(s_br_slider)) {
        return false;
    }

    lv_area_t a;
    lv_obj_get_coords(s_br_slider, &a);   /* 绝对坐标，页面全屏无偏移 */
    return (p.x >= a.x1 - BR_HIT_PAD_X) && (p.x <= a.x2 + BR_HIT_PAD_X) &&
           (p.y >= a.y1 - BR_HIT_PAD_Y) && (p.y <= a.y2 + BR_HIT_PAD_Y);
}

/* 30 ms 轮询一次指针：LVGL 的手势事件默认没开（LV_USE_GESTURE_RECOGNITION=0），
 * 自己看按下起点的位移，判断是不是一次横滑，两个方向都支持。 */

/* 密码浮层是否打开（实现在 WiFi 子页那一节）。打开时整页禁手势：
 * 软键盘上换行/切符号很容易带上横向位移，那时返回上一层是最坏的结果。 */
static bool wifi_modal_open(void);

static void swipe_poll_cb(lv_timer_t *t)
{
    (void)t;

    /* lv_indev_active() 只在 LVGL 内部处理输入时有效，定时器里必须自己找 */
    static lv_indev_t *indev = NULL;
    if (indev == NULL) {
        for (lv_indev_t *i = lv_indev_get_next(NULL); i != NULL; i = lv_indev_get_next(i)) {
            if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER) {
                indev = i;
                break;
            }
        }
        if (indev == NULL) {
            return;
        }
    }

    if (lv_indev_get_state(indev) != LV_INDEV_STATE_PRESSED) {
        s_sw_tracking = false;
        s_sw_fired    = false;
        return;
    }

    /* 当前页不接受手势返回：本次按下直接作废（fired 置位，松手才复位）。
     * 亮度页不整页禁，只有起手点在滑块命中带里时才不算返回（见下）。 */
    if (s_cur == APP_HOME) {
        s_sw_tracking = false;
        s_sw_fired    = true;
        return;
    }

    /* 密码浮层开着时一律不返回（键盘上的横滑太多了） */
    if (wifi_modal_open()) {
        s_sw_tracking = false;
        s_sw_fired    = true;
        return;
    }

    lv_point_t p = {0};
    lv_indev_get_point(indev, &p);

    if (!s_sw_tracking) {
        s_sw_tracking = true;
        s_sw_start    = p;
        /* 起手位置同时决定两件事：在不在左 1/3，以及是不是在拖亮度滑块。
         * 在滑块带上就彻底不判返回 —— 手指从轨道上横拖是在调亮度。 */
        s_sw_edge     = (p.x < SWIPE_EDGE_W) && !point_on_bright_slider(p);
        return;
    }

    int dx = (int)p.x - (int)s_sw_start.x;
    int dy = (int)p.y - (int)s_sw_start.y;
    int adx = (dx < 0) ? -dx : dx;
    int ady = (dy < 0) ? -dy : dy;

    /* 左 1/3 起手 + 横滑足够远 + 明显比竖向大 → 认为是一次滑动返回
     * （起手点是否算数已在上面定好：APP_HOME 不判，亮度滑块带上不判） */
    if (!s_sw_fired && s_sw_edge && adx >= SWIPE_BACK_PX && adx > ady * 2) {
        s_sw_fired = true;
        ESP_LOGI(TAG, "滑动返回：dx=%d dy=%d 起手 x=%d", dx, dy, (int)s_sw_start.x);
        page_back();
    }
}

/* ---------------- 桌面 ---------------- */

static void home_app_cb(lv_event_t *e)
{
    app_id_t id = (app_id_t)(intptr_t)lv_event_get_user_data(e);
    ESP_LOGI(TAG, "点击图标：app=%d", (int)id);
    page_show(id, true);
}

/* App 图标块：淡色渐变底 + 同色系深图标。
 * 早先是高饱和渐变配白色图标，和淡蓝紫壁纸放一起显得"重"；
 * 改成浅底深字后，四个块在壁纸上是一层薄薄的色片，观感更接近 iOS 浅色。 */
static lv_obj_t *app_tile(lv_obj_t *parent, int x, int y, i18n_str_t label,
                          uint32_t c1, uint32_t c2, uint32_t c_ico,
                          const char *glyph, app_id_t id)
{
    lv_obj_t *holder = plain(parent);
    lv_obj_set_pos(holder, x, y);
    lv_obj_set_size(holder, 96, 124);
    lv_obj_add_flag(holder, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(holder, home_app_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);

    lv_obj_t *inner = plain(holder);
    lv_obj_set_size(inner, 96, 96);
    lv_obj_set_pos(inner, 0, 0);
    /* 图标方块本身也接一次点击：手指落在实测覆盖面积最大的这块上，
     * 双重保险，避免命中判定落在非可点的子对象上导致"点了没反应"。 */
    lv_obj_add_flag(inner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(inner, home_app_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    lv_obj_set_style_radius(inner, 24, LV_PART_MAIN);
    lv_obj_set_style_bg_color(inner, lv_color_hex(c1), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(inner, lv_color_hex(c2), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(inner, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(inner, LV_OPA_COVER, LV_PART_MAIN);
    /* 按下时压暗，模拟 iPadOS 的图标按压反馈 */
    lv_obj_set_style_bg_opa(inner, LV_OPA_70, LV_STATE_PRESSED);

    lv_obj_t *ico = icon_glyph(inner, glyph, c_ico, &ui_icon_40);
    lv_obj_center(ico);

    lv_obj_t *l = mk_label(holder);
    lv_label_set_text(l, i18n_t(label));
    lv_obj_set_style_text_font(l, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TXT), LV_PART_MAIN);
    lv_obj_set_width(l, 96);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_pos(l, 0, 102);

    return holder;
}

/* ---------------- 桌面系统状态：内存 / TF 卡 ---------------- */

/* 内部 RAM 三段统计 —— 主页占率条和信息页内存条**必须**走这一个函数。
 *
 * 以前两处各算一套：主页用 heap_caps 的 total/free（分母约 462 KB，
 * 只算动态堆），信息页用硬件 768 KB 减去 free（分母含静态段 + 启动预留
 * 那 306 KB）。同一时刻主页显示 50%、信息页显示 70%，看着就像两处数据打架。
 * 现在统一按硬件容量算：预留也算"被占着"，因为它确实应用拿不到。
 *
 * 为什么分母不用默认堆：默认堆里并了 32 MB PSRAM，按它算永远是几个百分点，
 * 完全看不出内部 RAM 的运行时压力。 */
typedef struct {
    unsigned hw_kb;      /* 硬件标称内部 RAM（SOC_DRAM_HIGH - SOC_DRAM_LOW） */
    unsigned heap_kb;    /* heap_caps 实际管到的部分 */
    unsigned free_kb;    /* 当前空闲 */
    unsigned rsvd_kb;    /* hw - heap：静态段 + 启动预留，应用拿不到 */
    unsigned used_kb;    /* hw - free：含预留 */
    unsigned pct;        /* used / hw，四舍五入，0~100 */
} mem_stat_t;

static mem_stat_t mem_stat(void)
{
    mem_stat_t m = { 0 };

    const size_t total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t fre   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);

    m.hw_kb   = UI_RAM_HW_KB;
    m.heap_kb = (unsigned)(total / 1024u);
    m.free_kb = (unsigned)(fre / 1024u);
    m.rsvd_kb = m.hw_kb > m.heap_kb ? m.hw_kb - m.heap_kb : 0u;
    m.used_kb = m.hw_kb > m.free_kb ? m.hw_kb - m.free_kb : 0u;

    if (m.hw_kb == 0u) {
        return m;                   /* 调用方用 hw_kb == 0 判不可用 */
    }

    m.pct = (unsigned)(((uint64_t)m.used_kb * 100u + m.hw_kb / 2u) / m.hw_kb);
    if (m.pct > 100u) {
        m.pct = 100u;
    }
    return m;
}

/* 容量格式化：大卡用 GB 一位小数，小卡用 MB 整数 */
static void fmt_cap(char *buf, size_t n, uint64_t used_kb, uint64_t total_kb)
{
    if (total_kb >= 1024u * 1024u) {
        const unsigned u10 = (unsigned)(used_kb * 10u / (1024u * 1024u));
        const unsigned t10 = (unsigned)(total_kb * 10u / (1024u * 1024u));
        snprintf(buf, n, "%u.%u / %u.%u GB", u10 / 10u, u10 % 10u, t10 / 10u, t10 % 10u);
    } else {
        snprintf(buf, n, "%u / %u MB",
                 (unsigned)(used_kb / 1024u), (unsigned)(total_kb / 1024u));
    }
}

/* 每 400 ms 调一次的刷新，文字都带死区。 */
static void home_stat_update(int64_t now_us)
{
    (void)now_us;

    if (s_cur != APP_HOME) {
        return;                     /* 看不见就不写文字，省掉重排 */
    }

    /* ---- 设备台数：整数变了才写（稳态完全不重绘） ----
     * 大字 = 已识别且在线的 OTA 设备；右上角只在真有设备掉线时才出现，
     * 平时（离线 0 台）整条隐藏，避免又出现一个"看不懂的第二数字"。 */
    const int online = dev_table_online_count();
    if (online != s_home_online_shown) {
        s_home_online_shown = online;
        set_txt_fmt(s_home_online, "%d", online);
    }

    const int offl = dev_table_offline_count();
    if (offl != s_home_devoff_shown) {
        s_home_devoff_shown = offl;
        if (offl <= 0) {
            lv_obj_add_flag(s_home_dev_off, LV_OBJ_FLAG_HIDDEN);
        } else {
            set_txt_fmt(s_home_dev_off, i18n_t(H_DEV_OFFLINE_FMT), (unsigned)offl);
            lv_obj_remove_flag(s_home_dev_off, LV_OBJ_FLAG_HIDDEN);
        }
    }

    /* ---- 内存：2% 死区（内部 RAM 的 1% ≈ 7.7 KB，稳态下进度条不重绘） ---- */
    const mem_stat_t ms = mem_stat();
    if (ms.hw_kb > 0u
        && (s_home_mem_shown < 0 || abs((int)ms.pct - s_home_mem_shown) >= 2)) {
        s_home_mem_shown = (int)ms.pct;
        set_txt_fmt(s_home_mem_pct, "%u%%", ms.pct);
        lv_bar_set_value(s_home_mem_bar, (int32_t)ms.pct, LV_ANIM_OFF);
    }

    /* ---- TF 卡：只读 bsp_sdcard 的缓存，不碰文件系统 ---- */
    uint64_t tk = 0;
    uint64_t fk = 0;
    if (bsp_sdcard_usage(&tk, &fk)) {
        char cap[40];
        fmt_cap(cap, sizeof(cap), tk > fk ? tk - fk : 0, tk);
        set_txt(s_home_tf, cap);              /* set_txt 自带判重 */
        if (s_tf_shown != 1) {
            s_tf_shown = 1;
            lv_obj_set_style_text_color(s_home_tf, lv_color_hex(C_TXT), LV_PART_MAIN);
        }
    } else if (s_tf_shown != -1) {
        s_tf_shown = -1;
        set_txt(s_home_tf, i18n_t(H_TF_NONE));
        lv_obj_set_style_text_color(s_home_tf, lv_color_hex(C_SUB), LV_PART_MAIN);
    }
}

static void build_home(lv_obj_t *page)
{
    /* 状态栏不在这里建：它是全局的（s_sb），浮在所有页之上，见 build_status_bar() */

    /* ---- 左：网络 widget ----
     * 底和右卡一样是实底白（原来是 80% 半透明，两张卡摆一起色差明显）。
     * 下面三行的行距从 32 放到 41：原来最后一行停在 y=172，
     * 卡高 236、小字行高 19，底下空出 45 px，比左右 24 px 内边距宽出一截，
     * 看着像"内容没填满"。三行等距摊到 108 / 149 / 190 之后，
     * 底边留白 236-190-19 = 27，和右卡 TF 行（同样 y=190）对齐。
     *
     * 标签 20→16、IP 42→55：原来标签底 38 紧贴 IP 顶 42（只隔 4 px），
     * 而 IP 底 74 到 LINK 行 108 却空着 34 px，上下严重不对称，看着就是
     * "标题黏在 IP 上、IP 下面挂了块空"。按行盒算，改成上 21 / 下 21
     * （55-16-18 = 21，108-55-32 = 21），数字落在整块的视觉中心。
     * 标签同时与右卡 DEVICES 的 y=16 对齐，两卡首行同一基线。 */
    lv_obj_t *c1 = card(page, 32, 56, 466, 236, 24);
    lv_obj_set_style_border_width(c1, 0, LV_PART_MAIN);

    text(c1, i18n_t(H_NETWORK), UI_F_SMALL, C_SUB, 24, 16);
    s_home_ip = text(c1, "0.0.0.0", UI_F_LARGE, C_TXT, 24, 55);

    text(c1, i18n_t(H_LINK), UI_F_SMALL, C_SUB, 24, 108);
    s_home_link = text(c1, "--", UI_F_SMALL, C_TXT, 0, 108);
    lv_obj_align(s_home_link, LV_ALIGN_TOP_RIGHT, -24, 108);

    text(c1, i18n_t(H_DHCP_LEASE), UI_F_SMALL, C_SUB, 24, 149);
    s_home_lease = text(c1, "0", UI_F_SMALL, C_TXT, 0, 149);
    lv_obj_align(s_home_lease, LV_ALIGN_TOP_RIGHT, -24, 149);

    text(c1, i18n_t(H_FREE_HEAP), UI_F_SMALL, C_SUB, 24, 190);
    s_home_heap = text(c1, "0 KB", UI_F_SMALL, C_TXT, 0, 190);
    lv_obj_align(s_home_heap, LV_ALIGN_TOP_RIGHT, -24, 190);

    /* ---- 右：设备 / 运行状态（在线台数 + 内存 + TF 卡） ----
     * 这里原来是 CPU 折线（60 点、每秒推一个点）。换成"在线设备台数"的理由：
     * 主页是用户一进来就会看的位置，而"现在有几台设备能升、有几台掉线了"
     * 才是这个工具的主信息；CPU 占用率属于开发期数据，信息页里仍有百分比。
     * 顺带也去掉了每秒一次的整卡重绘（"主页一直闪"的老来源）。
     *
     * 卡片是实底白，不做半透明：半透明意味着每次重绘都要把下面的渐变壁纸
     * 重新合成一遍，而且两张卡摆一起能有肉眼可见的色差。 */
    lv_obj_t *c2 = card(page, 526, 56, 466, 236, 24);
    lv_obj_set_style_border_width(c2, 0, LV_PART_MAIN);

    text(c2, i18n_t(H_DEVICES), UI_F_SMALL, C_SUB, 24, 16);

    /* 大号数字 = 已识别且在线的 OTA 设备台数。
     * 之前这里还有一个右上角"共 N 台"，取自设备表的 used 槽位数 ——
     * 而表里凡是拿到 DHCP 租约的主机都会占一槽（PC、手机、打印机都算），
     * 于是"共 5 台 / 在线 1 台"这种数字对用户毫无意义。
     * 现在右上角只在真有已识别设备掉线时显示"N 台离线"，平时隐藏。 */
    s_home_online = text(c2, "-", UI_F_LARGE, C_TXT, 24, 40);
    text(c2, i18n_t(H_DEV_ONLINE), UI_F_SMALL, C_SUB, 24, 88);

    s_home_dev_off = text(c2, "", UI_F_SMALL, C_SUB, 0, 56);
    lv_obj_align(s_home_dev_off, LV_ALIGN_TOP_RIGHT, -24, 56);
    lv_obj_add_flag(s_home_dev_off, LV_OBJ_FLAG_HIDDEN);   /* 0 台离线 → 不占位 */

    /* 细分隔线：设备区 / 运行状态区各占一半，视觉上分得开 */
    lv_obj_t *dsep = plain(c2);
    lv_obj_set_pos(dsep, 24, 118);
    lv_obj_set_size(dsep, 466 - 48, 1);
    lv_obj_set_style_bg_color(dsep, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dsep, LV_OPA_COVER, LV_PART_MAIN);

    /* 内部 RAM 行：标签 + 右侧百分比（同一行），进度条单独占下一行。
     *
     * 原来三者挤在一行：标签 x=24、进度条 x=78。中文"内存"只有 32 px 还看不出来，
     * 英文 "MEMORY" 在 16 px 下约 66 px，直接压到进度条头上。
     * 这一行的高度是随语言浮动的（"TF CARD" 也比 "TF 卡" 宽），
     * 横向顺排就得先量文字宽度，量早了 coords 还没算出来；
     * 改成上下两行最稳：进度条固定 x=24、占满卡片内宽，任何语言都不会撞。
     *
     * 标签叫 "INTERNAL RAM" / "内部 RAM" 而不是 "MEMORY"：这块板子上同时有
     * 32 MB PSRAM 和 8 MB flash 分区，"MEMORY" 到底是哪一个说不清；而这条
     * 数字只统计片内堆（MALLOC_CAP_INTERNAL），和信息页那行同名同源。 */
    text(c2, i18n_t(H_MEM), UI_F_SMALL, C_SUB, 24, 138);

    s_home_mem_pct = text(c2, "--", UI_F_SMALL, C_TXT, 0, 138);
    lv_obj_align(s_home_mem_pct, LV_ALIGN_TOP_RIGHT, -24, 138);

    s_home_mem_bar = lv_bar_create(c2);
    lv_obj_remove_flag(s_home_mem_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_home_mem_bar, 24, 166);
    lv_obj_set_size(s_home_mem_bar, 466 - 48, 8);   /* 卡片内宽，左右各留 24 px */
    lv_bar_set_range(s_home_mem_bar, 0, 100);
    lv_bar_set_value(s_home_mem_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_home_mem_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_home_mem_bar, lv_color_hex(0xE9E9EE), LV_PART_MAIN);
    lv_obj_set_style_radius(s_home_mem_bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_home_mem_bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);

    /* TF 卡行：只读缓存，不碰文件系统（f_getfree 要遍历 FAT，会卡 LVGL 任务） */
    text(c2, i18n_t(H_TF), UI_F_SMALL, C_SUB, 24, 190);
    s_home_tf = text(c2, i18n_t(H_TF_NONE), UI_F_SMALL, C_SUB, 0, 190);
    lv_obj_align(s_home_tf, LV_ALIGN_TOP_RIGHT, -24, 190);

    /* ---- 图标网格：4 个居中排布，4*96 + 3*32 = 480，(1024-480)/2 = 272 ---- */
    app_tile(page, 272, 322, A_DEVICES,  0xEAF3FF, 0xD4E6FF, 0x1A63C8, ICO_DEVICES,  APP_DEVICES);
    app_tile(page, 400, 322, A_UPGRADE,  0xE8F9EF, 0xD0F1DD, 0x127A3E, ICO_UPGRADE, APP_UPGRADE);
    app_tile(page, 528, 322, A_INFO,     0xF3ECFF, 0xE3D4FF, 0x6B34C0, ICO_INFO,     APP_INFO);
    app_tile(page, 656, 322, A_SETTINGS, 0xF2F2F7, 0xE4E4EC, 0x4A4C5A, ICO_SETTINGS, APP_SETTINGS);

    /* ---- 底部浮条：工具名 + 副标题 + 版本 ---- */
    lv_obj_t *dock = pill(page, 32, 516, 960, 56, C_CARD, LV_OPA_70);

    lv_obj_t *dic = icon_glyph(dock, ICO_UPLOAD, C_BLUE, &ui_icon_24);
    lv_obj_align(dic, LV_ALIGN_LEFT_MID, 24, 0);

    lv_obj_t *dn = mk_label(dock);
    lv_label_set_text(dn, APP_NAME);
    lv_obj_set_style_text_font(dn, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(dn, lv_color_hex(C_TXT), LV_PART_MAIN);
    lv_obj_align(dn, LV_ALIGN_LEFT_MID, 60, 0);

    /* 原来的副标题 "Ethernet + Wi-Fi" 已按需求去掉，浮条只留工具名 + 版本 */

    lv_obj_t *dv = mk_label(dock);
    lv_label_set_text(dv, APP_VERSION);
    lv_obj_set_style_text_font(dv, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(dv, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_align(dv, LV_ALIGN_RIGHT_MID, -28, 0);
}

/* ---------------- 设备列表 ---------------- */

static int ip_a(uint32_t ip) { return (int)(ip & 0xFF); }
static int ip_b(uint32_t ip) { return (int)((ip >> 8) & 0xFF); }
static int ip_c(uint32_t ip) { return (int)((ip >> 16) & 0xFF); }
static int ip_d(uint32_t ip) { return (int)((ip >> 24) & 0xFF); }

/* 界面上显示的 MAC 用设备自报的 staMac（/device 的 staMac 字段），
 * 不是 DHCP 租约里记的链路层 MAC —— 这台 colorscaping 两者不同：
 * 以太网口 …:D3，WiFi STA …:D0（hostname WAC_CS_7E2FD0 也是 D0）。
 * 文档 device 信息里只定义了 staMac，显示它才和文档/设备标签对得上。
 *
 * REST 通道把 staMac 放在 id.uid 前 6 字节、后 10 字节补 0；私有协议通道的
 * uid 是 16 字节随机串，后 10 字节不会是全 0，所以用这个特征区分来源，
 * 避免把随机 UID 当前 6 字节 MAC 画出来。识别不出就退回链路层 MAC。 */
static const char *entry_mac_str(const dev_entry_t *e)
{
    if (e->identified) {
        static const uint8_t zero[DEV_UID_LEN] = {0};
        static const uint8_t tail[DEV_UID_LEN - 6] = {0};
        if (memcmp(e->id.uid + 6, tail, sizeof(tail)) == 0 &&
            memcmp(e->id.uid, zero, 6) != 0) {
            return dev_mac_str(e->id.uid);
        }
    }
    return dev_mac_str(e->mac);
}

static void open_detail(int idx)
{
    s_detail_idx = idx;
    page_show(APP_DETAIL, true);
}

static void dev_row_cb(lv_event_t *e)
{
    open_detail((int)(intptr_t)lv_event_get_user_data(e));
}

/* 「型号 | 设备名」一行三块：型号（主色）、竖线分隔符（C_SUB）、设备名（C_TXT2）。
 *
 * 竖线紧跟型号，位置按实测宽度算，不落在固定列上 —— 型号是自由文本，
 * 长短差一倍，固定列会把竖线推到离型号很远的地方，那看起来像表格的列
 * 分隔线，不像"这两个字段是一组"。
 *
 * 型号最多吃掉可用宽的 45%：超过就 DOTS 截断，把宽度让给设备名。
 * 同型号接 4-8 台时，型号那一列逐行相同，认台全靠后面的设备名。 */
static void draw_model_name(lv_obj_t *parent, const char *model, const char *name,
                            int x, int y, int xright)
{
    const int gap = 8;
    int mw = text_w(model, UI_F_BASE);
    int cap = (xright - x) * 45 / 100;

    if (mw > cap) {
        mw = cap;
    }

    lv_obj_t *m = text(parent, model, UI_F_BASE, C_TXT, x, y);
    /* +1：宽度恰好等于文本宽时，字体内部的进位差 1 px 就会触发换行，
     * 换行后第二行压在 IP/MAC 上。DOTS 只在真的放不下时补省略号。 */
    lv_obj_set_width(m, mw + 1);
    lv_label_set_long_mode(m, LV_LABEL_LONG_MODE_DOTS);

    int xb = x + mw + gap;
    text(parent, "|", UI_F_BASE, C_SUB, xb, y);

    int xn = xb + text_w("|", UI_F_BASE) + gap;
    lv_obj_t *nm = text(parent, name[0] != '\0' ? name : "-", UI_F_BASE, C_TXT2, xn, y);
    int wn = xright - xn;
    lv_obj_set_width(nm, wn < 60 ? 60 : wn);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_DOTS);
}

static uint32_t dev_sig(const dev_entry_t *s, int n)
{
    uint32_t h = 2166136261u ^ (uint32_t)n;

    for (int i = 0; i < n; i++) {
        h = h * 16777619u ^ s[i].ip;
        h = h * 16777619u ^ (uint32_t)((s[i].online ? 1u : 0u) | (s[i].identified ? 2u : 0u));
        for (int k = 0; k < 4; k++) {
            h = h * 16777619u ^ s[i].id.fw_ver[k];
        }
        for (const char *p = s[i].id.model; *p != '\0'; p++) {
            h = h * 16777619u ^ (uint8_t)*p;
        }
    }
    return h;
}

static void build_dev_list(void)
{
    dev_entry_t *snap = s_dsnap;
    int cnt = dev_table_snapshot(snap, APP_DEV_MAX);

    lv_obj_clean(s_dev_list);

    if (cnt == 0) {
        lv_obj_t *empty = card(s_dev_list, 0, 0, 984, 120, 18);
        lv_obj_t *l = mk_label(empty);
        /* 没链路和设备表为空是两件事：前者请用户插网线，后者请用户开设备。
         * 链路断开时上层已把表清空，光靠 "No device yet" 会让人以为设备没启动。 */
        if (!net_eth_link_up()) {
            lv_label_set_text(l, i18n_t(S_NO_LINK_HINT));
        } else {
            lv_label_set_text(l, i18n_t(S_NO_DEVICE_HINT));
        }
        lv_obj_set_style_text_font(l, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(l, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(l);
        return;
    }

    for (int i = 0; i < cnt; i++) {
        const dev_entry_t *e = &snap[i];
        int y = i * 104;

        lv_obj_t *r = card(s_dev_list, 0, y, 984, 92, 18);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, dev_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *dot = plain(r);
        lv_obj_set_size(dot, 10, 10);
        lv_obj_set_pos(dot, 24, 26);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(e->online ? C_GREEN : C_SUB), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

        if (e->identified) {
            /* 顺序：**先 systemType（型号），再 deviceName**，中间用竖线分隔。
             * 设备页和升级页同序；详情页仍是 deviceName 在前，这轮不动。
             * 右边界 688 = 固件胶囊 x=700 再留 12 空隙。 */
            char mname[40];
            dev_model_display(e->id.model, mname, sizeof(mname));
            if (mname[0] == '\0') {
                snprintf(mname, sizeof(mname), "%s", i18n_t(S_UNKNOWN));
            }
            draw_model_name(r, mname, e->hostname, 48, 18, 688);

            char sub[64];
            snprintf(sub, sizeof(sub), "%d.%d.%d.%d    %s",
                     ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip), entry_mac_str(e));
            text(r, sub, UI_F_SMALL, C_SUB, 48, 50);
        } else {
            text(r, i18n_t(S_UNKNOWN_HOST), UI_F_BASE, C_SUB, 48, 18);

            char sub[64];
            snprintf(sub, sizeof(sub), "%d.%d.%d.%d    %s",
                     ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip),
                     i18n_t(S_LEASES_ONLY));
            text(r, sub, UI_F_SMALL, C_SUB, 48, 50);
        }

        /* 右侧：固件胶囊 + 箭头 */
        lv_obj_t *chip = pill(r, 700, 32, 210, 30, 0xF2F2F7, LV_OPA_COVER);
        lv_obj_t *cl = mk_label(chip);
        if (e->identified) {
            lv_label_set_text_fmt(cl, i18n_t(D_FW),
                                  e->id.fw_ver[0], e->id.fw_ver[1], e->id.fw_ver[2], e->id.fw_ver[3]);
        } else {
            lv_label_set_text(cl, i18n_t(D_FW_NONE));
        }
        lv_obj_set_style_text_font(cl, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(cl, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(cl);

        text(r, ">", UI_F_BASE, C_SUB, 932, 32);
    }
}

/* ---------------- 设备详情 ---------------- */

static void upg_select_ip(uint32_t ip);      /* 定义在升级页那一节 */

static void dt_upgrade_cb(lv_event_t *e)
{
    (void)e;

    /* "升级这台"＝把它设成升级页的唯一目标（现在是单选，不是追加） */
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    if (s_detail_idx >= 0 && s_detail_idx < n && snap[s_detail_idx].ip != 0) {
        upg_select_ip(snap[s_detail_idx].ip);
    }
    page_show(APP_UPGRADE, true);
}

static lv_obj_t *kv_row_at(lv_obj_t *parent, const char *k, int xk, int xv, int y, lv_obj_t **out)
{
    text(parent, k, UI_F_SMALL, C_SUB, xk, y);
    lv_obj_t *v = text(parent, "-", UI_F_BASE, C_TXT, xv, y - 4);
    if (out) {
        *out = v;
    }
    return v;
}

/* 左列：标签 24、值 240；右列：标签 520、值 736。
 * 值宽 240（左）/ 228（右），够放 17 字符的 MAC 和 12 字符的型号。 */
static void build_detail(lv_obj_t *page)
{
    /* 上卡：这台设备是谁 + 5 个模块各自跑什么版本。
     * 下卡：IP / MAC / restVer / dateCode / accessoryType —— 排障时才看的信息。
     *
     * 为什么这么分：判断"要不要升、升哪个模块"只看上卡；下卡是接线和身份核对。
     * 原来 11 项平铺一列，型号和版本被 MAC 夹在中间，扫一眼找不到重点。 */
    lv_obj_t *a = card(page, 20, CONTENT_Y, 984, 152, 20);

    /* 标题区按"字段名小字在上、值在下"排，和下面那排模块版本用同一个逻辑：
     * 左上角就是 deviceName，右边紧跟 systemType，扫一眼能对上自己是哪个字段，
     * 不会把设备名和型号看混。
     *
     * 两个值同字号（UI_F_XLARGE，34 px ASCII）、同颜色（C_TXT）：字段名已经由
     * 上面那行小字交代清楚了，值本身没有主次之分。中文设备名没有 34 px 字形，
     * 会由 i18n.c 的 fallback 画成 30 px，不出方框。 */
    text(a, "deviceName", UI_F_SMALL, C_SUB, 24, 8);
    s_dt_host = text(a, "-", UI_F_XLARGE, C_TXT, 24, 30);
    lv_obj_set_width(s_dt_host, 460);
    lv_label_set_long_mode(s_dt_host, LV_LABEL_LONG_MODE_DOTS);

    text(a, "systemType", UI_F_SMALL, C_SUB, 504, 8);
    s_dt_model = text(a, "-", UI_F_XLARGE, C_TXT, 504, 30);
    lv_obj_set_width(s_dt_model, 452);
    lv_label_set_long_mode(s_dt_model, LV_LABEL_LONG_MODE_DOTS);

    lv_obj_t *sep = plain(a);
    lv_obj_set_pos(sep, 24, 80);
    lv_obj_set_size(sep, 936, 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);

    /* 5 列 controller 固件：主控 IOTM、子板 SCM，加三个外挂模组（DMX 排第三）。
     * RGBWW 那列去掉了 —— 它是 controller 后面接的灯具，不是这台设备的一部分。
     *
     * 列宽 180（不是 936/5 的 187）：最后一列从 24+4*180=744 起，
     * 加 174 的宽度是 918，落在卡片 944 的可用宽度里，不会压到右边框。 */
    static const char *SLOT[FW_SLOT_NUM] = {"IOTM", "SCM", "DMX", "ELV", "PANEL"};

    for (int i = 0; i < FW_SLOT_NUM; i++) {
        const int x = 24 + i * 180;
        text(a, SLOT[i], UI_F_SMALL, C_SUB, x, 92);
        s_fw_slot[i] = text(a, "-", UI_F_BASE, C_SUB, x, 114);
        lv_obj_set_width(s_fw_slot[i], 174);
        lv_label_set_long_mode(s_fw_slot[i], LV_LABEL_LONG_MODE_DOTS);
    }

    /* 下卡：行距 42。左列 4 项（网络身份，IP 排第一 —— 敲 readdcm 选第几台、
     * 对日志都用 IP 定位），右列 3 项（软硬件信息）。 */
    lv_obj_t *b = card(page, 20, CONTENT_Y + 168, 984, 220, 20);

    kv_row_at(b, i18n_t(DT_IP), 24, 240, 24, &s_dt_ip);
    kv_row_at(b, i18n_t(DT_MAC), 24, 240, 66, &s_dt_mac);
    kv_row_at(b, i18n_t(DT_AP_MAC), 24, 240, 108, &s_dt_apmac);
    kv_row_at(b, i18n_t(DT_BLE_MAC), 24, 240, 150, &s_dt_blemac);

    kv_row_at(b, i18n_t(DT_REST_VER), 520, 736, 24, &s_dt_rest);
    kv_row_at(b, i18n_t(DT_DATE_CODE), 520, 736, 66, &s_dt_date);
    kv_row_at(b, i18n_t(DT_ACC), 520, 736, 108, &s_dt_acc);

    lv_obj_t *btn = plain(page);
    lv_obj_set_pos(btn, 20, 500);
    lv_obj_set_size(btn, 320, 56);
    lv_obj_set_style_radius(btn, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_color(btn, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, dt_upgrade_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *bl = mk_label(btn);
    lv_label_set_text(bl, i18n_t(DT_UPGRADE_THIS));
    lv_obj_set_style_text_font(bl, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(bl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(bl);

    lv_obj_set_style_bg_color(btn, lv_color_hex(0x0060DF), LV_STATE_PRESSED);
}

/* 有值用主文字色、没有用次文字色。
 * 后三列（ELV/DMX/PANEL）在模组没插或没回版本时会一直是空的，
 * 全用主色会让"未知"和"有版本"看起来一样重，扫一眼分不出哪格是真的。 */
static void fw_slot_set(int i, const char *v)
{
    if (i < 0 || i >= FW_SLOT_NUM || s_fw_slot[i] == NULL) {
        return;
    }
    const bool has = (v != NULL && v[0] != '\0');
    set_txt(s_fw_slot[i], has ? v : "-");
    if (s_fw_has[i] != (int)has) {
        s_fw_has[i] = (int)has;
        lv_obj_set_style_text_color(s_fw_slot[i],
                                    lv_color_hex(has ? C_TXT : C_SUB), LV_PART_MAIN);
    }
}

static void detail_fill(int idx)
{
    dev_entry_t *snap = s_dsnap;
    int n = dev_table_snapshot(snap, APP_DEV_MAX);

    if (idx < 0 || idx >= n) {
        set_txt(s_dt_host, i18n_t(S_DEVICE_GONE));
        set_txt(s_dt_model, "-");
        return;
    }

    const dev_entry_t *e = &snap[idx];

    if (e->identified) {
        /* 两个值各占一格，字段名是旁边那行固定的小字标签。
         * hostname 在识别后被 /device 的 deviceName 覆盖，未识别时是 DHCP 主机名。 */
        char mname[40];
        set_txt(s_dt_host, e->hostname[0] ? e->hostname : "-");
        set_txt(s_dt_model, dev_model_display(e->id.model, mname, sizeof(mname)));

        /* 模块 0 = IOTM（主控），1 = SCM（子板）。/device 只给这两个版本。
         * 显示一律用设备报的**原串**（"01.04.0192" / "03.43"）：id.fw_ver[]
         * 是按 major.minor.patch.build 解析出来的数字，三段式会变成
         * "1.4.0.192"，和固件清单里的写法对不上。原串没有再退回数字拼接。 */
        char vb[20];
        if (e->iotm_ver[0] != '\0') {
            fw_slot_set(0, e->iotm_ver);
        } else if (e->id.fw_ver[0] | e->id.fw_ver[1] | e->id.fw_ver[2] | e->id.fw_ver[3]) {
            snprintf(vb, sizeof(vb), "%u.%u.%u.%u",
                     e->id.fw_ver[0], e->id.fw_ver[1], e->id.fw_ver[2], e->id.fw_ver[3]);
            fw_slot_set(0, vb);
        } else {
            fw_slot_set(0, NULL);       /* 全 0 = /device 没给，别画成 0.0.0.0 */
        }

        if (e->scm_ver_raw[0] != '\0') {
            fw_slot_set(1, e->scm_ver_raw);
        } else if (e->scm_ver[0] | e->scm_ver[1] | e->scm_ver[2] | e->scm_ver[3]) {
            snprintf(vb, sizeof(vb), "%u.%u.%u.%u",
                     e->scm_ver[0], e->scm_ver[1], e->scm_ver[2], e->scm_ver[3]);
            fw_slot_set(1, vb);
        } else {
            fw_slot_set(1, NULL);
        }

        /* 后三列是 controller 的外挂模组，/device 不报：
         *   DMX 来自 POST /dmx {"action":6}（DMX 不是"一盏灯"，不走 /fixture），
         *   ELV / PANEL 来自 POST /fixture {"action":3,"addr":<模组地址>} 的 detail.fwVer。
         * 由 dev_rest 的 read_controller_ver() 在设备识别后读一次并落表，
         * 设备升级完由 fw_batch 清标记重取。 */
        fw_slot_set(2, e->mod_dmx);
        fw_slot_set(3, e->mod_elv);
        fw_slot_set(4, e->mod_panel);

        /* accessoryType（文档：0=none，1=0-10V ADC，2=DMX）。
         * 2 表示插了 DMX 模块，是选固件时最该看一眼的信息。 */
        switch (e->acc_type) {
        case 0:  set_txt(s_dt_acc, "-");                break;
        case 1:  set_txt(s_dt_acc, "0-10V");            break;
        case 2:  set_txt(s_dt_acc, "DMX");              break;
        default: set_txt(s_dt_acc, i18n_t(S_UNKNOWN));  break;   /* 0xFF：设备没报 */
        }

        /* 以下两项是 /device 的原始字符串，设备没报就显示 "-" */
        set_txt(s_dt_rest, e->rest_ver[0] ? e->rest_ver : "-");
        set_txt(s_dt_date, e->date_code[0] ? e->date_code : "-");

        set_txt(s_dt_apmac,
                (e->ap_mac[0] | e->ap_mac[1] | e->ap_mac[2] |
                 e->ap_mac[3] | e->ap_mac[4] | e->ap_mac[5]) ? dev_mac_str(e->ap_mac) : "-");
        set_txt(s_dt_blemac,
                (e->ble_mac[0] | e->ble_mac[1] | e->ble_mac[2] |
                 e->ble_mac[3] | e->ble_mac[4] | e->ble_mac[5]) ? dev_mac_str(e->ble_mac) : "-");
    } else {
        set_txt(s_dt_host, i18n_t(S_UNKNOWN_HOST));
        set_txt(s_dt_model, "-");       /* 没识别 = 没有 systemType */
        for (int i = 0; i < FW_SLOT_NUM; i++) {
            fw_slot_set(i, NULL);
        }
        set_txt(s_dt_acc, "-");
        set_txt(s_dt_rest, "-");
        set_txt(s_dt_date, "-");
        set_txt(s_dt_apmac, "-");
        set_txt(s_dt_blemac, "-");
    }

    set_txt_fmt(s_dt_ip, "%d.%d.%d.%d", ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip));
    set_txt(s_dt_mac, entry_mac_str(e));
}

/* ---------------- 升级页 ---------------- */

static void build_upg_list(void);
static void build_upg_marks(void);

/* 按当前选中的 Module 挑固件。
 *
 * 之前是"取排序第一的 .bin"，于是选 SCM / DCM 时显示的仍是 IOTM 的包 —— 用户看到
 * 的就是"模块换了、文件没换"。现在按模块匹配（见 upg_fw_score），挑不出来就置
 * s_upg_fw_ok = false，界面会显示"没有可用固件"，而不是拿错包去刷。
 *
 * 同分时取排序靠前的那个；两个产品都有同名模块文件时（colorscaping 与 ventrix 都有
 * IOTM），目前还没有产品选择器，取第一个并在副标题里显示文件名，让人能看出刷的是谁。 */
static void upg_pick_fw(void)
{
    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    if (items == NULL) {
        s_upg_fw_ok = false;
        s_upg_fw_ver[0] = '\0';
        return;
    }

    const int n = fw_store_snapshot(items, FW_STORE_MAX);

    int best = -1;
    int best_score = 0;
    char best_ver[16] = "";

    for (int i = 0; i < n; i++) {
        const int sc = fw_store_module_score(&items[i], fw_module_key(s_upg_module));
        if (sc == 0) {
            continue;
        }

        bool take = false;
        if (sc > best_score) {
            take = true;
        } else if (sc == best_score) {
            /* 同一模块在卡上常常留了多份（旧包没删 + 刚下回来的新包）。
             * 库是按文件名升序的，取"第一个够分的"等于永远挑最旧的那份 —— 于是
             * "下载最新"下完了还是刷旧的。同分时按版本号取大的。 */
            char v[16] = "";
            if (fw_ver_from_name(items[i].name, v, sizeof(v))) {
                take = (best_ver[0] == '\0') || (fw_ver_cmp(v, best_ver) > 0);
            }
        }
        if (!take) {
            continue;
        }

        best = i;
        best_score = sc;
        best_ver[0] = '\0';
        (void)fw_ver_from_name(items[i].name, best_ver, sizeof(best_ver));
    }

    s_upg_fw_ok = (best >= 0);
    s_upg_fw_ver[0] = '\0';
    if (s_upg_fw_ok) {
        s_upg_fw = items[best];
        /* 卡上这个包是什么版本：从文件名推（IOTM-01-04-0196.bin → "01.04.0196"）。
         * 推不出来就留空，界面上"卡上"那行显示 "-"，也不会去做升级/降级的判断。 */
        (void)fw_ver_from_name(s_upg_fw.name, s_upg_fw_ver, sizeof(s_upg_fw_ver));
    }
    /* 换包/换模块/重扫之后，"降级二次确认"必须作废 —— 不能拿上一个包确认过的
     * 那一次点击去刷另一个包。 */
    s_upg_confirm = false;
    free(items);
}

static const char *fwq_txt(fwq_state_t s)
{
    switch (s) {
    case FWQ_WAIT:    return i18n_t(U_WAIT_Q);
    case FWQ_SENDING: return i18n_t(U_UPGRADING);
    case FWQ_OK:      return i18n_t(ST_SUCCESS);
    case FWQ_SAME:    return i18n_t(U_LATEST);
    case FWQ_FAIL:    return i18n_t(ST_FAILED);
    case FWQ_ABORT:   return i18n_t(U_CANCEL);
    default:          return "-";
    }
}

static uint32_t fwq_color(fwq_state_t s)
{
    switch (s) {
    case FWQ_OK:      return C_GREEN;
    case FWQ_SAME:    return C_GREEN;      /* 已是最新也是好结果 */
    case FWQ_FAIL:    return C_RED;
    case FWQ_SENDING: return C_BLUE;
    default:          return C_SUB;
    }
}

/* fw_ota_err_str / fw_ota_result_str 返回的是**固定中文**，那是给串口日志看的；
 * 英文界面用的是 ASCII 字库（ui_font_en_14 只有 0x20-0x7E），把它们直接贴到 label 上
 * 就是一串方块 —— 现场"FAILED 下面几个方块"就是这么来的。屏幕这一侧另走一张表。 */
static i18n_str_t ota_err_id(fw_ota_err_t e)
{
    switch (e) {
    case FW_OTA_ERR_ARG:     return O_ERR_ARG;
    case FW_OTA_ERR_FILE:    return O_ERR_FILE;
    case FW_OTA_ERR_CONNECT: return O_ERR_CONN;
    case FW_OTA_ERR_HTTP:    return O_ERR_HTTP;
    case FW_OTA_ERR_DEVICE:  return O_ERR_DEVICE;
    case FW_OTA_ERR_TIMEOUT: return O_ERR_TIMEOUT;
    case FW_OTA_ERR_ABORT:   return U_CANCEL;      /* 取消不算错误，文案复用 */
    case FW_OTA_OK:          return ST_SUCCESS;
    default:                 return O_ERR_UNKNOWN;
    }
}

/* 设备的 result 码 → 文案。码值和 fw_ota.c 的 fw_ota_result_str 保持一致。 */
static i18n_str_t ota_result_id(int r)
{
    switch (r) {
    case FW_OTA_RESULT_NONE: return O_RES_NONE;
    case 0:                  return ST_SUCCESS;
    case -1:                 return O_RES_DEVFAIL;
    case -2:                 return O_RES_NOSTART;
    case -3:                 return O_RES_IMGBAD;
    case -4:                 return O_RES_FINISH;
    case FW_OTA_RESULT_SAME:  return U_LATEST;      /* -5：与当前镜像相同 */
    case -6:                 return O_RES_SETBOOT;
    case -7:                 return O_RES_BUSY;
    case -8:                 return O_RES_NOPART;
    case -9:                 return O_RES_TOOBIG;
    case -10:                return O_RES_START;
    case -11:                return O_RES_ARG;
    case -12:                return O_RES_WRITE;
    default:                 return O_RES_UNKNOWN;
    }
}

/* 从批次状态里找某个 IP 对应的那台；没有返回 NULL */
static const fwq_dev_t *upg_find_state(const fw_batch_status_t *bs, uint32_t ip)
{
    for (int i = 0; i < bs->n; i++) {
        if (bs->dev[i].ip == ip) {
            return &bs->dev[i];
        }
    }
    return NULL;
}

/**
 * 设备当前运行的、**当前选中模块**的版本（原串，设备怎么写就怎么给）。
 *
 * 五个来源全在设备表里，不需要为了"有没有新版本"再发一条请求：
 *   IOTM  /device.iotmVer
 *   SCM   /device.scmVer
 *   DMX   /dmx {"action":6}          → mod_dmx
 *   ELV   /fixture {"action":3,…}    → mod_elv
 *   PANEL /fixture {"action":3,…}    → mod_panel
 * 后三项由 dev_rest 在识别后读一次就落表（见 dev_table.h 的说明）。
 *
 * @return NULL = 设备没报 / 还没识别 → 界面显示 "-"，也不做版本比较
 */
static const char *upg_dev_ver(const dev_entry_t *e)
{
    if (e == NULL || !e->identified) {
        return NULL;
    }
    switch (s_upg_module) {
    case FW_MOD_IOTM:  return e->iotm_ver[0]    ? e->iotm_ver    : NULL;
    case FW_MOD_SCM:   return e->scm_ver_raw[0] ? e->scm_ver_raw : NULL;
    case FW_MOD_DMX:   return e->mod_dmx[0]     ? e->mod_dmx     : NULL;
    case FW_MOD_ELV:   return e->mod_elv[0]     ? e->mod_elv     : NULL;
    case FW_MOD_PANEL: return e->mod_panel[0]   ? e->mod_panel   : NULL;
    default:           return NULL;
    }
}

/* 点设备条目：单选。只重画列表，不动右卡。 */
static void upg_row_cb(lv_event_t *e)
{
    if (fw_batch_busy()) {
        return;                     /* 升级中不许换目标 */
    }
    const uint32_t ip = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    if (ip == 0 || ip == s_upg_sel_ip) {
        return;
    }
    s_upg_sel_ip = ip;
    /* 换了设备，"这台是不是降级"的结论要重新算，确认状态不能带过去 */
    s_upg_confirm = false;
    build_upg_list();
}

/* "升级这台"（详情页跳过来）：把它设为唯一目标 */
static void upg_select_ip(uint32_t ip)
{
    if (ip != 0) {
        s_upg_sel_ip = ip;
    }
}

static void upg_mod_cb(lv_event_t *e)
{
    if (fw_batch_busy()) {
        return;
    }
    const int m = (int)(intptr_t)lv_event_get_user_data(e);
    if (m < 0 || m >= UPG_MOD_N) {
        return;
    }
    s_upg_module = UPG_MODS[m];
    /* 模块变了，要换的是"哪个包"而不只是高亮：重挑一次固件，
     * 否则选了 SCM 还拿着 IOTM 的包在刷。 */
    upg_pick_fw();
    build_upg_marks();
}

/* 卡上这个包比设备旧，但清单里有更新的版本 —— "下载最新"这条路。
 *
 * 走的是现有的 fw_dl（清单 link → .tmp → MD5 → rename），和"卡里没固件"那个
 * 下载按钮完全同一条链路，只是入口藏在版本块里：用户是看到"卡上更旧"才想下新的，
 * 这一步不该让他离开这一页去找串口命令。 */
static void upg_dl_latest_cb(lv_event_t *e)
{
    (void)e;

    if (fw_batch_busy() || fw_dl_busy()) {
        return;
    }
    if (!fw_catalog_manifest_ok()) {
        ESP_LOGW(TAG, "没有可用的清单，先敲 fwsync 拉一份再下");
        return;
    }
    /* 下载不需要那个"降级二次确认"，顺手作废掉：
     * 否则下完回来按钮还挂着橙色"确认降级"，容易误触。 */
    s_upg_confirm = false;

    (void)bsp_sdcard_mount_now();
    const esp_err_t err = fw_dl_start(UPG_PRODUCT, fw_module_key(s_upg_module));
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "卡上 %s 是 %s，清单最新 %s，开始下载",
                 fw_module_str(s_upg_module),
                 s_upg_fw_ver[0] ? s_upg_fw_ver : "?",
                 s_upg_has_latest ? s_upg_latest : "?");
    } else {
        ESP_LOGE(TAG, "启动下载失败：%s", esp_err_to_name(err));
    }
}

static void upg_start_cb(lv_event_t *e)
{
    (void)e;

    /* 升级中这个按钮就是"取消"：只剩一个按钮，不再另外加控件 */
    if (fw_batch_busy()) {
        fw_batch_cancel();
        return;
    }
    /* 下载中同理 */
    if (fw_dl_busy()) {
        fw_dl_cancel();
        return;
    }

    if (!s_upg_fw_ok) {
        /* 本地没有这个模块的固件 —— 按钮此刻显示的是"下载"，去清单里拉一份。
         * 下完会触发一次重扫，文件挑到了按钮自己会变回"开始升级"。 */
        if (!fw_catalog_manifest_ok()) {
            ESP_LOGW(TAG, "没有可用的清单，先敲 fwsync 拉一份再下");
            return;
        }
        (void)bsp_sdcard_mount_now();
        const esp_err_t derr = fw_dl_start(UPG_PRODUCT, fw_module_key(s_upg_module));
        if (derr != ESP_OK) {
            ESP_LOGE(TAG, "启动下载失败：%s", esp_err_to_name(derr));
        }
        return;
    }

    if (s_upg_sel_ip == 0) {
        return;
    }

    /* 卡上这个包比设备当前跑的版本还旧 —— 不禁止（回滚到旧版本是合理需求），
     * 但也不能一点就刷：第一下只把按钮换成"确认"，第二下才真的发。
     * 8 s 内没有再点就自动退回（见 refresh_cb），避免过一会儿误触。 */
    if (s_upg_vcmp < 0 && !s_upg_confirm) {
        const char *dv = upg_dev_ver(dev_table_find_ip(s_upg_sel_ip));
        s_upg_confirm = true;
        s_upg_confirm_ms = (uint32_t)(esp_timer_get_time() / 1000);
        ESP_LOGW(TAG, "%s 的版本 %s 低于设备当前 %s，等二次确认",
                 s_upg_fw.name, s_upg_fw_ver[0] ? s_upg_fw_ver : "?",
                 dv != NULL ? dv : "?");
        /* 立刻换按钮外观：refresh_cb 400 ms 才跑一拍，等它会把"点了没反应"
         * 的错觉留给用户。s_upg_btn_key 同步成 5，避免下一拍又被改回去。 */
        s_upg_btn_key = 5;
        lv_obj_set_style_bg_color(s_upg_btn, lv_color_hex(C_ORANGE), LV_PART_MAIN);
        set_txt(s_upg_btn_lbl, i18n_t(U_DG_CONFIRM));

        /* 提示行同步改成"再点一次就确认降级"，并把色从橙提成红：
         * 之前只把按钮文字换成"确认"，谁也不知道在确认什么。 */
        s_upg_hint_key = 2;
        set_txt(s_upg_hint, i18n_t(U_DG_TIP));
        lv_obj_set_style_text_color(s_upg_hint, lv_color_hex(C_RED), LV_PART_MAIN);
        lv_obj_remove_flag(s_upg_hint, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    /* 列表是几秒前扫的，卡可能已经被拔：现查一次大小。
     * 用旧 size 发，Content-Length 和实读字节对不上，设备会一直等剩下的。 */
    uint32_t sz = 0;
    if (fw_store_probe(s_upg_fw.path, &sz) != ESP_OK) {
        ESP_LOGE(TAG, "打不开 %s（TF 卡被拔了？）", s_upg_fw.path);
        return;
    }

    fw_item_t it = s_upg_fw;
    it.size = sz;

    const uint32_t ip = s_upg_sel_ip;
    /* expect_ver 传 NULL：由 fw_batch 从文件名推（IOTM-01-04-0196.bin → 01.04.0196），
     * 用来在升级后回读 /device 确认版本真的变了。 */
    esp_err_t err = fw_batch_start(&it, s_upg_module, &ip, 1, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "启动升级失败：%s", esp_err_to_name(err));
    }
}

/* ---------------- 左卡：设备单选 ---------------- */

static void build_upg_list(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);

    lv_obj_clean(s_upg_list);

    if (n == 0) {
        if (s_upg_hdr != NULL) {
            lv_obj_add_flag(s_upg_hdr, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_upg_sep != NULL) {
            lv_obj_add_flag(s_upg_sep, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_upg_cnt != NULL) {
            lv_obj_add_flag(s_upg_cnt, LV_OBJ_FLAG_HIDDEN);
        }

        lv_obj_t *l = mk_label(s_upg_list);
        lv_label_set_text(l, i18n_t(S_NO_DEVICE));
        lv_obj_set_style_text_font(l, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(l, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(l);
        s_upg_sel      = -1;
        s_upg_sel_ip   = 0;
        return;
    }

    if (s_upg_hdr != NULL) {
        lv_obj_remove_flag(s_upg_hdr, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_upg_sep != NULL) {
        lv_obj_remove_flag(s_upg_sep, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_upg_cnt != NULL) {
        lv_obj_remove_flag(s_upg_cnt, LV_OBJ_FLAG_HIDDEN);
        set_txt_fmt(s_upg_cnt, "%d", n);
    }

    /* 按 IP 找回上次选中的那台（顺序可能已经变了），找不到就退回第一台 */
    if (s_upg_sel_ip != 0) {
        s_upg_sel = -1;
        for (int i = 0; i < n; i++) {
            if (snap[i].ip == s_upg_sel_ip) {
                s_upg_sel = i;
                break;
            }
        }
    }
    if (s_upg_sel < 0 || s_upg_sel >= n) {
        s_upg_sel    = 0;
        s_upg_sel_ip = snap[0].ip;
    }

    for (int i = 0; i < n; i++) {
        const dev_entry_t *e = &snap[i];
        const bool sel = (i == s_upg_sel);

        /* 条目 432×56、步进 62：去掉 IP/MAC 那行后一行字就够了，
         * 条目压矮一点，同样 340 高的列表区能多放一台（5 台满屏，第 6 台起滚动）。 */
        lv_obj_t *c = card(s_upg_list, 0, i * 62, 432, 56, 14);
        lv_obj_set_style_border_width(c, sel ? 2 : 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(c, lv_color_hex(sel ? C_BLUE : C_LINE), LV_PART_MAIN);
        if (sel) {
            lv_obj_set_style_bg_color(c, lv_color_hex(0xEAF3FF), LV_PART_MAIN);
        }
        lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(c, upg_row_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)e->ip);

        lv_obj_t *dot = plain(c);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_pos(dot, 16, 24);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(e->online ? C_GREEN : C_SUB), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

        char mname[40];
        dev_model_display(e->identified ? e->id.model : NULL, mname, sizeof(mname));
        if (mname[0] == '\0') {
            snprintf(mname, sizeof(mname), "%s", i18n_t(S_UNKNOWN));
        }
        /* 只画"型号 | 设备名"一行，并垂直居中。
         * IP 和 MAC 不再显示：这一页要认的是"哪一台"（型号 + deviceName 已经够），
         * 两组地址占掉半行还逼着眼睛去比对十六进制；要查地址去详情页。 */
        draw_model_name(c, mname, e->hostname, 32, 15, 418);
    }
}

/* ---------------- Module 五选一 ---------------- */

static void upg_mod_chip_make(lv_obj_t *parent, int i, int x)
{
    lv_obj_t *c = plain(parent);
    lv_obj_set_pos(c, x, 430);
    /* 440 可用宽度放 5 个：5×80 + 4×10 = 440，正好铺满 */
    lv_obj_set_size(c, 80, 48);
    lv_obj_set_style_radius(c, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(c, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(c, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(c, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(c, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(c, upg_mod_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

    lv_obj_t *l = mk_label(c);
    lv_label_set_text(l, fw_module_str(UPG_MODS[i]));
    lv_obj_set_style_text_font(l, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TXT), LV_PART_MAIN);
    lv_obj_center(l);

    s_upg_mod_chip[i] = c;
    s_upg_mod_lbl[i]  = l;
}

static void build_upg_marks(void)
{
    for (int i = 0; i < UPG_MOD_N; i++) {
        if (s_upg_mod_chip[i] == NULL || s_upg_mod_lbl[i] == NULL) {
            continue;
        }
        const bool on = (s_upg_module == UPG_MODS[i]);
        lv_obj_set_style_border_width(s_upg_mod_chip[i], on ? 2 : 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(s_upg_mod_chip[i],
                                      lv_color_hex(on ? C_BLUE : C_LINE), LV_PART_MAIN);
        lv_obj_set_style_bg_color(s_upg_mod_chip[i],
                                  lv_color_hex(on ? 0xEAF3FF : 0xFFFFFF), LV_PART_MAIN);
        lv_obj_set_style_text_color(s_upg_mod_lbl[i],
                                    lv_color_hex(on ? C_BLUE : C_TXT), LV_PART_MAIN);
    }
}

/* ---------------- 页面骨架 ---------------- */

static void build_upgrade(lv_obj_t *page)
{
    /* 左：设备单选 + Module 选择（480）。右：进度环 + 状态 + 按钮（484）。 */
    lv_obj_t *left = card(page, 20, CONTENT_Y, 480, 492, 20);

    s_upg_hdr = text(left, i18n_t(U_SELECT_DEVICE), UI_F_BASE, C_TXT, 20, 14);

    s_upg_cnt = text(left, "", UI_F_SMALL, C_SUB, 0, 18);
    lv_obj_align(s_upg_cnt, LV_ALIGN_TOP_RIGHT, -20, 18);

    s_upg_sep = plain(left);
    lv_obj_set_pos(s_upg_sep, 20, 50);
    lv_obj_set_size(s_upg_sep, 440, 1);
    lv_obj_set_style_bg_color(s_upg_sep, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_upg_sep, LV_OPA_COVER, LV_PART_MAIN);

    s_upg_list = plain(left);
    lv_obj_set_pos(s_upg_list, 20, 58);
    lv_obj_set_size(s_upg_list, 448, 340);
    lv_obj_add_flag(s_upg_list, LV_OBJ_FLAG_CLICKABLE);   /* 滚动判定要求可点 */
    lv_obj_add_flag(s_upg_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_upg_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_upg_list, LV_SCROLLBAR_MODE_ACTIVE);
    lv_obj_set_style_width(s_upg_list, 6, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_upg_list, lv_color_hex(0xD8D8DE), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_upg_list, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_upg_list, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_upg_list, LV_OPA_TRANSP, LV_PART_MAIN);

    text(left, "Module", UI_F_SMALL, C_SUB, 20, 406);
    for (int i = 0; i < UPG_MOD_N; i++) {
        upg_mod_chip_make(left, i, 20 + i * 90);
    }
    build_upg_marks();

    /* 右卡：目标 + 版本对比 + 进度条 + 状态 + 按钮（492 高） */
    lv_obj_t *right = card(page, 520, CONTENT_Y, 484, 492, 20);

    s_upg_tgt = text(right, "-", UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_set_width(s_upg_tgt, 440);
    lv_obj_set_style_text_align(s_upg_tgt, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_long_mode(s_upg_tgt, LV_LABEL_LONG_CLIP);
    lv_obj_align(s_upg_tgt, LV_ALIGN_TOP_MID, 0, 18);

    /* ---- 版本对比块：两级比较 ----
     * 第一级：卡上这个包 vs 清单（线上）里的最新版本 —— 回答"卡上是不是最新的"；
     * 第二级：卡上这个包 vs 设备当前运行版本 —— 回答"能不能升 / 会不会降级"。
     * 三行数据都必须同屏可见：只显示两行时，"卡上比设备新"和"卡上比线上旧"
     * 会各自成立却看不出矛盾（0196 对 0149 是可升级，可线上已经 0201 了）。 */
    lv_obj_t *vb = plain(right);
    lv_obj_set_pos(vb, 22, 54);
    lv_obj_set_size(vb, 440, 136);
    lv_obj_set_style_radius(vb, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(vb, lv_color_hex(0xF2F2F7), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(vb, LV_OPA_COVER, LV_PART_MAIN);

    text(vb, i18n_t(U_VER_NOW), UI_F_SMALL, C_SUB, 18, 14);
    s_upg_ver_cur = text(vb, "-", UI_F_BASE, C_TXT, 0, 12);
    lv_obj_align(s_upg_ver_cur, LV_ALIGN_TOP_RIGHT, -18, 12);

    lv_obj_t *lb_card = text(vb, i18n_t(U_VER_CARD), UI_F_SMALL, C_SUB, 18, 48);
    /* 角标按**标签右边缘**定位，不写死 x。
     * 英文标签比中文宽得多（"TF card" 对"卡上"），写死 66 时角标会直接压在
     * 标签上 —— 英文界面里那种"字叠字"就是这么来的。 */
    s_upg_card_tag = text(vb, "", UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_align_to(s_upg_card_tag, lb_card, LV_ALIGN_OUT_RIGHT_MID, 8, 0);
    s_upg_ver_card = text(vb, "-", UI_F_BASE, C_TXT, 0, 46);
    lv_obj_align(s_upg_ver_card, LV_ALIGN_TOP_RIGHT, -18, 46);

    text(vb, i18n_t(U_VER_ONLINE), UI_F_SMALL, C_SUB, 18, 82);
    s_upg_ver_online = text(vb, "-", UI_F_BASE, C_TXT, 0, 80);
    lv_obj_align(s_upg_ver_online, LV_ALIGN_TOP_RIGHT, -18, 80);

    /* 结论（第二级：卡上 vs 设备）："可升级" / "已是最新" / "版本更低"。
     * 上面三行是数据、这一行是判断，层次才分得开。
     * 限宽 250 并在超长时裁切：右边 276 起就是"下载最新"chip，
     * 英文结论（older than device）再长也不能爬过去压住按钮。 */
    s_upg_ver_tag = text(vb, "", UI_F_SMALL, C_SUB, 18, 112);
    lv_obj_set_width(s_upg_ver_tag, 250);
    lv_label_set_long_mode(s_upg_ver_tag, LV_LABEL_LONG_CLIP);

    /* "下载最新"：卡上落后于线上时出现（默认隐藏），位置在结论行右端。
     * 它服务的是第一级结论（卡上旧了），不再要求"卡上比设备旧"——
     * 卡上 0196、设备 0149、线上 0201 这一组，照样该提示去下 0201。 */
    s_upg_dl_btn = plain(vb);
    lv_obj_set_size(s_upg_dl_btn, 150, 26);
    lv_obj_align(s_upg_dl_btn, LV_ALIGN_TOP_RIGHT, -14, 108);
    lv_obj_set_style_radius(s_upg_dl_btn, 13, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_upg_dl_btn, lv_color_hex(0xEAF3FF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_upg_dl_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(s_upg_dl_btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_upg_dl_btn, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_add_flag(s_upg_dl_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_upg_dl_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_upg_dl_btn, upg_dl_latest_cb, LV_EVENT_CLICKED, NULL);

    s_upg_dl_lbl = mk_label(s_upg_dl_btn);
    lv_label_set_text(s_upg_dl_lbl, i18n_t(U_DL_NEW));
    lv_obj_set_style_text_font(s_upg_dl_lbl, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_upg_dl_lbl, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_center(s_upg_dl_lbl);

    /* ---- 进度条 ----
     * 换掉原来的 240 px 圆环：升级只有一条线性进度，环形读数要绕一圈眼睛，
     * 而它占掉的高度正好够放三行版本。
     *
     * 纵向留白（卡内坐标）：版本块 54~190 → 百分比 210 → 进度条 262 → 状态 300。
     * 百分比原来是 196、紧贴版本块下沿 6 px，加上大字本身的行高，上半截看着堵；
     * 现在上下各留出 20 / 12 px，"块 → 数字 → 条"三段才分得开。 */
    s_upg_pct = text(right, "--", UI_F_LARGE, C_TXT, 0, 0);
    lv_obj_set_width(s_upg_pct, 440);
    lv_obj_set_style_text_align(s_upg_pct, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_pos(s_upg_pct, 22, 210);

    s_upg_bar = lv_bar_create(right);
    lv_obj_remove_flag(s_upg_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_upg_bar, 22, 262);
    lv_obj_set_size(s_upg_bar, 440, 16);
    lv_bar_set_range(s_upg_bar, 0, 100);
    lv_bar_set_value(s_upg_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_upg_bar, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_upg_bar, lv_color_hex(0xE9E9EE), LV_PART_MAIN);
    lv_obj_set_style_radius(s_upg_bar, 8, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_upg_bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);

    s_upg_state = text(right, i18n_t(U_READY), UI_F_BASE, C_TXT, 22, 300);
    lv_obj_set_width(s_upg_state, 440);
    lv_obj_set_style_text_align(s_upg_state, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_label_set_long_mode(s_upg_state, LV_LABEL_LONG_CLIP);

    /* 副标题要写"这次用的是哪个文件"，宽度锁死避免长短变化时左右跳。
     * CLIP：英文文件名 + 模块名超宽时裁切，绝不允许绕到下一行 —— 下面 368
     * 就是降级提示行，一旦换行两者必然叠在一起。 */
    s_upg_sub = text(right, "", UI_F_SMALL, C_SUB, 22, 336);
    lv_obj_set_width(s_upg_sub, 440);
    lv_label_set_long_mode(s_upg_sub, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_upg_sub, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    /* 降级提示行（默认隐藏）：卡上包比设备旧时出现，先说明"会降级刷写"，
     * 第一次点完按钮再变成"再点一次按钮即确认降级" —— 只把按钮改名叫"确认"、
     * 不说确认什么，等于让用户猜。放在状态行和按钮之间的空隙里。 */
    s_upg_hint = text(right, "", UI_F_SMALL, C_ORANGE, 22, 368);
    lv_obj_set_width(s_upg_hint, 440);
    lv_label_set_long_mode(s_upg_hint, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(s_upg_hint, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_add_flag(s_upg_hint, LV_OBJ_FLAG_HIDDEN);

    s_upg_btn = plain(right);
    lv_obj_set_size(s_upg_btn, 260, 54);
    lv_obj_align(s_upg_btn, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_set_style_radius(s_upg_btn, 16, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_upg_btn, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_upg_btn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_add_flag(s_upg_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_upg_btn, upg_start_cb, LV_EVENT_CLICKED, NULL);

    s_upg_btn_lbl = mk_label(s_upg_btn);
    lv_label_set_text(s_upg_btn_lbl, i18n_t(U_START));
    lv_obj_set_style_text_font(s_upg_btn_lbl, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_upg_btn_lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(s_upg_btn_lbl);

    /* 页面一建好就填一次，别让用户看到半秒的空列表 */
    upg_pick_fw();
    build_upg_list();
}

/* ---------------- 信息页 ---------------- */

static lv_obj_t *info_row(lv_obj_t *parent, const char *k, int y)
{
    text(parent, k, UI_F_SMALL, C_SUB, 24, y);
    lv_obj_t *v = text(parent, "-", UI_F_BASE, C_TXT, 0, y - 4);
    lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -24, y - 4);
    return v;
}

/* 卡片小标题：比行标签大一号、用主文字色，下面压一条 1 px 分隔线。
 * 原来标题和行标签都是 UI_F_SMALL + C_SUB，两行字在视觉上完全同级，
 * 一眼看不出"这张卡从哪开始"。 */
static void info_title(lv_obj_t *card, const char *t)
{
    text(card, t, UI_F_BASE, C_TXT, 24, 14);

    lv_obj_t *sep = plain(card);
    lv_obj_set_pos(sep, 24, 50);
    lv_obj_set_size(sep, 484 - 48, 1);
    lv_obj_set_style_bg_color(sep, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(sep, LV_OPA_COVER, LV_PART_MAIN);
}

static void build_info(lv_obj_t *page)
{
    /* 两张卡等高 340：内容（5 / 4 行）铺满即可，原来 460 高只是为了塞下
     * 已经删掉的设备数 / 升级状态 / CPU 三行，留着底下一大片空白反而难看。 */
    lv_obj_t *a = card(page, 20, CONTENT_Y, 484, 340, 20);
    info_title(a, i18n_t(I_NETWORK));
    s_in_ip    = info_row(a, i18n_t(I_ADDRESS), 66);
    s_in_mask  = info_row(a, i18n_t(I_NETMASK), 120);
    s_in_gw    = info_row(a, i18n_t(I_GATEWAY), 174);
    s_in_link  = info_row(a, i18n_t(I_LINK), 228);
    s_in_lease = info_row(a, i18n_t(I_LEASE), 282);

    lv_obj_t *b = card(page, 520, CONTENT_Y, 484, 340, 20);
    info_title(b, i18n_t(I_SYSTEM));

    /* 内存：一条三段条 + 右上角大号百分比。
     * 只看内部 RAM（MALLOC_CAP_INTERNAL）：默认堆里并入了 32 MB PSRAM，
     * 按默认堆算占用率会被稀释到个位数，看不出运行时的真实压力。 */
    text(b, i18n_t(I_RAM), UI_F_SMALL, C_SUB, 24, 68);

    s_in_mem_pct = text(b, "0%", UI_F_LARGE, C_TXT, 0, 54);
    lv_obj_align(s_in_mem_pct, LV_ALIGN_TOP_RIGHT, -24, 54);

    /* 条不用 lv_bar：bar 只有一个 indicator，没法把"系统预留"和"堆已用"
     * 分两种颜色。这里自己拼三段，坐标由 refresh 按实际 KB 数算宽度：
     *   [0, res)          灰   系统/静态预留（开机即固定，768 - 堆总量）
     *   [res, used)       彩色 堆已用（蓝 / 橙 / 红）
     *   [used, 768)       浅灰 堆空闲
     * 彩色段左移 6 px 盖住灰段的圆角，接缝才不会有豁口。 */
    lv_obj_t *trk = plain(b);
    lv_obj_set_pos(trk, 24, 96);
    lv_obj_set_size(trk, UI_MEM_BAR_W, 12);
    lv_obj_set_style_radius(trk, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(trk, lv_color_hex(0xE9E9EE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(trk, LV_OPA_COVER, LV_PART_MAIN);

    s_in_mem_res = plain(b);
    lv_obj_set_pos(s_in_mem_res, 24, 96);
    lv_obj_set_size(s_in_mem_res, 0, 12);
    lv_obj_set_style_radius(s_in_mem_res, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_in_mem_res, lv_color_hex(0xB4B4BF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_in_mem_res, LV_OPA_COVER, LV_PART_MAIN);

    s_in_mem_used = plain(b);
    lv_obj_set_pos(s_in_mem_used, 24, 96);
    lv_obj_set_size(s_in_mem_used, 0, 12);
    lv_obj_set_style_radius(s_in_mem_used, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_in_mem_used, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_in_mem_used, LV_OPA_COVER, LV_PART_MAIN);

    /* 小字就是这条的图例：三段各写一个 KB 数，并用 recolor 染成和条上
     * 一一对应的颜色（已用=条色 / 系统=灰 / 空闲=浅灰），不用再去猜
     * "这根蓝的到底算不算系统"。'#' 只作标记，不进渲染。 */
    s_in_mem_sub = text(b, "", UI_F_SMALL, C_SUB, 24, 118);
    lv_label_set_recolor(s_in_mem_sub, true);

    s_in_psram = info_row(b, i18n_t(I_PSRAM), 152);
    s_in_flash = info_row(b, i18n_t(I_FLASH), 200);
    s_in_min   = info_row(b, i18n_t(I_MIN_HEAP), 248);
    s_in_up    = info_row(b, i18n_t(I_UPTIME), 296);
}

/* ---------------- 设置页 ---------------- */

static void ui_app_rebuild(void);

/* 语言切换走异步：当前是在"点击某一行"的事件派发过程中，
 * 如果直接 lv_obj_clean(screen) 会把正在派发事件的那个对象一起删掉，
 * LVGL 之后取不到它的父链，轻则事件错乱重则死机。
 * lv_async_call 把重建推到本轮事件处理结束之后执行。 */
/* NVS 写在独立任务里做：nvs_commit 的栈需求会叠加到调用者任务上，
 * 而 LVGL 任务的栈本来就紧（还要跑 build_all 这一串递归）。
 * 写失败不影响本次会话，只是下次上电回到默认语言。 */
static void lang_save_task(void *arg)
{
    i18n_save((ui_lang_t)(intptr_t)arg);
    vTaskDelete(NULL);
}

static void rebuild_async(void *arg)
{
    /* 注意别写 if (arg != NULL)：LANG_EN 的值就是 0，转成 void* 等于 NULL，
     * 那样的判空会让"切回英文"永远不生效。这里无条件当语言用。 */
    ui_lang_t lang = (ui_lang_t)(intptr_t)arg;

    i18n_set_mem(lang);          /* 内存里先切，重建时文案和字体就是新语言 */
    ui_app_rebuild();

    if (xTaskCreate(lang_save_task, "ui_lang", 3072, (void *)(intptr_t)lang,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建语言保存任务失败，本次切换不会持久化");
    }
}

static void lang_pick_cb(lv_event_t *e)
{
    ui_lang_t want = (ui_lang_t)(intptr_t)lv_event_get_user_data(e);
    if (want == i18n_lang()) {
        return;
    }
    lv_async_call(rebuild_async, (void *)(intptr_t)want);
}

/* 设置行：左侧图标 + 标题，右侧当前值（+ 可选箭头）。
 * 行本身透明，靠卡片的白色底和 1 px 分隔线形成 iOS 分组列表的观感。
 * 以后要加设置项，只要再调一次 set_row / row_sep，卡片高度跟着算就行。
 * 返回值是右侧那个数值 label（没有值时为 NULL），调用方拿它可以后续改写，
 * 比如"亮度"行要在子页里拖滑块时同步更新。
 *
 * ico_scale：图标的绘制缩放，256 = 原样。iconfont 里各字形的实际画幅并不统一
 * （e698 是 18×18，e654 是 22×22），同一字号下有的字看着"矮一头"，
 * 用这个参数按需放大到与其他行视觉一致；以字形中心为支点，行高不动。 */
static lv_obj_t *set_row(lv_obj_t *parent, int y, int w, const char *ico, const char *title,
                         const char *value, lv_event_cb_t cb, void *ud, bool chevron,
                         int ico_scale)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 24, y);
    lv_obj_set_size(r, w, 64);

    if (cb != NULL) {
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, cb, LV_EVENT_CLICKED, ud);
        /* 按下整行变灰：iOS 的行内按压反馈 */
        lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);
        lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
    }

    lv_obj_t *ic = icon_glyph(r, ico, C_BLUE, &ui_icon_24);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);
    if (ico_scale != 0 && ico_scale != 256) {
        lv_obj_set_style_transform_pivot_x(ic, lv_pct(50), 0);
        lv_obj_set_style_transform_pivot_y(ic, lv_pct(50), 0);
        lv_obj_set_style_transform_scale_x(ic, ico_scale, 0);
        lv_obj_set_style_transform_scale_y(ic, ico_scale, 0);
    }

    lv_obj_t *t = text(r, title, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 42, 0);

    int shift = 0;
    if (chevron) {
        lv_obj_t *ar = text(r, ">", UI_F_SMALL, C_LINE, 0, 0);
        lv_obj_align(ar, LV_ALIGN_RIGHT_MID, -4, 0);
        shift = 24;
    }

    lv_obj_t *v = NULL;
    if (value != NULL) {
        v = text(r, value, UI_F_SMALL, C_SUB, 0, 0);
        lv_obj_align(v, LV_ALIGN_RIGHT_MID, -shift, 0);
    }
    return v;
}

/* 行间分隔线：和 iOS 一样从图标右侧起画，不顶到卡片边缘 */
static void row_sep(lv_obj_t *parent, int y, int w, int x0)
{
    lv_obj_t *l = plain(parent);
    lv_obj_set_pos(l, x0, y);
    lv_obj_set_size(l, w, 1);
    lv_obj_set_style_bg_color(l, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(l, LV_OPA_COVER, LV_PART_MAIN);
}

/* ---------------- 亮度 ---------------- */

/* 读上一次的亮度。需要 nvs_flash_init 之后调用（ui_app_start 里）。 */
static void bright_load(void)
{
    nvs_handle_t h;
    if (nvs_open(BRIGHT_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "无亮度记录，用默认 %d%%", s_bright);
        return;
    }

    uint8_t v = 0;
    if (nvs_get_u8(h, BRIGHT_KEY, &v) == ESP_OK && v >= BRIGHT_MIN && v <= 100) {
        s_bright = v;
    }
    nvs_close(h);

    ESP_LOGI(TAG, "亮度：%d%%", s_bright);
}

/* 写 NVS 放独立任务里做：nvs_commit 的栈需求会叠加到调用者身上，
 * 而 LVGL 任务的栈本来就紧。和语言保存同一套做法。 */
static void bright_save_task(void *arg)
{
    int v = (int)(intptr_t)arg;

    nvs_handle_t h;
    esp_err_t err = nvs_open(BRIGHT_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, BRIGHT_KEY, (uint8_t)v);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "亮度保存失败（本次仍生效）：%s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

static void bright_save_async(void)
{
    if (xTaskCreate(bright_save_task, "ui_bright", 3072, (void *)(intptr_t)s_bright,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建亮度保存任务失败，本次设置不会持久化");
    }
}

/* 统一入口：夹范围 → 立刻改背光 → 同步设置行和子页两处百分比。
 * 拖动时每格都会进来，所以这里除了写 label 不干别的重活。 */
static void bright_apply(int pct, bool save)
{
    if (pct < BRIGHT_MIN) {
        pct = BRIGHT_MIN;
    } else if (pct > 100) {
        pct = 100;
    }
    s_bright = pct;

    /* 升级熄屏期间（s_ab_blank）只记新档位，不真去点灯：这时屏幕是被我们
     * 主动关掉的，误触滑块把它点亮就会立刻露出 flash 写的花屏。
     * 升级结束按新的 s_bright 恢复。 */
    bsp_display_brightness_set(s_ab_blank ? 0 : pct);

    if (s_br_pct != NULL) {
        set_txt_fmt(s_br_pct, "%d%%", pct);
    }
    if (s_set_br_val != NULL) {
        set_txt_fmt(s_set_br_val, "%d%%", pct);
    }

    if (save) {
        bright_save_async();
    }
}

/* 拖动中只改背光；松手才落盘，避免一次拖动写几十遍 NVS */
static void bright_slider_cb(lv_event_t *e)
{
    lv_obj_t *sl = lv_event_get_target(e);
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_VALUE_CHANGED) {
        bright_apply((int)lv_slider_get_value(sl), false);
    } else if (code == LV_EVENT_RELEASED) {
        bright_apply((int)lv_slider_get_value(sl), true);
    }
}

/* 点"亮度"进子页 */
static void bright_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_BRIGHT, true);
}

/* 亮度子页：一张卡 = 左侧太阳 + 中间滑块 + 右侧大号百分比。
 *
 * 滑块几何（LVGL 9）：横向滑块的旋钮直径直接取**对象高度**，
 * 所以对象高 28 → 旋钮 28；再给 PART_MAIN 上下各 8 px 的 pad，
 * 轨道就只剩 12 px 高的一条细槽，看起来才像 iOS 的亮度条。 */
static void build_bright(lv_obj_t *page)
{
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 132, 20);

    /* 图标用 40 px 档（24 px 在这张卡里明显偏小）。
     * 用 LEFT_MID 对齐而不是手算 y：字形在行盒里已归一化到中心，
     * 这样换任何字号都不会偏。 */
    lv_obj_t *ic = icon_glyph(c, ICO_BRIGHT, C_SUB, &ui_icon_40);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 20, 0);

    s_br_pct = text(c, "", UI_F_BASE, C_TXT, 0, 0);
    lv_obj_set_width(s_br_pct, 96);
    lv_obj_set_style_text_align(s_br_pct, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_obj_align(s_br_pct, LV_ALIGN_RIGHT_MID, -28, 0);

    /* 宽度留到 750：旋钮在 100% 时会以右端为中心向外探出 14 px，
     * 再长就会压到右边的百分比文字上。 */
    lv_obj_t *sl = lv_slider_create(c);
    s_br_slider = sl;
    lv_obj_set_pos(sl, 76, 52);
    lv_obj_set_size(sl, 750, 28);
    lv_slider_set_range(sl, BRIGHT_MIN, 100);
    lv_slider_set_value(sl, s_bright, LV_ANIM_OFF);
    lv_obj_add_event_cb(sl, bright_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    lv_obj_add_event_cb(sl, bright_slider_cb, LV_EVENT_RELEASED, NULL);

    /* 轨道：灰细槽。原 0xE0E0E6 在白色卡片上几乎看不出边界，压深一档 */
    lv_obj_set_style_pad_top(sl, 8, LV_PART_MAIN);
    lv_obj_set_style_pad_bottom(sl, 8, LV_PART_MAIN);
    lv_obj_set_style_radius(sl, 6, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0xD5D5DE), LV_PART_MAIN);

    /* 已填充段：主题蓝 */
    lv_obj_set_style_radius(sl, 6, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(sl, lv_color_hex(C_BLUE), LV_PART_INDICATOR);

    /* 旋钮：白色圆片 + 灰色描边 + 一点投影。
     * 纯白圆片落在白色卡片上边界会消失（尤其 100% 时旋钮整个探到卡片留白区），
     * 所以描一圈 2 px 淡灰，再压一层投影把它"垫"起来。 */
    lv_obj_set_style_pad_all(sl, 0, LV_PART_KNOB);
    lv_obj_set_style_radius(sl, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_bg_color(sl, lv_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_border_width(sl, 2, LV_PART_KNOB);
    lv_obj_set_style_border_color(sl, lv_color_hex(0xB9B9C4), LV_PART_KNOB);
    lv_obj_set_style_border_opa(sl, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(sl, 10, LV_PART_KNOB);
    lv_obj_set_style_shadow_opa(sl, LV_OPA_30, LV_PART_KNOB);
    lv_obj_set_style_shadow_color(sl, lv_color_hex(0x000000), LV_PART_KNOB);
    lv_obj_set_style_shadow_offset_y(sl, 2, LV_PART_KNOB);

    /* 按住时旋钮胀 4 px，松手复位 */
    lv_obj_set_style_transform_width(sl, 4, LV_PART_KNOB | LV_STATE_PRESSED);
    lv_obj_set_style_transform_height(sl, 4, LV_PART_KNOB | LV_STATE_PRESSED);

    bright_apply(s_bright, false);      /* 把百分比文字补上（背光在进页面前已设过） */
}

/* ---------------- 设置 → WiFi ---------------- */

#define WIFI_ROW_H     64
#define WIFI_GROUP_H   34       /* 分组标题行（"已知网络" / "其他网络"） */
#define WIFI_LIST_H    320      /* 5 行可见，再多靠滚动 */

/* 给 swipe_poll_cb 用（它在文件前面，只能靠前向声明）。
 * 连接遮罩也算"模态"：连的过程中被侧滑退回桌面，结果就没人看了。 */
static bool wifi_modal_open(void)
{
    return s_pw_modal != NULL || s_cn_mask != NULL;
}

/* 失败原因的一句话文案。
 *
 * 归类在 net_wifi.c 里做（reason_kind()），这里只负责取字：
 * 界面不该出现 "reason 15" 这种东西，也不该把 60 多个码位逐个翻译。
 * OTHER 才退回通用"连接失败" —— 那种情况用户确实只能看串口日志。 */
static const char *wifi_fail_text(void)
{
    switch (net_wifi_fail_reason()) {
    case NET_WIFI_ERR_PASSWORD:  return i18n_t(W_ERR_PASSWORD);
    case NET_WIFI_ERR_NO_AP:     return i18n_t(W_ERR_NO_AP);
    case NET_WIFI_ERR_REJECTED:  return i18n_t(W_ERR_REJECTED);
    case NET_WIFI_ERR_TIMEOUT:   return i18n_t(W_ERR_TIMEOUT);
    case NET_WIFI_ERR_LINK_LOST: return i18n_t(W_ERR_LINK_LOST);
    default:                     return i18n_t(W_FAILED);
    }
}

/* ---------------- SSID 显示兜底 ----------------
 *
 * SSID 是**任意字节串**：中文、日文、emoji、控制字符都可能有；而界面字库
 * 是固定字符集 —— 英文 en_14/20/28 只有 0x20-0x7E，中文 zh_16/22/30 只有
 * 243 个常用字（见 tools/fontgen/gen_fonts.py 的码位表）。字库外的码位
 * LVGL 找不到字形，画成缺字方块；一整串都在字库外时，那一行看着就是**空白**。
 *
 * 现场表现：WiFi 明明连着（有 IP、有 dBm），名字却什么都没有 —— 看起来像
 * "连了个没名字的网络"，或者干脆像状态读错了。
 *
 * 所以显示前过一遍：字形存在就原样保留，不存在折成一个 '?'；整串为空就写
 * "(no name)"。宁可见几个问号，也不要一片空白 —— 空白让人怀疑状态，问号
 * 至少说明"名字有，只是这套字库画不出来"。
 */

/* 解一个 UTF-8 码位，返回消耗的字节数。非法序列按 U+FFFD 处理并跳 1 字节，
 * 保证循环一定前进 —— SSID 来自驱动，正常是合法 UTF-8，但别让异常字节
 * 把界面卡死在这里。 */
static size_t utf8_next(const char *s, uint32_t *cp)
{
    const unsigned char *p = (const unsigned char *)s;

    if (p[0] < 0x80) {
        *cp = p[0];
        return 1;
    }

    size_t   len;
    uint32_t c;
    if ((p[0] & 0xE0) == 0xC0) {
        len = 2;
        c   = p[0] & 0x1F;
    } else if ((p[0] & 0xF0) == 0xE0) {
        len = 3;
        c   = p[0] & 0x0F;
    } else if ((p[0] & 0xF8) == 0xF0) {
        len = 4;
        c   = p[0] & 0x07;
    } else {
        *cp = 0xFFFD;
        return 1;
    }

    for (size_t i = 1; i < len; i++) {
        if ((p[i] & 0xC0) != 0x80) {    /* 被截断的序列 */
            *cp = 0xFFFD;
            return i;
        }
        c = (c << 6) | (p[i] & 0x3F);
    }

    *cp = c;
    return len;
}

/* 把 SSID 转成"这套字体画得出来"的形式。font 必须传该行**实际使用**的那套
 * 字体：中英两套字库覆盖范围不同，同一个名字在两种语言下结果可能不一样。 */
static void ssid_disp(char *dst, size_t n, const char *src, const lv_font_t *font)
{
    if (n == 0) {
        return;
    }
    if (src == NULL || src[0] == '\0') {
        snprintf(dst, n, "%s", i18n_t(W_UNNAMED));
        return;
    }

    size_t o = 0;
    for (const char *s = src; *s != '\0' && o + 1 < n;) {
        uint32_t cp;
        size_t   len = utf8_next(s, &cp);

        lv_font_glyph_dsc_t dsc;
        /* cp < 0x20 是控制字符：字库里没有，画出来也是方块 */
        const bool ok = (cp >= 0x20) && lv_font_get_glyph_dsc(font, &dsc, cp, 0);

        if (ok && len <= n - 1 - o) {
            memcpy(dst + o, s, len);
            o += len;
        } else {
            dst[o++] = '?';
        }
        s += len;
    }
    dst[o] = '\0';
}

/* 设置页那一行右侧的短状态 */
static void wifi_short_state(char *buf, size_t n)
{
    switch (net_wifi_state()) {
    case NET_WIFI_OFF:         snprintf(buf, n, "%s", i18n_t(W_OFF));         break;
    case NET_WIFI_UNAVAILABLE: snprintf(buf, n, "%s", i18n_t(W_UNAVAILABLE)); break;
    case NET_WIFI_CONNECTING:  snprintf(buf, n, "%s", i18n_t(W_CONNECTING));  break;
    case NET_WIFI_CONNECTED:   ssid_disp(buf, n, net_wifi_ssid(), UI_F_SMALL); break;
    case NET_WIFI_FAILED: {
        /* 刚进 FAILED 的一秒内先按"连接中"显示：切网/重配可能只是过渡态，
         * 钉上"连接失败"再跳回"已连接"很难看。根因在 net_wifi 的
         * CONN_GRACE_MS 里已处理，这里是第二道保险（比如真失败时也不会
         * 让四个字只闪一帧）。 */
        int32_t age = net_wifi_fail_age_s();
        if (age >= 0 && age < 1) {
            snprintf(buf, n, "%s", i18n_t(W_CONNECTING));
        } else if (!net_wifi_retry_pending()) {
            /* 重连预算用尽：只留原因。这一行是设置页的窄行，加后缀会截断；
             * 详细说明在 WiFi 子页（见 wifi_detail_state）。 */
            snprintf(buf, n, "%s", wifi_fail_text());
        } else if (age >= 5) {
            /* 退避重连期间不能只剩一句"正在重试…"：那正是之前那版的问题
             * —— 失败原因一闪而过，之后用户只看到一个永远转不完的状态。
             * 原因留着，后面缀上"正在重试"，两件事一次说完。 */
            snprintf(buf, n, i18n_t(W_RETRY_REASON_FMT), wifi_fail_text());
        } else {
            snprintf(buf, n, "%s", wifi_fail_text());
        }
        break;
    }
    default:                   snprintf(buf, n, "%s", i18n_t(W_NOT_CONNECTED)); break;
    }
}

/* WiFi 子页状态行的长文本：连上时把 SSID / IP / 信号都摆出来，
 * 这三样是现场排障最先要看的东西（能不能上网、信号够不够）。 */
static void wifi_detail_state(char *buf, size_t n)
{
    net_wifi_state_t st = net_wifi_state();

    /* 连接相关的几个状态都要摆出 SSID，统一先折叠一次：字库画不出来的
     * 名字会在这一行变空白（详见 ssid_disp 的注释）。 */
    char nm[NET_WIFI_SSID_MAX * 2];
    ssid_disp(nm, sizeof(nm), net_wifi_ssid(), UI_F_SMALL);

    switch (st) {
    case NET_WIFI_OFF:
        snprintf(buf, n, "%s", i18n_t(W_OFF));
        break;
    case NET_WIFI_UNAVAILABLE:
        snprintf(buf, n, "%s", i18n_t(W_UNAVAILABLE));
        break;
    case NET_WIFI_CONNECTED: {
        /* 分隔符必须按语言切：
         *   中文走 ui_font_zh_16，字库里补了 U+00B7（见 gen_fonts.py 的
         *   --range 0xB7），中点正常；
         *   英文走 ui_font_en_14（SF Pro Display 的 ASCII 子集），只有
         *   0x20-0x7E，U+00B7 会被渲染成方块（用户反馈"英文界面下那个
         *   也是方块"）。原来用 Montserrat 时同理。
         * 不去给英文字库加 fallback：两套字库行高与字宽不同，
         * 混排会让整行基线抖动，代价远大于换个分隔符。 */
        const char *sep = (i18n_lang() == LANG_ZH) ? " · " : "  |  ";

        /* RSSI 是连上之后每 5 s 才刷一次的（RPC 不便宜），
         * 刚拿到 IP 的那几秒还是无效值 -127；这时候别把 -127 dBm 甩给用户，
         * 只显示 SSID + IP。 */
        int8_t r = net_wifi_rssi();
        if (r <= -127) {
            snprintf(buf, n, "%s%s%s", nm, sep, net_wifi_ip());
        } else {
            snprintf(buf, n, "%s%s%s%s%d dBm", nm, sep, net_wifi_ip(), sep, (int)r);
        }
        break;
    }
    case NET_WIFI_CONNECTING:
        snprintf(buf, n, "%s %s", i18n_t(W_CONNECTING), nm);
        break;
    case NET_WIFI_FAILED: {
        /* 同 wifi_short_state：第一秒按"连接中"显示，别闪失败。
         * 之后 1~5 s 显示"原因: SSID"（还能看出在连谁）；
         * 退避重连阶段只留原因 + 正在重试，行宽才够，也不会把
         * SSID 顶到屏幕外。 */
        int32_t age = net_wifi_fail_age_s();
        if (age >= 0 && age < 1) {
            snprintf(buf, n, "%s %s", i18n_t(W_CONNECTING), nm);
        } else if (!net_wifi_retry_pending()) {
            /* 重连用完了：把"停了"说出来，否则用户会一直等它自己好。
             * 行的宽度够（712 px），"原因 + 已停止重试"一行放得下。 */
            snprintf(buf, n, i18n_t(W_ERR_STOPPED_FMT), wifi_fail_text());
        } else if (age >= 5) {
            snprintf(buf, n, i18n_t(W_RETRY_REASON_FMT), wifi_fail_text());
        } else {
            snprintf(buf, n, "%s: %s", wifi_fail_text(), nm);
        }
        break;
    }
    default:
        snprintf(buf, n, "%s", i18n_t(W_NOT_CONNECTED));
        break;
    }
}

/* 信号强度分 4 档。原来只用图标颜色深浅区分（深灰 / 中灰 / 浅灰），
 * 实测这块屏上三种灰几乎分不出来，"信号好不好"完全看不出 —— 改成
 * "信号格 + dBm 数字"：格数给一眼的强弱，数字给现场排障要的具体值。 */
static int wifi_sig_level(int8_t rssi)
{
    if (rssi >= -55) {
        return 4;                   /* 满格：贴着路由 */
    }
    if (rssi >= -67) {
        return 3;
    }
    if (rssi >= -78) {
        return 2;
    }
    return 1;                       /* 一格：勉强能扫到 */
}

/* 信号档位只用来挑字形（e6a1..e6a4），**不再参与颜色**。
 * 以前这里还有一档 wifi_sig_color()：满格深灰、一格浅灰，结果同一张列表里
 * 每一行的 dBm 深浅都不一样，弱信号那几行看着像被置灰了（用户反馈"文字
 * 颜色会变淡"）。强度是图形该表达的事，文字就该是一个颜色。 */

/* ---- 连接结果徽标：88 px 实心圆 + 白勾/白叉 ----
 *
 * 勾和叉不进 iconfont：iconfont 里没有这两个字形，补字形要重生成整套
 * ui_icon_{24,40}.c（几十 KB 的表格），而这里只要一个 88 px 的圆徽标，
 * 两段折线就够了。 */

/* 画布：透明底 + 无边框 + 无点击，尺寸就是纯坐标系 */
static lv_obj_t *glyph_canvas(lv_obj_t *parent, int w, int h, uint32_t color,
                              lv_event_cb_t cb)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(o, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(o, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(o, 0, LV_PART_MAIN);
    lv_obj_set_style_text_color(o, lv_color_hex(color), LV_PART_MAIN);
    lv_obj_set_size(o, w, h);
    lv_obj_add_event_cb(o, cb, LV_EVENT_DRAW_MAIN, NULL);
    return o;
}

/* ---------------- 加载转圈 ---------------- */
/*
 * 匀速转圈：固定 90° 的弧段绕圈，弧长和角速度都不变。
 *
 * 不用 lv_spinner：它内部跑**两个**动画 —— end_angle 走线性、start_angle 走
 * 贝塞尔 (0.42, 0.58, 0, 1)（见 lv_spinner.c 的 lv_spinner_set_anim_params）。
 * 两条边的速度曲线不一样，弧长就会在 90°~360° 之间来回伸缩，观感是
 * "甩一下 → 停一下 → 再甩一下"，在 600 px 的屏上非常明显。
 * 这里只保留一个线性动画，弧长钉死 90°。
 *
 * 背景整圈留浅灰轨道：没有轨道时，一段孤零零的蓝弧在空白里转，看不出是
 * "在等结果"；有轨道一眼就是 loading。
 */
static void spin_anim_cb(void *var, int32_t v)
{
    lv_arc_set_angles((lv_obj_t *)var, v, v + 90);
}

static lv_obj_t *spin_create(lv_obj_t *parent, int size, int width)
{
    lv_obj_t *a = lv_arc_create(parent);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);      /* 不要那个可拖的圆点 */

    lv_obj_set_size(a, size, size);
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_border_width(a, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_all(a, 0, LV_PART_MAIN);

    lv_obj_set_style_arc_width(a, width, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);

    lv_obj_set_style_arc_width(a, width, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_hex(C_BLUE), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);

    lv_arc_set_bg_angles(a, 0, 360);
    lv_arc_set_rotation(a, 270);                     /* 0° 指向 12 点 */
    lv_arc_set_angles(a, 0, 90);                     /* 首帧就是这个样子，不用等动画 */

    lv_anim_t an;
    lv_anim_init(&an);
    lv_anim_set_var(&an, a);
    lv_anim_set_exec_cb(&an, spin_anim_cb);
    lv_anim_set_values(&an, 0, 360);
    lv_anim_set_duration(&an, 1100);                 /* 比原来的 1000 略慢，稳一点 */
    lv_anim_set_path_cb(&an, lv_anim_path_linear);
    lv_anim_set_repeat_count(&an, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&an);
    return a;
}

/* 行左侧的信号图标：直接用设计稿的四档字形 e6a1-e6a4，
 * 和状态栏那套弧线是同源图形（同一份 SVG），两块地方说的是同一件事。
 * 原来手画的四段竖条撤掉了 —— 竖条和状态栏的弧线在两个地方用了两种语言。 */
static void wifi_sig_glyph(lv_obj_t *row, int8_t rssi)
{
    static const char *const ico[4] = { ICO_SIG1, ICO_SIG2, ICO_SIG3, ICO_SIG4 };
    int lvl = wifi_sig_level(rssi);

    if (lvl < 1) {
        lvl = 1;
    } else if (lvl > 4) {
        lvl = 4;
    }

    lv_obj_t *g = icon_glyph(row, ico[lvl - 1], C_TXT, &ui_icon_24);
    lv_obj_align(g, LV_ALIGN_LEFT_MID, 0, 0);
}

/* 点击某一行的动作分三种：已连接 → 忽略；存过密码 → 直接连；
 * 其余加密网络 → 弹密码框。开放网络直接连。 */

/* 连接一定要走独立任务：net_wifi_connect() 写 NVS（nvs_commit 要几百字节栈），
 * 在 LVGL 任务里直接做有溢栈风险 —— 亮度和语言当初就是因为这个改成异步的。 */
typedef struct {
    char ssid[NET_WIFI_SSID_MAX];
    char pass[NET_WIFI_PASS_MAX];
    bool use_saved;             /* true = 用已存密码（pass 忽略） */
} wifi_cred_t;

static void open_password(const char *ssid);

static void wifi_connect_task(void *arg)
{
    wifi_cred_t *c = (wifi_cred_t *)arg;

    if (c->use_saved) {
        net_wifi_connect_saved(c->ssid);
    } else {
        net_wifi_connect(c->ssid, c->pass, true);
    }

    free(c);
    vTaskDelete(NULL);
}

static bool wifi_connect_async(const char *ssid, const char *pass, bool use_saved)
{
    wifi_cred_t *c = calloc(1, sizeof(*c));
    if (c == NULL) {
        return false;
    }

    strncpy(c->ssid, ssid, NET_WIFI_SSID_MAX - 1);
    if (pass != NULL) {
        strncpy(c->pass, pass, NET_WIFI_PASS_MAX - 1);
    }
    c->use_saved = use_saved;

    if (xTaskCreate(wifi_connect_task, "wifi_conn", 4096, c, 4, NULL) != pdPASS) {
        free(c);
        return false;
    }
    return true;
}

/* ---------------- 连接反馈浮层 ----------------
 *
 * 参考 esp_brookesia 的 Setting 应用（apps/setting/Setting.cpp：
 * processWifiConnect + wifiConnectTask + 全屏 _panel_wifi_connect）：
 * 按下之后先盖一层半透明遮罩转圈，拿到结果换成对勾/叉，各停 1 s 再收。
 *
 * 差别在于那边是**同步等**（xEventGroupWaitBits 阻塞一个任务，10 s 超时），
 * 本工程的 net_wifi 是异步状态机（退避重连、密码错停试、失败后回落 IDLE
 * 都在它里面）。所以这里只做"观察者"：100 ms 轮询 net_wifi_state()，
 * 不参与任何决策，也不改动 net_wifi 的重试策略 —— 否则两套状态机会打架。 */

#define CONN_POLL_MS      100    /* 状态轮询周期 */
#define CONN_SETTLE_MS    800    /* 这之前不判失败：刚下发配置时状态还是上一轮的 */
#define CONN_HOLD_OK_MS   1200   /* 对勾停留 */
#define CONN_HOLD_FAIL_MS 1600   /* 叉停留（多给一点，用户要看清原因） */
#define CONN_TIMEOUT_MS   25000  /* 兜底：状态机一直在重试也不能无限挡屏 */

static void close_password(void);
static void conn_teardown(void);

/* 结果徽标：实心圆 + 白色笔画，88×88。
 * 颜色跟着结果走，形状复用锁/勾/叉那套 lv_draw_* 画法。 */
static void conn_badge_draw_cb(lv_event_t *e)
{
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_obj_t   *o = lv_event_get_target(e);
    lv_area_t   c;
    lv_obj_get_coords(o, &c);

    const bool ok = (s_cn_result == 1);

    lv_draw_rect_dsc_t rd;
    lv_draw_rect_dsc_init(&rd);
    rd.bg_color = lv_color_hex(ok ? C_GREEN : C_RED);
    rd.bg_opa   = LV_OPA_COVER;
    rd.radius   = LV_RADIUS_CIRCLE;
    lv_draw_rect(layer, &rd, &c);

    lv_draw_line_dsc_t ld;
    lv_draw_line_dsc_init(&ld);
    ld.color       = lv_color_hex(0xFFFFFF);
    ld.width       = 5;
    ld.round_start = 1;
    ld.round_end   = 1;

    if (ok) {
        ld.p1 = (lv_point_precise_t){ .x = c.x1 + 26, .y = c.y1 + 45 };
        ld.p2 = (lv_point_precise_t){ .x = c.x1 + 38, .y = c.y1 + 58 };
        lv_draw_line(layer, &ld);
        ld.p1 = (lv_point_precise_t){ .x = c.x1 + 38, .y = c.y1 + 58 };
        ld.p2 = (lv_point_precise_t){ .x = c.x1 + 63, .y = c.y1 + 30 };
        lv_draw_line(layer, &ld);
    } else {
        ld.p1 = (lv_point_precise_t){ .x = c.x1 + 30, .y = c.y1 + 30 };
        ld.p2 = (lv_point_precise_t){ .x = c.x1 + 58, .y = c.y1 + 58 };
        lv_draw_line(layer, &ld);
        ld.p1 = (lv_point_precise_t){ .x = c.x1 + 58, .y = c.y1 + 30 };
        ld.p2 = (lv_point_precise_t){ .x = c.x1 + 30, .y = c.y1 + 58 };
        lv_draw_line(layer, &ld);
    }
}

/* 拆遮罩（幂等：没开也能调）。子对象（卡片/转圈/图标）随 mask 一起删。 */
static void conn_teardown(void)
{
    if (s_cn_timer != NULL) {
        lv_timer_delete(s_cn_timer);
        s_cn_timer = NULL;
    }
    if (s_cn_mask != NULL) {
        lv_obj_delete(s_cn_mask);
        s_cn_mask = NULL;
    }
    s_cn_spin   = NULL;
    s_cn_glyph  = NULL;
    s_cn_msg    = NULL;
    s_cn_result = 0;
    s_cn_hold_us = 0;
}

/* 出结果：转圈换成徽标 + 一句话，并记下"停到什么时候" */
static void conn_show_result(int r)
{
    s_cn_result = r;

    if (s_cn_spin != NULL) {
        lv_obj_add_flag(s_cn_spin, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_cn_glyph != NULL) {
        lv_obj_remove_flag(s_cn_glyph, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(s_cn_glyph);      /* 徽标颜色由 s_cn_result 决定，必须重画 */
    }
    if (s_cn_msg != NULL) {
        set_txt(s_cn_msg, r == 1 ? i18n_t(W_CONNECTED) : wifi_fail_text());
        lv_obj_set_style_text_color(s_cn_msg, lv_color_hex(r == 1 ? C_GREEN : C_RED),
                                    LV_PART_MAIN);
    }

    s_cn_hold_us = esp_timer_get_time() +
                   (int64_t)(r == 1 ? CONN_HOLD_OK_MS : CONN_HOLD_FAIL_MS) * 1000;
}

static void conn_poll_cb(lv_timer_t *t)
{
    (void)t;

    if (s_cn_mask == NULL) {
        return;
    }

    const int64_t now = esp_timer_get_time();

    if (s_cn_result == 0) {
        net_wifi_state_t st = net_wifi_state();
        const bool settled  = (now - s_cn_t0_us) / 1000 >= CONN_SETTLE_MS;

        if (st == NET_WIFI_CONNECTED) {
            conn_show_result(1);
        } else if (settled &&
                   (st == NET_WIFI_IDLE || st == NET_WIFI_OFF ||
                    st == NET_WIFI_UNAVAILABLE ||
                    (st == NET_WIFI_FAILED && !net_wifi_retry_pending()))) {
            /* 三种"结束了"的形态：
             *   IDLE   —— 重试预算用完，net_wifi 自己回落了（密码错走这条）
             *   FAILED 且不再重试 —— 同上的另一种观察时刻
             *   OFF / UNAVAILABLE —— 用户中途关了开关，或 C6 掉线
             * 带 settled 判断是因为：刚下发配置的那几百毫秒里状态还停在
             * 上一轮的 FAILED，不判延迟会"一按就报错"。 */
            conn_show_result(2);
        } else if ((now - s_cn_t0_us) / 1000 >= CONN_TIMEOUT_MS) {
            /* 状态机还在退避里打转（比如 AP 一直 205 拒），不能让遮罩
             * 无限期挡住整页，25 s 后按失败收场，原因照实显示。 */
            conn_show_result(2);
        }
        return;
    }

    /* 结果已亮够时间：先记下成功与否再拆（拆的时候会把 s_cn_result 清零） */
    if (s_cn_hold_us != 0 && now >= s_cn_hold_us) {
        const bool ok = (s_cn_result == 1);
        const bool from_pw = s_cn_from_pw;

        conn_teardown();
        s_cn_from_pw = false;

        if (ok && from_pw) {
            close_password();           /* 连上了才把密码浮层收掉：失败要留着改 */
        }
    }
}

/* 开遮罩。from_pw = 从密码浮层发起的（成功后要顺手关掉它）。 */
static void conn_open(const char *ssid, bool from_pw)
{
    conn_teardown();                    /* 上一轮没收干净的先拆，避免叠两层 */

    s_cn_from_pw = from_pw;
    s_cn_result  = 0;
    s_cn_t0_us   = esp_timer_get_time();
    s_cn_hold_us = 0;

    /* 白雾而不是黑雾：整机是浅色系，压黑会把页面"关灯"，观感突兀。
     * 这层同时负责吃掉点击 —— 连接过程中别让用户又点开另一个网络。 */
    lv_obj_t *mask = plain(lv_layer_top());
    lv_obj_set_pos(mask, 0, 0);
    lv_obj_set_size(mask, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(mask, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(mask, LV_OPA_70, LV_PART_MAIN);
    lv_obj_add_flag(mask, LV_OBJ_FLAG_CLICKABLE);
    s_cn_mask = mask;

    /* 420×250 居中：SSID / 图标 / 一句话三行，留白比密码框小一号 */
    lv_obj_t *c = card(mask, (BSP_LCD_H_RES - 420) / 2, (BSP_LCD_V_RES - 250) / 2,
                       420, 250, 26);

    /* 弹窗标题也是 SSID：同样要过一遍字库检查，否则连"在连哪个网"都看不清 */
    char nmbuf[NET_WIFI_SSID_MAX * 2];
    ssid_disp(nmbuf, sizeof(nmbuf), ssid, UI_F_BASE);

    lv_obj_t *nm = text(c, nmbuf, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_set_width(nm, 372);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_style_text_align(nm, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(nm, LV_ALIGN_TOP_MID, 0, 24);

    /* 转圈与徽标占同一个位置，靠显隐切换（同尺寸居中，切换时不会跳） */
    s_cn_spin = spin_create(c, 56, 5);
    lv_obj_align(s_cn_spin, LV_ALIGN_TOP_MID, 0, 96);

    s_cn_glyph = glyph_canvas(c, 88, 88, 0xFFFFFF, conn_badge_draw_cb);
    lv_obj_align(s_cn_glyph, LV_ALIGN_TOP_MID, 0, 80);
    lv_obj_add_flag(s_cn_glyph, LV_OBJ_FLAG_HIDDEN);

    s_cn_msg = text(c, "", UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_set_width(s_cn_msg, 372);
    lv_obj_set_style_text_align(s_cn_msg, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_align(s_cn_msg, LV_ALIGN_TOP_MID, 0, 194);
    set_txt(s_cn_msg, i18n_t(W_CONNECTING));

    s_cn_timer = lv_timer_create(conn_poll_cb, CONN_POLL_MS, NULL);
}

/* 统一入口：连谁 + 界面反馈绑在一起，调用点只关心语义。
 * 返回 false 只代表"任务没建起来"，不代表连接失败。 */
static bool wifi_connect_ui(const char *ssid, const char *pass, bool use_saved,
                            bool from_pw)
{
    if (!wifi_connect_async(ssid, pass, use_saved)) {
        return false;
    }
    conn_open(ssid, from_pw);
    return true;
}

static void wifi_row_cb(lv_event_t *e)
{
    if (s_row_long) {
        s_row_long = false;         /* 长按弹框后松开的那次 CLICKED，吞掉 */
        return;
    }

    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_w_apn) {
        return;
    }

    const net_wifi_ap_t *a = &s_w_aps[idx];
    ESP_LOGI(TAG, "选中网络 \"%s\"（rssi=%d auth=%u saved=%d）",
             a->ssid, (int)a->rssi, (unsigned)a->authmode, (int)a->saved);

    if (net_wifi_state() == NET_WIFI_CONNECTED &&
        strncmp(a->ssid, net_wifi_ssid(), NET_WIFI_SSID_MAX - 1) == 0) {
        return;                     /* 已经连着它了 */
    }

    if (a->saved) {
        /* 上一次就是拿这个网络的"已存密码"连失败 → 存的那份很可能不对
         * （密码改过、或者是从旧固件带进来的脏数据）。此时再走
         * connect_saved 只会用同一份错密码白试一轮，用户会觉得
         * "我密码明明是对的、怎么点都失败"。
         * 改成弹密码框：密文已预填（见 open_password），
         * 想直接重试就按"连接"，想改密码就改——两条路都留着。 */
        if (net_wifi_state() == NET_WIFI_FAILED &&
            strncmp(a->ssid, net_wifi_ssid(), NET_WIFI_SSID_MAX - 1) == 0) {
            ESP_LOGI(TAG, "已存密码连接失败，改为重新输入：\"%s\"", a->ssid);
            open_password(a->ssid);
            return;
        }
        wifi_connect_ui(a->ssid, NULL, true, false);   /* 走已存密码 */
        return;
    }
    if (a->authmode == 0) {                        /* WIFI_AUTH_OPEN */
        wifi_connect_ui(a->ssid, "", false, false);
        return;
    }
    open_password(a->ssid);
}

static void wifi_scan_cb(lv_event_t *e)
{
    (void)e;
    net_wifi_scan_start();
}

/* "断开"：不只是断当前连接，同时清掉 s_want，让重连退避停下来。
 * 用户连错网络、或者不想让它开机自动连回去时，这是唯一的出口。
 * 仍走一次性任务：esp_wifi_disconnect() 是 RPC，别在 LVGL 任务里同步等。 */
static void wifi_disconnect_task(void *arg)
{
    (void)arg;
    net_wifi_disconnect();
    vTaskDelete(NULL);
}

static void wifi_disconnect_cb(lv_event_t *e)
{
    (void)e;
    if (xTaskCreate(wifi_disconnect_task, "wifi_dis", 3072, NULL, 4, NULL) != pdPASS) {
        ESP_LOGW(TAG, "断开任务创建失败");
    }
}

/* 开关回调：net_wifi_set_enabled() 会写 NVS（nvs_commit 要几百字节栈），
 * 不能直接在 LVGL 任务里做，扔给一次性任务。 */
static void wifi_enable_task(void *arg)
{
    net_wifi_set_enabled((bool)(intptr_t)arg);
    vTaskDelete(NULL);
}

static void wifi_switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    bool on = lv_obj_has_state(sw, LV_STATE_CHECKED);
    s_sw_touch_ms = esp_timer_get_time() / 1000;

    if (xTaskCreate(wifi_enable_task, "wifi_en", 3072, (void *)(intptr_t)on, 5, NULL) != pdPASS) {
        ESP_LOGW(TAG, "开关任务创建失败");
        return;
    }
    if (on) {
        /* 开关一打开就搜一次。此刻驱动大概率还没起来（C6 走一遍 SDIO 握手要几秒），
         * net_wifi_scan_start() 会把这个请求挂起，等 STA_START 之后由 wifi 任务
         * 自动补扫 —— 见 net_wifi.c 的 s_scan_wanted。 */
        net_wifi_scan_start();
    }
}

/* 点"WiFi"进子页 */
static void wifi_fill_list(void);

static void wifi_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_WIFI, true);
    wifi_fill_list();               /* 先把旧结果摆上，别让列表空 400 ms */
    if (net_wifi_enabled()) {
        net_wifi_scan_start();      /* 进页面就刷一次，别让用户先按"扫描" */
    }
}

/* ---- 密码浮层 ---- */

static void close_password(void)
{
    if (s_pw_modal != NULL) {
        lv_obj_delete(s_pw_modal);      /* 子对象（键盘、文本框）一起删 */
        s_pw_modal = NULL;
        s_pw_ta    = NULL;
        s_pw_kb    = NULL;
    }
}

static void pw_cancel_cb(lv_event_t *e)
{
    (void)e;
    close_password();
}

static void pw_connect_cb(lv_event_t *e)
{
    (void)e;
    if (s_pw_ta == NULL) {
        return;
    }
    const char *pass = lv_textarea_get_text(s_pw_ta);
    /* 空密码也放行：有的是"开放但广播了加密类型"的怪 AP，
     * 真连不上会走失败重试，用户能看到结果 */
    if (!wifi_connect_ui(s_pw_ssid, pass, false, true)) {
        ESP_LOGW(TAG, "连接任务创建失败：\"%s\"", s_pw_ssid);
        return;
    }
    /* 这里**不关**浮层：连接遮罩会压在上面转圈，结果出来才决定收不收
     * （成功 → 自动关浮层回到列表；失败 → 浮层留着，用户直接改密码重试）。 */
}

static void pw_kb_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_READY) {           /* 键盘右下角的勾 */
        pw_connect_cb(e);
    } else if (code == LV_EVENT_CANCEL) {   /* 键盘左上角的收起 */
        close_password();
    }
}

/* 点一下输入框 → 保证键盘可见并重新绑定。
 * LVGL 的键盘不会"跟着输入框自动出现"（只有按下特定键时才发 READY/CANCEL，
 * 而且默认示例是自己在获得焦点时 remove_flag(HIDDEN)）。这里显式兜底，
 * 免得出现"输入框有焦点、键盘不见了"的死局。 */
static void pw_ta_cb(lv_event_t *e)
{
    (void)e;
    if (s_pw_kb == NULL || s_pw_ta == NULL) {
        return;
    }
    lv_keyboard_set_textarea(s_pw_kb, s_pw_ta);
    lv_obj_remove_flag(s_pw_kb, LV_OBJ_FLAG_HIDDEN);
}

/* 造一个文字按钮（浮层用，尺寸和设置页的行不是一套） */
static lv_obj_t *pw_button(lv_obj_t *parent, int x, int y, int w, int h,
                           const char *label, uint32_t bg, uint32_t fg,
                           lv_event_cb_t cb)
{
    lv_obj_t *b = pill(parent, x, y, w, h, bg, LV_OPA_COVER);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_border_width(b, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(b, lv_color_hex(C_LINE), LV_PART_MAIN);

    lv_obj_t *t = mk_label(b);
    lv_label_set_text(t, label);
    lv_obj_set_style_text_font(t, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_hex(fg), LV_PART_MAIN);
    lv_obj_center(t);
    return b;
}

static void open_password(const char *ssid)
{
    if (s_pw_modal != NULL) {
        close_password();
    }
    strncpy(s_pw_ssid, ssid, NET_WIFI_SSID_MAX - 1);
    s_pw_ssid[NET_WIFI_SSID_MAX - 1] = '\0';

    /* 遮罩挂在 lv_layer_top() 上：这一层永远压在所有页面之上，不受页面的
     * 入场动画 / 隐藏标志 / 裁剪影响。设成可点是为了把点击吃掉，别透到下面。 */
    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_pw_modal = modal;

    /* 卡片 210 高 + 键盘 300 高，加起来 40 + 210 + 12 + 300 = 562，
     * 留在 600 的屏里还有 38 px 余量，不会压到屏幕边缘。 */
    lv_obj_t *c = card(modal, 32, 40, 960, 210, 24);

    char tbuf[NET_WIFI_SSID_MAX * 2];
    ssid_disp(tbuf, sizeof(tbuf), s_pw_ssid, UI_F_BASE);

    lv_obj_t *t = text(c, tbuf, UI_F_BASE, C_TXT, 28, 14);
    lv_obj_set_width(t, 900);
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);

    text(c, i18n_t(W_PASSWORD), UI_F_SMALL, C_SUB, 28, 48);

    s_pw_ta = lv_textarea_create(c);
    lv_obj_set_pos(s_pw_ta, 28, 74);
    lv_obj_set_size(s_pw_ta, 620, 64);
    lv_textarea_set_one_line(s_pw_ta, true);
    lv_textarea_set_password_mode(s_pw_ta, true);
    lv_textarea_set_max_length(s_pw_ta, NET_WIFI_PASS_MAX - 1);
    lv_textarea_set_placeholder_text(s_pw_ta, "********");
    /* 已存的密码预填进去（掩码显示，屏上看不见明文）：
     * 这个框只在两种情况下弹 —— 第一次给新网络输密码（预填为空串，无影响），
     * 或者已存密码连失败（预填的就是失败的那份）。后者让用户能
     * "直接按连接重试"或"改掉错的那几位"，不必把整串重新敲一遍。 */
    if (net_wifi_state() == NET_WIFI_FAILED &&
        strncmp(ssid, net_wifi_ssid(), NET_WIFI_SSID_MAX - 1) == 0) {
        lv_textarea_set_text(s_pw_ta, net_wifi_pass());
    }
    lv_obj_set_style_text_font(s_pw_ta, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_pw_ta, lv_color_hex(0xF4F4F8), LV_PART_MAIN);
    lv_obj_set_style_border_color(s_pw_ta, lv_color_hex(C_BLUE), LV_STATE_FOCUSED);
    lv_obj_set_style_border_width(s_pw_ta, 2, LV_STATE_FOCUSED);
    lv_obj_set_style_radius(s_pw_ta, 12, LV_PART_MAIN);

    pw_button(c, 688, 74, 108, 64, i18n_t(W_CANCEL), C_CARD, C_BLUE, pw_cancel_cb);
    pw_button(c, 808, 74, 124, 64, i18n_t(W_CONNECT), C_BLUE, 0xFFFFFF, pw_connect_cb);

    /* 软键盘：和卡片同宽，贴在卡片下方。300 px / 4 行 = 每行 75 px，
     * 手指按得准；之前 210 px 时每行只有 52 px，本来就偏小。
     *
     * 注意用 lv_obj_align(..., LV_ALIGN_DEFAULT, x, y) 而不是 lv_obj_set_pos：
     * lv_keyboard 的构造函数里有 lv_obj_align(obj, LV_ALIGN_BOTTOM_MID, 0, 0)，
     * 会把对齐方式存成样式；只要 align 不是 DEFAULT，lv_obj_refr_pos() 就按
     * 对齐算坐标、完全忽略 set_pos 写进去的 x/y —— 位置会被"底部居中"吃掉。 */
    lv_obj_t *kb = lv_keyboard_create(modal);
    lv_obj_set_size(kb, 960, 300);
    lv_obj_align(kb, LV_ALIGN_DEFAULT, 32, 262);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_textarea(kb, s_pw_ta);

    /* 这三句是"点了输入框没键盘"的直接对症处理：
     *   remove_flag(HIDDEN) —— 键盘控件默认可能带隐藏标志（LVGL 文档的例子
     *                          里就是自己 add_flag(HIDDEN) 再在获得焦点时放开），
     *                          我们不玩"按需弹出"，建出来就必须是可见的；
     *   move_to_index(-1)   —— 保证键盘压在卡片之后的 top 位置，不被任何
     *                          后建的子对象盖住；
     *   remove_flag(IGNORE_LAYOUT) 不需要，位置是显式 set_pos 算好的。 */
    lv_obj_remove_flag(kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_to_index(kb, -1);
    s_pw_kb = kb;

    lv_obj_add_event_cb(kb, pw_kb_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, pw_kb_cb, LV_EVENT_CANCEL, NULL);

    /* 键盘样式跟着白色卡片走，默认主题偏灰，放在浅色页面上像挖了个洞 */
    lv_obj_set_style_bg_color(kb, lv_color_hex(C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(kb, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(kb, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_radius(kb, 18, LV_PART_MAIN);

    /* 输入框一被点就把键盘放出来（有些情况下键盘会自己消失，
     * 比如按过键、或别处改过标志），这里兜一道底。 */
    lv_obj_add_event_cb(s_pw_ta, pw_ta_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_event_cb(s_pw_ta, pw_ta_cb, LV_EVENT_FOCUSED, NULL);

    ESP_LOGI(TAG, "密码浮层：ssid=\"%s\" ta=%p kb=%p", s_pw_ssid,
             (void *)s_pw_ta, (void *)s_pw_kb);
}

/* ---- 忘记某个已知网络（长按列表行） ----
 *
 * 为什么要有这个入口：以前只有串口 `wifi forget` 能清，而且一次清整表。
 * 一条脏记录（比如旧固件在"下发配置就落表"时代写进去的错密码网络）
 * 会一直卡在 Known networks 里，用户既删不掉、点它又只会用错密码白试。
 *
 * 交互：长按已知网络行 → 确认框 → 忘了这一条（连同密码）。 */
static lv_obj_t *s_fg_modal = NULL;
static char      s_fg_ssid[NET_WIFI_SSID_MAX];
static volatile bool s_fg_busy = false;   /* 后台任务正在删，连点只算一次 */

static void close_forget(void)
{
    if (s_fg_modal != NULL) {
        lv_obj_delete(s_fg_modal);
        s_fg_modal = NULL;
    }
}

static void forget_task(void *arg)
{
    char *ssid = (char *)arg;
    net_wifi_forget_one(ssid);
    free(ssid);
    s_fg_busy = false;
    vTaskDelete(NULL);
}

static void fg_cancel_cb(lv_event_t *e)
{
    (void)e;
    close_forget();
}

static void fg_ok_cb(lv_event_t *e)
{
    (void)e;
    if (s_fg_busy) {
        return;
    }
    s_fg_busy = true;

    /* 先关框再干活：删除要断开连接 + 写 NVS，都是慢操作，
     * 不能卡在 LVGL 任务里 */
    char *ssid = strdup(s_fg_ssid);
    close_forget();
    if (ssid == NULL || xTaskCreate(forget_task, "wifi_fg", 5120, ssid, 4, NULL) != pdPASS) {
        free(ssid);
        s_fg_busy = false;
        ESP_LOGW(TAG, "忘记网络任务创建失败");
    }
}

static void open_forget_confirm(const char *ssid)
{
    if (s_fg_modal != NULL) {
        close_forget();
    }
    strncpy(s_fg_ssid, ssid, NET_WIFI_SSID_MAX - 1);
    s_fg_ssid[NET_WIFI_SSID_MAX - 1] = '\0';

    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_fg_modal = modal;

    /* 520×180 居中：比密码框窄，因为它只有一句话和两个按钮 */
    lv_obj_t *c = card(modal, 252, 210, 520, 180, 24);

    text(c, i18n_t(W_FORGET_TITLE), UI_F_BASE, C_TXT, 28, 24);

    /* SSID 单独一行：确认框里必须能看清"到底要删哪个" */
    lv_obj_t *nm = text(c, s_fg_ssid, UI_F_SMALL, C_SUB, 28, 62);
    lv_obj_set_width(nm, 464);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_DOTS);

    pw_button(c, 248, 108, 116, 48, i18n_t(W_CANCEL), C_CARD, C_BLUE, fg_cancel_cb);
    /* 危险操作用红字白底，和"取消"区分开 */
    pw_button(c, 372, 108, 116, 48, i18n_t(W_FORGET), C_CARD, 0xD93025, fg_ok_cb);
}

static void wifi_row_long_cb(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= s_w_apn) {
        return;
    }

    const net_wifi_ap_t *a = &s_w_aps[idx];
    if (!a->saved) {
        return;                 /* 没存过密码的网络没什么可忘记的 */
    }

    ESP_LOGI(TAG, "长按已知网络 \"%s\"，弹忘记确认", a->ssid);
    s_row_long = true;
    open_forget_confirm(a->ssid);
}

/* ---- 列表 ---- */

/* 分组标题：全大写小字 + 灰色，尺寸对齐 iOS 的"Known Networks"那种分隔条。
 * 高度由调用方按 WIFI_GROUP_H 记账。 */
static void wifi_group_title(lv_obj_t *parent, int y, i18n_str_t s)
{
    lv_obj_t *t = text(parent, i18n_t(s), UI_F_SMALL, C_SUB, 4, y + 10);
    lv_obj_set_width(t, 900);
}

/* 画一行网络。y 是列表内的绝对位置 —— 分组标题占掉一段之后，
 * 行号乘行高就不对了，所以位置必须由调用方累加着传进来。
 * idx 是 s_w_aps 的下标，点击回调直接用它取数据。 */
static void wifi_list_row(lv_obj_t *parent, int y, int idx, bool connected)
{
    const net_wifi_ap_t *a = &s_w_aps[idx];

    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 0, y);
    lv_obj_set_size(r, 936, WIFI_ROW_H);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(r, wifi_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)idx);
    /* 长按已知网络 = 忘记它（见 open_forget_confirm）。
     * 未保存的行在回调里自己 return，不额外判断。 */
    lv_obj_add_event_cb(r, wifi_row_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)idx);
    lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);

    /* 左侧信号图标（四档字形），SSID 紧跟其后 */
    wifi_sig_glyph(r, a->rssi);

    /* SSID 原样塞进 label，中文网络名在英文界面下必成一片空白 —— 列表里
     * 连名字都看不到，等于没法选网络（详见 ssid_disp）。 */
    char nmbuf[NET_WIFI_SSID_MAX * 2];
    ssid_disp(nmbuf, sizeof(nmbuf), a->ssid, UI_F_BASE);

    lv_obj_t *nm = text(r, nmbuf, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_set_width(nm, 500);
    lv_label_set_long_mode(nm, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(nm, LV_ALIGN_LEFT_MID, 34, 0);   /* 定宽之后再对齐，否则按文本宽度算 */

    /* 右侧三件套从右往左：文字标记（仅当前连接）/ dBm 数字 / 锁（加密网络）。
     * dBm 和文字用**固定右边距**，不会因 SSID 长短左右跳；锁挂在 dBm 左侧
     * 跟着它走，这样 dBm 位数变化时两者也咬得住、不会叠在一起。 */
    const bool is_cur = connected &&
                        strncmp(a->ssid, net_wifi_ssid(), NET_WIFI_SSID_MAX - 1) == 0;

    char dbm[16];
    snprintf(dbm, sizeof(dbm), "%d dBm", (int)a->rssi);
    lv_obj_t *dv = text(r, dbm, UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_align(dv, LV_ALIGN_RIGHT_MID, -100, 0);

    /* 锁只画在加密网络上：开放网络不画，看一眼就知道不用密码。
     * authmode 0 = WIFI_AUTH_OPEN（net_wifi.c 里映射的 wifi_auth_mode_t 原值）。
     * 字形是 iconfont 的 U+F00C9（suoding），24 px 那套字库里单独补了这个码位。 */
    if (a->authmode != 0) {
        lv_obj_t *lk = icon_glyph(r, ICO_LOCK, C_SUB, &ui_icon_24);
        lv_obj_align_to(lk, dv, LV_ALIGN_OUT_LEFT_MID, -14, 0);
    }

    /* "已连接"文字只用一行字，比自绘对勾克制的多 —— 勾在 20 px 上笔画细，
     * 而且和右侧 dBm 的视觉重量不匹配，看起来像个漏画的符号。 */
    if (is_cur) {
        lv_obj_t *tv = text(r, i18n_t(W_CONNECTED), UI_F_SMALL, C_BLUE, 0, 0);
        lv_obj_align(tv, LV_ALIGN_RIGHT_MID, -10, 0);
    }
}

/* 重建列表：只在"条数 / 连接状态 / 是否在扫描"变了时才做
 * （每 400 ms 重建一次列表会让整页持续重绘，就是之前主页闪的老毛病）。 */
static void wifi_fill_list(void)
{
    if (s_w_list == NULL) {
        return;
    }

    lv_obj_clean(s_w_list);

    s_w_apn = net_wifi_scan_get(s_w_aps, NET_WIFI_SCAN_MAX);

    if (s_w_apn <= 0) {
        lv_obj_t *empty = mk_label(s_w_list);
        lv_label_set_text(empty, i18n_t(net_wifi_scanning() ? W_SCANNING : W_NO_AP));
        lv_obj_set_style_text_font(empty, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(empty, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_set_width(empty, 936);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_pos(empty, 0, 120);

        /* 空列表也要更新这三个值：否则 refresh_cb 每次都认为"还没画过"，
         * 每 400 ms 重建一次空标签 —— 屏幕上就是一行字不停闪。 */
        s_w_drawn_apn  = s_w_apn;
        s_w_drawn_st   = (int)net_wifi_state();
        s_w_drawn_scan = net_wifi_scanning();
        s_w_drawn_sv   = net_wifi_saved_count();
        return;
    }

    bool connected = (net_wifi_state() == NET_WIFI_CONNECTED);

    /* 就地刷新 saved 标记：刚连上的那一刻凭据才进表，而 s_aps 里的标记
     * 还是上次扫描时算的。不刷新的话要等下一轮扫描它才会挪到"已知网络"。
     * 两趟遍历分别画两组，组内顺序沿用 net_wifi 给的（信号降序）。 */
    int saved_n = 0;
    for (int k = 0; k < s_w_apn; k++) {
        s_w_aps[k].saved = net_wifi_is_saved(s_w_aps[k].ssid);
        if (s_w_aps[k].saved) {
            saved_n++;
        }
    }

    int y = 0;

    if (saved_n > 0) {
        wifi_group_title(s_w_list, y, W_KNOWN);
        y += WIFI_GROUP_H;

        int left = saved_n;
        for (int i = 0; i < s_w_apn; i++) {
            if (!s_w_aps[i].saved) {
                continue;
            }
            wifi_list_row(s_w_list, y, i, connected);
            if (--left > 0) {
                row_sep(s_w_list, y + WIFI_ROW_H - 1, 852, 44);
            }
            y += WIFI_ROW_H;
        }
    }

    if (saved_n < s_w_apn) {
        wifi_group_title(s_w_list, y, W_OTHER);
        y += WIFI_GROUP_H;

        int left = s_w_apn - saved_n;
        for (int i = 0; i < s_w_apn; i++) {
            if (s_w_aps[i].saved) {
                continue;
            }
            wifi_list_row(s_w_list, y, i, connected);
            if (--left > 0) {
                row_sep(s_w_list, y + WIFI_ROW_H - 1, 852, 44);
            }
            y += WIFI_ROW_H;
        }
    }

    s_w_drawn_apn  = s_w_apn;
    s_w_drawn_st   = (int)net_wifi_state();
    s_w_drawn_scan = net_wifi_scanning();
    s_w_drawn_sv   = net_wifi_saved_count();
}

static void build_wifi(lv_obj_t *page)
{
    /* ---- 开关 ---- */
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 76, 20);

    lv_obj_t *ic = icon_glyph(c, ICO_WIFI, C_BLUE, &ui_icon_24);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 24, 0);

    lv_obj_t *t = text(c, i18n_t(W_WIFI), UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 66, 0);

    s_w_sw = lv_switch_create(c);
    lv_obj_set_size(s_w_sw, 64, 34);
    lv_obj_align(s_w_sw, LV_ALIGN_RIGHT_MID, -24, 0);
    lv_obj_set_style_bg_color(s_w_sw, lv_color_hex(0xD5D5DE), LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_w_sw, lv_color_hex(C_GREEN), LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(s_w_sw, LV_OPA_COVER, LV_PART_MAIN);
    if (net_wifi_enabled()) {
        lv_obj_add_state(s_w_sw, LV_STATE_CHECKED);
    }
    lv_obj_add_event_cb(s_w_sw, wifi_switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* ---- 状态行 + 断开 + 扫描 ---- */
    s_w_state = text(page, "", UI_F_SMALL, C_SUB, 32, 176);
    lv_obj_set_width(s_w_state, 712);
    lv_label_set_long_mode(s_w_state, LV_LABEL_LONG_MODE_DOTS);

    /* 断开：连错网络、或不想让它按退避一直重连时的出口。
     * 只在"已连 / 连接中 / 失败重试中"出现（见 refresh 里的显隐逻辑），
     * 关闭和空闲时藏起来 —— 常驻一个点了没反应的按钮比不显示更让人困惑。 */
    s_w_disc = pill(page, 756, 168, 116, 36, C_CARD, LV_OPA_COVER);
    lv_obj_set_style_border_width(s_w_disc, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(s_w_disc, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(s_w_disc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_w_disc, wifi_disconnect_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *dl = mk_label(s_w_disc);
    lv_label_set_text(dl, i18n_t(W_DISCONNECT));
    lv_obj_set_style_text_font(dl, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(dl, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_center(dl);

    lv_obj_t *btn = pill(page, 884, 168, 120, 36, C_CARD, LV_OPA_COVER);
    lv_obj_set_style_border_width(btn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(btn, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, wifi_scan_cb, LV_EVENT_CLICKED, NULL);

    s_w_scan_lbl = mk_label(btn);
    lv_label_set_text(s_w_scan_lbl, i18n_t(W_SCAN));
    lv_obj_set_style_text_font(s_w_scan_lbl, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_w_scan_lbl, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_center(s_w_scan_lbl);

    /* ---- 网络列表 ---- */
    text(page, i18n_t(W_AVAILABLE), UI_F_SMALL, C_SUB, 32, 216);

    lv_obj_t *box = card(page, 20, 240, 984, 336, 20);

    s_w_list = plain(box);
    lv_obj_set_pos(s_w_list, 24, 8);
    lv_obj_set_size(s_w_list, 936, WIFI_LIST_H);
    lv_obj_add_flag(s_w_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_w_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_w_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_w_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(s_w_list, LV_OPA_TRANSP, LV_PART_MAIN);

    /* 扫描转圈：占列表区中心，扫描期间顶掉列表（参考实现也是这个行为：
     * 转圈与列表互斥）。不放在页面上方是因为视线本来就落在列表上，
     * 转圈出现在"正在变的地方"才不用到处找。 */
    s_w_spin = spin_create(box, 64, 5);
    lv_obj_align(s_w_spin, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(s_w_spin, LV_OBJ_FLAG_HIDDEN);
}

/* 点"语言"进子页。page_show 会压栈，返回时回设置页而不是桌面。 */
static void lang_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_LANG, true);
}

/* 语言子页里的一行：选中 = 蓝底淡蓝 + 实心圆点，未选中 = 空心圈。
 * 和设置页的 set_row 同一套尺寸，切页时视觉不跳。 */
static void lang_row(lv_obj_t *parent, int y, int w, const char *ico, i18n_str_t label,
                     ui_lang_t lang)
{
    bool sel = (i18n_lang() == lang);

    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 24, y);
    lv_obj_set_size(r, w, 64);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(r, lang_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)lang);
    lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);

    lv_obj_t *ic = icon_glyph(r, ico, sel ? C_BLUE : C_SUB, &ui_icon_24);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *t = text(r, i18n_t(label), UI_F_BASE, sel ? C_BLUE : C_TXT, 0, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 42, 0);

    /* 右侧圆点：选中 = 实心蓝点，未选中 = 空心灰圈 */
    lv_obj_t *dot = plain(r);
    lv_obj_set_size(dot, 22, 22);
    lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(sel ? C_BLUE : C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(dot, lv_color_hex(sel ? C_BLUE : C_LINE), LV_PART_MAIN);
}

/* 设置 → 关于：设备信息 + 本机固件升级（热点 + 网页上传）。
 *
 * 进这一页才会开热点，退回设置页立刻关掉 —— 触发点在 page_show / page_back，
 * 这里只负责画。数据全部来自 ota_server_*() 的只读接口，每 400 ms 刷新一次。
 * 密码是固定值（见 ota_server.c 的 OTA_AP_PASS），不需要跟着状态刷新。 */
static void about_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_ABOUT, true);
}

/* 关于页的一行：左标签、右取值。排布照参考实现（SquareLine 的 Setting → About：
 * 一张白卡里竖排若干行，行间一条细线，标签在左、取值右对齐）。
 * 参考里每行 82 px、标签和值同字号；这里屏幕还要留给下面的升级卡，
 * 行高压到 50（四行等分，不再给某一行特殊字号），字号沿用全工程的
 * "标签 BASE / 取值 SMALL"。
 * 用容器而不是直接摆坐标，是为了让 LVGL 自己把两种字号在行内垂直居中。 */
static void ab_row(lv_obj_t *parent, int y, int h, const char *label,
                   const char *value, const lv_font_t *vf, uint32_t vc)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 24, y);
    lv_obj_set_size(r, 936, h);

    lv_obj_t *l = text(r, label, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *v = text(r, value, vf, vc, 0, 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
}

static void build_about(lv_obj_t *page)
{
    /* ---- 关于信息：产品名 / 版本 / MAC ----
     *
     * 顺序照参考实现的清单来：产品名打头（设备是谁），版本紧随其后
     * （它现在是哪一版），最后是 MAC。三行同为 50 px、同一套字号 ——
     * 统一成一列取值后，整块读起来才像一张清单。
     *
     * 三行的取舍：
     *   - 产品名：设备的身份，和桌面浮条同一个宏；
     *   - 版本：刷完机回来看这个值变了，就说明新镜像确实生效了；
     *   - MAC：多台同型机并排时唯一的区分方式，也是热点名后缀的来源 ——
     *     WAC_OTA_TOOL_ 后面两字节就是它的末两字节，对得上才敢确认连的是哪台。
     *
     * 芯片型号原来也有一行，去掉了：P4 的 IDF 移植里 esp_chip_info() 的 model
     * 是写死的、features 恒为 0，只有 revision 是真从 eFuse 读的 —— 显示一行
     * "ESP32-P4 rev vX.Y" 信息量太低，还得为它手写型号字符串。
     * 运行槽（ota_0 / ota_1）和编译时间也不显示：前者是内部实现细节，
     * 后者容易被误读成"上次升级时间"。 */
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_BASE) == ESP_OK) {
        snprintf(s_ab_mac, sizeof(s_ab_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        snprintf(s_ab_mac, sizeof(s_ab_mac), "-");
    }

    lv_obj_t *a = card(page, 20, CONTENT_Y, 984, 150, 20);

    ab_row(a, 0, 50, i18n_t(AB_PRODUCT), APP_NAME, UI_F_SMALL, C_SUB);
    row_sep(a, 50, 936, 24);
    ab_row(a, 50, 50, i18n_t(AB_VERSION), APP_VERSION, UI_F_SMALL, C_SUB);
    row_sep(a, 100, 936, 24);
    /* 这一行是本机（P4）以太网口的 MAC，不是设备的 staMac，
     * 所以不走 DT_MAC —— 那个标签已经改成 /device 的字段名 "staMac" 了。 */
    ab_row(a, 100, 50, "MAC", s_ab_mac, UI_F_SMALL, C_SUB);

    /* ---- 本机固件升级 ----
     * 操作提示并进这张卡的底部（原来是独立一张卡）：三行信息 + 分组标题 +
     * 升级卡之后底部只剩 22 px，再单独给提示一张卡就溢出了。
     * 提示讲的本来就是"怎么用这个网页"，并进来更紧凑。
     *
     * 间距和设置页的分组标题保持一致：上距上一张卡 20 px、标题占 24 px、
     * 下距卡片 5 px（标题贴着自己的卡，20 px 用来分隔两组）。
     * 上一版是"上 4 / 下 5"，标题像被两张卡夹住，看着别扭就是因为这个。 */
    text(page, i18n_t(AB_SELF_OTA), UI_F_SMALL, C_SUB, 32, CONTENT_Y + 170);

    lv_obj_t *c = card(page, 20, CONTENT_Y + 194, 984, 292, 20);

    text(c, i18n_t(AB_AP_SSID), UI_F_SMALL, C_SUB, 24, 22);
    s_ab_ssid = text(c, "", UI_F_SMALL, C_TXT, 0, 22);
    lv_obj_align(s_ab_ssid, LV_ALIGN_TOP_RIGHT, -24, 22);

    text(c, i18n_t(AB_AP_PASS), UI_F_SMALL, C_SUB, 24, 64);
    lv_obj_t *pv = text(c, ota_server_pass(), UI_F_SMALL, C_TXT, 0, 64);
    lv_obj_align(pv, LV_ALIGN_TOP_RIGHT, -24, 64);

    text(c, i18n_t(AB_AP_URL), UI_F_SMALL, C_SUB, 24, 106);
    s_ab_url = text(c, "", UI_F_SMALL, C_BLUE, 0, 106);
    lv_obj_align(s_ab_url, LV_ALIGN_TOP_RIGHT, -24, 106);

    /* 状态行：等手机连接 / 接收中 / 校验中 / 完成 / 失败原因 */
    s_ab_state = text(c, "", UI_F_SMALL, C_SUB, 24, 152);
    lv_obj_set_width(s_ab_state, 936);
    lv_label_set_long_mode(s_ab_state, LV_LABEL_LONG_MODE_DOTS);

    /* 上传进度：只在 UPLOAD/VERIFY/DONE 时有意义，其余时候是 0，
     * 但一直显示 —— 一会儿出现一会儿消失会让人分不清是没开始还是已经结束。 */
    s_ab_bar = lv_bar_create(c);
    lv_obj_remove_flag(s_ab_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_ab_bar, 24, 190);
    lv_obj_set_size(s_ab_bar, 936, 8);
    lv_bar_set_range(s_ab_bar, 0, 100);
    lv_bar_set_value(s_ab_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_ab_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ab_bar, lv_color_hex(0xE9E9EE), LV_PART_MAIN);
    lv_obj_set_style_radius(s_ab_bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_ab_bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);

    /* 操作提示：并进升级卡的底部 */
    lv_obj_t *tip = mk_label(c);
    lv_label_set_text(tip, i18n_t(AB_TIP));
    lv_obj_set_style_text_font(tip, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(tip, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_width(tip, 936);
    lv_label_set_long_mode(tip, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(tip, 24, 214);
}

/* 设置主页：手机式的竖向单列。分组标题在卡片外（iOS 的做法），
 * 每个分组 = 一行灰色小标题 + 一张白卡，卡片高度按行数算：8 + 64*n。
 * 现在"通用"里两行：亮度、语言。以后加"网络 / 升级默认值"就是再起一组。 */

/* 亮度图标 e698 的字形画幅是 18×18，语言 e654 是 22×22 —— 同字号下看着小一圈。
 * 按 22/18 ≈ 1.22 放大（LVGL 的 scale 以 256 为 1.0）。 */
#define ICO_SCALE_BRIGHT   312

static void build_settings(lv_obj_t *page)
{
    int y = CONTENT_Y;
    char cur[32];

    /* ---- 通用：亮度 + 语言，两行一张卡（8 + 64×2 + 8 = 144） ---- */
    text(page, i18n_t(SET_GENERAL), UI_F_SMALL, C_SUB, 32, y);
    y += 24;

    lv_obj_t *g = card(page, 20, y, 984, 144, 20);

    snprintf(cur, sizeof(cur), "%d%%", s_bright);
    /* 记下数值 label：在亮度子页拖滑块时直接改这里，返回设置页就是新值 */
    s_set_br_val = set_row(g, 8, 936, ICO_BRIGHT, i18n_t(SET_BRIGHTNESS), cur,
                           bright_open_cb, NULL, true, ICO_SCALE_BRIGHT);

    row_sep(g, 72, 894, 66);        /* 与 iOS 一致：从图标右侧起，不到卡片边 */

    snprintf(cur, sizeof(cur), "%s",
             i18n_t(i18n_lang() == LANG_ZH ? SET_LANG_ZH : SET_LANG_EN));
    set_row(g, 72, 936, ICO_LANG, i18n_t(SET_LANGUAGE), cur, lang_open_cb, NULL, true, 0);
    y += 144 + 20;

    /* ---- 网络：WiFi 一行（8 + 64 + 8 = 80） ---- */
    text(page, i18n_t(SET_NETWORK), UI_F_SMALL, C_SUB, 32, y);
    y += 24;

    lv_obj_t *n = card(page, 20, y, 984, 80, 20);
    wifi_short_state(cur, sizeof(cur));
    s_set_wifi_val = set_row(n, 8, 936, ICO_WIFI, i18n_t(W_WIFI), cur,
                             wifi_open_cb, NULL, true, 0);
    y += 80 + 20;

    /* ---- 关于 ---- */
    text(page, i18n_t(SET_ABOUT), UI_F_SMALL, C_SUB, 32, y);
    y += 24;

    /* 名字很长（Automatic Firmware Update Tool），但一行放得下：名字 BASE 22 px
     * 约 330 px，版本只有 6 个字符，右边对齐在箭头左侧就够，不必再分两行。
     * 高度用 64 —— 和 WiFi 那种标准行一致，名字在行内垂直居中。 */
    lv_obj_t *a = card(page, 20, y, 984, 64, 20);
    /* 整张卡可点：点进去是本机固件升级页（设备信息 + 热点 + 网页上传）。
     * 按压反馈沿用列表行那套（整块变浅灰 + 圆角），和 WiFi 的行一致。 */
    lv_obj_add_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(a, about_open_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_radius(a, 16, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(a, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);

    lv_obj_t *nm = text(a, APP_NAME, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(nm, LV_ALIGN_LEFT_MID, 24, 0);

    /* 版本放右侧当"取值"，和本页其它行（语言、WiFi）的右对齐取值一致；
     * 右移 48 是给箭头留位置（箭头贴在 -24）。 */
    lv_obj_t *vr = text(a, APP_VERSION, UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_align(vr, LV_ALIGN_RIGHT_MID, -48, 0);

    lv_obj_t *ar = text(a, ">", UI_F_SMALL, C_LINE, 0, 0);
    lv_obj_align(ar, LV_ALIGN_RIGHT_MID, -24, 0);

    y += 64 + 16;

    /* ---- 说明 ---- */
    lv_obj_t *h = card(page, 20, y, 984, 64, 20);
    lv_obj_t *hint = mk_label(h);
    lv_label_set_text(hint, i18n_t(SET_ABOUT_HINT));
    lv_obj_set_style_text_font(hint, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(hint, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_width(hint, 936);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(hint, 24, 14);
}

/* 语言子页：单列宽卡，两行选项 */
static void build_lang(lv_obj_t *page)
{
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 176, 20);

    lang_row(c, 24, 936, ICO_LANG_ZH, SET_LANG_ZH, LANG_ZH);
    row_sep(c, 88, 894, 66);       /* 分隔线从图标右侧起，止于行右端 */
    lang_row(c, 92, 936, ICO_LANG_EN, SET_LANG_EN, LANG_EN);
}

/* ---------------- 刷新 ---------------- */

/* 升级完成 → 重启前那 2.5 秒的过渡画面。
 *
 * 为什么要它：校验通过后设备不会立刻复位（OTA_REBOOT_MS = 2.5 s，留给浏览器
 * 渲染"校验通过"）。这期间如果什么都不做，用户看到的是进度条停在 100% 的
 * 旧界面，紧接着屏幕突然一黑（重启前会关背光）—— 像卡死之后被拔电。
 * 加一层遮罩 + 一个转圈，这段时间就有明确交代：它在重启，不是死了。
 *
 * 只建一次：refresh_cb 每 400 ms 都会进 DONE 分支，靠 s_ab_mask 判空挡住。 */
static void ab_reboot_mask(void)
{
    if (s_ab_mask != NULL || s_page[APP_ABOUT] == NULL) {
        return;
    }

    /* 挂 lv_layer_top()，不要挂在页面上。
     *
     * 状态栏 s_sb 是 scr 的直属子对象，还被 lv_obj_move_to_index(-1) 压在
     * 所有页面之上（见 build_status_bar）。遮罩如果建在页面里，就只盖得住
     * 页面本身 —— 右上角网线 / WiFi 那两个图标仍然全亮，看着就像"重启时
     * 图标没灭干净"。挂到 top layer 才能真正压住一切（页面、状态栏、浮层）。
     *
     * 且不透明：半透明会留个暗影，一样是没灭干净。这一层出现后设备只剩
     * 2.5 s 寿命，页面内容看不看得见都无所谓，转圈 + "正在重启"足够。 */
    lv_obj_t *m = plain(lv_layer_top());
    lv_obj_set_pos(m, 0, 0);
    lv_obj_set_size(m, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(m, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, LV_PART_MAIN);
    /* 盖住整屏之后旧控件就点不到了，这里再显式拦一次点击 */
    lv_obj_add_flag(m, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *sp = spin_create(m, 64, 6);
    lv_obj_align(sp, LV_ALIGN_CENTER, 0, -38);

    lv_obj_t *t = text(m, i18n_t(ST_REBOOTING), UI_F_BASE, 0xFFFFFF, 0, 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, 46);

    s_ab_mask = m;
}

static void refresh_cb(lv_timer_t *t)
{
    (void)t;

    /* 刷新统计：只在"明显超过正常刷新量"时才打一行，不破坏
     * "日志只在异常/连接变化时输出"的约定。
     *
     * 阈值 30 次/10 s ≈ 平均 3 fps。桌面 CPU 折线撤掉之后，静止的主页
     * 正常应该接近 0 次；一旦稳定超过这个数，基本就是有对象在被反复
     * invalidate，配合后面的区域坐标能直接定位。 */
    static int64_t s_flush_log_us = 0;
    int64_t now_us = esp_timer_get_time();
    if (s_flush_log_us == 0) {
        s_flush_log_us = now_us;
    } else if (now_us - s_flush_log_us >= 10000000) {
        if (s_flush_cnt >= 30) {
            ESP_LOGI(TAG, "10 s 内刷新 %u 次，最近区域 (%d,%d)-(%d,%d)",
                     (unsigned)s_flush_cnt, (int)s_flush_x1, (int)s_flush_y1,
                     (int)s_flush_x2, (int)s_flush_y2);
        }
        s_flush_cnt = 0;
        s_flush_log_us = now_us;
    }

    /* ---- 公共数据 ---- */
    bool link = net_eth_link_up();
    esp_netif_ip_info_t ipinfo = {0};
    esp_netif_t *nif = net_eth_netif();
    if (nif != NULL) {
        esp_netif_get_ip_info(nif, &ipinfo);
    }

    /* ---- 顶部状态栏（全局，所有页面都显示） ----
     * 现在只有两个网络接口图标，没有文字要更新。 */
    if (s_sb != NULL) {
        /* 壁纸改成淡色后，桌面和应用页都用深色字；dark_ui 只留作"配色变过"的判据 */
        bool dark_ui = (s_cur == APP_HOME);
        uint32_t fg = C_TXT;

        /* 网线图标只在"插拔"或"换页面配色"时重画，避免每 400 ms 刷新一次 */
        int key = (link ? 1 : 0) | (dark_ui ? 2 : 0);
        if (key != s_lan_key) {
            s_lan_key = key;
            lan_icon_update(link, fg);
        }

        /* WiFi 图标同理，判重放在 wifi_icon_update() 内部 */
        wifi_icon_update();
    }

    /* ---- WiFi：设置页那一行 + WiFi 子页 ----
     * 设置页的行值无论当前在哪一页都要更新：用户在 WiFi 子页连上/断开，
     * 返回设置页时必须立刻是对的，不能等下一次重建。 */
    if (s_set_wifi_val != NULL) {
        char wb[64];
        wifi_short_state(wb, sizeof(wb));
        set_txt(s_set_wifi_val, wb);
    }

    if (s_cur == APP_WIFI) {
        if (s_w_state != NULL) {
            char wb[128];
            wifi_detail_state(wb, sizeof(wb));
            set_txt(s_w_state, wb);
        }
        if (s_w_scan_lbl != NULL) {
            set_txt(s_w_scan_lbl, i18n_t(net_wifi_scanning() ? W_SCANNING : W_SCAN));
        }

        /* 扫描中：列表让位给转圈。两者互斥（参考实现同样如此），
         * 照旧先比标志位再动对象 —— 每 400 ms 无脑 add/remove 会持续
         * 触发无效区重绘，就是"主页一直闪"那个老毛病。 */
        if (s_w_spin != NULL && s_w_list != NULL) {
            const bool scan = net_wifi_scanning();
            const bool spin_shown = !lv_obj_has_flag(s_w_spin, LV_OBJ_FLAG_HIDDEN);
            if (spin_shown != scan) {
                if (scan) {
                    lv_obj_remove_flag(s_w_spin, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_add_flag(s_w_list, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s_w_spin, LV_OBJ_FLAG_HIDDEN);
                    lv_obj_remove_flag(s_w_list, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }

        /* "断开"只在有意义的状态下露出来。用 has_flag 比对再动对象：
         * 每 400 ms 无脑 add/remove 会一直触发无效区重绘（主页闪屏的老毛病）。 */
        if (s_w_disc != NULL) {
            net_wifi_state_t wst = net_wifi_state();
            bool need = (wst == NET_WIFI_CONNECTED ||
                         wst == NET_WIFI_CONNECTING ||
                         wst == NET_WIFI_FAILED);
            bool shown = !lv_obj_has_flag(s_w_disc, LV_OBJ_FLAG_HIDDEN);
            if (shown != need) {
                if (need) {
                    lv_obj_remove_flag(s_w_disc, LV_OBJ_FLAG_HIDDEN);
                } else {
                    lv_obj_add_flag(s_w_disc, LV_OBJ_FLAG_HIDDEN);
                }
            }
        }

        /* 开关可能被串口命令改过（wifi on/off），反向同步一次。
         * 用户刚拨过的这 1.5 s 里跳过：那时 s_enabled 还没跟上，
         * 跟着同步会把开关弹回原位（见 s_sw_touch_ms 的注释）。 */
        if (s_w_sw != NULL
            && esp_timer_get_time() / 1000 - s_sw_touch_ms > 1500) {
            bool on  = net_wifi_enabled();
            bool chk = lv_obj_has_state(s_w_sw, LV_STATE_CHECKED);
            if (on != chk) {
                if (on) {
                    lv_obj_add_state(s_w_sw, LV_STATE_CHECKED);
                } else {
                    lv_obj_clear_state(s_w_sw, LV_STATE_CHECKED);
                }
            }
        }

        /* 列表只在"条数 / 状态 / 扫描态 / 已知网络条数"变了时才重建。
         * 最后一项是给"连上成功 → 凭据才进已知网络"这条新规则用的：
         * 连上的那一拍还没落表，光看状态不会重建，它会一直留在"其他网络"
         * 里，要等用户手动扫描才归位。 */
        if (net_wifi_scan_count() != s_w_drawn_apn ||
            (int)net_wifi_state() != s_w_drawn_st ||
            net_wifi_saved_count() != s_w_drawn_sv ||
            net_wifi_scanning() != s_w_drawn_scan) {
            wifi_fill_list();
        }
    }

    if (s_cur == APP_HOME) {
        /* ---- 桌面 widget ----
         * 这里全部走 set_txt/set_txt_fmt：内容没变就不写。
         * 桌面两张卡片是半透明的，一次重绘要连带下面的渐变壁纸重新合成，
         * 每 400 ms 无条件重写 8 个字段就是"主页一直闪"的直接原因。 */
        char buf[48];
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ipinfo.ip));
        set_txt(s_home_ip, buf);

        if (link) {
            eth_speed_t sp = ETH_SPEED_10M;
            eth_duplex_t dp = ETH_DUPLEX_HALF;
            if (net_eth_get_link(&sp, &dp) == ESP_OK) {
                snprintf(buf, sizeof(buf), "%s  %s/%s", i18n_t(S_LINK_UP),
                         sp == ETH_SPEED_10M ? "10M" : "100M",
                         dp == ETH_DUPLEX_HALF ? "half" : "full");
            } else {
                snprintf(buf, sizeof(buf), "%s", i18n_t(S_LINK_UP));
            }
        } else {
            snprintf(buf, sizeof(buf), "%s", i18n_t(S_LINK_DOWN));
        }
        set_txt(s_home_link, buf);

        set_txt_fmt(s_home_lease, "%u", (unsigned)net_dhcps_lease_count());

        /* 堆余量天然有 1~2 KB 抖动（LVGL 自己也在分配/释放），
         * 死区内的变化不写，否则这个数字每拍都在跳、带着整块卡片重绘。
         * 口径与信息页统一：只看内部 RAM（默认堆含 32 MB PSRAM，
         * 拿它当"内存余量"会一直显示三十多 MB，没有参考意义）。
         * 死区 8 KB → 24 KB：这个数只是给人看的余量，精确到 KB 没有意义，
         * 死区太小时余量会贴着阈值来回跳，等于每 400 ms 重绘一次卡片。 */
        unsigned heap_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL
                                                              | MALLOC_CAP_8BIT) / 1024);
        if (s_heap_shown < 0
            || (heap_kb > (unsigned)s_heap_shown ? heap_kb - (unsigned)s_heap_shown
                                                 : (unsigned)s_heap_shown - heap_kb) >= 24u) {
            s_heap_shown = (int)heap_kb;
            set_txt_fmt(s_home_heap, "%u KB", heap_kb);
        }
    }

    /* ---- 桌面右侧系统状态（CPU / 内存 / TF） ----
     * 放在页面判断外面：CPU 要 1 s 一个采样点，离开桌面也得继续采，
     * 否则从别的页面回来折线上就是一段空白。 */
    home_stat_update(now_us);

    /* ---- 设备列表 / 详情 / 升级页才需要设备快照 ----
     * 停在桌面/WiFi/设置/关于页时跳过 3.5 KB 拷贝与哈希，也跳过表未变更时的重复拷贝。 */
    static uint32_t s_snap_gen = 0;
    static int      s_snap_n   = 0;
    static uint32_t s_snap_sig = 0;
    dev_entry_t *snap = s_dsnap;
    int n = s_snap_n;
    uint32_t sig = s_snap_sig;
    if (s_cur == APP_DEVICES || s_cur == APP_DETAIL || s_cur == APP_UPGRADE) {
        const uint32_t gen = dev_table_generation();
        if (gen != s_snap_gen) {
            s_snap_gen = gen;
            n = dev_table_snapshot(snap, APP_DEV_MAX);
            sig = dev_sig(snap, n);
            s_snap_n = n;
            s_snap_sig = sig;
        }
    }

    if (s_cur == APP_DEVICES) {
        {
            char cnt[32];
            i18n_dev_count(cnt, sizeof(cnt), n);
            set_txt(s_dev_count, cnt);
        }

        if (!s_dev_have_sig || sig != s_dev_sig || link != s_dev_last_link) {
            s_dev_sig = sig;
            s_dev_have_sig = true;
            s_dev_last_link = link;
            build_dev_list();
        }
    }

    /* ---- 详情 ---- */
    if (s_cur == APP_DETAIL) {
        detail_fill(s_detail_idx);
    }

    /* ---- 升级页 ---- */
    if (s_cur == APP_UPGRADE) {
        /* 进页面主动扫一次卡；之后靠扫描代次变化重新挑固件 */
        if (!s_upg_scanned) {
            s_upg_scanned = true;
            fw_store_request_scan();
            upg_pick_fw();
            /* 清单要在这儿建一次：没有它，"本地缺固件"时按钮就不会变成"下载"。
             * 已经有缓存时 ensure() 只是比一下 mtime，很便宜。 */
            (void)fw_catalog_ensure();
        }
        uint32_t fg = fw_store_generation();
        if (fg != s_upg_fw_gen) {
            s_upg_fw_gen = fg;
            upg_pick_fw();
        }

        if (!s_upg_have_sig || sig != s_upg_sig) {
            s_upg_sig = sig;
            s_upg_have_sig = true;
            build_upg_list();
        }

        /* 右卡顶部：这次升的是哪一台（型号 | 名字 | IP）。
         * de 在外面还要用（版本对比），所以不能只在块内可见。 */
        const dev_entry_t *de = NULL;
        for (int i = 0; i < n; i++) {
            if (snap[i].ip == s_upg_sel_ip) {
                de = &snap[i];
                break;
            }
        }
        {
            /* 96 字节：mname(32) + hostname(33) + 三段分隔 + IP(15) 有余量，
             * 80 的话 GCC 会判可能截断（-Werror=format-truncation） */
            char tbuf[96];
            if (de != NULL) {
                char mname[32];
                dev_model_display(de->identified ? de->id.model : NULL, mname, sizeof(mname));
                snprintf(tbuf, sizeof(tbuf), "%s  |  %s  |  %d.%d.%d.%d",
                         mname[0] ? mname : "-",
                         de->hostname[0] ? de->hostname : "-",
                         ip_a(de->ip), ip_b(de->ip), ip_c(de->ip), ip_d(de->ip));
            } else {
                snprintf(tbuf, sizeof(tbuf), "%s", i18n_t(S_NO_DEVICE));
            }
            set_txt(s_upg_tgt, tbuf);
        }

        fw_batch_status_t bs;
        fw_batch_get(&bs);

        const bool busy = fw_batch_busy();

        /* 批次结果的有效窗口：抓"在跑 → 停"这个下降沿，把结束时刻记下来。
         * 之后按结果类型给 9 s / 20 s，到点就当作没有结果。
         * 为什么必须做：fw_batch 的快照在结束后仍保留 DONE + 每台的终态，
         * 界面照读会把"成功"永远挂在右卡上 —— 用户看到的是"卡住了不会恢复"，
         * 而且按钮已经是"开始升级"却顶着绿字，分不清这是本次还是上一批的。 */
        if (busy) {
            s_upg_busy_was = true;
        } else if (s_upg_busy_was) {
            s_upg_busy_was = false;
            s_upg_res_ms   = (uint32_t)(now_us / 1000);
        }

        /* 批次结果是"上一次刷的是哪颗芯片"的结论，不是"这台设备"的属性。
         * 只按 IP 找的话，IOTM 刷完切到 SCM，右卡依旧是绿字"成功" —— 用户以为
         * SCM 也升过了。这里把"这批刷的模块"和"当前选中的模块"对上，
         * 对不上就当没有结果（回到"开始升级 / 下载"的正常待机态）。 */
        const fwq_dev_t *d = (bs.module == s_upg_module)
                           ? upg_find_state(&bs, s_upg_sel_ip)
                           : NULL;

        /* 结果过期后 d 置空，下面所有分支自动落回"就绪 / 文件名"。
         * s_upg_res_ms == 0 表示本次上电还没跑过批次：那种情况下的残留快照
         * （比如刚从别的页面切回来）也一并作废，不然会显示一个远古结论。 */
        if (d != NULL && !busy &&
            (d->st == FWQ_OK || d->st == FWQ_SAME ||
             d->st == FWQ_FAIL || d->st == FWQ_ABORT)) {
            const uint32_t now_ms_v = (uint32_t)(now_us / 1000);
            /* 需要用户处理的结论给长窗口：失败、以及"回了 200 但版本没变 /
             * 一直没上线"这两种——它们比纯失败更容易被当成成功划过去。 */
            const bool bad = (d->st == FWQ_FAIL) ||
                             (d->st == FWQ_OK &&
                              (d->verify == FWQ_VERIFY_MISMATCH ||
                               d->verify == FWQ_VERIFY_OFFLINE));
            const uint32_t hold = bad ? UPG_RES_HOLD_FAIL_MS : UPG_RES_HOLD_MS;
            if (s_upg_res_ms == 0 || (uint32_t)(now_ms_v - s_upg_res_ms) > hold) {
                d = NULL;
            }
        }

        /* 下载状态：顺便判一次"刚下完"——文件是新的，要重扫卡才能挑到 */
        fw_dl_status_t ds;
        fw_dl_get(&ds);
        const bool dl_busy = (ds.st == FW_DL_RUNNING);
        if (s_dl_was && !dl_busy) {
            s_dl_was = false;
            fw_store_request_scan();        /* 下完/取消后都会走到这里 */
        }
        if (dl_busy) {
            s_dl_was = true;
        }

        /* ---- 两级版本对比 ----
         * 第二级 vcmp：卡上这个包 vs 设备当前跑的（能不能升 / 会不会降级）
         * 第一级 mcmp：卡上这个包 vs 清单里的线上版本（卡上是不是最新的）
         * 两件事必须分开算、分开显示：卡上 0196、设备 0149、线上 0201 这一组，
         * "可升级"成立、"卡上最新"不成立。合并成一个结论就会自相矛盾。
         * 设备侧优先用刚回读到的 ver_now（升级完那几秒设备表还没刷新完，
         * 用表里的旧值会显示成"卡上是新版"，和上面绿字"成功"自相矛盾）。 */
        const char *v_cur = NULL;
        if (d != NULL && d->ver_now[0] != '\0') {
            v_cur = d->ver_now;
        } else {
            v_cur = upg_dev_ver(de);
        }

        int vcmp = -2;
        if (s_upg_fw_ok && s_upg_fw_ver[0] != '\0' && v_cur != NULL) {
            vcmp = fw_ver_cmp(s_upg_fw_ver, v_cur);   /* >0 = 卡上更新 */
        }
        if (vcmp != s_upg_vcmp) {
            s_upg_vcmp = vcmp;
            s_upg_confirm = false;      /* 结论变了，上一次的"确认"不能再算数 */
        }
        /* 二次确认有时限：8 s 内没有再按，按钮自己退回"开始升级"。
         * 否则用户十几秒后随手一按就真刷下去了。 */
        if (s_upg_confirm &&
            (uint32_t)(now_us / 1000) - s_upg_confirm_ms > 8000u) {
            s_upg_confirm = false;
        }

        /* 第一级：清单版本由 fw_catalog 解析时已落表，这里只是查一次，无网络请求 */
        s_upg_has_latest = fw_catalog_latest_ver(UPG_PRODUCT,
                                                fw_module_key(s_upg_module),
                                                s_upg_latest, sizeof(s_upg_latest));
        int mcmp = -2;
        if (s_upg_has_latest && s_upg_fw_ok && s_upg_fw_ver[0] != '\0') {
            mcmp = fw_ver_cmp(s_upg_latest, s_upg_fw_ver);   /* >0 = 线上更新 */
        }

        set_txt(s_upg_ver_cur, v_cur != NULL ? v_cur : "-");
        set_txt(s_upg_ver_card, s_upg_fw_ver[0] != '\0' ? s_upg_fw_ver : "-");
        set_txt(s_upg_ver_online, s_upg_has_latest ? s_upg_latest : "-");

        /* 卡上那行的角标 = 第一级结论 */
        const char *ctag_txt = "";
        uint32_t    ctag_col = C_SUB;
        if (mcmp > 0) {
            ctag_txt = i18n_t(U_CARD_OLD);      /* 线上有更新的，卡上这个不是最新的 */
            ctag_col = C_ORANGE;
        } else if (mcmp == 0) {
            ctag_txt = i18n_t(U_CARD_OK);
            ctag_col = C_GREEN;
        }
        /* mcmp < 0：卡上比线上还新（清单没跟上），不给结论；
         * mcmp == -2：没清单或推不出版本，角标留空。 */
        if (ctag_col != s_upg_card_tag_col) {
            s_upg_card_tag_col = ctag_col;
            lv_obj_set_style_text_color(s_upg_card_tag, lv_color_hex(ctag_col), LV_PART_MAIN);
        }
        set_txt(s_upg_card_tag, ctag_txt);

        const char *tag_txt;
        uint32_t    tag_col;
        if (vcmp == -2) {
            tag_txt = i18n_t(S_UNKNOWN);            /* 至少一边没版本，不做判断 */
            tag_col = C_SUB;
        } else if (vcmp > 0) {
            tag_txt = i18n_t(U_VER_NEW);
            tag_col = C_GREEN;
        } else if (vcmp == 0) {
            /* 卡上 == 设备，两级结论会分岔：
             *   线上也就这个版本 → 真的"已是最新"（灰）；
             *   线上还有更新的   → 设备是"没得升"，不是"最新"。这时说"已是最新"
             *   会让用户以为不用管了，而右边的"下载最新"其实已经在等他点。
             * 判断只用一个 mcmp，不需要再查表。 */
            if (mcmp > 0) {
                tag_txt = i18n_t(U_VER_ONLINE_NEW);
                tag_col = C_ORANGE;
            } else {
                tag_txt = i18n_t(U_LATEST);
                tag_col = C_SUB;
            }
        } else {
            tag_txt = i18n_t(U_VER_LOW);
            tag_col = C_ORANGE;                     /* 和"确认"按钮同色，不额外引入第三种警示色 */
        }
        set_txt(s_upg_ver_tag, tag_txt);
        if (tag_col != s_upg_tag_col) {
            s_upg_tag_col = tag_col;
            lv_obj_set_style_text_color(s_upg_ver_tag, lv_color_hex(tag_col), LV_PART_MAIN);
        }

        unsigned pct = 0;
        if (dl_busy && ds.total > 0) {
            pct = (unsigned)(((uint64_t)ds.sent * 100u) / ds.total);
        } else if (d != NULL && d->total > 0) {
            pct = (unsigned)(((uint64_t)d->sent * 100u) / d->total);
        }
        if (pct > 100) {
            pct = 100;
        }

        /* 进度真变了才画：条和百分比一起，避免每拍重绘整条 440 px */
        if ((int)pct != s_pct_shown) {
            s_pct_shown = (int)pct;
            lv_bar_set_value(s_upg_bar, (int32_t)pct, LV_ANIM_OFF);
            set_txt_fmt(s_upg_pct, "%u%%", pct);
        }

        const char *st_txt;
        uint32_t    st_col;
        char        sub_buf[96];

        if (dl_busy) {
            st_txt = i18n_t(U_DL_RUN);
            st_col = C_BLUE;
            if (ds.total > 0) {
                snprintf(sub_buf, sizeof(sub_buf), "%u / %u KB",
                         (unsigned)(ds.sent / 1024u), (unsigned)(ds.total / 1024u));
            } else {
                snprintf(sub_buf, sizeof(sub_buf), "%s  %u KB", ds.cur_name,
                         (unsigned)(ds.sent / 1024u));
            }
        } else if (busy && d != NULL) {
            /* 推送完 ≠ 升级完。设备收下镜像后要重启，起来之后还要报回新版本，
             * 这一段由 fw_batch 的 verify_devices() 盯着（最长 45 s，3 s 一轮）。
             * 原来这里直接 fwq_txt(FWQ_OK) → "SUCCESS"，就是"太快显示成功"的来源：
             * 发送一结束就绿字，而设备还在重启，版本号过几秒才变。 */
            if (d->st == FWQ_OK) {
                st_txt = i18n_t(ST_REBOOTING);
                st_col = C_BLUE;                /* 蓝色 = 还在进行，不是结论 */
                if (bs.expect_ver[0] != '\0') {
                    snprintf(sub_buf, sizeof(sub_buf), "%s %s",
                             i18n_t(U_WAIT_FOR), bs.expect_ver);
                } else {
                    snprintf(sub_buf, sizeof(sub_buf), "%s", i18n_t(ST_WAIT_ONLINE));
                }
            } else {
                st_txt = fwq_txt(d->st);
                st_col = fwq_color(d->st);
                snprintf(sub_buf, sizeof(sub_buf), "%u / %u KB",
                         (unsigned)(d->sent / 1024u), (unsigned)(d->total / 1024u));
            }
        } else if (d != NULL && d->st == FWQ_OK) {
            /* 结论只认回读，不认"设备回了 200"：
             *   OK      —— 设备重启后报的版本 = 包里的版本，这才叫成功；
             *   未生效  —— 设备在线但版本没变（写进去了没跑起来 / 刷了旧包）；
             *   未确认  —— 45 s 内一次都没上线，读不到就不能替它说成功；
             *   未校验  —— DCM（版本按 Address 分）或文件名没版本号，没有可比对象。
             * 回读一致时 d->ver_now 已是新版本，上面"设备当前运行"那一行同一拍就变，
             * 不会出现"绿字成功 + 版本还是旧的"这种自相矛盾。 */
            switch (d->verify) {
            case FWQ_VERIFY_OK:
                st_txt = i18n_t(ST_SUCCESS);
                st_col = C_GREEN;
                snprintf(sub_buf, sizeof(sub_buf), "%s  %u ms",
                         s_upg_fw.name, (unsigned)d->ms);
                break;
            case FWQ_VERIFY_MISMATCH:
                st_txt = i18n_t(U_NOT_APPLIED);
                st_col = C_RED;
                snprintf(sub_buf, sizeof(sub_buf), "%s %s",
                         i18n_t(U_STILL), d->ver_now[0] ? d->ver_now : "-");
                break;
            case FWQ_VERIFY_OFFLINE:
                st_txt = i18n_t(U_NOT_CONFIRMED);
                st_col = C_ORANGE;
                snprintf(sub_buf, sizeof(sub_buf), "%s", i18n_t(U_DEV_OFFLINE));
                break;
            default:                            /* SKIP / NONE（被取消） */
                /* 回读窗口里一直没读到，但设备表后来又问到了、而且正是期望版本 ——
                 * 以设备表为准改判成功。ELV 就吃过这个亏：重启后 httpd 先起，
                 * controller 跟模组握手晚 5 s，回读那一次恰好落在空档里，
                 * 界面挂着 not verified，上面"设备当前运行"却已经是 05.84。 */
                if (d->verify == FWQ_VERIFY_SKIP && bs.expect_ver[0] != '\0' &&
                    v_cur != NULL && fw_ver_cmp(v_cur, bs.expect_ver) == 0) {
                    st_txt = i18n_t(ST_SUCCESS);
                    st_col = C_GREEN;
                    snprintf(sub_buf, sizeof(sub_buf), "%s", s_upg_fw.name);
                } else {
                    st_txt = i18n_t(U_NOT_VERIFIED);
                    st_col = C_ORANGE;
                    snprintf(sub_buf, sizeof(sub_buf), "%s", s_upg_fw.name);
                }
                break;
            }
        } else if (d != NULL && d->st == FWQ_SAME) {
            st_txt = i18n_t(U_LATEST);
            st_col = C_GREEN;
            snprintf(sub_buf, sizeof(sub_buf), "%s", s_upg_fw.name);
        } else if (d != NULL && (d->st == FWQ_FAIL || d->st == FWQ_ABORT)) {
            st_txt = (d->st == FWQ_ABORT) ? i18n_t(U_CANCEL) : i18n_t(ST_FAILED);
            st_col = (d->st == FWQ_ABORT) ? C_SUB : C_RED;
            /* 小字走 i18n（不是 fw_ota_*_str 那套固定中文），英文界面才不会成方块。
             * 设备拒绝时把 result 码一起印出来：屏幕只说"设备拒绝"没法排查，
             * 而 -3 镜像校验失败 / -7 已有升级在进行 的处置方式完全不同。 */
            if (d->st == FWQ_ABORT) {
                snprintf(sub_buf, sizeof(sub_buf), "%s", s_upg_fw.name);
            } else if (d->err == FW_OTA_ERR_DEVICE) {
                snprintf(sub_buf, sizeof(sub_buf), "%s (result %d)",
                         i18n_t(ota_result_id(d->result)), d->result);
            } else {
                snprintf(sub_buf, sizeof(sub_buf), "%s", i18n_t(ota_err_id(d->err)));
            }
        } else if (!s_upg_fw_ok && !busy && ds.st == FW_DL_DONE && ds.fail > 0 &&
                   ds.last_err[0] != '\0') {
            /* 下载失败：界面只说"下载失败 + 哪个模块"，具体原因（DNS/HTTP/MD5）看日志 */
            st_txt = i18n_t(U_DL_FAIL);
            st_col = C_RED;
            snprintf(sub_buf, sizeof(sub_buf), "%s  %s",
                     fw_module_str(s_upg_module), i18n_t(U_DL_FAIL));
        } else if (!s_upg_fw_ok) {
            /* 空闲但没挑到固件：把"缺的是哪个模块"写出来。
             * 用的是已有文案（"没有固件文件"），不新增字形 —— 字库只有 243 码点，
             * 加字得重跑 tools/fontgen/gen_fonts.py 才能显示。 */
            st_txt = i18n_t(U_FW_EMPTY);
            st_col = C_SUB;
            snprintf(sub_buf, sizeof(sub_buf), "%s  %s",
                     fw_module_str(s_upg_module), i18n_t(U_FW_EMPTY));
        } else {
            st_txt = i18n_t(U_READY);
            st_col = C_TXT;
            /* 只写"文件名 + 大小"：模块名已经在上排 chip 里高亮着，名字右边再挂一个
             * "IOTM" 是同一句话说了两遍，还白占 40 px 宽度（长文件名下会挤掉大小）。 */
            snprintf(sub_buf, sizeof(sub_buf), "%s (%u KB)",
                     s_upg_fw.name, (unsigned)((s_upg_fw.size + 1023u) / 1024u));
        }

        set_txt(s_upg_state, st_txt);
        set_txt(s_upg_sub, sub_buf);

        if (st_col != s_upg_col_shown) {
            s_upg_col_shown = st_col;
            lv_obj_set_style_text_color(s_upg_state, lv_color_hex(st_col), LV_PART_MAIN);
        }

        /* 按钮只有一个，按上下文换语义（省一整套布局）：
         *   升级中 → 取消（红） | 下载中 → 取消（红）
         *   本地没这个模块的固件、但有清单 → 下载（蓝）
         *   卡上版本比设备低 → 开始升级（蓝）→ 按一下变"确认降级"（橙）→ 再按才刷
         *   都就绪 → 开始升级（蓝） | 其余 → 灰（并**不可点**） */
        const bool ready = s_upg_fw_ok && (s_upg_sel_ip != 0);
        const bool can_dl = !s_upg_fw_ok && fw_catalog_manifest_ok();

        uint32_t btn_mode;
        if (busy) {
            btn_mode = 2;
        } else if (dl_busy) {
            btn_mode = 4;
        } else if (ready && s_upg_vcmp < 0) {
            btn_mode = s_upg_confirm ? 5 : 1;   /* 5 = 降级待确认 */
        } else if (ready) {
            btn_mode = 1;
        } else if (can_dl) {
            btn_mode = 3;
        } else {
            btn_mode = 0;
        }

        if (btn_mode != s_upg_btn_key) {
            s_upg_btn_key = btn_mode;
            const bool red = (btn_mode == 2 || btn_mode == 4);
            lv_obj_set_style_bg_color(s_upg_btn,
                                      lv_color_hex(red        ? C_RED
                                                   : (btn_mode == 0) ? 0xC7C7CC
                                                   : (btn_mode == 5) ? C_ORANGE
                                                                     : C_BLUE),
                                      LV_PART_MAIN);
            set_txt(s_upg_btn_lbl,
                    (btn_mode == 2 || btn_mode == 4) ? i18n_t(U_CANCEL)
                    : (btn_mode == 3)                ? i18n_t(U_DL)
                    : (btn_mode == 5)                ? i18n_t(U_DG_CONFIRM)
                                                     : i18n_t(U_START));
            /* 灰态彻底不可点：只变灰的话 CLICKABLE 还在，点上去照样进
             * upg_start_cb（然后被里面一串 return 咽掉），手感像"按钮坏了"。 */
            if (btn_mode == 0) {
                lv_obj_remove_flag(s_upg_btn, LV_OBJ_FLAG_CLICKABLE);
            } else {
                lv_obj_add_flag(s_upg_btn, LV_OBJ_FLAG_CLICKABLE);
            }
        }

        /* ---- "下载最新"：服务第一级结论（卡上落后于线上） ----
         * 判据全在内存里 —— 清单版本由 fw_catalog 解析时已落表，mcmp 上面算过了。
         * 注意这里**不再要求"卡上比设备旧"**：卡上 0196 / 设备 0149 / 线上 0201
         * 这一组，虽然当前是"可升级"，但卡上并不是最新的，照样该给下载入口。 */
        const bool show_dl = (mcmp > 0) && !busy && !dl_busy;
        if (show_dl != s_upg_dl_vis) {
            s_upg_dl_vis = show_dl;
            if (show_dl) {
                lv_obj_remove_flag(s_upg_dl_btn, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_upg_dl_btn, LV_OBJ_FLAG_HIDDEN);
            }
        }

        /* 2) 提示行：说清"这一下按下去会发生什么"，而不是只把按钮改个名。
         *    0 = 不显示（不降级 / 正在干活）；1 = 警告；2 = 等第二次确认。 */
        int      hint_key = 0;
        uint32_t hint_col = C_ORANGE;
        if (s_upg_vcmp < 0 && s_upg_fw_ok && !busy && !dl_busy) {
            if (s_upg_confirm) {
                hint_key = 2;
                hint_col = C_RED;
            } else {
                hint_key = 1;
            }
        }
        if (hint_key != s_upg_hint_key) {
            s_upg_hint_key = hint_key;
            if (hint_key == 0) {
                lv_obj_add_flag(s_upg_hint, LV_OBJ_FLAG_HIDDEN);
            } else {
                set_txt(s_upg_hint, (hint_key == 2) ? i18n_t(U_DG_TIP)
                                                    : i18n_t(U_DG_WARN));
                lv_obj_set_style_text_color(s_upg_hint, lv_color_hex(hint_col), LV_PART_MAIN);
                lv_obj_remove_flag(s_upg_hint, LV_OBJ_FLAG_HIDDEN);
            }
        }
    } else {
        /* 离开页面：下次进来重新扫卡（用户可能刚插上卡） */
        s_upg_scanned = false;
    }

    /* ---- 信息页 ---- */
    if (s_cur == APP_INFO) {
        char ibuf[48];

        snprintf(ibuf, sizeof(ibuf), IPSTR, IP2STR(&ipinfo.ip));
        set_txt(s_in_ip, ibuf);
        snprintf(ibuf, sizeof(ibuf), IPSTR, IP2STR(&ipinfo.netmask));
        set_txt(s_in_mask, ibuf);
        snprintf(ibuf, sizeof(ibuf), IPSTR, IP2STR(&ipinfo.gw));
        set_txt(s_in_gw, ibuf);

        if (link) {
            eth_speed_t sp = ETH_SPEED_10M;
            eth_duplex_t dp = ETH_DUPLEX_HALF;
            if (net_eth_get_link(&sp, &dp) == ESP_OK) {
                snprintf(ibuf, sizeof(ibuf), "%s %s",
                         sp == ETH_SPEED_10M ? "10M" : "100M",
                         dp == ETH_DUPLEX_HALF ? "half" : "full");
            } else {
                snprintf(ibuf, sizeof(ibuf), "%s", i18n_t(S_LINK_UP));
            }
        } else {
            snprintf(ibuf, sizeof(ibuf), "%s", i18n_t(S_LINK_DOWN));
        }
        set_txt(s_in_link, ibuf);

        set_txt_fmt(s_in_lease, "%u", (unsigned)net_dhcps_lease_count());

        /* ---- 内存：按硬件 768 KB 画全长 ----
         * heap_caps 只统计到 462 KB 左右，差额是静态段 + 启动预留。那段内存
         * 应用拿不到，但确实被占着，所以条上单独涂灰；不把它从总数里悄悄
         * 减掉 —— 否则"共 462 KB"会让人以为这颗芯片只有这么多 RAM。
         * 百分比同样按 768 算，和条保持一致。
         * 三段数值统一由 mem_stat() 给，主页占率条用的也是它（以前两处
         * 各算各的，主页 50% / 这里 70%，同一个时刻两个数）。 */
        const mem_stat_t mstat = mem_stat();

        const unsigned hw_kb   = mstat.hw_kb;
        const unsigned heap_kb = mstat.heap_kb;
        const unsigned free_kb = mstat.free_kb;
        const unsigned rsvd_kb = mstat.rsvd_kb;
        const unsigned used_kb = mstat.used_kb;      /* 含预留 */
        const unsigned hw_safe = hw_kb > 0u ? hw_kb : 1u;
        const unsigned ram_pct = mstat.pct;

        /* 只在百分比整数变化时重画：1% ≈ 7.7 KB，稳态下三段条完全不重绘 */
        if ((int)ram_pct != s_in_mem_shown) {
            s_in_mem_shown = (int)ram_pct;

            const int32_t rpx = (int32_t)((uint32_t)UI_MEM_BAR_W * rsvd_kb / hw_safe);
            const int32_t upx = (int32_t)((uint32_t)UI_MEM_BAR_W * used_kb / hw_safe);
            const int32_t uw  = upx - rpx + 6;    /* 左移 6 px 盖住灰段的圆角 */

            lv_obj_set_width(s_in_mem_res, rpx);
            lv_obj_set_pos(s_in_mem_used, 24 + rpx - 6, 96);
            lv_obj_set_width(s_in_mem_used, uw > 0 ? uw : 6);

            set_txt_fmt(s_in_mem_pct, "%u%%", ram_pct);
            /* 蓝 → 橙 → 红。门槛按 768 口径重设：开机就背着 306 KB 预留，
             * 沿用旧的 85/70 会一上电就亮橙色。88% ≈ 堆用掉 91%，94% ≈ 98%。 */
            const unsigned used_rgb = ram_pct >= 94u ? C_RED
                                    : ram_pct >= 88u ? C_ORANGE : C_BLUE;
            lv_obj_set_style_bg_color(s_in_mem_used, lv_color_hex(used_rgb), LV_PART_MAIN);

            /* 图例就是这行字本身：三个 KB 数各染成条上对应那段的颜色，
             * 再加一个总数，"颜色代表什么"不用再猜。
             * 英文串全 ASCII（Montserrat 没有 ·，之前那两个点会变方框）。 */
            char seg_u[32], seg_s[32], seg_f[32], seg_t[32], line[192];
            snprintf(seg_u, sizeof seg_u, i18n_t(I_RAM_USED_FMT), heap_kb - free_kb);
            snprintf(seg_s, sizeof seg_s, i18n_t(I_RAM_SYS_FMT),  rsvd_kb);
            snprintf(seg_f, sizeof seg_f, i18n_t(I_RAM_FREE_FMT), free_kb);
            snprintf(seg_t, sizeof seg_t, i18n_t(I_RAM_TOTAL_FMT), hw_kb);

            /* 拼串的缓冲要留足：4 组 "#RRGGBB 文字#" 固定 43 字节，编译器按
             * 每段最多 31 字节算，192 才够它确认不会截断（-Wformat-truncation
             * 会按缓冲区上限而不是实际内容长度推最坏情况）。
             * 系统段文字用 9A9AA4 而不是条上那个 B4B4BF：同样是大块面积才
             * 显浓的浅灰，14/16 px 的字按 B4B4BF 上白底几乎看不清。
             *
             * ⚠ recolor 的语法是 "#RRGGBB<空格>文字#"，颜色参数后面**必须是空格**，
             * 写成 "#RRGGBB#文字#" 会整段错乱。lv_draw_label.c 的状态机是：
             *   '#' 之后进入 PARAMETER，非空格字符一律 continue（吞掉），
             *   只有遇到空格且 "#" 到空格恰好 7 个字符时才算颜色解析成功、
             *   进入 TEXT_INPUT 开始染色，并把这个分隔空格跳过不画。
             * 如果第 7 个字符是 '#'：PARAMETER 分支只把状态退回 WAIT_FOR_PARAMETER
             * 而**不 continue**，于是那个 '#' 被当普通字符画出来；紧接着的文字用
             * 默认色绘制；下一段开头的 "#9A9AA4" 又因为没有 TEXT_INPUT 的收尾 '#'
             * 被当正文，屏上就出现 "#已占用 233 KB 9A9AA4…" 这种东西。 */
            snprintf(line, sizeof line,
                     "#%06X %s#  #9A9AA4 %s#  #8E8E93 %s#  #8E8E93 %s#",
                     used_rgb, seg_u, seg_s, seg_f, seg_t);
            set_txt(s_in_mem_sub, line);
        }

        /* PSRAM 单独一行：和上面 INTERNAL RAM 统一成"已用"口径，两处数字
         * 才是同一个方向，不会一处读已用、另一处读空闲。
         * 32 MB 里实际只占着 1024×600 RGB565 单帧缓冲约 1.2 MB，所以是
         * "已用 1 MB / 共 32 MB"，看着空得多是正常的。 */
        size_t ps_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
        size_t ps_free  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        const size_t ps_used = ps_total > ps_free ? ps_total - ps_free : 0u;
        set_txt_fmt(s_in_psram, i18n_t(I_PSRAM_FMT),
                    (unsigned)((ps_used + 512u * 1024u) / (1024u * 1024u)),
                    (unsigned)((ps_total + 512u * 1024u) / (1024u * 1024u)));

        /* Flash 容量：问驱动要（读 JEDEC ID / SFDP 实测），
         * 不是 CONFIG_ESPTOOLPY_FLASHSIZE —— 那个只是烧录时假设的值，
         * 换了模组不重配就会骗人。容量不会变，只写一次。 */
        if (s_flash_shown < 0) {
            uint32_t fsz = 0;
            if (esp_flash_get_size(NULL, &fsz) == ESP_OK && fsz > 0) {
                s_flash_shown = 1;
                if (fsz >= 0x100000u) {
                    set_txt_fmt(s_in_flash, "%u MB", (unsigned)(fsz >> 20));
                } else {
                    set_txt_fmt(s_in_flash, "%u KB", (unsigned)(fsz >> 10));
                }
            } else {
                s_flash_shown = 0;
                set_txt(s_in_flash, "-");
            }
        }

        /* 最低水位同样只看内部 RAM，才能和上面的进度条对得上 */
        set_txt_fmt(s_in_min, "%u KB",
                    (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL
                                                               | MALLOC_CAP_8BIT) / 1024));

        /* 运行时间：按时长自动选单位，比 0:00:37 这种纯 HH:MM:SS 直观；
         * 注意 ILP32 下 uint32_t 是 unsigned long，%u 必须显式转 (unsigned)。 */
        unsigned up_s = (unsigned)(esp_timer_get_time() / 1000000);
        if (up_s < 60u) {
            set_txt_fmt(s_in_up, "%u s", up_s);
        } else if (up_s < 3600u) {
            set_txt_fmt(s_in_up, "%u m %u s", up_s / 60u, up_s % 60u);
        } else if (up_s < 86400u) {
            set_txt_fmt(s_in_up, "%u h %u m", up_s / 3600u, (up_s / 60u) % 60u);
        } else {
            set_txt_fmt(s_in_up, "%u d %u h",
                        up_s / 86400u, (up_s % 86400u) / 3600u);
        }

        /* 设备数 / 升级状态 / CPU 三行已删：这一页是给现场排障用的，
         * 设备数量在桌面和升级页都看得到，升级进度在升级页更准，
         * CPU 占用率属于开发期数据，日常没人看。 */
    }

    /* ---- 关于页 / 本机固件升级 ---- */
    /* 兜底：不在关于页就别继续黑屏。正常升级中返回键是被拦住的（见
     * page_back），这条只是防止以后动了导航逻辑把屏留在黑着没人恢复。 */
    if (s_ab_blank && s_cur != APP_ABOUT) {
        s_ab_blank = false;
        bsp_display_brightness_set(s_bright);
    }

    if (s_cur == APP_ABOUT) {
        /* 自愈：页面还在这儿，热点就该在。启动任务有可能因为"进出关于页太快"
         * 自己收尾退出（见 ota_server.c 里的 s_want_on），这里补一次启动，
         * 免得页面永远停在"正在启动热点…"。start() 是幂等的，已经在跑就只
         * 表达一下意愿，不会重复建任务。 */
        if (ota_server_state() == OTA_SRV_IDLE) {
            ota_server_start();
        }

        const ota_srv_state_t st  = ota_server_state();
        const ota_srv_err_t   err = ota_server_error();
        const int             pct = ota_server_progress();

        /* ---- 上传/校验期间熄屏，遮住 flash 写造成的花屏 ----
         *
         * 屏的 framebuffer 是 1024x600 RGB565 = 1.2 MB，内部 RAM 装不下，
         * 只能放 PSRAM（见 bsp_display.c 的 num_fbs=1）。而 P4 的 PSRAM 与
         * flash 共用 MSPI：每调一次 esp_ota_write，IDF 都要关 cache 去操作
         * flash，这段时间 DSI 从 PSRAM 取帧会被整段堵住，帧补不上 → 屏幕
         * 花一下。1.6 MB 镜像约 50 次写（32 KB 一块，见 ota_server.c 的
         * OTA_BUF_SIZE），攒大块只能把"一直抽"降到"偶尔顿"，消不掉 ——
         * 只要 framebuffer 还在 PSRAM，写 flash 就一定会闪。
         *
         * 所以干脆把背光关掉：面板还在扫，但用户看不见；失败、取消或
         * 校验通过立刻恢复成用户设定的亮度（s_bright）。升级时用户看的是
         * 手机上的进度条，屏黑着不影响任何操作。 */
        const bool ab_busy = (st == OTA_SRV_UPLOAD || st == OTA_SRV_VERIFY);
        if (ab_busy != s_ab_blank) {
            s_ab_blank = ab_busy;
            bsp_display_brightness_set(ab_busy ? 0 : s_bright);
            ESP_LOGI(TAG, "升级%s：%s", ab_busy ? "开始" : "结束",
                     ab_busy ? "关背光遮住 flash 写导致的闪屏" : "背光恢复");
        }

        /* 签名 = 状态 | 错误 | 进度。三者都没变就一个字都不写 —— 这一页
         * 在等手机连接的几分钟里是完全静止的，不该每 400 ms 重排一次文字。
         *
         * 熄屏期间（ab_busy）一个字都不用写：用户看不见，而每次局部重绘都要
         * 往 PSRAM 里的 framebuffer 写数据，和 flash 写抢同一条 MSPI，纯属
         * 自己踩自己。状态一变 sig 必变，升级结束那一下会把最终画面一次画全。 */
        const int sig = ((int)st << 20) | ((int)err << 12) | pct;
        if (sig != s_ab_shown && !ab_busy) {
            s_ab_shown = sig;

            const char *txt;
            uint32_t    col = C_SUB;

            switch (st) {
            case OTA_SRV_STARTING: txt = i18n_t(AB_ST_STARTING); break;
            case OTA_SRV_WAIT:     txt = i18n_t(AB_ST_WAIT);     break;
            case OTA_SRV_UPLOAD:   txt = i18n_t(AB_ST_UPLOAD);   break;
            case OTA_SRV_VERIFY:   txt = i18n_t(AB_ST_VERIFY);   break;
            case OTA_SRV_DONE:
                txt = i18n_t(AB_ST_DONE);
                col = C_GREEN;
                /* 校验通过之后还有 2.5 s 才复位，这期间盖一层"正在重启"遮罩 */
                ab_reboot_mask();
                break;
            case OTA_SRV_FAIL:
                switch (err) {
                case OTA_SRV_ERR_AP:      txt = i18n_t(AB_ERR_AP);      break;
                case OTA_SRV_ERR_HTTP:    txt = i18n_t(AB_ERR_HTTP);    break;
                case OTA_SRV_ERR_NO_PART: txt = i18n_t(AB_ERR_NO_PART); break;
                case OTA_SRV_ERR_BEGIN:   txt = i18n_t(AB_ERR_BEGIN);   break;
                case OTA_SRV_ERR_WRITE:   txt = i18n_t(AB_ERR_WRITE);   break;
                case OTA_SRV_ERR_IMAGE:   txt = i18n_t(AB_ERR_IMAGE);   break;
                default:                  txt = i18n_t(AB_ST_FAIL);     break;
                }
                col = C_RED;
                break;
            case OTA_SRV_IDLE:
            default:
                txt = i18n_t(AB_ST_STARTING);
                break;
            }

            set_txt(s_ab_state, txt);
            /* 颜色只在真变时才写。sig 里带了进度，上传时每涨 1% 都会进这个
             * 分支；无条件 set_style 会让状态行跟着重绘一次，纯粹是浪费 ——
             * 升级期间 flash 操作本来就在抢显示带宽，能省一次是一次。 */
            if (col != s_ab_col) {
                s_ab_col = col;
                lv_obj_set_style_text_color(s_ab_state, lv_color_hex(col), LV_PART_MAIN);
            }
            /* 热点名和地址在 start() 里才生成，跟着状态一起刷一次就够 */
            set_txt(s_ab_ssid, ota_server_ssid());
            set_txt(s_ab_url, ota_server_url());
            lv_bar_set_value(s_ab_bar, pct, LV_ANIM_OFF);
        }
    }
}

/* ---------------- 组装 ---------------- */

static lv_obj_t *make_page(lv_obj_t *parent, bool solid_bg)
{
    lv_obj_t *p = plain(parent);
    lv_obj_set_pos(p, 0, 0);
    lv_obj_set_size(p, BSP_LCD_H_RES, BSP_LCD_V_RES);

    if (solid_bg) {
        lv_obj_set_style_bg_color(p, lv_color_hex(C_PAGE_BG), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(p, LV_OPA_COVER, LV_PART_MAIN);
    }
    return p;
}

/* 返回胶囊的点击回调（头部通用） */
static void back_cb(lv_event_t *e)
{
    (void)e;
    page_back();
}

static lv_obj_t *header(lv_obj_t *page, const char *title, lv_obj_t **chip_out)
{
    /* y=34 起：上面 30 px 留给全局状态栏 */
    lv_obj_t *back = pill(page, 20, 34, 108, 40, C_CARD, LV_OPA_COVER);
    lv_obj_set_style_border_width(back, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(back, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *bl = mk_label(back);
    lv_label_set_text(bl, i18n_t(S_BACK));
    lv_obj_set_style_text_font(bl, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(bl, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_center(bl);

    text(page, title, UI_F_LARGE, C_TXT, 148, 36);

    if (chip_out != NULL) {
        *chip_out = text(page, "", UI_F_SMALL, C_SUB, 0, 46);
        lv_obj_align(*chip_out, LV_ALIGN_TOP_RIGHT, -24, 46);
    }
    return back;
}

static void build_all(void)
{
    lv_obj_t *scr = lv_screen_active();

    /* 壁纸：中性石墨竖向渐变，桌面是唯一带壁纸的页面，应用页都盖在它上面。
     * 想换配色只改 C_WALL_TOP / C_WALL_BOT 两个宏。 */
    lv_obj_set_style_bg_color(scr, lv_color_hex(C_WALL_TOP), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(scr, lv_color_hex(C_WALL_BOT), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(scr, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 页面栈不在这里重置：rebuild（切语言）要保留用户的返回路径，
     * 栈的初始化放在 ui_app_start，定时器也在那里建（rebuild 不能重复创建）。 */
    for (int i = 0; i < APP_COUNT; i++) {
        s_page[i] = make_page(scr, i != APP_HOME);
        if (i != APP_HOME) {
            lv_obj_add_flag(s_page[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    build_home(s_page[APP_HOME]);

    header(s_page[APP_DEVICES], i18n_t(D_TITLE), &s_dev_count);
    s_dev_list = plain(s_page[APP_DEVICES]);
    lv_obj_set_pos(s_dev_list, 20, CONTENT_Y);
    lv_obj_set_size(s_dev_list, 984, 492);
    /* 滚动依赖"可点"：LVGL 只对可点的对象做拖动/滑动判定 */
    lv_obj_add_flag(s_dev_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_dev_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_dev_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_dev_list, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(s_dev_list, LV_OPA_TRANSP, LV_PART_MAIN);

    header(s_page[APP_DETAIL], i18n_t(DT_TITLE), NULL);
    build_detail(s_page[APP_DETAIL]);

    header(s_page[APP_UPGRADE], i18n_t(U_TITLE), NULL);
    build_upgrade(s_page[APP_UPGRADE]);

    header(s_page[APP_INFO], i18n_t(I_TITLE), NULL);
    build_info(s_page[APP_INFO]);

    header(s_page[APP_SETTINGS], i18n_t(SET_TITLE), NULL);
    build_settings(s_page[APP_SETTINGS]);

    /* 语言是设置下的子页：文案和字体都要跟着语言变，所以也走整页重建 */
    header(s_page[APP_LANG], i18n_t(SET_LANGUAGE), NULL);
    build_lang(s_page[APP_LANG]);

    /* 亮度子页：标题复用"亮度"这一条文案 */
    header(s_page[APP_BRIGHT], i18n_t(SET_BRIGHTNESS), NULL);
    build_bright(s_page[APP_BRIGHT]);

    /* WiFi 子页：标题就是 "WiFi" */
    header(s_page[APP_WIFI], i18n_t(W_WIFI), NULL);
    build_wifi(s_page[APP_WIFI]);

    /* 关于子页：应用信息 + 本机固件升级（进页面才开热点） */
    header(s_page[APP_ABOUT], i18n_t(SET_ABOUT), NULL);
    build_about(s_page[APP_ABOUT]);

    /* 状态栏最后创建：屏幕的最后一个子对象 → 永远画在页面之上 */
    build_status_bar(scr);
}

/* 整界面重建（目前只有切语言用得到：文案和字体同时换，逐条改写太容易漏）。
 * 做法是把屏幕上所有对象清掉重新 build，再把用户送回原来那一页。
 * 注意：refresh_cb 里的"上次值"缓存必须一起复位，否则新 label 上不会写内容。 */
static void ui_app_rebuild(void)
{
    app_id_t keep = s_cur;

    s_dev_sig        = 0;
    s_dev_have_sig   = false;
    s_dev_last_link  = false;
    s_upg_sig        = 0;
    s_upg_have_sig   = false;
    s_heap_shown     = -1;
    s_in_mem_shown   = -1;
    s_flash_shown    = -1;
    s_busy_shown     = -1;
    s_lan_key        = -1;
    s_lan_drawn      = -1;      /* 图标是新建的对象，必须重画一次 */
    s_lan_fg_drawn   = 0;

    /* 桌面卡片：新 label 都是新对象，台数/内存/TF 行必须重写一次 */
    s_home_online_shown    = -1;
    s_home_devoff_shown    = -1;
    s_home_mem_shown = -1;
    s_tf_shown       = -2;

    /* 这三个是新页面里的新对象，旧指针必须清掉：
     * rebuild 期间若 400 ms 定时器或滑块回调进来，写旧对象就是野指针；
     * 手势那边也会用 s_br_slider 算命中带，留着旧指针更危险。 */
    s_br_slider  = NULL;
    s_br_pct     = NULL;
    s_set_br_val = NULL;

    /* 升级页的控件都是新对象，重建后必须清掉旧指针。
     * s_upg_sel_ip / s_upg_module 不清：那是"升哪台、升哪个模块"的语义，
     * 换语言重建界面不该把用户的选择丢掉。 */
    s_upg_hdr     = NULL;
    s_upg_sep     = NULL;
    s_upg_cnt     = NULL;
    s_upg_list    = NULL;
    s_upg_tgt     = NULL;
    s_upg_ver_cur = NULL;
    s_upg_ver_card = NULL;
    s_upg_card_tag = NULL;
    s_upg_ver_online = NULL;
    s_upg_ver_tag = NULL;
    s_upg_dl_btn  = NULL;
    s_upg_dl_lbl  = NULL;
    s_upg_hint    = NULL;
    s_upg_bar     = NULL;
    s_upg_pct     = NULL;
    s_upg_state   = NULL;
    s_upg_sub     = NULL;
    s_upg_btn     = NULL;
    s_upg_btn_lbl = NULL;
    for (int i = 0; i < FW_MOD_COUNT; i++) {
        s_upg_mod_chip[i] = NULL;
        s_upg_mod_lbl[i]  = NULL;
    }
    s_pct_shown     = -1;
    s_upg_col_shown = 0xFFFFFFFFu;
    s_upg_tag_col   = 0xFFFFFFFFu;
    s_upg_card_tag_col = 0xFFFFFFFFu;
    s_upg_btn_key   = 0xFFFFFFFFu;
    s_upg_hint_key  = -1;
    s_upg_dl_vis    = false;
    s_upg_has_latest = false;
    s_upg_latest[0] = '\0';
    s_upg_sig       = 0;
    s_upg_have_sig  = false;
    /* 结果窗口不因换语言而重置：批次可能正跑着，busy 状态要延续，
     * 否则重建界面会把"已结束"误判成刚结束，结论再多挂 9 s。 */
    s_upg_busy_was  = fw_batch_busy();

    /* 桌面右侧卡片的 label 也会被 lv_obj_clean 删掉 */
    s_home_online    = NULL;
    s_home_dev_off   = NULL;
    s_home_mem_pct = NULL;
    s_home_mem_bar = NULL;
    s_home_tf      = NULL;

    /* WiFi 子页同理。注意密码浮层现在挂在 lv_layer_top() 上，
     * lv_obj_clean(screen) 清不到它，必须显式删掉再清指针 ——
     * 留着的话 swipe_poll 会一直认为"浮层开着"，整机侧滑返回永久失效。 */
    s_w_sw         = NULL;
    s_w_state      = NULL;
    s_w_scan_lbl   = NULL;
    s_w_disc       = NULL;
    s_w_list       = NULL;
    s_w_spin       = NULL;
    s_set_wifi_val = NULL;

    /* 关于页（本机升级）：label 全换了，判重签名也要归位。
     * s_ab_mask 挂在 lv_layer_top() 上，lv_obj_clean(screen) 清不到它 ——
     * 必须显式删掉。只清指针的话它会一直盖在屏幕上，而且挡掉所有触摸。 */
    s_ab_ssid      = NULL;
    s_ab_url       = NULL;
    s_ab_state     = NULL;
    s_ab_bar       = NULL;
    if (s_ab_mask != NULL) {
        lv_obj_delete(s_ab_mask);
    }
    s_ab_mask      = NULL;
    s_ab_col       = 0xFFFFFFFFu;   /* 新 label，颜色要重写一次 */
    s_ab_shown     = -1;
    /* 连接遮罩同理挂在 lv_layer_top() 上，lv_obj_clean(screen) 清不到，
     * 必须显式拆掉：不拆的话 wifi_modal_open() 永远为真，整机侧滑返回
     * 永久失效，而且 100 ms 轮询定时器会一直活到下次开机。 */
    conn_teardown();
    s_cn_from_pw   = false;
    close_password();
    s_pw_modal     = NULL;
    s_pw_ta        = NULL;
    s_pw_kb        = NULL;
    s_w_drawn_apn  = -1;
    s_w_drawn_st   = -1;
    s_w_drawn_scan = false;
    s_w_drawn_sv   = -1;
    /* 状态栏对象会被 lv_obj_clean() 删掉，指针必须一起清：
     * 只把 s_wifi_lvl 复位成 -1 是不够的，wifi_icon_update() 若在这一帧
     * 被调到，lvl(-1) != 新档位就会去操作已释放的 s_wifi。 */
    s_wifi         = NULL;
    s_wifi_slash   = NULL;
    s_wifi_lvl     = -1;        /* 状态栏是新对象：wifi_icon_create() 会重设 */

    lv_obj_clean(lv_screen_active());
    build_all();

    if (keep != APP_HOME) {
        /* page_show 会判断栈顶，栈顶已经是 keep 时不会重复压栈 */
        s_cur = APP_HOME;
        page_show(keep, false);
    } else {
        s_cur = APP_HOME;
    }

    ESP_LOGI(TAG, "界面已按当前语言重建（停留页 %d）", (int)keep);
}

esp_err_t ui_app_start(void)
{
    /* 语言偏好在 NVS 里，先读出来再建界面 —— 字体和文案在建对象时就定死了，
     * 建完再改只能整页重建。 */
    i18n_init();

    /* 亮度：只读回用户上次设的档位，**先不点**。
     * bsp_display_init() 现在也不点背光，要等到首帧画进 FB 之后（函数末尾）
     * 才一起点亮 —— 否则会先露出一屏 PSRAM 里的随机像素，就是开机那片蓝。 */
    bright_load();

    /* 超时必须给非 0：lvgl_port_lock(0) 是"不等待"，会直接失败 */
    if (!bsp_display_lock(5000)) {
        ESP_LOGE(TAG, "5 秒内拿不到 LVGL 锁");
        /* 界面没起来也得让屏亮，否则跟死机没区别 */
        bsp_display_brightness_set(s_bright);
        return ESP_FAIL;
    }

    s_stack[0] = APP_HOME;
    s_depth    = 0;
    s_cur      = APP_HOME;

    build_all();

    /* 两个定时器只在这里建一次：ui_app_rebuild() 不会再建，否则越切越多 */
    lv_timer_create(refresh_cb, 400, NULL);
    lv_timer_create(swipe_poll_cb, 30, NULL);   /* 滑动返回：30 ms 轮询指针位移 */

    /* 刷新统计：挂在 display 上而不是 screen 上 —— screen 会被 rebuild 清掉，
     * display 的生命周期才是整个应用。也只在这里注册一次。 */
    lv_display_t *disp = lv_display_get_default();
    if (disp != NULL) {
        lv_display_add_event_cb(disp, disp_flush_stat_cb, LV_EVENT_FLUSH_START, NULL);
    }

    /* 首帧立刻渲染进 FB，然后才解锁、点亮背光。
     * 顺序反过来（先点背光再画）就会先看到一片蓝 —— 那是 PSRAM 里 FB 的
     * 上电随机值，不是画面。lv_refr_now 在锁内同步跑完这一帧，返回时
     * FB 已经是完整的首屏了。 */
    lv_refr_now(NULL);

    bsp_display_unlock();

    /* 等最后一次 DMA 把脏区真正搬进面板，再开背光（30 ms 是留的余量） */
    vTaskDelay(pdMS_TO_TICKS(30));
    bsp_display_brightness_set(s_bright);

    ESP_LOGI(TAG, "界面就绪：桌面 + 设备 / 升级 / 信息 / 设置（%s，400 ms 刷新）",
             i18n_lang() == LANG_ZH ? "中文" : "English");
    return ESP_OK;
}
