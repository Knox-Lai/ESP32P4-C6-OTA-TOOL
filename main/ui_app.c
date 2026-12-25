/**
 * @file  ui_app.c
 * @brief iPadOS 风格界面：桌面（组件尺寸 App 图标 + 底部浮条）+ 四个应用页
 *
 * 视觉规则（照 iPadOS 的观感提炼，不追求逐像素复刻）：
 *   - 桌面是渐变壁纸，内容浮在上面：四个 216×216 大图标 + 底部浮条
 *     （原先顶部两张 widget 卡已按需求撤掉，状态改到信息页/设备页看）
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
#include <dirent.h>         /* 设置 → 文件：TF 卡目录浏览（opendir/readdir） */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>       /* stat/S_ISDIR：判断目录项是不是目录 */
#include <time.h>           /* localtime_r：升级页显示清单缓存的本地时间 */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_attr.h"       /* EXT_RAM_BSS_ATTR：大块只读数据缓冲放 PSRAM */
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
#include "fw_catalog.h"
#include "fw_batch.h"       /* fw_batch_busy：升级模式切换时的忙判定（兼容旧链路） */
#include "fw_dl.h"
#include "fw_manifest.h"    /* fw_ver_from_name / fw_ver_cmp：清单与文件名的版本串 */
#include "fw_store.h"
#include "fw_sync.h"        /* 进页面"拉取最新固件"那一路 */
#include "i18n.h"
#include "disc_cfg.h"       /* 设置 → 设备发现：mDNS / IP Scan + Auto Scan 配置 */
#include "dev_rest.h"       /* 扫描状态快照 / 立即扫描 */
#include "net_eth.h"
#include "net_iface.h"
#include "net_wifi.h"
#include "ota_plan.h"       /* 单台判版引擎：计划任务表 */
#include "ota_sched.h"      /* 多设备队列与调度（Phase 4B） */
#include "prod_cfg.h"       /* 三款支持产品的模块表/显示名（界面按产品动态展示） */
#include "ota_server.h"     /* 本机 OTA：设置 → 关于 → 固件升级 */
#include "sys_clock.h"      /* 状态栏中间的时间（RTC + SNTP） */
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
    APP_FW,            /* 设置 → 固件更新（拉清单/下载新固件/删旧固件） */
    APP_DISC,          /* 设置 → 设备发现（mDNS / IP Scan + Auto Scan） */
    APP_FILES,         /* 设置 → 文件（TF 卡目录树只读浏览，两种模式常驻） */
    APP_TZ,            /* 设置 → 时区（子页，单选 UTC 偏移） */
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
 * 它本来就是开发期看"到底是谁在乱重绘"的诊断量，不该占用户界面的位置。
 * 中间是时钟（RTC + 开机 SNTP 对时），只在分钟变化时重绘。 */
static lv_obj_t *s_sb = NULL;
static lv_obj_t *s_sb_clock = NULL;

/* 桌面不再有状态卡（网络 / 设备台数 / 内存 / TF 两张 widget 卡已撤掉），
 * 这些信息分别看设备页与信息页；桌面只留四个放大的 App 图标 + 底部浮条。 */

/* 设备列表 */
static lv_obj_t *s_dev_list  = NULL;
static lv_obj_t *s_dev_count = NULL;
static uint32_t  s_dev_sig   = 0;
static bool      s_dev_have_sig  = false;
static bool      s_dev_last_link = false;   /* 链路断/通时空态文案不同，需要重建 */

/* 设备详情：认 IP，不认下标。
 * 离线超过 APP_DEV_OFFLINE_TTL_MS（1.5 s）的条目会被设备表删掉，后面的槽整体前移 ——
 * 按刷新时的下标取快照会把隔壁那台的版本画上来，用户再点"升级这台"就刷错了。 */
static uint32_t  s_detail_ip  = 0;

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
EXT_RAM_BSS_ATTR static dev_entry_t s_dsnap[APP_DEV_MAX];

static lv_obj_t *s_dt_ip    = NULL;   /* nwkState.ipAddr */
/* 这里只放 controller 自己的东西：主控 IOTM、子板 SCM、三个外挂模组。
 * RGBWW 那列已经去掉 —— 它是 controller 后面接的灯具，不属于这台设备。 */
#define FW_SLOT_NUM  5

static lv_obj_t *s_fw_slot[FW_SLOT_NUM] = {NULL};  /* IOTM / SCM / DMX / ELV / PANEL */
static lv_obj_t *s_fw_slot_lbl[FW_SLOT_NUM] = {NULL}; /* 列标题（按产品配置动态改） */
static int       s_fw_has[FW_SLOT_NUM]  = {-1, -1, -1, -1, -1};  /* 该格是否有值，颜色只在翻转时改 */
static lv_obj_t *s_dt_rest  = NULL;   /* restVer：REST 接口版本 */
static lv_obj_t *s_dt_date  = NULL;   /* dateCode：生产日期 */
static lv_obj_t *s_dt_host  = NULL;   /* deviceName 的值（左上角大字） */
static lv_obj_t *s_dt_model = NULL;   /* systemType 的值 */
static lv_obj_t *s_dt_mac   = NULL;   /* staMac */
static lv_obj_t *s_dt_apmac = NULL;   /* apMac */
static lv_obj_t *s_dt_blemac = NULL;  /* bleMac */

/* 升级页
 *
 * 选中态按 **IP** 记不按下标：设备表是槽位快照，掉线、新设备补空槽都会让
 * 同一台换位置；只记下标会刷错设备，而刷错固件是不可逆的。
 *
 * 2026-12 起这一页改成"自动模式"（开发文档 v1.2 Phase 4A）：
 * 选一台设备 → 工具自己判版、生成五模块队列、按顺序推、逐颗回读，
 * 人只需要按一次"开始升级"。旧链路（手动选模块 + 手挑 .bin + fw_batch 单推一台）
 * 保留在固件里但不再从界面进入，串口 `fwbatch` / `ota` 仍可用。
 */
static uint32_t    s_upg_sel_ip = 0;   /* 从详情页"升级这台"进来时只升这一台 */

/* 设置 → 升级模式：false = 正常版本（全自动升级页，固件来自 /sdcard/firmware + 清单判版），
 * true = 特殊版本（同一套全自动升级页，固件只来自 /sdcard/special：卡上有包的
 * 模块自动升、没包的跳过，发送前先发 /scmDebug 关闭目标模块的固件校验）。
 * 持久化在 NVS（ui / special）。定义在设置页那一节，这里先放状态供升级页使用。 */
static bool        s_special_mode = false;

/* 升级页（2026-12 全自动版）：一屏只有一条状态栏 + 一张设备卡。
 *
 * 现场是普通操作员，不是工程师：他们不需要知道刷的是哪颗芯片、目标版本号是
 * 多少、MD5 对不对得上，只需要"插了几台 / 升到哪了 / 有几台红的"。
 * 所以五行模块队列、左右双卡、版本号全部撤掉，进度改用**每行的底色宽度**
 * （按这台需要升级的模块数等分），颜色即结论。细节仍然在串口 plan 与日志里。
 */
static lv_obj_t *s_upg_src     = NULL;   /* 统计栏：固件来源（SD firmware / SD special / 内部存储） */
static lv_obj_t *s_upg_sb_dev  = NULL;   /* 状态栏：接入 N 台 */
static lv_obj_t *s_upg_sb_done = NULL;   /* 状态栏：完成 N */
static lv_obj_t *s_upg_sb_todo = NULL;   /* 状态栏：待升级 N */
static lv_obj_t *s_upg_sb_fail = NULL;   /* 状态栏：失败 N */
static lv_obj_t *s_upg_list    = NULL;   /* 唯一的一张卡：设备行（可滚） */
static lv_obj_t *s_upg_state   = NULL;   /* 一句话状态 */
static lv_obj_t *s_upg_btn     = NULL;   /* 取消：只在真的在干活时出现 */
static lv_obj_t *s_upg_btn_lbl = NULL;

/* 每行四件套：底色进度层 / 在线点 / 设备名 / 右侧一句话状态。
 * 底色层建在最底下（文字之后建才能压在上面），宽度 = 需升级模块的完成度。
 * s_upg_row_card 存整行卡片，供状态变化时只挪 y 位置重排，不重建控件。 */
static lv_obj_t *s_upg_row_card[APP_DEV_MAX];
static lv_obj_t *s_upg_row_bg[APP_DEV_MAX];
static lv_obj_t *s_upg_row_dot[APP_DEV_MAX];
static lv_obj_t *s_upg_row_st[APP_DEV_MAX];
static uint32_t  s_upg_row_ip[APP_DEV_MAX];
static bool      s_upg_row_ready[APP_DEV_MAX];   /* 行对应设备在线且已识别 */
static int       s_upg_row_pct[APP_DEV_MAX];     /* 上次画的宽度（千分比 0~1000），变了才重设 */
static uint32_t  s_upg_row_bgcol[APP_DEV_MAX];   /* 上次画的底色 */
static uint32_t  s_upg_row_stcol[APP_DEV_MAX];   /* 上次画的文字色 */
static int       s_upg_row_n   = 0;
static int       s_upg_ready_n = 0;              /* 在线且已识别的台数 */

/* 固件更新页当前处理的产品（prod_cfg.key）。不再写死 colorscaping：
 * 进入检查时按当前在线且已识别的设备型号推断（ColorScaping / WAC Home /
 * Ventrix），没有设备时默认 ColorScaping；一轮检查/下载/清理都用同一份，
 * 中途新接入别的产品不会把正在跑的下载切走。 */
static char s_fwp_prod[FW_STORE_PROD_LEN] = "colorscaping";

static uint32_t  s_upg_sig       = 0;
static bool      s_upg_have_sig  = false;
static bool      s_upg_scanned   = false;    /* 进页面后有没有主动扫过卡 */
static bool      s_upg_entered   = false;    /* 本次停留是否已经自动起过一轮 */
static uint32_t  s_upg_col_shown = 0xFFFFFFFFu;  /* 上次画的状态文字色 */
static int       s_upg_btn_kind  = 0;        /* 0=隐藏 1=取消 2=重试（判重用） */
static int       s_upg_block_key = 0;        /* 自动起步被拦下的原因（i18n key，0=无） */

/* 计划内容不再留在界面侧：判版、发颗、复核全由 ota_sched 持有，
 * 界面只按 IP 取一份轻量摘要（ota_sched_brief）来画行。 */

/* ---------------- 升级页自动流程 ----------------
 *
 * 2026-12 起进页面不再弹"是否拉取线上最新固件"：
 *   升级页自己只管"用本地固件自动升一轮"（设备就绪 → 判版 → 发送 → 复核）；
 *   线上拉清单 / 补齐缺件 / 清理旧固件搬到 设置 → 固件更新（APP_FW）。
 * 升级页的自动推进仍靠主刷新 400 ms 节拍；真正阻塞的活在后台任务里。
 */
enum {
    AUTO_IDLE = 0,      /* 没在自动跑（刚进页面 / 已结束 / 出错停下） */
    AUTO_STARTED,       /* 已经交给 ota_sched，界面只看结果 */
};
static int      s_auto_stage   = AUTO_IDLE;
static bool     s_upg_only_one = false;  /* 从详情页"升级这台"进来：只升那一台 */
static bool     s_upg_single   = false;  /* 本次停留锁定单台模式（重试也只升那一台） */
/* 特殊版本进页面要先等一次 /sdcard/special 重扫完成（卡可能刚插上/刚拷完包）：
 * 记下挂牌时的扫描代次，代次变了才允许自动起步。正常版本恒 true。 */
static bool     s_upg_store_ready = true;
static uint32_t s_upg_scan_gen    = 0;
/* 无卡内部存储下载前的确认弹窗（挂 lv_layer_top，和升级确认框同一套做法） */
static lv_obj_t *s_fwp_int_modal  = NULL;

/* 升级中"返回/取消"的二次确认框（挂 lv_layer_top，和密码浮层同一套做法） */
static lv_obj_t *s_upg_modal      = NULL;
static bool     s_upg_modal_back  = false;  /* 确认后是否顺带退出升级页 */
static bool     s_upg_force_back  = false;  /* 返回已确认：page_back 不再弹框 */

/* 信息页 */
static lv_obj_t *s_in_ip, *s_in_mask, *s_in_gw, *s_in_link, *s_in_lease;
static lv_obj_t *s_in_mem_pct, *s_in_mem_sub, *s_in_psram;
static lv_obj_t *s_in_mem_res, *s_in_mem_used;   /* 768 KB 条里的"系统预留"/"堆已用"两段 */
static lv_obj_t *s_in_flash, *s_in_sd, *s_in_min, *s_in_up;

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

/* ---- 设置 → 时区 ----
 * 右侧取值 label 要跟着子页选择即时更新（不用重建整页）。 */
static lv_obj_t *s_set_tz_val = NULL;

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

/* ---- 设置 → 设备发现（APP_DISC）----
 * 发现方式 mDNS / IP Scan、Auto Scan 开关、立即扫描与诊断状态。
 * 子页控件指针 + 判重缓存都在 ui_app_rebuild() 里复位。 */
static lv_obj_t *s_disc_val       = NULL;  /* 设置页"设备发现"行右侧（当前模式） */
static lv_obj_t *s_disc_dot_mdns  = NULL;  /* 子页单选圆点 */
static lv_obj_t *s_disc_dot_ip    = NULL;
static lv_obj_t *s_disc_lbl_mdns  = NULL;
static lv_obj_t *s_disc_lbl_ip    = NULL;
static lv_obj_t *s_disc_mdns_addr_val = NULL; /* mDNS 子行"DHCP 地址"右侧（路由器分配给本机的地址） */
static lv_obj_t *s_disc_addr_val  = NULL;  /* IP Scan 子行"DHCP 主机地址"右侧（本机作 DHCP 主机的地址） */
static lv_obj_t *s_disc_status    = NULL;  /* 子页说明卡里的发现状态/诊断 */
static lv_obj_t *s_disc_hint      = NULL;  /* 底部说明/诊断提示 */
static lv_obj_t *s_disc_ic_ip     = NULL;  /* IP Scan 行图标 */
static int       s_disc_drawn_mode = -1;   /* 上次画出的模式（圆点样式判重） */

/* IP Scan 地址输入浮层（挂在 lv_layer_top() 上，和密码浮层同一套做法） */
static lv_obj_t *s_disc_addr_modal = NULL;
static lv_obj_t *s_disc_addr_ta[4] = { NULL, NULL, NULL, NULL };  /* 4 段 IPv4 输入框 */
static lv_obj_t *s_disc_addr_kb    = NULL;
static lv_obj_t *s_disc_addr_err   = NULL;
static bool      s_disc_addr_fill  = false;   /* 预填 4 段时屏蔽自动跳格 */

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

/* ---- 设置 → 固件更新（APP_FW）----
 *
 * 2026-12：线上拉取从升级页搬到这里。进页面自动拉一次清单、和卡上文件逐条
 * 比对，告诉用户是否需要拉取最新固件；点"下载最新固件"后补齐缺件，再把
 * 卡上同模块的旧版本 .bin 删掉。拉清单/下载/清理都在后台任务，页面只轮询状态。 */
typedef enum {
    FWP_IDLE = 0,     /* 还没开始检查 */
    FWP_CHECK,        /* 拉清单中（后台任务） */
    FWP_READY,        /* 检查完成：s_fwp_need = 缺件数（0 = 已是最新） */
    FWP_DL,           /* 下载缺件中（fw_dl 后台任务） */
    FWP_FINISH,       /* 下载结束：重扫卡 + 清理旧固件（后台任务） */
    FWP_DONE,         /* 本轮下载完成 */
    FWP_FAIL,         /* 出错：s_fwp_err = 文案 key */
} fw_page_st_t;

static lv_obj_t *s_fwp_hint    = NULL;   /* 说明卡文字：插卡/无卡各一套 */
static lv_obj_t *s_fwp_c_card_hdr = NULL;/* 对比表第 3 列头：卡上 / 内部 */
static lv_obj_t *s_fwp_status  = NULL;   /* 大字结论 */
static lv_obj_t *s_fwp_detail  = NULL;   /* 清单时间 / 结果明细 */
static lv_obj_t *s_fwp_bar     = NULL;   /* 下载进度条 */
static lv_obj_t *s_fwp_prog    = NULL;   /* 文件名 + 字节 + 件数 */
static lv_obj_t *s_fwp_btn     = NULL;   /* 动作按钮（下载 / 重试 / 取消） */
static lv_obj_t *s_fwp_btn_lbl = NULL;
static int      s_fwp_st       = FWP_IDLE;
static bool     s_fwp_req_check = false; /* 进页/点重试后请求开始检查 */
static int      s_fwp_need     = -1;     /* 清单比对缺件数，-1 未知 */
static int      s_fwp_err      = 0;      /* i18n_str_t（失败时） */
static int      s_fwp_ok       = 0;
static int      s_fwp_skip     = 0;
static int      s_fwp_fail     = 0;
static int      s_fwp_pruned   = 0;      /* 本轮删掉的旧固件数 */
static bool     s_fwp_cancel_req = false;/* 用户点了取消下载 */
static int      s_fwp_btn_kind = -1;     /* 判重：0 隐藏 1 下载 2 重试 3 取消 */
static int      s_fwp_bar_shown = -1;    /* 进度条显隐判重 */
static int      s_fwp_bar_pct  = -1;
static int64_t  s_fwp_prog_us  = 0;      /* 进度文字节流：上次写入时间 */
static int      s_fwp_prog_pct = -1;     /* 上次写入时的整批百分比 */
static int      s_fwp_prog_cur = -2;     /* 上次写入时的文件序号 */
static uint32_t s_fwp_col_shown = 0xFFFFFFFFu;

/* 线上 vs 卡上版本对比表：行数上限 = 单产品最多模块数（当前 ColorScaping 5 /
 * WAC Home 2 / Ventrix 3）。每行模块名/版本按当前产品动态填。 */
#define FWP_CMP_N PROD_MOD_MAX
static lv_obj_t *s_fwp_c_mod[FWP_CMP_N]    = {NULL};
static lv_obj_t *s_fwp_c_online[FWP_CMP_N] = {NULL};
static lv_obj_t *s_fwp_c_card[FWP_CMP_N]   = {NULL};
static lv_obj_t *s_fwp_c_st[FWP_CMP_N]     = {NULL};
static uint32_t  s_fwp_c_col[FWP_CMP_N]    = {0};

/* 产品切换条（ColorScaping / Ventrix / WAC Home）：三款支持产品都在这一页
 * 看对比/下载，不再只显示按在线设备挑出来的那一款（有 ColorScaping 在线时
 * 永远只看到它那组模块）。 */
#define FWP_TAB_N PROD_ID_COUNT
static lv_obj_t *s_fwp_tab[FWP_TAB_N]     = {NULL};
static lv_obj_t *s_fwp_tab_lbl[FWP_TAB_N] = {NULL};
static int       s_fwp_tab_on[FWP_TAB_N]  = {-1, -1, -1}; /* 高亮判重，-1=还没画 */
static char      s_fwp_sel[FW_STORE_PROD_LEN] = "";      /* 用户手动选的产品，空=跟随在线设备 */

/* 后台任务标志（升级页自动起步要避开固件更新正在写卡/建目录的时段） */
static volatile bool s_sync_busy      = false;  /* 拉清单任务跑着 */
static bool          s_sync_ok        = false;  /* 本次拉清单是否成功 */
static volatile bool s_fwp_post_busy  = false;  /* 下载后的重扫+清旧任务跑着 */
static int           s_fwp_post_removed = 0;    /* 清理任务删掉的旧固件数 */

EXT_RAM_BSS_ATTR static net_wifi_ap_t s_w_aps[NET_WIFI_SCAN_MAX];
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
static int      s_in_mem_shown   = -1;          /* 信息页内部 RAM 占用率 % */
static int      s_flash_shown    = -1;          /* 信息页 Flash 容量（-1 未读，只读一次） */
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

/* 状态栏：中间时钟，右边 WiFi + 网线图标。
 * 它是屏幕直属子对象、最后创建，所以永远压在页面之上；
 * 透明且不可点，不会挡住下面的图标和列表。 */
static void build_status_bar(lv_obj_t *scr)
{
    s_sb = plain(scr);
    lv_obj_set_pos(s_sb, 0, 0);
    lv_obj_set_size(s_sb, BSP_LCD_H_RES, 30);

    /* 中间时钟："HH:MM"，开机读 RTC / 编译时间，有 WiFi 后 SNTP 校准。
     * 用 set_txt 判重（.refresh_cb 每 400 ms 调），只有分钟变了才重绘。 */
    char tbuf[16];
    sys_clock_time_str(tbuf, sizeof(tbuf));
    s_sb_clock = text(s_sb, tbuf, UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(s_sb_clock, LV_ALIGN_CENTER, 0, 0);

    /* 右边依次是 WiFi 和网线两个 24 px 图标（-18 网线、-46 WiFi，各占 24 px） */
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

static void upg_on_enter(void);      /* 定义在升级页那一节 */
static void upg_confirm_cancel(bool back);  /* 升级中返回/取消确认框 */
static void upg_confirm_close(void);
static void fw_on_enter(void);       /* 定义在设置 → 固件更新那一节 */
static void fl_on_enter(void);       /* 定义在设置 → 文件那一节 */

static void page_show(app_id_t id, bool animate)
{
    if (s_page[id] == NULL) {
        return;
    }

    const app_id_t was = s_cur;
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

    /* 进升级页：重新扫卡 + 重新分析（不再弹询问框，直接用本地固件自动跑）。
     * 放在这里而不是 refresh_cb 里，是因为"进页面"这个动作只有导航知道。 */
    if (id == APP_UPGRADE && was != APP_UPGRADE) {
        upg_on_enter();
    }
    /* 进固件更新页：自动拉一次清单，看卡上是否需要拉取最新固件 */
    if (id == APP_FW && was != APP_FW) {
        fw_on_enter();
    }
    /* 进文件浏览页：回卡根、重扫一次（卡可能刚插上/刚拷完文件） */
    if (id == APP_FILES && was != APP_FILES) {
        fl_on_enter();
    }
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

    /* 升级任务进行中：返回（按钮/侧滑）先弹确认，避免误触把升级中断。
     * 确认框里点"取消升级"后置 s_upg_force_back 再调回来，才真正退出
     * （退出时下面那段会负责 cancel 后台任务）。 */
    if (s_cur == APP_UPGRADE && ota_sched_busy() && !s_upg_force_back) {
        ESP_LOGI(TAG, "升级进行中，返回前先确认");
        upg_confirm_cancel(true);
        return;
    }

    app_id_t prev = s_stack[s_depth - 1];
    s_depth--;

    const app_id_t leaving = s_cur;

    /* 退出升级页 = 取消正在进行的升级（正常/特殊版本都走 ota_sched）。
     * 后台任务在块边界检查 abort，会停下当前发送并清理剩余任务；这里先把
     * 界面状态复位，避免回来后自动再起一轮。 */
    if (leaving == APP_UPGRADE) {
        if (ota_sched_busy()) {
            ota_sched_cancel();
            ESP_LOGI(TAG, "退出升级页：取消自动升级");
        }
        s_auto_stage  = AUTO_IDLE;
        s_upg_entered = false;
    }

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

    /* 密码浮层开着时不返回：键盘上的横滑太多，横滑退页等于把浮层留在别处。 */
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
 * 顶部两张 widget 卡撤掉之后图标放大到 216×216（组件级大小），字形改用
 * 96 px 的专用子集 ui_icon_96（只含四个 App 码位，避免整套 40 px 字形放大）。
 * 早先是高饱和渐变配白色图标，和淡蓝紫壁纸放一起显得"重"；
 * 改成浅底深字后，四个块在壁纸上是一层薄薄的色片，观感更接近 iOS 浅色。 */
#define HOME_TILE_W    216
#define HOME_TILE_H    216
#define HOME_TILE_LBL  40      /* 图标下方标签区：间距 12 + 一行文字（22/30 档） */

static lv_obj_t *app_tile(lv_obj_t *parent, int x, int y, i18n_str_t label,
                          uint32_t c1, uint32_t c2, uint32_t c_ico,
                          const char *glyph, app_id_t id)
{
    lv_obj_t *holder = plain(parent);
    lv_obj_set_pos(holder, x, y);
    lv_obj_set_size(holder, HOME_TILE_W, HOME_TILE_H + HOME_TILE_LBL);
    lv_obj_add_flag(holder, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(holder, home_app_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);

    lv_obj_t *inner = plain(holder);
    lv_obj_set_size(inner, HOME_TILE_W, HOME_TILE_H);
    lv_obj_set_pos(inner, 0, 0);
    /* 图标方块本身也接一次点击：手指落在实测覆盖面积最大的这块上，
     * 双重保险，避免命中判定落在非可点的子对象上导致"点了没反应"。 */
    lv_obj_add_flag(inner, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(inner, home_app_cb, LV_EVENT_CLICKED, (void *)(intptr_t)id);
    lv_obj_set_style_radius(inner, 48, LV_PART_MAIN);
    lv_obj_set_style_bg_color(inner, lv_color_hex(c1), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_color(inner, lv_color_hex(c2), LV_PART_MAIN);
    lv_obj_set_style_bg_grad_dir(inner, LV_GRAD_DIR_VER, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(inner, LV_OPA_COVER, LV_PART_MAIN);
    /* 按下时压暗，模拟 iPadOS 的图标按压反馈 */
    lv_obj_set_style_bg_opa(inner, LV_OPA_70, LV_STATE_PRESSED);

    lv_obj_t *ico = icon_glyph(inner, glyph, c_ico, &ui_icon_96);
    lv_obj_center(ico);

    lv_obj_t *l = mk_label(holder);
    lv_label_set_text(l, i18n_t(label));
    lv_obj_set_style_text_font(l, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(l, lv_color_hex(C_TXT), LV_PART_MAIN);
    lv_obj_set_width(l, HOME_TILE_W);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
    lv_obj_set_pos(l, 0, HOME_TILE_H + 12);

    return holder;
}

/* ---------------- 桌面系统状态：内存 / TF 卡 ---------------- */

/* 内部 RAM 三段统计 —— 信息页内存条走这一个函数。
 * （桌面原来的内存条卡片已撤掉，信息页是唯一用它的地方。）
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

static void build_home(lv_obj_t *page)
{
    /* 状态栏不在这里建：它是全局的（s_sb），浮在所有页之上，见 build_status_bar() */

    /* ---- 顶部两张 widget 卡（网络 / 设备状态）已按需求撤掉 ----
     * 原先它们占 y=56..292；现在桌面只留四个放大的 App 图标 + 底部浮条。
     * 网络 IP / LINK / DHCP 租约 / 堆余量、在线台数 / 内存 / TF 卡这些信息
     * 在信息页与设备页都能看到，桌面不再重复占位。
     *
     * 布局：4×216 + 3×32 = 960，左右各留 (1024-960)/2 = 32；
     * 垂直方向在状态栏底(30)与底部浮条顶(516)之间居中：
     * (30 + 516 - (216+40)) / 2 = 145 → 取 144。 */
    const int gap = 32;
    const int x0  = (BSP_LCD_H_RES - (4 * HOME_TILE_W + 3 * gap)) / 2;
    const int y0  = 144;
    const int step = HOME_TILE_W + gap;

    app_tile(page, x0 + 0 * step, y0, A_DEVICES,  0xEAF3FF, 0xD4E6FF, 0x1A63C8, ICO_DEVICES,  APP_DEVICES);
    app_tile(page, x0 + 1 * step, y0, A_UPGRADE,  0xE8F9EF, 0xD0F1DD, 0x127A3E, ICO_UPGRADE, APP_UPGRADE);
    app_tile(page, x0 + 2 * step, y0, A_INFO,     0xF3ECFF, 0xE3D4FF, 0x6B34C0, ICO_INFO,     APP_INFO);
    app_tile(page, x0 + 3 * step, y0, A_SETTINGS, 0xF2F2F7, 0xE4E4EC, 0x4A4C5A, ICO_SETTINGS, APP_SETTINGS);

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
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    if (idx < 0 || idx >= n) {
        return;
    }
    s_detail_ip  = snap[idx].ip;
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
static void draw_model_name_f(lv_obj_t *parent, const char *model, const char *name,
                              int x, int y, int xright, const lv_font_t *f)
{
    const int gap = 8;
    int mw = text_w(model, f);
    int cap = (xright - x) * 45 / 100;

    if (mw > cap) {
        mw = cap;
    }

    lv_obj_t *m = text(parent, model, f, C_TXT, x, y);
    /* +1：宽度恰好等于文本宽时，字体内部的进位差 1 px 就会触发换行，
     * 换行后第二行压在 IP/MAC 上。DOTS 只在真的放不下时补省略号。 */
    lv_obj_set_width(m, mw + 1);
    lv_label_set_long_mode(m, LV_LABEL_LONG_MODE_DOTS);

    int xb = x + mw + gap;
    text(parent, "|", f, C_SUB, xb, y);

    int xn = xb + text_w("|", f) + gap;
    lv_obj_t *nm = text(parent, name[0] != '\0' ? name : "-", f, C_TXT2, xn, y);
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
        lv_label_set_text(l, i18n_t(S_NO_DEVICE));
        lv_obj_set_style_text_font(l, UI_F_BASE, LV_PART_MAIN);
        lv_obj_set_style_text_color(l, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(l);
        return;
    }

    /* 两行文字整体在 92 高的卡片里垂直居中：用字体的实际行高算，
     * 中文/英文切换后行高不同也不会偏上（原来写死 y=8/48，下方留白
     * 比上方多 12 px，看起来像贴在卡片顶部）。 */
    const int lh_title = lv_font_get_line_height(UI_F_LARGE);
    const int lh_sub   = lv_font_get_line_height(UI_F_BASE);
    const int gap      = 4;
    const int y_title  = (92 - (lh_title + gap + lh_sub)) / 2;
    const int y_sub    = y_title + lh_title + gap;

    for (int i = 0; i < cnt; i++) {
        const dev_entry_t *e = &snap[i];
        int y = i * 104;

        lv_obj_t *r = card(s_dev_list, 0, y, 984, 92, 18);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, dev_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *dot = plain(r);
        lv_obj_set_size(dot, 10, 10);
        lv_obj_set_pos(dot, 24, 41);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(e->online ? C_GREEN : C_SUB), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

        if (e->identified) {
            /* 顺序：**先 systemType（型号），再 deviceName**，中间用竖线分隔。
             * 设备页和升级页同序；详情页仍是 deviceName 在前，这轮不动。
             * 右侧只留箭头，文字可用宽放到 920（箭头在 932）。 */
            char mname[40];
            dev_model_display(e->id.model, mname, sizeof(mname));
            if (mname[0] == '\0') {
                snprintf(mname, sizeof(mname), "%s", i18n_t(S_UNKNOWN));
            }
            draw_model_name_f(r, mname, e->hostname, 48, y_title, 920, UI_F_LARGE);

            char sub[64];
            snprintf(sub, sizeof(sub), "%d.%d.%d.%d    %s",
                     ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip), entry_mac_str(e));
            text(r, sub, UI_F_BASE, C_SUB, 48, y_sub);
        } else {
            text(r, i18n_t(S_UNKNOWN_HOST), UI_F_LARGE, C_SUB, 48, y_title);

            char sub[64];
            snprintf(sub, sizeof(sub), "%d.%d.%d.%d    %s",
                     ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip),
                     i18n_t(S_LEASES_ONLY));
            text(r, sub, UI_F_BASE, C_SUB, 48, y_sub);
        }

        /* 右侧只留进入详情的箭头（固件版本胶囊已去掉，详情页里看） */
        text(r, ">", UI_F_BASE, C_SUB, 932, 46 - lh_sub / 2);
    }
}

/* ---------------- 设备详情 ---------------- */

static void upg_select_ip(uint32_t ip);      /* 定义在升级页那一节 */

static void dt_upgrade_cb(lv_event_t *e)
{
    (void)e;

    /* "升级这台"＝把它设成升级页的唯一目标（现在是单选，不是追加） */
    if (s_detail_ip != 0) {
        upg_select_ip(s_detail_ip);
    }
    page_show(APP_UPGRADE, true);
}

/* 版本行右侧"刷新"：强制重读这台设备全部模块版本（走 rest_task 串行执行）。
 * 图标短暂变灰 1.5 s 作为点击反馈，刷新结果由 400 ms 的 detail_fill 自动上屏。 */
static lv_obj_t *s_dt_refresh_icon = NULL;
static uint32_t  s_dt_refresh_done_ms = 0;
static uint32_t  s_dt_refresh_last_ms = 0;

static void dt_refresh_cb(lv_event_t *e)
{
    (void)e;
    const uint32_t t = (uint32_t)(esp_timer_get_time() / 1000);
    if ((uint32_t)(t - s_dt_refresh_last_ms) < 1000u) {
        return;                 /* 1 s 防抖，避免连点堆请求 */
    }
    s_dt_refresh_last_ms = t;
    if (s_detail_ip == 0) {
        return;
    }
    dev_rest_refresh_ver(s_detail_ip);
    if (s_dt_refresh_icon != NULL) {
        lv_obj_set_style_text_color(s_dt_refresh_icon, lv_color_hex(C_SUB), LV_PART_MAIN);
        s_dt_refresh_done_ms = t + 1500u;
    }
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

/* e655 刷新字形画幅 838×706，按视觉面积等效放大到与语言 e654 (959×894) 一致：
 * sqrt((959×894)/(838×706)) ≈ 1.204 → 256×1.204 ≈ 308。 */
#define ICO_SCALE_REFRESH  308

/* 左列：标签 24、值 240；右列：标签 520、值 736。
 * 值宽 240（左）/ 228（右），够放 17 字符的 MAC 和 12 字符的型号。 */
static void build_detail(lv_obj_t *page)
{
    /* 上卡：这台设备是谁 + 5 个模块各自跑什么版本。
     * 下卡：IP / MAC / restVer / dateCode —— 排障时才看的信息。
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
     * 列宽 170：最后一列从 24+4*170=704 起，加 164 的宽度是 868，
     * 右侧留 88 px 给版本行末尾的"刷新"按钮（x=906，宽 48），互不压到。 */
    for (int i = 0; i < FW_SLOT_NUM; i++) {
        const int x = 24 + i * 170;
        s_fw_slot_lbl[i] = text(a, "", UI_F_SMALL, C_SUB, x, 92);
        s_fw_slot[i] = text(a, "-", UI_F_BASE, C_SUB, x, 114);
        lv_obj_set_width(s_fw_slot[i], 164);
        lv_label_set_long_mode(s_fw_slot[i], LV_LABEL_LONG_MODE_DOTS);
        /* 页面重建后新标签初始是灰色；不复位 s_fw_has，原本有值的槽
         * 会因为“状态没变”跳过改色，留下灰字（2026-12-18 现场反馈：
         * 版本数字有的灰有的黑）。 */
        s_fw_has[i] = -1;
    }

    /* 版本行最右侧"刷新"：和 5 列模块版本同处上卡、同一行（y=92..136），
     * 只升部分模块、设备没重启时，外挂模组版本不会随心跳更新；点这里立刻
     * 重读 /device + ELV/DMX/PANEL，不触发整轮发现扫描。 */
    lv_obj_t *rbtn = plain(a);
    lv_obj_set_pos(rbtn, 906, 92);
    lv_obj_set_size(rbtn, 48, 44);
    lv_obj_set_style_radius(rbtn, 12, LV_PART_MAIN);
    lv_obj_set_style_bg_color(rbtn, lv_color_hex(0xEEF4FF), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(rbtn, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(rbtn, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(rbtn, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(rbtn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(rbtn, dt_refresh_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_ext_click_area(rbtn, 6);
    lv_obj_set_style_bg_color(rbtn, lv_color_hex(0xD6E4FA), LV_STATE_PRESSED);

    s_dt_refresh_icon = icon_glyph(rbtn, ICO_REFRESH, C_BLUE, &ui_icon_24);
    /* LVGL 的 transform pivot 默认是对象左上角 (0,0)，直接放大 1.203 倍
     * 会把图标往右下推约 5 px；先设支点为图标自身中心再缩放，才能真居中。 */
    lv_obj_set_style_transform_pivot_x(s_dt_refresh_icon, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(s_dt_refresh_icon, lv_pct(50), 0);
    lv_obj_set_style_transform_scale_x(s_dt_refresh_icon, ICO_SCALE_REFRESH, 0);
    lv_obj_set_style_transform_scale_y(s_dt_refresh_icon, ICO_SCALE_REFRESH, 0);
    lv_obj_center(s_dt_refresh_icon);
    s_dt_refresh_done_ms = 0;

    /* 下卡：行距 42。左列 4 项（网络身份，IP 排第一 —— 敲 readdcm 选第几台、
     * 对日志都用 IP 定位），右列 3 项（软硬件信息）。 */
    lv_obj_t *b = card(page, 20, CONTENT_Y + 168, 984, 220, 20);

    kv_row_at(b, i18n_t(DT_IP), 24, 240, 24, &s_dt_ip);
    kv_row_at(b, i18n_t(DT_MAC), 24, 240, 66, &s_dt_mac);
    kv_row_at(b, i18n_t(DT_AP_MAC), 24, 240, 108, &s_dt_apmac);
    kv_row_at(b, i18n_t(DT_BLE_MAC), 24, 240, 150, &s_dt_blemac);

    kv_row_at(b, i18n_t(DT_REST_VER), 520, 736, 24, &s_dt_rest);
    kv_row_at(b, i18n_t(DT_DATE_CODE), 520, 736, 66, &s_dt_date);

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

/* 某模块在设备表里能读到的运行版本原串（详情页/计划引擎同一套来源）。
 * Ventrix 的 DCM2/CCT/SENSOR/MOTOR 等还没有确认回读链路，返回 false（显示 "-"）。 */
static bool detail_slot_ver(const dev_entry_t *e, fw_module_t m, char *out, size_t cap)
{
    if (e == NULL || !e->identified || out == NULL || cap == 0) {
        return false;
    }
    switch (m) {
    case FW_MOD_IOTM:
        if (e->iotm_ver[0] != '\0') {
            snprintf(out, cap, "%s", e->iotm_ver);
            return true;
        }
        if (e->id.fw_ver[0] | e->id.fw_ver[1] | e->id.fw_ver[2] | e->id.fw_ver[3]) {
            snprintf(out, cap, "%u.%u.%u.%u", e->id.fw_ver[0], e->id.fw_ver[1],
                     e->id.fw_ver[2], e->id.fw_ver[3]);
            return true;
        }
        return false;
    case FW_MOD_SCM:
        if (e->scm_ver_raw[0] != '\0') {
            snprintf(out, cap, "%s", e->scm_ver_raw);
            return true;
        }
        if (e->scm_ver[0] | e->scm_ver[1] | e->scm_ver[2] | e->scm_ver[3]) {
            snprintf(out, cap, "%u.%u.%u.%u", e->scm_ver[0], e->scm_ver[1],
                     e->scm_ver[2], e->scm_ver[3]);
            return true;
        }
        return false;
    case FW_MOD_DMX:   if (e->mod_dmx[0]   != '\0') { snprintf(out, cap, "%s", e->mod_dmx);   return true; } return false;
    case FW_MOD_ELV:   if (e->mod_elv[0]   != '\0') { snprintf(out, cap, "%s", e->mod_elv);   return true; } return false;
    case FW_MOD_PANEL: if (e->mod_panel[0] != '\0') { snprintf(out, cap, "%s", e->mod_panel); return true; } return false;
    case FW_MOD_HOST:  if (e->host_ver[0]  != '\0') { snprintf(out, cap, "%s", e->host_ver);  return true; } return false;
    default: return false;
    }
}

/* 详情页 5 格：列标题与取值按这台设备所属产品的模块表动态摆（prod_detail_slots）。
 * ColorScaping = IOTM/SCM/DMX/ELV/PANEL；WAC Home（含 SLS）= IOTM/HOST（hostVer，
 * 对应清单 sls_gateway_host，OTA 走 Module=SCM）；Ventrix = IOTM/SCM/DMX（其余格留空）。 */
static void detail_fill_slots(const dev_entry_t *e)
{
    const prod_info_t *pi = (e != NULL && e->identified) ? prod_by_model(e->model_id) : NULL;
    if (pi == NULL) {
        pi = prod_by_key("colorscaping");
    }
    const prod_mod_t *slots[FW_SLOT_NUM];
    const int ns = (pi != NULL) ? prod_detail_slots(pi, slots, FW_SLOT_NUM) : 0;

    for (int i = 0; i < FW_SLOT_NUM; i++) {
        if (i < ns) {
            set_txt(s_fw_slot_lbl[i], slots[i]->label);
            char vb[20];
            const bool has = detail_slot_ver(e, slots[i]->mod, vb, sizeof(vb));
            fw_slot_set(i, has ? vb : NULL);
        } else {
            set_txt(s_fw_slot_lbl[i], "");
            fw_slot_set(i, NULL);
        }
    }
}

static void detail_fill(uint32_t ip)
{
    dev_entry_t *snap = s_dsnap;
    int n = dev_table_snapshot(snap, APP_DEV_MAX);

    /* 按 IP 定位，不按下标：见 s_detail_ip 的注释。找不到有两种情况 ——
     * 设备离线被移出表，或者刚被回收给另一台；两种都该显示"已离开"。 */
    const dev_entry_t *e = NULL;
    for (int i = 0; i < n; i++) {
        if (ip != 0 && snap[i].ip == ip) {
            e = &snap[i];
            break;
        }
    }
    if (e == NULL) {
        set_txt(s_dt_host, i18n_t(S_DEVICE_GONE));
        set_txt(s_dt_model, "-");
        detail_fill_slots(NULL);
        return;
    }

    if (e->identified) {
        /* 两个值各占一格，字段名是旁边那行固定的小字标签。
         * hostname 在识别后被 /device 的 deviceName 覆盖，未识别时是 DHCP 主机名。 */
        char mname[40];
        set_txt(s_dt_host, e->hostname[0] ? e->hostname : "-");
        set_txt(s_dt_model, dev_model_display(e->id.model, mname, sizeof(mname)));

        /* 5 格模块版本按产品配置动态填（ColorScaping 五颗 controller /
         * WAC Home = IOTM + HOST（值取 hostVer）/ Ventrix = IOTM/SCM/DMX）。取值来源同一套只读链路：
         *   IOTM / SCM <- /device；DMX <- POST /dmx action 6；
         *   ELV / PANEL <- POST /fixture action 3；HOST <- /device hostVer。 */
        detail_fill_slots(e);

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
        detail_fill_slots(NULL);
        set_txt(s_dt_rest, "-");
        set_txt(s_dt_date, "-");
        set_txt(s_dt_apmac, "-");
        set_txt(s_dt_blemac, "-");
    }

    set_txt_fmt(s_dt_ip, "%d.%d.%d.%d", ip_a(e->ip), ip_b(e->ip), ip_c(e->ip), ip_d(e->ip));
    set_txt(s_dt_mac, entry_mac_str(e));
}

/* ---------------- 升级页（全自动） ----------------
 *
 * 现场要求：给普通工作人员用，一屏只回答三个问题 ——
 *   插了几台？ 升到哪了？ 有没有做坏的？
 * 所以这里没有模块名、没有版本号、没有 MD5，也没有"开始 / 全部"两颗按钮：
 * 点掉"是否从线上拉取最新固件"之后，拉清单 → 补齐固件 → 逐台升级 → 复核，
 * 全部自动跑完，人只需要在旁边看着。
 *
 * 进度用**行的底色宽度**表示（每台一行，5 个模块各占 20%），颜色即结论：
 * 蓝 = 正在升 / 绿 = 完成 / 红 = 失败 / 橙 = 缺固件 / 灰 = 已最新。
 * 详细结论仍然在串口 plan 与日志里，界面对不上就去查日志 —— 现场看到的和
 * `plan` 打印的是同一份 ota_sched 状态，不是两套逻辑。
 */

static void build_upg_list(void);

/* ---------------- 升级页自动起步 ----------------
 *
 * 进页面不再弹询问框，直接用本地固件开一轮：
 *   在线且已识别设备就绪 → 判版/发颗/复核全交给 ota_sched。
 * 没卡/启动失败把原因留在底部状态行，按钮变"重试"再跑一遍。
 * 线上拉清单 / 补缺件 / 清理旧固件搬到 设置 → 固件更新（APP_FW）。
 */
static esp_err_t upg_run_start(void)
{
    esp_err_t err;
    if ((s_upg_only_one || s_upg_single) && s_upg_sel_ip != 0) {
        err = ota_sched_start(&s_upg_sel_ip, 1);
        ESP_LOGI(TAG, "自动升级单台：%u.%u.%u.%u",
                 (unsigned)(s_upg_sel_ip & 0xFFu),
                 (unsigned)((s_upg_sel_ip >> 8) & 0xFFu),
                 (unsigned)((s_upg_sel_ip >> 16) & 0xFFu),
                 (unsigned)((s_upg_sel_ip >> 24) & 0xFFu));
    } else {
        err = ota_sched_start(NULL, 0);
        ESP_LOGI(TAG, "自动升级全部在线设备");
    }
    s_upg_only_one = false;
    return err;
}

/* 当前固件来源文案 key：特殊模式 > SD 卡 firmware > 内部存储 */
static i18n_str_t fw_src_label(void)
{
    if (s_special_mode) {
        return SRC_SD_SPECIAL;
    }
    return bsp_sdcard_mounted() ? SRC_SD_FW : SRC_INT;
}

/* 用本地固件自动起步一次；失败原因留给状态行（不弹窗）。
 * 没插 SD 卡时只要内部 8 MB 仓库已挂载就照常升级，固件来自 /storage/fw。 */
static void upg_auto_start(void)
{
    if (!bsp_sdcard_mounted() && (s_special_mode || !fw_store_int_mounted())) {
        s_upg_block_key = U_ERR_NO_SD;   /* special 模式只认 SD special，无卡不降级 */
        return;
    }
    if (upg_run_start() != ESP_OK) {
        ESP_LOGE(TAG, "自动升级起不来（有任务在跑？）");
        s_upg_block_key = U_AUTO_WAIT;
        return;
    }
    s_upg_block_key = 0;
    s_auto_stage    = AUTO_STARTED;
}

/* 进页面：作废上一轮状态；正在跑的那一轮不打断（离开再回来接着看进度）。 */
static void upg_on_enter(void)
{
    s_upg_scanned   = false;
    s_upg_entered   = false;
    s_upg_block_key = 0;

    /* 上一轮已经结束：回到 IDLE，允许重新自动起步 */
    if (s_auto_stage == AUTO_STARTED && !ota_sched_busy()) {
        s_auto_stage = AUTO_IDLE;
    }

    /* 新开一次升级页会话：清掉累计完成/失败与旧设备台账。
     * 正在跑的轮次不动（函数内部会跳过）；现场停留期间不重新进页面就不清。 */
    ota_sched_session_reset();

    if (s_special_mode) {
        /* 特殊版本固件只认 /sdcard/special：进页面先挂一次重扫，等扫描代次
         * 变化后再自动起步（见 refresh_cb / upg_page_fill）。 */
        s_upg_store_ready = false;
        s_upg_scan_gen    = fw_store_generation();
        fw_store_request_scan();
    } else {
        s_upg_store_ready = true;
    }
}

/* 详情页"升级这台"跳过来：只升这一台 */
static void upg_select_ip(uint32_t ip)
{
    if (ip == 0) {
        return;
    }
    s_upg_sel_ip   = ip;
    s_upg_only_one = true;
    s_upg_single   = true;
}

/* ---------------- 每行的一句话状态 ---------------- */

typedef struct {
    int         pct;        /* 底色宽度（千分比 0~1000，每颗固件等分一段、段内按真实字节推进） */
    uint32_t    bg;         /* 底色 */
    uint32_t    fg;         /* 文字色 */
    const char *txt;        /* 右侧状态文字 */
    bool        pending;    /* 这台还没出终态结论（计入"待升级"） */
    char        buf[24];    /* 需要拼数字时用这个当 txt */
} upg_row_vm_t;

static void upg_row_brief(uint32_t ip, upg_row_vm_t *vm)
{
    ota_sched_brief_t br;
    const bool has = (ip != 0) && ota_sched_brief(ip, &br) && br.has;

    vm->pct     = 0;
    vm->bg      = 0;
    vm->fg      = C_SUB;
    vm->txt     = "";
    vm->pending = true;     /* 默认未结论：无计划/准备中/升级中 */

    if (!has) {
        return;                 /* 还没判版：白底、无文字，看着就是"待办" */
    }

    switch (br.st) {
    case OTA_PLAN_ANALYZING:
        vm->fg  = C_BLUE;
        vm->txt = i18n_t(U_PREPARING);
        break;

    case OTA_PLAN_RUNNING: {
        /* 分母只用"确实要升"的模块数：本来就最新的 PANEL/DMX 不能一上来
         * 就占掉 2 颗进度，否则 3 颗待升刚开始就显示 2/5。 */
        const int todo = (br.todo > 0) ? br.todo : 1;
        const int done = br.done_n;
        if (done >= todo) {
            /* 全部发完、还在等设备重启上线并回读版本：不能提前显示完成，
             * 等复核通过后 ota_sched 把计划置 DONE 才变绿"升级完成"。 */
            vm->pct = 1000;
            vm->bg  = 0xDCEBFF;
            vm->fg  = C_BLUE;
            vm->txt = i18n_t(U_VERIFYING);
            break;
        }
        /* 每颗固件等分一段（1000/todo 千分比），段内按该颗已发字节的
         * 千分比推进：p = (done * 1000 + cur_permille) / todo。
         * 用千分比而不是整数百分比，934 px 条宽下每 1‰ ≈ 0.93 px，
         * 不再出现"一跳一格 9 px"的阶梯感。 */
        int p = (done * 1000 + br.cur_permille) / todo;
        if (p > 1000) {
            p = 1000;
        }
        vm->pct = p;
        vm->bg  = 0xDCEBFF;     /* 淡蓝 */
        vm->fg  = C_BLUE;
        snprintf(vm->buf, sizeof(vm->buf), "%s %d/%d",
                 i18n_t(U_UPGRADING), done, todo);
        vm->txt = vm->buf;
        break;
    }

    case OTA_PLAN_ABORTED: {
        const int todo = (br.todo > 0) ? br.todo : 1;
        int p = (br.done_n * 1000) / todo;
        if (p > 1000) {
            p = 1000;
        }
        vm->pct     = p;
        vm->bg      = 0xEDEDF2;
        vm->fg      = C_SUB;
        vm->txt     = i18n_t(U_CANCEL);
        vm->pending = false;
        break;
    }

    case OTA_PLAN_DONE:
        vm->pct = 1000;
        if (br.failed > 0 || br.unknown > 0) {
            vm->bg      = 0xFDE3E1; /* 淡红 */
            vm->fg      = C_RED;
            vm->txt     = i18n_t(ST_FAILED);
            vm->pending = false;
        } else if (br.blocked > 0) {
            vm->bg      = 0xFFEEDA; /* 淡橙：卡上缺包 */
            vm->fg      = C_ORANGE;
            vm->txt     = i18n_t(U_ST_NOFW);
            vm->pending = true;     /* 缺固件还没解决，不再算完成 */
        } else if (br.ok > 0) {
            vm->bg      = 0xD9F5E3; /* 淡绿 */
            vm->fg      = C_GREEN;
            vm->txt     = i18n_t(U_PLAN_DONE);
            vm->pending = false;
        } else if (br.todo > 0) {
            vm->bg      = 0xEAF3FF;
            vm->fg      = C_ORANGE;
            vm->txt     = i18n_t(U_PENDING_UP);
            vm->pending = true;
        } else {
            vm->bg      = 0xEDEDF2;
            vm->fg      = C_SUB;
            vm->txt     = i18n_t(U_LATEST);
            vm->pending = false;
        }
        break;

    default:
        vm->pending = false;
        break;
    }
}

/* ---------------- 唯一的卡：设备行 ---------------- */

/* 文档 §2.1 支持的产品：ColorScaping / WAC Home / Ventrix。
 * 已识别但型号不在白名单（如 iotGW）不放进升级列表；未识别条目先保留，
 * 等识别完成后按型号过滤。 */
static bool upg_dev_supported(const dev_entry_t *e)
{
    return !e->identified || dev_model_known(e->id.model);
}

static void build_upg_list(void)
{
    dev_entry_t *snap = s_dsnap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);

    lv_obj_clean(s_upg_list);
    s_upg_row_n   = 0;
    s_upg_ready_n = 0;

    /* 已画行的稳定身份：用于给"本轮在升、但此刻已从设备表消失"的设备补占位行 */
    uint8_t shown_sid[APP_DEV_MAX][6];
    int shown_n = 0;

    int r = 0;
    for (int i = 0; i < n; i++) {
        const dev_entry_t *e = &snap[i];

        if (!upg_dev_supported(e)) {
            continue;
        }

        if (e->online && e->identified && e->ip != 0) {
            s_upg_ready_n++;
        }

        /* 条目 934×68、步进 76：型号/设备名用 UI_F_XLARGE(34)，右侧状态用
         * UI_F_LARGE(28/30)。列表区 336 高 = 4 台满屏 + 第 5 台露出 32 px 提示可滚。 */
        lv_obj_t *c = card(s_upg_list, 0, r * 76, 934, 68, 10);

        /* 底色进度层：建在最底下，宽度由刷新改 —— 这就是进度条本体。 */
        lv_obj_t *bg = plain(c);
        lv_obj_set_pos(bg, 1, 1);
        lv_obj_set_size(bg, 0, 66);
        lv_obj_set_style_radius(bg, 9, LV_PART_MAIN);
        lv_obj_set_style_bg_color(bg, lv_color_hex(0xEDEDF2), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);

        lv_obj_t *dot = plain(c);
        lv_obj_set_pos(dot, 16, 29);
        lv_obj_set_size(dot, 10, 10);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(e->online ? C_GREEN : C_SUB), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

        char mname[40];
        dev_model_display(e->identified ? e->id.model : NULL, mname, sizeof(mname));
        if (mname[0] == '\0') {
            snprintf(mname, sizeof(mname), "%s", i18n_t(S_UNKNOWN));
        }
        /* 只画"型号 | 设备名"：普通人靠这两样认机器，IP/MAC 去详情页看。 */
        draw_model_name_f(c, mname, e->hostname, 36, 14, 620, UI_F_XLARGE);

        lv_obj_t *st = text(c, "", UI_F_LARGE, C_SUB, 0, 0);
        lv_obj_set_width(st, 250);
        lv_obj_set_style_text_align(st, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
        lv_label_set_long_mode(st, LV_LABEL_LONG_CLIP);
        lv_obj_align(st, LV_ALIGN_RIGHT_MID, -16, 0);

        s_upg_row_card[r] = c;
        s_upg_row_bg[r]   = bg;
        s_upg_row_dot[r]  = dot;
        s_upg_row_st[r]   = st;
        s_upg_row_ip[r]   = e->ip;
        s_upg_row_ready[r] = (e->online && e->identified && e->ip != 0);
        s_upg_row_pct[r]  = -1;
        s_upg_row_bgcol[r] = 0xFFFFFFFFu;
        s_upg_row_stcol[r] = 0xFFFFFFFFu;
        dev_table_stable_id(e, shown_sid[shown_n++]);
        r++;
        s_upg_row_n = r;
    }

    /* 本轮参与升级、但此刻不在设备表里的设备补一行占位。
     * WAC Home 整机重启后会换 IP，mDNS 认回新地址之前设备表会先淘汰旧 IP 条目；
     * 升级页若只按设备表画行，卡片就会从"复核中"凭空消失，过一会儿再以
     * "升级完成"回来。占位行用计划里的旧 IP 查 brief，状态能连续地从
     * Verifying → 升级完成；等新 IP 入表后按 MAC 去重，自动换成真实行。 */
    if (r < APP_DEV_MAX) {
        const int pcnt = ota_sched_count();
        for (int i = 0; i < pcnt && r < APP_DEV_MAX; i++) {
            ota_plan_status_t pl;
            if (!ota_sched_at(i, &pl) || pl.st == OTA_PLAN_IDLE) {
                continue;
            }
            bool has_mac = false;
            for (int k = 0; k < 6; k++) {
                if (pl.mac[k] != 0) {
                    has_mac = true;
                    break;
                }
            }
            if (!has_mac) {
                continue;
            }
            bool shown = false;
            for (int k = 0; k < shown_n; k++) {
                if (memcmp(shown_sid[k], pl.mac, 6) == 0) {
                    shown = true;
                    break;
                }
            }
            if (shown) {
                continue;
            }
            memcpy(shown_sid[shown_n++], pl.mac, 6);

            lv_obj_t *c = card(s_upg_list, 0, r * 76, 934, 68, 10);

            lv_obj_t *bg = plain(c);
            lv_obj_set_pos(bg, 1, 1);
            lv_obj_set_size(bg, 0, 66);
            lv_obj_set_style_radius(bg, 9, LV_PART_MAIN);
            lv_obj_set_style_bg_color(bg, lv_color_hex(0xEDEDF2), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(bg, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_add_flag(bg, LV_OBJ_FLAG_HIDDEN);

            lv_obj_t *dot = plain(c);
            lv_obj_set_pos(dot, 16, 29);
            lv_obj_set_size(dot, 10, 10);
            lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
            lv_obj_set_style_bg_color(dot, lv_color_hex(C_SUB), LV_PART_MAIN);
            lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);

            char mname[40];
            snprintf(mname, sizeof(mname), "%s",
                     pl.model[0] ? pl.model : i18n_t(S_UNKNOWN));
            draw_model_name_f(c, mname, pl.dev_name, 36, 14, 620, UI_F_XLARGE);

            lv_obj_t *st = text(c, "", UI_F_LARGE, C_SUB, 0, 0);
            lv_obj_set_width(st, 250);
            lv_obj_set_style_text_align(st, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
            lv_label_set_long_mode(st, LV_LABEL_LONG_CLIP);
            lv_obj_align(st, LV_ALIGN_RIGHT_MID, -16, 0);

            s_upg_row_card[r]  = c;
            s_upg_row_bg[r]    = bg;
            s_upg_row_dot[r]   = dot;
            s_upg_row_st[r]    = st;
            s_upg_row_ip[r]    = pl.ip;
            s_upg_row_ready[r] = false;
            s_upg_row_pct[r]   = -1;
            s_upg_row_bgcol[r] = 0xFFFFFFFFu;
            s_upg_row_stcol[r] = 0xFFFFFFFFu;
            r++;
            s_upg_row_n = r;
        }
    }

    if (r == 0) {
        lv_obj_t *l = mk_label(s_upg_list);
        lv_label_set_text(l, i18n_t(U_AUTO_WAIT));
        lv_obj_set_style_text_font(l, UI_F_BASE, LV_PART_MAIN);
        lv_obj_set_style_text_color(l, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(l);
    }
}

/* ---------------- 状态栏 ---------------- */

/* 状态栏的一个数字块：宽 150、右对齐，颜色自带语义（绿=完成 / 橙=待升级 / 红=失败）。
 * 字号跟着上方统计一起降到 UI_F_SMALL（原来 UI_F_BASE 太抢眼）。 */
static lv_obj_t *sb_item(lv_obj_t *parent, int right_off, uint32_t col)
{
    lv_obj_t *l = text(parent, "-", UI_F_SMALL, col, 0, 0);
    lv_obj_set_width(l, 150);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, LV_PART_MAIN);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_obj_align(l, LV_ALIGN_RIGHT_MID, right_off, 0);
    return l;
}

/* ---------------- 升级中返回/取消的二次确认 ---------------- */

static void upg_confirm_close(void)
{
    if (s_upg_modal != NULL) {
        lv_obj_delete(s_upg_modal);
        s_upg_modal = NULL;
    }
}

/* 确认弹窗的实心按钮：整颗带底色 + 白字，按下再压暗一档。
 * 原来是白底灰框 + 彩色字，现场一眼扫过去不明显。 */
static lv_obj_t *upg_confirm_btn(lv_obj_t *parent, int x, int y, int w, int h,
                                 const char *label, uint32_t bg, uint32_t bg_press,
                                 lv_event_cb_t cb)
{
    lv_obj_t *b = pill(parent, x, y, w, h, bg, LV_OPA_COVER);
    lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg_press), LV_STATE_PRESSED);

    lv_obj_t *t = mk_label(b);
    lv_label_set_text(t, label);
    lv_obj_set_style_text_font(t, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(t, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(t);
    return b;
}

static void upg_confirm_stay_cb(lv_event_t *e)
{
    (void)e;
    upg_confirm_close();
}

static void upg_confirm_ok_cb(lv_event_t *e)
{
    (void)e;
    const bool back = s_upg_modal_back;
    upg_confirm_close();

    if (back) {
        /* 退出升级页：page_back 自己会取消后台任务并复位界面状态 */
        s_upg_force_back = true;
        page_back();
        s_upg_force_back = false;
        ESP_LOGI(TAG, "确认退出升级页：取消自动升级");
        return;
    }
    if (ota_sched_busy()) {
        ota_sched_cancel();
        ESP_LOGI(TAG, "确认取消正在进行的升级");
    }
    s_auto_stage = AUTO_IDLE;
}

/* 弹确认框：back=true 表示"返回操作"被拦下，确认后退出页面；
 * back=false 表示底部"取消"按钮被按下，确认后留在本页。 */
static void upg_confirm_cancel(bool back)
{
    if (s_upg_modal != NULL) {
        upg_confirm_close();
    }
    s_upg_modal_back = back;

    /* 遮罩挂在 lv_layer_top()：吃掉下层点击，也挡住侧滑返回 */
    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_upg_modal = modal;

    lv_obj_t *c = card(modal, 212, 190, 600, 220, 24);
    text(c, i18n_t(U_CANCEL_TITLE), UI_F_LARGE, C_TXT, 28, 18);

    lv_obj_t *msg = text(c, i18n_t(U_CANCEL_MSG), UI_F_BASE, C_SUB, 28, 62);
    lv_obj_set_width(msg, 544);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_MODE_WRAP);

    /* 两颗按钮贴左右两边、中间留 24 px；实心蓝/红 + 白字，不用靠近了才看清 */
    upg_confirm_btn(c, 28, 136, 260, 56, i18n_t(U_KEEP_UPG),
                    C_BLUE, 0x0062CC, upg_confirm_stay_cb);
    upg_confirm_btn(c, 312, 136, 260, 56, i18n_t(U_CANCEL_UPG),
                    0xD93025, 0xA51E15, upg_confirm_ok_cb);
}

/* 底部那颗按钮：干活时是"取消"，出错/停手后是"重试"。
 *
 * 取消：正在发的包会在块边界停下，已发成功的模块结果保留
 *       （不再复核，未开始的标 CANCELLED）；运行中点它先弹确认框防误触。
 * 重试：清掉上次被拦下的原因（没插卡 / 启动失败），用本地固件再起一轮。 */
static void upg_btn_cb(lv_event_t *e)
{
    (void)e;

    if (ota_sched_busy()) {
        upg_confirm_cancel(false);
        return;
    }
    if (s_auto_stage != AUTO_IDLE) {
        return;                     /* 正在自动推进：别插一脚 */
    }
    if (!s_upg_store_ready) {
        s_upg_entered = false;      /* 特殊版本还在重扫卡：等扫完自动起步 */
        return;
    }
    /* 设置里的固件更新还在后台读写卡：先等它收尾，回来再自动起步 */
    if (fw_dl_busy() || s_sync_busy || s_fwp_post_busy) {
        s_upg_entered = false;
        return;
    }
    s_upg_block_key = 0;
    s_upg_entered   = true;
    if (s_upg_ready_n > 0) {
        /* 重试先把会话里失败/未知/缺固件/待升级的台账清掉：下一轮自动
         * 判版会重新带上这些设备；已成功的保留，不重复刷。 */
        ota_sched_retry_failed();
        upg_auto_start();
    } else {
        s_upg_entered = false;      /* 没设备就等接入后再自动起步 */
    }
}

/* ---------------- 页面骨架 ---------------- */

static void row_sep(lv_obj_t *parent, int y, int w, int x0);

/* 升级页布局（1024×600）：
 *   y=12   标题 30
 *   上方统计卡 y=52 高 56
 *   y=120  状态行 44  （「正在升级 2/5 · DeviceName」 + 取消按钮）
 *   y=160  设备卡 424   （行区 336 + 状态行 + 取消；行高 68 / 步进 76，4 台满屏）
 *   底边留 16
 */
static uint32_t s_upg_src_col = 0xFFFFFFFFu;

/* 统计栏中部标注当前固件来源，三类：SD 卡 firmware / SD 卡 special / 内部存储 */
static void upg_render_src(void)
{
    if (s_upg_src == NULL) {
        return;
    }
    const i18n_str_t key = fw_src_label();
    set_txt(s_upg_src, i18n_t(key));
    const uint32_t col = (key == SRC_SD_SPECIAL) ? C_ORANGE : C_BLUE;
    if (col != s_upg_src_col) {
        s_upg_src_col = col;
        lv_obj_set_style_text_color(s_upg_src, lv_color_hex(col), LV_PART_MAIN);
    }
}

static void build_upgrade(lv_obj_t *page)
{
    /* 唯一的大卡片：统计栏 + 灰线 + 设备列表 + 底部状态行/按钮都装在里面。
     * 492 = 56(统计) + 1(灰线) + 9 + 336(列表) + 28 + 44(底栏) + 18。 */
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 492, 20);

    /* ① 统计栏（卡片顶部 56 高） */
    lv_obj_t *sb = plain(c);
    lv_obj_set_pos(sb, 0, 0);
    lv_obj_set_size(sb, 984, 56);

    s_upg_sb_dev = text(sb, "-", UI_F_SMALL, C_TXT, 24, 0);
    lv_obj_set_width(s_upg_sb_dev, 200);
    lv_label_set_long_mode(s_upg_sb_dev, LV_LABEL_LONG_CLIP);
    lv_obj_align(s_upg_sb_dev, LV_ALIGN_LEFT_MID, 24, 0);

    s_upg_src = text(sb, "", UI_F_SMALL, C_BLUE, 240, 0);
    lv_obj_set_width(s_upg_src, 232);   /* "File source: Internal storage" 英文约 210 px；478 起是统计项 */
    lv_label_set_long_mode(s_upg_src, LV_LABEL_LONG_CLIP);
    lv_obj_align(s_upg_src, LV_ALIGN_LEFT_MID, 240, 0);

    s_upg_sb_done = sb_item(sb, -356, C_GREEN);
    s_upg_sb_todo = sb_item(sb, -190, C_ORANGE);
    s_upg_sb_fail = sb_item(sb, -24, C_RED);

    /* 统计栏与设备列表之间用灰线分割 */
    row_sep(c, 56, 936, 24);

    /* ② 设备列表（行的底色就是进度） */
    s_upg_list = plain(c);
    lv_obj_set_pos(s_upg_list, 16, 66);
    lv_obj_set_size(s_upg_list, 944, 336);
    lv_obj_add_flag(s_upg_list, LV_OBJ_FLAG_CLICKABLE);   /* 滚动判定要求可点 */
    lv_obj_add_flag(s_upg_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_upg_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_upg_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_width(s_upg_list, 6, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_color(s_upg_list, lv_color_hex(0xD8D8DE), LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_upg_list, LV_OPA_COVER, LV_PART_SCROLLBAR);
    lv_obj_set_style_radius(s_upg_list, 3, LV_PART_SCROLLBAR);
    lv_obj_set_style_bg_opa(s_upg_list, LV_OPA_TRANSP, LV_PART_MAIN);

    /* ③ 底部：左下角小字状态（灰底胶囊）+ 取消/重试
     * （总进度条已去掉：行底色已经表达进度，底部那条按"台"算的条在单台时
     * 永远是 0 或 100%，没有信息量） */
    lv_obj_t *stbox = pill(c, 16, 430, 740, 44, 0xF2F2F7, LV_OPA_COVER);
    s_upg_state = text(stbox, i18n_t(U_PREPARING), UI_F_SMALL, C_TXT, 14, 0);
    lv_obj_set_width(s_upg_state, 712);
    lv_label_set_long_mode(s_upg_state, LV_LABEL_LONG_CLIP);
    lv_obj_align(s_upg_state, LV_ALIGN_LEFT_MID, 14, 0);

    /* 取消只在跑的时候露面：平时"全自动"意味着没有可按的东西 */
    s_upg_btn = plain(c);
    lv_obj_set_pos(s_upg_btn, 784, 428);
    lv_obj_set_size(s_upg_btn, 184, 48);
    lv_obj_set_style_radius(s_upg_btn, 14, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_upg_btn, lv_color_hex(C_RED), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_upg_btn, LV_OPA_COVER, LV_PART_MAIN);
    /* plain() 会去掉 CLICKABLE（装饰容器一律不可点），按钮要显式加回来 */
    lv_obj_add_flag(s_upg_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_upg_btn, upg_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_add_flag(s_upg_btn, LV_OBJ_FLAG_HIDDEN);

    s_upg_btn_lbl = mk_label(s_upg_btn);
    lv_label_set_text(s_upg_btn_lbl, i18n_t(U_CANCEL));
    lv_obj_set_style_text_font(s_upg_btn_lbl, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_upg_btn_lbl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_center(s_upg_btn_lbl);

    /* 页面一建好就填一次，别让用户看到半秒的空列表 */
    build_upg_list();
    upg_render_src();
}

/* 收集当前在线已识别、但最近一轮调度里查不到计划的设备 IP。
 * 页面停留期间又插入新设备时，只把这些新设备交给下一轮，不重跑已出结论的
 * 设备；退出升级页再进来时会话台账已清，首次起步仍走全量自动检测。 */
static int upg_collect_unplanned(uint32_t *ips, int cap)
{
    int n = 0;
    for (int i = 0; i < s_upg_row_n && i < APP_DEV_MAX; i++) {
        if (!s_upg_row_ready[i] || s_upg_row_ip[i] == 0) {
            continue;
        }
        ota_sched_brief_t br;
        if (!ota_sched_brief(s_upg_row_ip[i], &br) || !br.has) {
            if (ips != NULL && n < cap) {
                ips[n] = s_upg_row_ip[i];
            }
            n++;
        }
    }
    return n;
}

static bool upg_has_unplanned(void)
{
    return upg_collect_unplanned(NULL, 0) > 0;
}

/* 当前接入里还没出终态结论（无计划/准备中/升级中/缺固件待补）的台数。
 * "待升级"按当前接入实时算；"完成/失败"是本次停留的累计数（拔下也保留）。 */
static int upg_pending_count(void)
{
    int n = 0;
    for (int i = 0; i < s_upg_row_n && i < APP_DEV_MAX; i++) {
        if (!s_upg_row_ready[i] || s_upg_row_ip[i] == 0) {
            continue;
        }
        upg_row_vm_t vm;
        upg_row_brief(s_upg_row_ip[i], &vm);
        if (vm.pending) {
            n++;
        }
    }
    return n;
}

/* ---------------- 每 400 ms 刷一次 ---------------- */

static void upg_page_fill(void)
{
    ota_sched_status_t ss;
    ota_sched_status(&ss);

    /* 确认框还开着但后台任务已经自己结束：收掉弹窗；若是"返回"被拦下的，
     * 直接继续退出页面，不让用户再点一次。 */
    if (s_upg_modal != NULL && !ota_sched_busy()) {
        const bool back = s_upg_modal_back;
        upg_confirm_close();
        if (back) {
            s_upg_force_back = true;
            page_back();
            s_upg_force_back = false;
            return;
        }
    }

    fw_dl_status_t ds;
    fw_dl_get(&ds);

    const bool sched_run = ota_sched_busy();
    const bool dl_run    = (ds.st == FW_DL_RUNNING);

    /* 进页面自动用本地固件跑一轮：设备就绪后自动起步一次，不弹窗。
     * 设置里的固件更新若还在后台拉清单/下载/清旧包，先等它收尾再起步。 */
    if (!s_upg_entered && s_auto_stage == AUTO_IDLE && s_upg_ready_n > 0 &&
        upg_has_unplanned() && s_upg_store_ready &&
        !sched_run && !dl_run && !s_sync_busy && !s_fwp_post_busy) {
        s_upg_entered = true;
        upg_auto_start();
    }

    /* 这一轮跑完了（成功或取消）：回到 IDLE，界面这才允许"重试"。
     * 不能一直挂在 STARTED 上 —— 有台做坏了却没按钮可推，现场只能拔电。 */
    if (s_auto_stage == AUTO_STARTED &&
        (ss.st == OTA_SCHED_DONE || ss.st == OTA_SCHED_ABORTED)) {
        s_auto_stage = AUTO_IDLE;
    }

    /* 自动模式：上一轮已结束，但页面停留期间又接入了新设备（它不在上一轮
     * 任务列表里，ota_sched_brief 查不到计划）→ 只对这些新设备起一轮定向升级，
     * 不重新判版/下发已出结论的设备，避免绿色"升级完成"被重判成灰色"已最新"。
     * 退出升级页再进来时 upg_on_enter() 清会话台账，首次自动起步仍全量重检。
     * 中途接入且本轮还在跑的设备由 ota_sched 的自动补录加进当前批；
     * 走到这里的是"批已收尾后才识别出来"的情况。 */
    if (!sched_run && s_auto_stage == AUTO_IDLE && s_upg_entered &&
        !s_upg_single &&
        ss.st == OTA_SCHED_DONE && s_upg_block_key == 0 &&
        !dl_run && !s_sync_busy && !s_fwp_post_busy) {
        uint32_t new_ips[APP_DEV_MAX];
        const int new_n = upg_collect_unplanned(new_ips, APP_DEV_MAX);
        if (new_n > 0) {
            ESP_LOGI(TAG, "发现 %d 台新接入设备，仅对新设备开始升级", new_n);
            if (ota_sched_start(new_ips, new_n) == ESP_OK) {
                s_auto_stage = AUTO_STARTED;
            } else {
                ESP_LOGE(TAG, "新设备升级起不来（有任务在跑？）");
                s_upg_block_key = U_AUTO_WAIT;
            }
        }
    }

    /* ---- 状态栏：接入 / 完成 / 待升级 / 失败 ---- */
    {
        /* 接入 = 当前在线已识别（含已升级待拔下的）；
         * 完成/失败 = 本次停留累计（含已拔下的）；
         * 待升级 = 当前接入里尚未出结论的（新插未判版、升级中、缺固件）。 */
        const int done_n = ss.sess_done;
        const int todo_n = upg_pending_count();

        char b[32];
        snprintf(b, sizeof(b), i18n_t(U_SB_DEV_FMT), s_upg_ready_n);
        set_txt(s_upg_sb_dev, b);

        snprintf(b, sizeof(b), i18n_t(U_SB_DONE_FMT), done_n);
        set_txt(s_upg_sb_done, b);

        snprintf(b, sizeof(b), i18n_t(U_SB_TODO_FMT), todo_n);
        set_txt(s_upg_sb_todo, b);

        snprintf(b, sizeof(b), i18n_t(U_SB_FAIL_FMT), ss.sess_fail);
        set_txt(s_upg_sb_fail, b);
    }

    /* ---- 每行：底色宽度 + 一句话结论 ----
     * 还在升级/待处理的行（vm.pending）始终排在已出结论（升级完成 / 已最新 /
     * 失败 / 已取消）之上，两组内部保持设备表原顺序。只挪卡片 y，不重建控件，
     * 所以行状态变化时不会整表闪一下。 */
    {
        static upg_row_vm_t s_vm[APP_DEV_MAX];
        static int          s_ord[APP_DEV_MAX];
        const int n = (s_upg_row_n < APP_DEV_MAX) ? s_upg_row_n : APP_DEV_MAX;
        for (int i = 0; i < n; i++) {
            upg_row_brief(s_upg_row_ip[i], &s_vm[i]);
        }
        int top = 0, bot = n;
        for (int i = n - 1; i >= 0; i--) {   /* 已出结论的从后往前填，保持原序 */
            if (!s_vm[i].pending) {
                s_ord[--bot] = i;
            }
        }
        for (int i = 0; i < n; i++) {        /* 进行中的从前往后填，保持原序 */
            if (s_vm[i].pending) {
                s_ord[top++] = i;
            }
        }
        for (int slot = 0; slot < n; slot++) {
            const int i = s_ord[slot];
            upg_row_vm_t *vm = &s_vm[i];
            lv_obj_t *card = s_upg_row_card[i];
            if (card != NULL && lv_obj_get_y(card) != slot * 76) {
                lv_obj_set_y(card, slot * 76);
            }

            if (vm->pct != s_upg_row_pct[i]) {
                s_upg_row_pct[i] = vm->pct;
                if (vm->pct <= 0) {
                    lv_obj_add_flag(s_upg_row_bg[i], LV_OBJ_FLAG_HIDDEN);
                } else {
                    int w = (934 * vm->pct) / 1000;
                    if (w < 6) {
                        w = 6;
                    }
                    lv_obj_set_size(s_upg_row_bg[i], w, 66);
                    lv_obj_remove_flag(s_upg_row_bg[i], LV_OBJ_FLAG_HIDDEN);
                }
            }

            if (vm->bg != 0 && vm->bg != s_upg_row_bgcol[i]) {
                s_upg_row_bgcol[i] = vm->bg;
                lv_obj_set_style_bg_color(s_upg_row_bg[i], lv_color_hex(vm->bg), LV_PART_MAIN);
            }

            set_txt(s_upg_row_st[i], vm->txt);

            if (vm->fg != s_upg_row_stcol[i]) {
                s_upg_row_stcol[i] = vm->fg;
                lv_obj_set_style_text_color(s_upg_row_st[i], lv_color_hex(vm->fg), LV_PART_MAIN);
            }
        }
    }

    /* ---- 状态行：一句话说清"现在在干嘛" ---- */
    const char *st_txt = NULL;
    uint32_t    st_col = C_TXT;
    char        tmp[128] = "";

    if (s_sync_busy) {
        st_txt = i18n_t(U_PLAN_SYNCING);
        st_col = C_BLUE;
    } else if (dl_run) {
        st_txt = i18n_t(U_DL_RUN);
        st_col = C_BLUE;
    } else if (s_auto_stage == AUTO_IDLE && s_upg_block_key != 0) {
        st_txt = i18n_t((i18n_str_t)s_upg_block_key);
        st_col = C_RED;
    } else if (ss.st == OTA_SCHED_ANALYZING) {
        st_txt = i18n_t(U_PREPARING);
        st_col = C_BLUE;
    } else if (ss.st == OTA_SCHED_RUNNING) {
        /* 正在发固件时把当前推送的固件文件名/进度/设备写出来，
         * 现场一眼知道在刷哪个包（文件名比模块名更具体，能分清同模块不同版本） */
        char fwname[48];
        char dname[33];
        int  push_pct = 0;
        if (ota_sched_push_info(fwname, sizeof(fwname), dname, sizeof(dname), &push_pct) &&
            fwname[0] != '\0') {
            snprintf(tmp, sizeof(tmp), i18n_t(U_PUSH_FMT), fwname, push_pct,
                     dname[0] ? dname : "-");
            st_txt = tmp;
        } else {
            st_txt = i18n_t(U_UPGRADING);
        }
        st_col = C_BLUE;
    } else if (ss.st == OTA_SCHED_DONE) {
        if (ss.sess_fail > 0) {
            snprintf(tmp, sizeof(tmp), i18n_t(U_FAIL_N_FMT), ss.sess_fail);
            st_txt = tmp;
            st_col = C_RED;
        } else if (ss.dev_ok == 0 && ss.uptodate > 0) {
            /* 一台都没下发、全是本来就最新：别写"全部升级完成"，听着像刚刷过 */
            st_txt = i18n_t(U_FW_LATEST);
            st_col = C_GREEN;
        } else {
            st_txt = i18n_t(U_ALL_DONE);
            st_col = C_GREEN;
        }
    } else if (ss.st == OTA_SCHED_ABORTED) {
        st_txt = i18n_t(U_CANCEL);
        st_col = C_SUB;
    } else if (s_upg_ready_n == 0) {
        st_txt = i18n_t(U_AUTO_WAIT);
        st_col = C_SUB;
    } else {
        st_txt = i18n_t(U_PREPARING);
        st_col = C_SUB;
    }

    /* 下载时把大小写出来：几 MB 的包要几十秒，只写"下载中"会被当成卡住 */
    if (dl_run && ds.total > 0) {
        snprintf(tmp, sizeof(tmp), "%s  %u/%u KB", st_txt,
                 (unsigned)(ds.sent / 1024u), (unsigned)(ds.total / 1024u));
        st_txt = tmp;
    }

    set_txt(s_upg_state, st_txt);
    if (st_col != s_upg_col_shown) {
        s_upg_col_shown = st_col;
        lv_obj_set_style_text_color(s_upg_state, lv_color_hex(st_col), LV_PART_MAIN);
    }

    /* ---- 底部那颗按钮只有两种身份：干活时"取消"，出错/停手后"重试" ----
     * 全自动不等于没有退路：拉取失败、没插卡、某台做坏了，人总得有个
     * 地方再推它一把，否则现场只能拔电重来。 */
    const bool can_cancel = sched_run;
    const bool can_retry  = !can_cancel && s_auto_stage == AUTO_IDLE &&
                            s_upg_entered && s_upg_ready_n > 0 &&
                            !s_sync_busy && !dl_run && !s_fwp_post_busy &&
                            !(ss.st == OTA_SCHED_DONE && ss.sess_fail == 0);
    const int  btn_kind   = can_cancel ? 1 : (can_retry ? 2 : 0);

    if (btn_kind != s_upg_btn_kind) {
        s_upg_btn_kind = btn_kind;
        if (btn_kind == 0) {
            lv_obj_add_flag(s_upg_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_upg_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_upg_btn,
                                      lv_color_hex(btn_kind == 1 ? C_RED : C_BLUE),
                                      LV_PART_MAIN);
            set_txt(s_upg_btn_lbl, i18n_t(btn_kind == 1 ? U_CANCEL : U_RETRY));
        }
    }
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
    /* 原来显示 DHCP Server 的租约数；以太网改成 DHCP Client 后没有本地租约，
     * 这一格改为显示"发现方式 + 上一轮发现台数" */
    s_in_lease = info_row(a, i18n_t(I_DISC), 282);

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

    /* 5 行数据排进 340 高的卡：行距从 48 压到 40，加 SD 卡这一行也不用加高卡片
     * （原来 4 行 152/200/248/296，现在 5 行 150/190/230/270/310）。 */
    s_in_psram = info_row(b, i18n_t(I_PSRAM), 150);
    s_in_flash = info_row(b, i18n_t(I_FLASH), 190);
    s_in_sd    = info_row(b, i18n_t(I_SDCARD), 230);
    s_in_min   = info_row(b, i18n_t(I_MIN_HEAP), 270);
    s_in_up    = info_row(b, i18n_t(I_UPTIME), 310);
}

/* ---------------- 设置页 ---------------- */

static void ui_app_rebuild(void);

/* ---------------- 设置 → 升级模式（正常版本 / 特殊版本） ----------------
 *
 * 正常版本：升级页全自动（/sdcard/firmware + 清单判版 + 多设备调度）。
 * 特殊版本：升级页回到 v1.0.1 的按设备 + 按模块单刷页面，固件只从
 *          /sdcard/special 取、不判版本、发送前关目标模块固件校验。
 * 模式存 NVS（ui / special），开机在 ui_app_start() 读回。 */
#define MODE_NS   "ui"
#define MODE_KEY  "special"
static lv_obj_t *s_mode_sw      = NULL;   /* 设置页那一行的开关 */
static lv_obj_t *s_set_mode_val = NULL;   /* 开关左侧的当前模式文字 */

static void mode_load(void)
{
    nvs_handle_t h;
    if (nvs_open(MODE_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "无升级模式记录，用默认：正常版本");
        return;
    }
    uint8_t v = 0;
    if (nvs_get_u8(h, MODE_KEY, &v) == ESP_OK) {
        s_special_mode = (v != 0);
    }
    nvs_close(h);
    ESP_LOGI(TAG, "升级模式：%s", s_special_mode ? "特殊版本（SD special）" : "正常版本");
}

/* NVS 写放独立任务：和亮度/语言保存同一套做法（LVGL 任务栈紧） */
static void mode_save_task(void *arg)
{
    const uint8_t v = (uint8_t)(intptr_t)arg;
    nvs_handle_t h;
    esp_err_t err = nvs_open(MODE_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, MODE_KEY, v);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "升级模式保存失败（本次仍生效）：%s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

static void mode_save_async(void)
{
    if (xTaskCreate(mode_save_task, "ui_mode", 3072,
                    (void *)(intptr_t)(s_special_mode ? 1 : 0),
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建模式保存任务失败，本次设置不会持久化");
    }
}

static void mode_rebuild_async(void *arg)
{
    (void)arg;
    ui_app_rebuild();
}

/* 升级/下载/调度在跑时不允许切模式：后台任务正拿着旧的固件来源和设备队列 */
static bool mode_busy(void)
{
    return ota_sched_busy() || fw_batch_busy() || fw_dl_busy() ||
           s_sync_busy || s_fwp_post_busy;
}

/* ---------------- 切到特殊版本前的须知确认框 ----------------
 * 特殊版本会把固件源切到 /sdcard/special（不走清单判版），现场放错包容易
 * 刷错固件；点开关时先弹三条须知，点"确认"才真正生效。 */
static lv_obj_t *s_mode_modal = NULL;

static void mode_special_close(void)
{
    if (s_mode_modal != NULL) {
        lv_obj_delete(s_mode_modal);
        s_mode_modal = NULL;
    }
}

static void mode_special_cancel_cb(lv_event_t *e)
{
    (void)e;
    mode_special_close();
}

static void mode_special_ok_cb(lv_event_t *e)
{
    (void)e;
    mode_special_close();
    s_special_mode = true;
    fw_store_set_special(true);
    fw_store_request_scan();
    mode_save_async();
    ESP_LOGI(TAG, "确认切换升级模式：特殊版本");
    /* 升级页两套布局完全不同，走整页重建（异步：不能在事件派发中删对象） */
    lv_async_call(mode_rebuild_async, NULL);
}

static void mode_special_confirm(void)
{
    mode_special_close();

    /* 遮罩挂在 lv_layer_top()：吃掉下层点击，也挡住侧滑返回 */
    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_mode_modal = modal;

    lv_obj_t *c = card(modal, 152, 110, 720, 380, 24);
    text(c, i18n_t(MODE_SPECIAL_TITLE), UI_F_LARGE, C_TXT, 28, 20);

    static const i18n_str_t k_tips[] = {
        MODE_SPECIAL_TIP1, MODE_SPECIAL_TIP2, MODE_SPECIAL_TIP3,
    };
    for (int i = 0; i < (int)(sizeof(k_tips) / sizeof(k_tips[0])); i++) {
        lv_obj_t *l = text(c, i18n_t(k_tips[i]), UI_F_BASE, C_SUB, 28, 70 + i * 56);
        lv_obj_set_width(l, 664);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_WRAP);
    }

    upg_confirm_btn(c, 28, 296, 316, 56, i18n_t(W_CANCEL),
                    0x6B7280, 0x555C69, mode_special_cancel_cb);
    upg_confirm_btn(c, 376, 296, 316, 56, i18n_t(U_CONFIRM),
                    C_ORANGE, 0xD97706, mode_special_ok_cb);
}

static void mode_switch_cb(lv_event_t *e)
{
    lv_obj_t *sw = lv_event_get_target(e);
    const bool want = lv_obj_has_state(sw, LV_STATE_CHECKED);
    if (want == s_special_mode) {
        return;
    }
    if (mode_busy()) {
        /* 把开关拨回去，保持视觉与真实模式一致 */
        if (s_special_mode) {
            lv_obj_add_state(sw, LV_STATE_CHECKED);
        } else {
            lv_obj_clear_state(sw, LV_STATE_CHECKED);
        }
        ESP_LOGW(TAG, "升级任务进行中，暂不能切换升级模式");
        return;
    }
    if (want) {
        /* 确认前先拨回原状态，避免弹窗期间界面看着已经切过去了 */
        lv_obj_clear_state(sw, LV_STATE_CHECKED);
        mode_special_confirm();
        return;
    }

    s_special_mode = want;
    fw_store_set_special(want);
    fw_store_request_scan();
    mode_save_async();
    ESP_LOGI(TAG, "切换升级模式：%s", want ? "特殊版本" : "正常版本");
    /* 升级页两套布局完全不同，走整页重建（异步：不能在事件派发中删对象） */
    lv_async_call(mode_rebuild_async, NULL);
}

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
static lv_obj_t *set_row_h(lv_obj_t *parent, int y, int w, int h, const char *ico,
                            const char *title, const char *value, lv_event_cb_t cb,
                            void *ud, bool chevron, int ico_scale)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 24, y);
    lv_obj_set_size(r, w, h);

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
        /* 箭头用次主文字色而非分隔线色：C_LINE 在白卡片上几乎看不见 */
        lv_obj_t *ar = text(r, ">", UI_F_SMALL, C_TXT2, 0, 0);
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
    return s_pw_modal != NULL || s_cn_mask != NULL || s_disc_addr_modal != NULL ||
           s_upg_modal != NULL || s_fwp_int_modal != NULL;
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

/* 分组标题：Sentence case 小字 + 灰色，尺寸对齐 iOS 的"Known networks"那种分隔条。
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
 * "通用"三行：亮度、语言、固件更新（拉清单/下载新固件/删旧固件，2026-12 搬入）。 */

/* 亮度图标 e698 的字形画幅是 18×18，语言 e654 是 22×22 —— 同字号下看着小一圈。
 * 按 22/18 ≈ 1.22 放大（LVGL 的 scale 以 256 为 1.0）。 */
#define ICO_SCALE_BRIGHT   312
/* 时区 e501 (804×752) 和固件更新 e727 (803×745) 的字形也比语言 e654 (893×893) 小一圈，
 * 按视觉面积等效放大到和语言一致：sqrt(893²/(804×752)) ≈ 1.15 → 294/296。 */
#define ICO_SCALE_TZ       294
#define ICO_SCALE_UPGRADE  296

static void fw_open_cb(lv_event_t *e);    /* 定义在"设置 → 固件更新"那一节 */
static void files_open_cb(lv_event_t *e); /* 定义在"设置 → 文件"那一节 */
static void tz_open_cb(lv_event_t *e);    /* 定义在"设置 → 时区"那一节 */

static void disc_open_cb(lv_event_t *e);

static void build_settings(lv_obj_t *page)
{
    /* 1024×600 版面：内容分成四个分组，整列放进 body 滚动容器里：
     *   通用：亮度 + 语言 + 时区
     *   网络：WiFi + 设备发现
     *   固件：固件更新 + 升级模式（"升级模式"挂在"固件更新"下面，两组
     *         不再放在"通用"分组下）
     *   关于：Automatic Firmware Update Tool
     * 四组内容约 550 px，超过 600-92 的可视区 —— 需要纵向滚动。 */
    const int ROW_H  = 56;
    const int BODY_H = BSP_LCD_V_RES - CONTENT_Y;
    char cur[32];

    /* 返回键/标题在 page 上固定不动，只有下面这层内容区滚动。 */
    lv_obj_t *body = plain(page);
    lv_obj_set_pos(body, 0, CONTENT_Y);
    lv_obj_set_size(body, BSP_LCD_H_RES, BODY_H);
    lv_obj_add_flag(body, LV_OBJ_FLAG_CLICKABLE);   /* 滚动判定要求可点 */
    lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, LV_PART_MAIN);

    int y = 0;

    /* ---- 通用：亮度 + 语言 + 时区（6 + 56×3 + 6 = 180） ---- */
    text(body, i18n_t(SET_GENERAL), UI_F_SMALL, C_SUB, 32, y);
    y += 20;

    lv_obj_t *g = card(body, 20, y, 984, 180, 20);

    snprintf(cur, sizeof(cur), "%d%%", s_bright);
    /* 记下数值 label：在亮度子页拖滑块时直接改这里，返回设置页就是新值 */
    s_set_br_val = set_row_h(g, 6, 936, ROW_H, ICO_BRIGHT, i18n_t(SET_BRIGHTNESS), cur,
                             bright_open_cb, NULL, true, ICO_SCALE_BRIGHT);

    row_sep(g, 6 + ROW_H, 894, 66);        /* 与 iOS 一致：从图标右侧起，不到卡片边 */

    snprintf(cur, sizeof(cur), "%s",
             i18n_t(i18n_lang() == LANG_ZH ? SET_LANG_ZH : SET_LANG_EN));
    set_row_h(g, 6 + ROW_H, 936, ROW_H, ICO_LANG, i18n_t(SET_LANGUAGE), cur,
              lang_open_cb, NULL, true, 0);

    row_sep(g, 6 + 2 * ROW_H, 894, 66);
    s_set_tz_val = set_row_h(g, 6 + 2 * ROW_H, 936, ROW_H, ICO_TZ,
                             i18n_t(SET_TIMEZONE), sys_tz_label(sys_tz_get()),
                             tz_open_cb, NULL, true, ICO_SCALE_TZ);
    y += 180 + 8;

    /* ---- 网络：WiFi + 设备发现两行（6 + 56×2 + 6 = 124） ---- */
    text(body, i18n_t(SET_NETWORK), UI_F_SMALL, C_SUB, 32, y);
    y += 20;

    lv_obj_t *n = card(body, 20, y, 984, 124, 20);
    wifi_short_state(cur, sizeof(cur));
    s_set_wifi_val = set_row_h(n, 6, 936, ROW_H, ICO_WIFI, i18n_t(W_WIFI), cur,
                               wifi_open_cb, NULL, true, 0);
    row_sep(n, 6 + ROW_H, 894, 66);
    /* 右侧显示当前发现方式（mDNS / IP Scan），点进去选方式/自动扫描/立即扫描 */
    s_disc_val = set_row_h(n, 6 + ROW_H, 936, ROW_H, ICO_FIND, i18n_t(SET_DISCOVERY),
                           disc_cfg_mode_str(disc_cfg_mode()),
                           disc_open_cb, NULL, true, 0);
    y += 124 + 8;

    /* ---- 固件：固件更新 + 升级模式 + 文件（6 + 56×3 + 6 = 180） ----
     * 升级模式决定固件源/升级页形态，是"固件更新"的附属开关，跟在其下；
     * "文件"（TF 卡目录浏览器）始终显示，两种模式都能只读查看卡上目录。 */
    text(body, i18n_t(SET_FIRMWARE), UI_F_SMALL, C_SUB, 32, y);
    y += 20;

    const int fw_card_h = 180;
    lv_obj_t *f = card(body, 20, y, 984, fw_card_h, 20);

    /* 固件更新行右侧不显示检查结果：在线清单只在点进子页后才拉。 */
    set_row_h(f, 6, 936, ROW_H, ICO_UPGRADE, i18n_t(SET_FW),
              "", fw_open_cb, NULL, true, ICO_SCALE_UPGRADE);

    row_sep(f, 6 + ROW_H, 894, 66);

    /* 升级模式开关：左图标+标题，右侧当前模式文字 + lv_switch */
    {
        lv_obj_t *r = plain(f);
        lv_obj_set_pos(r, 24, 6 + ROW_H);
        lv_obj_set_size(r, 936, ROW_H);

        lv_obj_t *ic = icon_glyph(r, ICO_DUAL_MODE, C_BLUE, &ui_icon_24);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *t = text(r, i18n_t(SET_UPG_MODE), UI_F_BASE, C_TXT, 0, 0);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 42, 0);

        /* 当前模式做成胶囊标签：普通=浅灰底，特殊=橙底白字（和升级页上的
         * "特殊版本"徽标同一套配色，一眼能看出当前不是正常模式） */
        const char *mt = i18n_t(s_special_mode ? MODE_SPECIAL : MODE_NORMAL);
        lv_obj_t *tag = plain(r);
        lv_obj_set_size(tag, text_w(mt, UI_F_SMALL) + 28, 34);
        lv_obj_align(tag, LV_ALIGN_RIGHT_MID, -88, 0);
        lv_obj_set_style_radius(tag, 17, LV_PART_MAIN);
        lv_obj_set_style_bg_color(tag, lv_color_hex(s_special_mode ? C_ORANGE : 0xF1F1F5),
                                  LV_PART_MAIN);
        lv_obj_set_style_bg_opa(tag, LV_OPA_COVER, LV_PART_MAIN);
        s_set_mode_val = mk_label(tag);
        lv_label_set_text(s_set_mode_val, mt);
        lv_obj_set_style_text_font(s_set_mode_val, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(s_set_mode_val,
                                    lv_color_hex(s_special_mode ? 0xFFFFFF : C_SUB),
                                    LV_PART_MAIN);
        lv_obj_center(s_set_mode_val);

        s_mode_sw = lv_switch_create(r);
        lv_obj_set_size(s_mode_sw, 64, 34);
        lv_obj_align(s_mode_sw, LV_ALIGN_RIGHT_MID, -8, 0);
        lv_obj_set_style_bg_color(s_mode_sw, lv_color_hex(0xD5D5DE), LV_PART_MAIN);
        /* 特殊模式用橙色（不是绿色）：它是"调试/非标"状态，不该看着像普通开启 */
        lv_obj_set_style_bg_color(s_mode_sw, lv_color_hex(C_ORANGE),
                                  LV_PART_INDICATOR | LV_STATE_CHECKED);
        lv_obj_set_style_bg_opa(s_mode_sw, LV_OPA_COVER, LV_PART_MAIN);
        if (s_special_mode) {
            lv_obj_add_state(s_mode_sw, LV_STATE_CHECKED);
        }
        lv_obj_add_event_cb(s_mode_sw, mode_switch_cb, LV_EVENT_VALUE_CHANGED, NULL);
    }

    /* 第三行"文件"：只读浏览 TF 卡目录树，两种模式都常驻显示 */
    row_sep(f, 6 + 2 * ROW_H, 894, 66);
    set_row_h(f, 6 + 2 * ROW_H, 936, ROW_H, ICO_FILE, i18n_t(SET_FILES), "",
              files_open_cb, NULL, true, 0);
    y += fw_card_h + 8;

    /* ---- 关于 ---- */
    text(body, i18n_t(SET_ABOUT), UI_F_SMALL, C_SUB, 32, y);
    y += 20;

    /* 名字很长（Automatic Firmware Update Tool），但一行放得下：名字 BASE 22 px
     * 约 330 px，版本只有 6 个字符，右边对齐在箭头左侧就够，不必再分两行。
     * 高度用 56 —— 和上面几行的紧凑行高一致，名字在行内垂直居中。 */
    lv_obj_t *a = card(body, 20, y, 984, 56, 20);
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

    lv_obj_t *ar = text(a, ">", UI_F_SMALL, C_TXT2, 0, 0);
    lv_obj_align(ar, LV_ALIGN_RIGHT_MID, -24, 0);
    y += 56;

    /* 底部留白 + 兜底：内容再短也放一个不可见的占位把可滚区域撑到视口
     * 之外 24 px —— 保证"下面已经没有内容"时页面仍然可以拖动（弹性
     * 回弹），不会出现整页滑不动的死手感。 */
    int tail_y = y + 16;
    if (tail_y <= BODY_H) {
        tail_y = BODY_H + 24;
    }
    lv_obj_t *tail = plain(body);
    lv_obj_set_pos(tail, 0, tail_y - 1);
    lv_obj_set_size(tail, 1, 1);
}

/* 语言子页：单列宽卡，两行选项 */
static void build_lang(lv_obj_t *page)
{
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 176, 20);

    lang_row(c, 24, 936, ICO_LANG_ZH, SET_LANG_ZH, LANG_ZH);
    row_sep(c, 88, 894, 66);       /* 分隔线从图标右侧起，止于行右端 */
    lang_row(c, 92, 936, ICO_LANG_EN, SET_LANG_EN, LANG_EN);
}

/* ---------------- 设置 → 时区 ----------------
 * 时区表 35 项，一屏放不下：用可滚动的 body + 一张长卡，按 64 px 一行排。
 * 选中态和语言子页一致（实心蓝点 + 蓝字），点选即时生效并写回 RTC/NVS。 */

static void tz_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_TZ, true);
}

/* 切换后：更新子页所有行的选中态 + 设置页右侧取值，不重建整页。
 * user_data 传新索引；行对象用 s_tz_row[] 直接索引。 */
static lv_obj_t *s_tz_dot[40];
static lv_obj_t *s_tz_text[40];
static lv_obj_t *s_tz_sub[40];

/* 右侧标注文本：只显示地区名（中/英按界面语言），不再拼 IANA 名
 * ——右侧空间有限，IANA 名常被省略号截掉，反而挤掉地区名。
 * 没有地区名的条目（UTC-12、UTC-2）留空。 */
static void tz_sub_text(int idx, char *out, size_t cap)
{
    const bool zh = (i18n_lang() == LANG_ZH);
    const char *rg = zh ? sys_tz_region(idx) : sys_tz_region_en(idx);

    snprintf(out, cap, "%s", rg != NULL ? rg : "");
}

static void tz_apply_async(void *arg)
{
    const int idx = (int)(intptr_t)arg;
    sys_tz_set(idx);

    for (int i = 0; i < sys_tz_count() && i < 40; i++) {
        const bool sel = (i == idx);
        if (s_tz_dot[i] != NULL) {
            lv_obj_set_style_bg_color(s_tz_dot[i], lv_color_hex(sel ? C_BLUE : C_CARD),
                                      LV_PART_MAIN);
            lv_obj_set_style_border_color(s_tz_dot[i], lv_color_hex(sel ? C_BLUE : C_LINE),
                                          LV_PART_MAIN);
        }
        if (s_tz_text[i] != NULL) {
            lv_obj_set_style_text_color(s_tz_text[i], lv_color_hex(sel ? C_BLUE : C_TXT),
                                        LV_PART_MAIN);
        }
        if (s_tz_sub[i] != NULL) {
            lv_obj_set_style_text_color(s_tz_sub[i], lv_color_hex(sel ? C_BLUE : C_SUB),
                                        LV_PART_MAIN);
        }
    }
    if (s_set_tz_val != NULL) {
        lv_label_set_text(s_set_tz_val, sys_tz_label(idx));
    }
}

static void tz_pick_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx < 0 || idx >= sys_tz_count() || idx == sys_tz_get()) {
        return;
    }
    /* sys_tz_set 里有 I2C 写（RTC），挪到 async 里跑，别堵在 LVGL 事件回调。 */
    lv_async_call(tz_apply_async, (void *)(intptr_t)idx);
}

static void build_tz(lv_obj_t *page)
{
    /* 顶部说明 */
    lv_obj_t *hint = text(page, i18n_t(TZ_HINT), UI_F_SMALL, C_SUB, 24, CONTENT_Y + 8);
    lv_obj_set_width(hint, 976);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_CLIP);

    /* 可滚动内容区 */
    lv_obj_t *body = plain(page);
    lv_obj_set_pos(body, 0, CONTENT_Y + 42);
    lv_obj_set_size(body, BSP_LCD_H_RES, BSP_LCD_V_RES - CONTENT_Y - 42);
    lv_obj_add_flag(body, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, LV_PART_MAIN);

    const int n = sys_tz_count();
    const int RH = 72;               /* 单行：左 UTC 名 + 右侧地区/IANA 标注 */
    lv_obj_t *c = card(body, 20, 0, 984, 12 + n * RH, 20);

    const int cur = sys_tz_get();
    for (int i = 0; i < n; i++) {
        const bool sel = (i == cur);
        lv_obj_t *r = plain(c);
        lv_obj_set_pos(r, 4, 6 + i * RH);
        lv_obj_set_size(r, 928, RH);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, tz_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);

        /* 左侧：显示名 "UTC+8"（垂直居中，宽 152 足够放 "UTC+10:30"） */
        lv_obj_t *t = text(r, sys_tz_label(i), UI_F_BASE, sel ? C_BLUE : C_TXT, 24, 0);
        lv_obj_set_width(t, 152);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 24, 0);
        lv_label_set_long_mode(t, LV_LABEL_LONG_CLIP);
        s_tz_text[i] = t;

        /* 右侧：地区标注 · IANA 名（与 UTC 名同一行，长文本省略号） */
        char sub[160];
        tz_sub_text(i, sub, sizeof(sub));
        lv_obj_t *sub_lbl = text(r, sub, UI_F_SMALL, sel ? C_BLUE : C_SUB, 192, 0);
        lv_obj_set_width(sub_lbl, 680);
        lv_obj_align(sub_lbl, LV_ALIGN_LEFT_MID, 192, 0);
        lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
        s_tz_sub[i] = sub_lbl;

        /* 最右：选中实心蓝点 / 未选中空心灰圈（垂直居中） */
        lv_obj_t *dot = plain(r);
        lv_obj_set_size(dot, 22, 22);
        lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -16, 0);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
        lv_obj_set_style_bg_color(dot, lv_color_hex(sel ? C_BLUE : C_CARD), LV_PART_MAIN);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_border_width(dot, 2, LV_PART_MAIN);
        lv_obj_set_style_border_color(dot, lv_color_hex(sel ? C_BLUE : C_LINE), LV_PART_MAIN);
        s_tz_dot[i] = dot;

        if (i < n - 1) {
            row_sep(r, RH - 1, 880, 24);
        }
    }
}

/* ---------------- 设置 → 设备发现 ---------------- */

static void disc_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_DISC, true);
}

/* 配置 IP Scan 的网卡形态：有 DHCP 地址时保持 DHCP Client（按本机网段扫描），
 * 没有 DHCP 地址时才按设置里的 IP Scan 地址进入静态地址 + DHCP Server。
 * 地址为空或非法时退回内置默认 192.168.1.100。 */
static bool disc_ipscan_apply_addr(void)
{
    if (net_eth_has_dhcp_ip()) {
        /* 路由器网络：IP Scan 只按当前 DHCP 网段扫描，不能停 DHCP Client /
         * 起 DHCP Server，否则工具自己会从路由器网段掉线。 */
        if (net_eth_ipscan_active()) {
            (void)net_eth_ipscan_leave();
        }
        return true;
    }

    uint32_t ip_h = 0;
    const char *addr = disc_cfg_ipscan_addr();
    if (addr[0] == '\0' || !disc_cfg_ipv4_parse(addr, &ip_h)) {
        if (!disc_cfg_ipv4_parse(DISC_IPSCAN_ADDR_DEFAULT, &ip_h)) {
            return false;
        }
    }
    const esp_err_t err = net_eth_ipscan_enter(ip_h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "进入 IP Scan 失败：%s", esp_err_to_name(err));
        return false;
    }
    return true;
}

/* 应用发现方式/地址改动（独立任务）：
 * 切模式时要停/启 DHCP Client、设静态 IP、起停 DHCP Server，这些都走 lwIP
 * 线程且可能阻塞；地址保存也一样。不能压着 LVGL 任务做，否则界面卡住、
 * 且扫描请求可能赶在网络配置完成之前。任务里统一按"先配网卡 → 落盘 →
 * 清缓存并重扫"的顺序做，切换后不再需要重启工具。 */
static void disc_apply_task(void *arg)
{
    (void)arg;

    if (disc_cfg_mode() == DISC_MODE_IP_SCAN) {
        (void)disc_ipscan_apply_addr();
    } else {
        (void)net_eth_ipscan_leave();
    }
    (void)disc_cfg_save();
    dev_rest_on_mode_change();
    vTaskDelete(NULL);
}

static void disc_apply_async(const char *why)
{
    if (xTaskCreate(disc_apply_task, "disc_apply", 5120, NULL,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建设备发现应用任务失败（%s）", why);
    }
}

/* ---- IP Scan 地址输入浮层 ----
 * 像路由器 LAN 设置那样拆成 4 段（点号分隔），每段 0–255；
 * 默认值来自 disc_cfg（未配置时 192.168.1.100），按该地址所在 /24 扫描。
 * 挂在 lv_layer_top() 上，键盘/浮层都随 modal 一起删。 */
static void disc_addr_close(void)
{
    if (s_disc_addr_modal != NULL) {
        lv_obj_delete(s_disc_addr_modal);
        s_disc_addr_modal = NULL;
        for (int i = 0; i < 4; i++) {
            s_disc_addr_ta[i] = NULL;
        }
        s_disc_addr_kb   = NULL;
        s_disc_addr_err  = NULL;
        s_disc_addr_fill = false;
    }
}

static void disc_addr_cancel_cb(lv_event_t *e)
{
    (void)e;
    disc_addr_close();
}

static const char *disc_addr_part_txt(int i)
{
    if (i < 0 || i >= 4 || s_disc_addr_ta[i] == NULL) {
        return "";
    }
    const char *t = lv_textarea_get_text(s_disc_addr_ta[i]);
    return (t != NULL) ? t : "";
}

static void disc_addr_save_cb(lv_event_t *e)
{
    (void)e;
    if (s_disc_addr_ta[0] == NULL) {
        return;
    }

    char ip[20];
    snprintf(ip, sizeof(ip), "%s.%s.%s.%s",
             disc_addr_part_txt(0), disc_addr_part_txt(1),
             disc_addr_part_txt(2), disc_addr_part_txt(3));

    uint32_t ip_h = 0;
    if (!disc_cfg_ipv4_parse(ip, &ip_h)) {
        if (s_disc_addr_err != NULL) {
            set_txt(s_disc_addr_err, i18n_t(DISC_ADDR_BAD));
        }
        return;
    }

    disc_cfg_set_ipscan_addr_mem(ip);
    /* 落盘 + 按当前模式重配网卡（IP Scan 静态模式下地址变了立刻重配）+ 重扫，
     * 统一在独立任务里做，不阻塞 LVGL 任务。 */
    disc_apply_async("地址变更");
    disc_addr_close();
}

static void disc_addr_kb_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        disc_addr_save_cb(e);
    } else if (code == LV_EVENT_CANCEL) {
        disc_addr_close();
    }
}

static void disc_addr_ta_cb(lv_event_t *e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    lv_obj_t *ta = lv_event_get_target(e);
    if (s_disc_addr_kb == NULL) {
        return;
    }

    int idx = -1;
    for (int i = 0; i < 4; i++) {
        if (s_disc_addr_ta[i] == ta) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        return;
    }

    if (code == LV_EVENT_CLICKED || code == LV_EVENT_FOCUSED) {
        lv_keyboard_set_textarea(s_disc_addr_kb, ta);
        lv_obj_remove_flag(s_disc_addr_kb, LV_OBJ_FLAG_HIDDEN);
    } else if (code == LV_EVENT_VALUE_CHANGED && !s_disc_addr_fill) {
        /* 像路由器输入框一样：某段填满 3 位就自动跳到下一段 */
        const char *t = lv_textarea_get_text(ta);
        if (t != NULL && strlen(t) >= 3 && idx < 3) {
            lv_keyboard_set_textarea(s_disc_addr_kb, s_disc_addr_ta[idx + 1]);
        }
    }
}

/* 把当前地址（非法/空则用默认）拆成 4 段填进输入框 */
static void disc_addr_fill(const char *ip)
{
    int part[4] = { 192, 168, 1, 100 };
    uint32_t h = 0;
    if (ip != NULL && disc_cfg_ipv4_parse(ip, &h)) {
        part[0] = (int)((h >> 24) & 0xFFu);
        part[1] = (int)((h >> 16) & 0xFFu);
        part[2] = (int)((h >> 8) & 0xFFu);
        part[3] = (int)(h & 0xFFu);
    }

    s_disc_addr_fill = true;
    for (int i = 0; i < 4; i++) {
        if (s_disc_addr_ta[i] != NULL) {
            char b[4];
            snprintf(b, sizeof(b), "%d", part[i]);
            lv_textarea_set_text(s_disc_addr_ta[i], b);
        }
    }
    s_disc_addr_fill = false;
}

static void disc_addr_open_cb(lv_event_t *e)
{
    (void)e;
    if (s_disc_addr_modal != NULL) {
        disc_addr_close();
    }

    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_disc_addr_modal = modal;

    /* 卡片 224 高 + 键盘 300 高：40 + 224 + 12 + 300 = 576 < 600 */
    lv_obj_t *c = card(modal, 32, 40, 960, 224, 24);

    text(c, i18n_t(DISC_ADDR_LBL), UI_F_BASE, C_TXT, 28, 14);

    lv_obj_t *tip = mk_label(c);
    lv_label_set_text(tip, i18n_t(DISC_ADDR_TIP));
    lv_obj_set_style_text_font(tip, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(tip, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_width(tip, 900);
    lv_label_set_long_mode(tip, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(tip, 28, 50);

    /* 4 段输入框：116×60，间隔 40 放 "."，x = 28 / 184 / 340 / 496 */
    for (int i = 0; i < 4; i++) {
        if (i > 0) {
            text(c, ".", UI_F_BASE, C_TXT, 28 + i * 156 - 26, 108);
        }
        lv_obj_t *ta = lv_textarea_create(c);
        lv_obj_set_pos(ta, 28 + i * 156, 92);
        lv_obj_set_size(ta, 116, 60);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_max_length(ta, 3);
        lv_textarea_set_accepted_chars(ta, "0123456789");
        lv_obj_set_style_text_font(ta, UI_F_BASE, LV_PART_MAIN);
        lv_obj_set_style_text_align(ta, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
        lv_obj_set_style_bg_color(ta, lv_color_hex(0xF4F4F8), LV_PART_MAIN);
        lv_obj_set_style_border_color(ta, lv_color_hex(C_BLUE), LV_STATE_FOCUSED);
        lv_obj_set_style_border_width(ta, 2, LV_STATE_FOCUSED);
        lv_obj_set_style_radius(ta, 12, LV_PART_MAIN);
        s_disc_addr_ta[i] = ta;
    }
    disc_addr_fill(disc_cfg_ipscan_addr());

    pw_button(c, 688, 90, 108, 64, i18n_t(W_CANCEL), C_CARD, C_BLUE, disc_addr_cancel_cb);
    pw_button(c, 808, 90, 124, 64, i18n_t(DISC_SAVE), C_BLUE, 0xFFFFFF, disc_addr_save_cb);

    s_disc_addr_err = text(c, "", UI_F_SMALL, C_RED, 28, 168);
    lv_obj_set_width(s_disc_addr_err, 900);
    lv_label_set_long_mode(s_disc_addr_err, LV_LABEL_LONG_CLIP);

    lv_obj_t *kb = lv_keyboard_create(modal);
    lv_obj_set_size(kb, 960, 300);
    lv_obj_align(kb, LV_ALIGN_DEFAULT, 32, 276);
    lv_keyboard_set_mode(kb, LV_KEYBOARD_MODE_NUMBER);
    lv_keyboard_set_textarea(kb, s_disc_addr_ta[0]);
    lv_obj_remove_flag(kb, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_to_index(kb, -1);
    s_disc_addr_kb = kb;

    lv_obj_add_event_cb(kb, disc_addr_kb_cb, LV_EVENT_READY, NULL);
    lv_obj_add_event_cb(kb, disc_addr_kb_cb, LV_EVENT_CANCEL, NULL);

    lv_obj_set_style_bg_color(kb, lv_color_hex(C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(kb, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(kb, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(kb, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_set_style_radius(kb, 18, LV_PART_MAIN);

    for (int i = 0; i < 4; i++) {
        lv_obj_add_event_cb(s_disc_addr_ta[i], disc_addr_ta_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_add_event_cb(s_disc_addr_ta[i], disc_addr_ta_cb, LV_EVENT_FOCUSED, NULL);
        lv_obj_add_event_cb(s_disc_addr_ta[i], disc_addr_ta_cb, LV_EVENT_VALUE_CHANGED, NULL);
    }
}

static void disc_mode_pick_cb(lv_event_t *e);

/* 单选行：选中 = 实心蓝点 + 蓝字，未选中 = 空心灰圈 + 黑字 */
static lv_obj_t *disc_radio_row(lv_obj_t *parent, int y, int w, const char *ico,
                                i18n_str_t label, disc_mode_t mode,
                                lv_obj_t **dot_out, lv_obj_t **ico_out)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 24, y);
    lv_obj_set_size(r, w, 64);
    lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(r, disc_mode_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)mode);
    lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);

    lv_obj_t *ic = icon_glyph(r, ico, C_BLUE, &ui_icon_24);
    lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *t = text(r, i18n_t(label), UI_F_BASE, C_TXT, 0, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 42, 0);

    lv_obj_t *dot = plain(r);
    lv_obj_set_size(dot, 22, 22);
    lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -4, 0);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, LV_PART_MAIN);
    lv_obj_set_style_bg_color(dot, lv_color_hex(C_CARD), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_border_width(dot, 2, LV_PART_MAIN);
    lv_obj_set_style_border_color(dot, lv_color_hex(C_LINE), LV_PART_MAIN);

    if (dot_out != NULL) {
        *dot_out = dot;
    }
    if (ico_out != NULL) {
        *ico_out = ic;
    }
    return t;
}

/* 模式单选：立刻切内存值并落盘，网卡形态切换/重扫交给独立任务
 * （IP Scan 任何时候都可以选：有 DHCP 地址只换扫描方式；无 DHCP 地址进入
 *  静态地址 + DHCP Server）。 */
static void disc_mode_pick_cb(lv_event_t *e)
{
    const disc_mode_t want = (disc_mode_t)(intptr_t)lv_event_get_user_data(e);
    if (want == disc_cfg_mode()) {
        return;
    }
    disc_cfg_set_mode_mem(want);
    disc_apply_async("模式切换");
}

/* mDNS 子行"DHCP 地址"：本机被路由器 DHCP 分配到的实际 IPv4（以太网优先，其次 WiFi STA）。
 * 还没拿到地址时显示"未分配"。只读展示，与 IP Scan 的静态主机地址无关。 */
static void disc_lan_addr_str(char *out, size_t cap)
{
    esp_netif_ip_info_t info;
    if (net_eth_get_ip_info(&info) || net_wifi_get_ip_info(&info)) {
        snprintf(out, cap, IPSTR, IP2STR(&info.ip));
        return;
    }
    snprintf(out, cap, "%s", i18n_t(DISC_ADDR_NONE));
}

/**
 * 刷新设置页"设备发现"行与子页。
 * refresh_cb 每 400 ms 调一次：文本走 set_txt（自带 strcmp 判重），圆点样式
 * 只在模式变化时改，稳态下不触发重绘。
 */
static void disc_refresh_ui(void)
{
    const disc_mode_t mode = disc_cfg_mode();

    if (s_disc_val != NULL) {
        set_txt(s_disc_val, disc_cfg_mode_str(mode));
    }
    if (s_disc_mdns_addr_val != NULL) {
        /* mDNS 下方"DHCP 地址"：本机从路由器拿到的实际地址（只读，未拿到显示"未分配"） */
        char ab[24];
        disc_lan_addr_str(ab, sizeof(ab));
        set_txt(s_disc_mdns_addr_val, ab);
    }
    if (s_disc_addr_val != NULL) {
        /* IP Scan 下方"DHCP 主机地址"：本机作 DHCP 主机/静态 IP 用的配置地址 */
        const char *addr = disc_cfg_ipscan_addr();
        set_txt(s_disc_addr_val, addr[0] ? addr : DISC_IPSCAN_ADDR_DEFAULT);
    }

    /* 单选圆点样式只在模式变化时改（稳态不触发重绘）；
     * 地址行始终显示，卡片高度/下方两张卡的位置固定，不再随模式伸缩。 */
    if (s_disc_drawn_mode != (int)mode) {
        s_disc_drawn_mode = (int)mode;

        const bool sel_mdns = (mode == DISC_MODE_MDNS);
        const bool sel_ip   = (mode == DISC_MODE_IP_SCAN);

        if (s_disc_dot_mdns != NULL) {
            lv_obj_set_style_bg_color(s_disc_dot_mdns, lv_color_hex(sel_mdns ? C_BLUE : C_CARD), LV_PART_MAIN);
            lv_obj_set_style_border_color(s_disc_dot_mdns, lv_color_hex(sel_mdns ? C_BLUE : C_LINE), LV_PART_MAIN);
        }
        if (s_disc_lbl_mdns != NULL) {
            lv_obj_set_style_text_color(s_disc_lbl_mdns, lv_color_hex(sel_mdns ? C_BLUE : C_TXT), LV_PART_MAIN);
        }
        if (s_disc_dot_ip != NULL) {
            lv_obj_set_style_bg_color(s_disc_dot_ip, lv_color_hex(sel_ip ? C_BLUE : C_CARD), LV_PART_MAIN);
            lv_obj_set_style_border_color(s_disc_dot_ip,
                                          lv_color_hex(sel_ip ? C_BLUE : C_LINE),
                                          LV_PART_MAIN);
        }
        if (s_disc_lbl_ip != NULL) {
            lv_obj_set_style_text_color(s_disc_lbl_ip,
                                        lv_color_hex(sel_ip ? C_BLUE : C_TXT), LV_PART_MAIN);
        }
        if (s_disc_ic_ip != NULL) {
            lv_obj_set_style_text_color(s_disc_ic_ip, lv_color_hex(C_BLUE), LV_PART_MAIN);
        }
    }

    dev_rest_status_t st;
    dev_rest_get_status(&st);

    if (s_disc_status != NULL) {
        char sb[64];
        if (mode == DISC_MODE_IP_SCAN && !net_eth_ip_ready()) {
            snprintf(sb, sizeof(sb), "%s", i18n_t(DISC_WAIT_LINK));
        } else if (!net_iface_discovery_ready() || st.no_ip) {
            snprintf(sb, sizeof(sb), "%s", i18n_t(DISC_NO_IP));
        } else if (st.scanning) {
            snprintf(sb, sizeof(sb), "%s", i18n_t(DISC_SCANNING));
        } else if (!st.scanned) {
            snprintf(sb, sizeof(sb), "%s", i18n_t(DISC_NOT_SCANNED));
        } else if (st.last_mode == DISC_MODE_MDNS && !st.answered) {
            snprintf(sb, sizeof(sb), "%s", i18n_t(DISC_NO_ANSWER));
        } else {
            snprintf(sb, sizeof(sb), i18n_t(DISC_FOUND_FMT), st.last_found);
        }
        set_txt(s_disc_status, sb);
    }

    if (s_disc_hint != NULL) {
        set_txt(s_disc_hint, i18n_t(mode == DISC_MODE_IP_SCAN ? DISC_HINT_IPSCAN : DISC_HINT_MDNS));
    }
}

/* 发现方式下方的地址子行（缩进 x=42，小字、无图标）：
 *   - editable=true：IP Scan 子行，可点击弹出 IPv4 输入框修改配置地址；
 *   - editable=false：mDNS 子行，只读显示本机从路由器分配到的地址，无箭头、不可点。 */
static lv_obj_t *disc_addr_subrow(lv_obj_t *parent, int y, const char *label,
                                  bool editable, lv_obj_t **val_out)
{
    lv_obj_t *r = plain(parent);
    lv_obj_set_pos(r, 42, y);
    lv_obj_set_size(r, 894, 44);

    if (editable) {
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, disc_addr_open_cb, LV_EVENT_CLICKED, NULL);
        lv_obj_set_style_radius(r, 12, LV_STATE_PRESSED);
        lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, LV_STATE_PRESSED);
    }

    lv_obj_t *t = text(r, label, UI_F_SMALL, C_SUB, 0, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *ar = NULL;
    int shift = -4;
    if (editable) {
        ar = text(r, ">", UI_F_SMALL, C_TXT2, 0, 0);
        lv_obj_align(ar, LV_ALIGN_RIGHT_MID, -4, 0);
        shift = -24;
    }

    lv_obj_t *v = text(r, DISC_IPSCAN_ADDR_DEFAULT, UI_F_SMALL,
                       editable ? C_BLUE : C_TXT, 0, 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, shift, 0);
    if (val_out != NULL) {
        *val_out = v;
    }
    return r;
}

static void build_disc(lv_obj_t *page)
{
    /* ---- 发现方式卡：mDNS + 其下方的 DHCP 地址（路由器分配，只读）
     *                  IP Scan + 其下方的 DHCP 主机地址（可编辑） ---- */
    text(page, i18n_t(DISC_SEC_MODE), UI_F_SMALL, C_SUB, 32, CONTENT_Y);

    int y = CONTENT_Y + 24;
    lv_obj_t *c = card(page, 20, y, 984, 224, 20);

    s_disc_lbl_mdns = disc_radio_row(c, 4, 936, ICO_MDNS, DISC_LBL_MDNS,
                                     DISC_MODE_MDNS, &s_disc_dot_mdns, NULL);
    (void)disc_addr_subrow(c, 64, i18n_t(DISC_MDNS_ADDR_LBL), false, &s_disc_mdns_addr_val);
    row_sep(c, 111, 894, 66);
    s_disc_lbl_ip = disc_radio_row(c, 112, 936, ICO_DHCP, DISC_LBL_IPSCAN,
                                   DISC_MODE_IP_SCAN, &s_disc_dot_ip, &s_disc_ic_ip);
    (void)disc_addr_subrow(c, 172, i18n_t(DISC_ADDR_LBL), true, &s_disc_addr_val);
    y += 224 + 14;

    /* 自动扫描常开，设置页不再给开关（原"自动扫描"卡已去掉）。 */

    /* ---- 发现状态 + 分点说明（多行小字） ---- */
    lv_obj_t *h = card(page, 20, y, 984, 140, 16);
    s_disc_status = mk_label(h);
    lv_label_set_text(s_disc_status, "");
    lv_obj_set_style_text_font(s_disc_status, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_disc_status, lv_color_hex(C_TXT), LV_PART_MAIN);
    lv_obj_set_width(s_disc_status, 936);
    lv_label_set_long_mode(s_disc_status, LV_LABEL_LONG_CLIP);
    lv_obj_set_pos(s_disc_status, 24, 12);

    s_disc_hint = mk_label(h);
    lv_label_set_text(s_disc_hint, "");
    lv_obj_set_style_text_font(s_disc_hint, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_disc_hint, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_width(s_disc_hint, 936);
    lv_label_set_long_mode(s_disc_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_pos(s_disc_hint, 24, 40);

    /* 画布是新的：圆点/文字样式要重刷一次（s_disc_drawn_mode 在 rebuild 里复位） */
    disc_refresh_ui();
}

/* ---------------- 设置 → 文件（TF 卡目录浏览器） ----------------
 *
 * 设置页"文件"行常驻，正常/特殊两种模式都可进入。只读浏览 TF 卡目录树：
 * 从 /sdcard 起，目录行带 iconfont 下拉箭头（收起 ▶ ICO_CARET_RIGHT /
 * 展开 ▼ ICO_CARET_DOWN），点一下在下方缩进列出子项，再点收起；文件行只读
 * 不操作（绝不改动卡上文件）。现场用来确认卡上固件摆在哪个目录、文件名对不对。
 * FAT 系统目录（System Volume Information 等）自动过滤不显示。
 *
 * 目录遍历（opendir/readdir/stat）不进 LVGL 任务：起一次性后台任务扫目标层，
 * 结果先落全局 tmp[] 再插入扁平化的可见树 ent[]（按 depth 缩进），置 generation；
 * UI 在 refresh_cb 里按代次重建列表。扫描期间 busy 挡住重复点击，避免竞态写缓存。 */
#define FL_PATH_MAX    176
#define FL_NAME_MAX    60
/* 树形展开后可见行上限（含各层目录/文件）。40 足够固件目录场景；
 * 每行预建 3 个 LVGL 对象（容器+label+分隔线），常驻对象是内部 RAM 大头。 */
#define FL_ENTRY_MAX   40
#define FL_MAX_DEPTH   10       /* 展开深度上限（反推路径用，chain 仅 40 B 栈） */
/* 扫描任务栈：不在栈上放 entry 数组，直接复用全局 s_fl.tmp/ent。
 * 5120 = 与 sd_card 任务同档，覆盖 FATFS opendir/readdir/stat + qsort。 */
#define FL_SCAN_STACK  5120

typedef struct {
    char     name[FL_NAME_MAX];  /* basename */
    bool     is_dir;
    uint32_t size;               /* 文件字节数，目录为 0 */
    uint8_t  depth;              /* 缩进层级：0 = 卡根 */
    bool     expanded;           /* 目录：子项是否已展开显示 */
} fl_entry_t;

/* 一次扫描的请求参数（放全局，任务与 UI 交棒用，不进栈） */
typedef struct {
    char    dir[FL_PATH_MAX];    /* 要扫描的目录 */
    uint8_t depth;               /* 子项插入的层级 */
    int     insert;              /* 插入 ent[] 的位置；<0 = 清空重扫（卡根） */
    int     parent;              /* 展开来源行（-1 = 无），失败时复位 expanded */
} fl_scan_req_t;

typedef struct {
    fl_entry_t ent[FL_ENTRY_MAX];   /* 扁平化的展开树（可见行，顺序即显示顺序） */
    fl_entry_t tmp[FL_ENTRY_MAX];   /* 扫描临时缓冲，扫完再插入，避免栈上大数组 */
    int     n;                   /* ent[] 有效行数 */
    uint32_t gen;                /* 扫描完成代次，UI 据此重建 */
    bool    busy;                /* 扫描任务在跑（期间忽略新点击） */
    bool    pending_root;        /* 进页面时任务忙：结束后自动重扫卡根 */
    int      err_key;            /* 非 0 = i18n 错误文案 key */
    fl_scan_req_t req;           /* 本次扫描参数 */
} fl_state_t;

/* 文件列表展开树（22.8 KB）：只在 UI / 扫描任务上下文访问，放 PSRAM 省内部 RAM */
EXT_RAM_BSS_ATTR static fl_state_t s_fl = {
    .n = 0, .gen = 0, .busy = false, .pending_root = false, .err_key = 0,
};

/* 页面控件：列表行预建 FL_ENTRY_MAX 个，按 n 显隐（树形展开，无 ".." 首行） */
static lv_obj_t *s_fl_path_lbl = NULL;
static lv_obj_t *s_fl_status   = NULL;
static lv_obj_t *s_fl_list     = NULL;
static lv_obj_t *s_fl_row[FL_ENTRY_MAX] = {NULL};
static uint32_t  s_fl_drawn_gen = 0;   /* 已绘制代次判重 */
/* 列表行字体 + iconfont fallback：目录行内嵌 e60c/e60d 箭头字形，
 * 不额外预建 40 个图标对象。语言切换会整页重建，进 build_files 时重取一次。 */
static lv_font_t s_fl_font;

static void fl_scan_task(void *arg);

/* 起扫描任务：参数已在 s_fl.req 里设好。扫描中忽略新点击，避免两任务同时写缓冲 */
static void fl_start_scan(void)
{
    if (s_fl.busy) {
        return;
    }
    s_fl.busy = true;
    if (xTaskCreate(fl_scan_task, "fl_scan", FL_SCAN_STACK, NULL,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        s_fl.busy = false;
        if (s_fl.req.parent >= 0 && s_fl.req.parent < s_fl.n) {
            s_fl.ent[s_fl.req.parent].expanded = false;
            s_fl.gen++;              /* 复位箭头也要重绘 */
        }
        ESP_LOGW(TAG, "文件浏览扫描任务起不来");
    }
}

/* 从卡根重扫（进页面/刷新）：清空整棵树 */
static void fl_request_root_scan(void)
{
    snprintf(s_fl.req.dir, sizeof(s_fl.req.dir), "%s", BSP_SD_MOUNT_POINT);
    s_fl.req.depth  = 0;
    s_fl.req.insert = -1;     /* <0 = 清空重扫 */
    s_fl.req.parent = -1;
    fl_start_scan();
}

/* 扫描任务统一收尾：释放 busy，若期间用户又进了页面则补一次卡根重扫 */
static void fl_scan_done(void)
{
    s_fl.busy = false;
    if (s_fl.pending_root) {
        s_fl.pending_root = false;
        s_fl.n = 0;
        fl_request_root_scan();
    }
}

/* 大小写不敏感比较（过滤 FAT 系统目录，不依赖 strings.h） */
static bool fl_name_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (char)(ca + 32);
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (char)(cb + 32);
        }
        if (ca != cb) {
            return false;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* 过滤 FAT 系统噪声：Windows 的 System Volume Information、隐藏文件、lost+found */
static bool fl_skip_name(const char *name)
{
    if (name[0] == '.') {
        return true;
    }
    if (fl_name_eq_ci(name, "System Volume Information")) {
        return true;
    }
    if (fl_name_eq_ci(name, "lost+found")) {
        return true;
    }
    return false;
}

/* 目录在前、同类按名字升序：和 iOS 文件 App 一致的观感 */
static int fl_entry_cmp(const void *a, const void *b)
{
    const fl_entry_t *ea = (const fl_entry_t *)a;
    const fl_entry_t *eb = (const fl_entry_t *)b;
    if (ea->is_dir != eb->is_dir) {
        return ea->is_dir ? -1 : 1;
    }
    return strcmp(ea->name, eb->name);
}

/* 后台扫描：opendir 一层（不递归），stat 区分目录/文件。
 * 根模式：结果覆盖 ent[]；展开模式：结果插入到 ent[insert] 之后。 */
static void fl_scan_task(void *arg)
{
    (void)arg;
    const bool root = (s_fl.req.insert < 0);

    /* 没插卡就报"未检测到" */
    if (!bsp_sdcard_mounted() && bsp_sdcard_mount_now() != ESP_OK) {
        if (root) {
            s_fl.n = 0;
        }
        s_fl.err_key = FL_NO_SD;
        s_fl.gen++;
        fl_scan_done();
        vTaskDelete(NULL);
        return;
    }

    DIR *d = opendir(s_fl.req.dir);
    if (d == NULL) {
        if (root) {
            s_fl.n = 0;
        } else if (s_fl.req.parent >= 0 && s_fl.req.parent < s_fl.n) {
            s_fl.ent[s_fl.req.parent].expanded = false;   /* 展开失败复位 */
        }
        s_fl.err_key = root ? FL_EMPTY : 0;
        s_fl.gen++;
        fl_scan_done();
        vTaskDelete(NULL);
        return;
    }

    /* 不在栈上开 entry 数组：先扫进全局 tmp[]，扫完再插入 ent[]，
     * 避免此前 tmp[96] 撑爆 6 KB 栈的崩溃。 */
    int k = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && k < FL_ENTRY_MAX) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
            continue;
        }
        if (fl_skip_name(de->d_name)) {
            continue;        /* 过滤 System Volume Information / 隐藏文件 */
        }
        char full[FL_PATH_MAX + FL_NAME_MAX];
        int m = snprintf(full, sizeof(full), "%s/%s", s_fl.req.dir, de->d_name);
        if (m < 0 || m >= (int)sizeof(full)) {
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0) {
            continue;   /* 文件刚被拔走/读不到，跳过 */
        }
        fl_entry_t *e = &s_fl.tmp[k];
        memset(e, 0, sizeof(*e));
        /* de->d_name 是 256 B 的 NAME_MAX，用运行时精度限定到 60，避免
         * -Werror=format-truncation；超长名字（FATFS 上极罕见）截尾显示 */
        snprintf(e->name, sizeof(e->name), "%.*s",
                 (int)sizeof(e->name) - 1, de->d_name);
        e->is_dir = S_ISDIR(st.st_mode);
        e->size = e->is_dir ? 0 : (uint32_t)st.st_size;
        e->depth = s_fl.req.depth;
        e->expanded = false;
        k++;
    }
    closedir(d);

    if (k > 1) {
        qsort(s_fl.tmp, (size_t)k, sizeof(fl_entry_t), fl_entry_cmp);
    }

    if (root) {
        memcpy(s_fl.ent, s_fl.tmp, (size_t)k * sizeof(fl_entry_t));
        s_fl.n = k;
    } else {
        int at = s_fl.req.insert;
        if (at < 0 || at > s_fl.n) {
            at = s_fl.n;
        }
        if (k > FL_ENTRY_MAX - s_fl.n) {
            k = FL_ENTRY_MAX - s_fl.n;   /* 超容量的子项丢弃 */
        }
        if (k > 0) {
            memmove(&s_fl.ent[at + k], &s_fl.ent[at],
                    (size_t)(s_fl.n - at) * sizeof(fl_entry_t));
            memcpy(&s_fl.ent[at], s_fl.tmp, (size_t)k * sizeof(fl_entry_t));
            s_fl.n += k;
        }
    }
    s_fl.err_key = 0;
    s_fl.gen++;
    fl_scan_done();
    vTaskDelete(NULL);
}

/* 进页面：清空展开树、从卡根重扫（卡可能刚插上/刚拷完文件） */
static void fl_on_enter(void)
{
    s_fl_drawn_gen = 0;   /* 强制下一拍重画 */
    if (s_fl.busy) {
        /* 上一次扫描还没结束：挂起请求，任务收尾时补扫卡根，
         * 避免旧展开结果写进已被清空的树 */
        s_fl.pending_root = true;
        return;
    }
    s_fl.n = 0;
    fl_request_root_scan();
}

/* 由行索引反推"该行目录本身"的完整路径：沿 depth 链回溯父节点后，
 * 必须把本行名字也拼上 —— 之前只拼到父目录，点卡根下的 firmware 时
 * 实际扫的还是 /sdcard，展开后看到的还是 firmware 自己。
 * chain 只有 FL_MAX_DEPTH 个 int，栈占用极小。 */
static void fl_row_path(int idx, char *out, size_t cap)
{
    int chain[FL_MAX_DEPTH];
    int cnt = 0;
    int cur = idx;
    const int d = s_fl.ent[idx].depth;

    for (int level = d; level > 0; level--) {
        for (int j = cur - 1; j >= 0; j--) {
            if (s_fl.ent[j].depth == level - 1) {
                if (cnt < FL_MAX_DEPTH) {
                    chain[cnt++] = j;
                }
                cur = j;
                break;
            }
        }
    }
    snprintf(out, cap, "%s", BSP_SD_MOUNT_POINT);
    for (int i = cnt - 1; i >= 0; i--) {
        const char *nm = s_fl.ent[chain[i]].name;
        const size_t len = strlen(out);
        if (len + 1 + strlen(nm) < cap) {
            out[len] = '/';
            strcpy(&out[len + 1], nm);
        }
    }
    /* 补上本行目录名：展开要扫的是"这一行"，不是它爹 */
    const char *self = s_fl.ent[idx].name;
    const size_t len = strlen(out);
    if (len + 1 + strlen(self) < cap) {
        out[len] = '/';
        strcpy(&out[len + 1], self);
    }
}

/* 行点击：目录 → 展开/收起（子项在下方缩进列出）；文件只读不操作 */
static void fl_row_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    /* 扫描中忽略点击：任务正在读全局 s_fl.req，不能改写它 */
    if (s_fl.busy || idx < 0 || idx >= s_fl.n) {
        return;
    }
    fl_entry_t *en = &s_fl.ent[idx];
    if (!en->is_dir) {
        return;              /* 文件只读 */
    }

    if (en->expanded) {
        /* 收起：删掉后面所有 depth 更大的连续子孙行 */
        const int d = en->depth;
        int j = idx + 1;
        while (j < s_fl.n && s_fl.ent[j].depth > d) {
            j++;
        }
        if (j > idx + 1) {
            memmove(&s_fl.ent[idx + 1], &s_fl.ent[j],
                    (size_t)(s_fl.n - j) * sizeof(fl_entry_t));
            s_fl.n -= (j - idx - 1);
        }
        en->expanded = false;
        s_fl.gen++;          /* 触发重绘 */
    } else {
        /* 展开：扫该目录，结果插到本行之后 */
        char dir[FL_PATH_MAX];
        fl_row_path(idx, dir, sizeof(dir));
        snprintf(s_fl.req.dir, sizeof(s_fl.req.dir), "%s", dir);
        s_fl.req.depth  = (uint8_t)(en->depth + 1);
        s_fl.req.insert = idx + 1;
        s_fl.req.parent = idx;
        en->expanded = true;   /* 乐观置位，扫描期间不重画 */
        fl_start_scan();
    }
}

/* 文件大小：B / KB / MB，和信息页 TF 卡那行同一套口径 */
static void fl_fmt_size(uint32_t b, char *out, size_t cap)
{
    if (b < 1024) {
        snprintf(out, cap, "%u B", (unsigned)b);
    } else if (b < 1024u * 1024u) {
        snprintf(out, cap, "%u KB", (unsigned)(b / 1024u));
    } else {
        snprintf(out, cap, "%u.%u MB", (unsigned)(b / (1024u * 1024u)),
                 (unsigned)((b % (1024u * 1024u)) / 104858u));
    }
}

static void files_open_cb(lv_event_t *e)
{
    (void)e;
    page_show(APP_FILES, true);
}

static void build_files(lv_obj_t *page)
{
    /* 拷一份当前语言的大字号字体头，挂 ui_icon_24 作缺字回退，
     * 让行文本里的 U+E60C/E60D 走 iconfont 而不是显示方框 */
    s_fl_font = *i18n_font(UI_TXT_LARGE);
    s_fl_font.fallback = &ui_icon_24;

    /* 当前路径 + 条目数/错误 + 只读提示 */
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 100, 20);
    s_fl_path_lbl = text(c, BSP_SD_MOUNT_POINT, UI_F_LARGE, C_TXT, 24, 6);
    lv_obj_set_width(s_fl_path_lbl, 936);
    lv_label_set_long_mode(s_fl_path_lbl, LV_LABEL_LONG_CLIP);

    s_fl_status = text(c, "", UI_F_BASE, C_SUB, 24, 42);
    lv_obj_set_width(s_fl_status, 936);
    lv_label_set_long_mode(s_fl_status, LV_LABEL_LONG_CLIP);

    lv_obj_t *hint = text(c, i18n_t(FL_HINT), UI_F_BASE, C_SUB, 24, 70);
    lv_obj_set_width(hint, 936);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_CLIP);

    /* 列表卡：可滚动；行预建好按 n 显隐，避免每拍增删对象。
     * 行高 36 → 48，字号 BASE(22) → LARGE(30)，现场单手点得中。 */
    lv_obj_t *list = card(page, 20, CONTENT_Y + 108, 984, 380, 20);
    s_fl_list = plain(list);
    lv_obj_set_pos(s_fl_list, 0, 4);
    lv_obj_set_size(s_fl_list, 984, 372);
    lv_obj_add_flag(s_fl_list, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_fl_list, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(s_fl_list, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_fl_list, LV_SCROLLBAR_MODE_AUTO);
    lv_obj_set_style_bg_opa(s_fl_list, LV_OPA_TRANSP, LV_PART_MAIN);

    const int RH = 48;
    const int lh = lv_font_get_line_height(UI_F_LARGE);
    const int ty = (RH > lh) ? (RH - lh) / 2 : 2;
    for (int i = 0; i < FL_ENTRY_MAX; i++) {
        lv_obj_t *r = plain(s_fl_list);
        lv_obj_set_pos(r, 0, i * RH);
        lv_obj_set_size(r, 936, RH);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(r, fl_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_set_style_bg_color(r, lv_color_hex(0xE9E9EE), LV_STATE_PRESSED);
        lv_obj_set_style_radius(r, 8, LV_STATE_PRESSED);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);   /* 等第一次扫描结果按 n 显示 */
        s_fl_row[i] = text(r, "", UI_F_LARGE, C_TXT, 12, ty);
        lv_obj_set_style_text_font(s_fl_row[i], &s_fl_font, LV_PART_MAIN);
        lv_obj_set_width(s_fl_row[i], 912);
        lv_label_set_long_mode(s_fl_row[i], LV_LABEL_LONG_DOT);
        if (i < FL_ENTRY_MAX - 1) {
            row_sep(r, RH - 1, 912, 12);
        }
    }
    s_fl_drawn_gen = 0;
}

/* 每拍刷新：代次变了才重画列表；扫描中给个提示 */
static void fl_refresh_ui(void)
{
    if (s_page[APP_FILES] == NULL || s_fl_path_lbl == NULL) {
        return;
    }

    if (s_fl.busy) {
        set_txt(s_fl_status, i18n_t(DISC_SCANNING));
        return;
    }
    if (s_fl.gen == s_fl_drawn_gen) {
        return;
    }
    s_fl_drawn_gen = s_fl.gen;

    if (s_fl.err_key != 0) {
        set_txt(s_fl_status, i18n_t((i18n_str_t)s_fl.err_key));
    } else {
        set_txt_fmt(s_fl_status, i18n_t(FL_COUNT_FMT), s_fl.n);
    }

    /* 树形展开，无 ".." 首行：多出来的行藏起来 */
    for (int i = s_fl.n; i < FL_ENTRY_MAX; i++) {
        if (s_fl_row[i] != NULL) {
            lv_obj_add_flag(lv_obj_get_parent(s_fl_row[i]), LV_OBJ_FLAG_HIDDEN);
        }
    }

    char line[FL_NAME_MAX + 80];
    char indent[FL_MAX_DEPTH * 3 + 1];
    for (int i = 0; i < s_fl.n; i++) {
        const fl_entry_t *en = &s_fl.ent[i];
        lv_obj_t *lbl = s_fl_row[i];
        lv_obj_remove_flag(lv_obj_get_parent(lbl), LV_OBJ_FLAG_HIDDEN);

        /* 字号放大后每层缩进 3 空格才看得出层级 */
        int sp = (int)en->depth * 3;
        if (sp > FL_MAX_DEPTH * 3) {
            sp = FL_MAX_DEPTH * 3;
        }
        memset(indent, ' ', (size_t)sp);
        indent[sp] = '\0';

        if (en->is_dir) {
            /* 目录：iconfont 箭头（收起 ▶ / 展开 ▼）+ 名字，蓝色 */
            snprintf(line, sizeof(line), "%s%s %s", indent,
                     en->expanded ? ICO_CARET_DOWN : ICO_CARET_RIGHT, en->name);
            lv_obj_set_style_text_color(lbl, lv_color_hex(C_BLUE), LV_PART_MAIN);
        } else {
            char sz[24];
            fl_fmt_size(en->size, sz, sizeof(sz));
            snprintf(line, sizeof(line), "%s  %s   %s", indent, en->name, sz);
            lv_obj_set_style_text_color(lbl, lv_color_hex(C_TXT), LV_PART_MAIN);
        }
        set_txt(lbl, line);
    }
}

/* ---------------- 设置 → 固件更新 ---------------- */

/* 拉清单和清理旧固件各起独立任务：
 *   - fw_sync_manifest 是阻塞 HTTPS，gzip 路径的 tinfl_decompressor 占 11 KB 栈，
 *     加上 TLS 握手要求调用方至少留 16 KB 空闲栈（见 fw_sync.h @warning）；
 *     12 KB 会在拉清单时直接栈溢出重启，所以这里给 24 KB（与 shell 任务一致）；
 *   - 清理前的重扫/目录重建全在任务里做，避免卡住 LVGL 的 400 ms 节拍。
 * 页面侧只轮询状态（fwp_poll），后台任务用 volatile 标志交棒。 */
#define FWP_SYNC_TASK_STACK  24576
#define FWP_POST_TASK_STACK  8192

static void fw_open_cb(lv_event_t *e)
{
    (void)e;
    if (s_special_mode) {
        return;     /* 特殊版本固件源只有 SD special，固件更新页（清单/下载）停用 */
    }
    page_show(APP_FW, true);
}

/* 进页面：正在跑的检查/下载不打断（回来接着看进度），否则重查一次 */
static void fw_on_enter(void)
{
    if (s_special_mode) {
        return;
    }
    /* 不在 page_show 的滑入动画里同步挂卡 / 扫卡 / 解析清单：
     * 这些都是几十到几百毫秒的阻塞活，卡住 LVGL 帧会让动画一顿一顿地闪。
     * 目录已有缓存时直接显示，没有则由 fwp_sync_task 在后台挂卡并重建目录，
     * 拉完清单再一次性刷新对比表。 */
    if (s_fwp_st == FWP_CHECK || s_fwp_st == FWP_DL || s_fwp_st == FWP_FINISH) {
        return;
    }
    s_fwp_st        = FWP_IDLE;
    s_fwp_req_check = true;
}

static void fwp_sync_task(void *arg)
{
    (void)arg;

    /* 缓存写卡还是写内部存储，取决于卡在不在（和原升级页拉清单同一套） */
    (void)bsp_sdcard_mount_now();

    fw_sync_res_t r;
    const esp_err_t err = fw_sync_manifest(&r);
    if (err == ESP_OK) {
        /* 清单换了 → 卡上文件的版本/归属可能变，重扫并重建目录，
         * 后面 fwp_poll 直接按目录算缺件数 */
        fw_store_scan();
        (void)fw_catalog_ensure();
        s_sync_ok = true;
        ESP_LOGI(TAG, "固件更新：清单已更新 %u B → %s", (unsigned)r.bytes, r.saved_path);
    } else {
        s_sync_ok = false;
        ESP_LOGW(TAG, "固件更新：拉取清单失败：%s（HTTP %d，%s）",
                 fw_sync_err_str(r.err), r.http_status,
                 r.detail[0] ? r.detail : "-");
        /* 离线时也刷新一下目录：版本对比表仍用上次缓存的清单 + 卡上实际文件，
         * 用户至少能看到卡里都是什么版本 */
        fw_store_scan();
        (void)fw_catalog_ensure();
    }
    s_sync_busy = false;
    vTaskDelete(NULL);
}

static void fwp_post_task(void *arg)
{
    (void)arg;

    /* 新包刚落卡：先重扫固件库并重建目录，再按目录删掉同模块的旧版本 */
    fw_store_scan();
    (void)fw_catalog_ensure();

    fw_prune_res_t pr;
    memset(&pr, 0, sizeof(pr));
    const esp_err_t err = fw_catalog_prune_old(s_fwp_prod, &pr);
    if (err == ESP_OK && pr.removed > 0) {
        fw_store_scan();
        (void)fw_catalog_ensure();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "固件更新：清理旧固件失败：%s", esp_err_to_name(err));
    }
    s_fwp_post_removed = pr.removed;
    ESP_LOGI(TAG, "固件更新：清理旧固件 %d 个（%u KB），删除失败 %d 个",
             pr.removed, (unsigned)(pr.bytes / 1024u), pr.failed);
    s_fwp_post_busy = false;
    vTaskDelete(NULL);
}

/* 当前产品：用户手动在切换条上选过就跟着手动选择走；没选过时按当前在线
 * 已识别设备推（多产品同屏时取第一台支持的）；都没设备默认 ColorScaping。 */
static const char *fwp_pick_product(void)
{
    if (s_fwp_sel[0] != '\0' && prod_by_key(s_fwp_sel) != NULL) {
        return s_fwp_sel;
    }
    const int n = dev_table_snapshot(s_dsnap, APP_DEV_MAX);
    for (int i = 0; i < n; i++) {
        if (!s_dsnap[i].used || !s_dsnap[i].identified) {
            continue;
        }
        const prod_info_t *pi = prod_by_model(s_dsnap[i].model_id);
        if (pi != NULL) {
            return pi->key;
        }
    }
    return "colorscaping";
}

static void fwp_begin_check(void)
{
    s_fwp_req_check  = false;
    s_fwp_need       = -1;
    s_fwp_err        = 0;
    s_fwp_cancel_req = false;
    /* 本轮处理哪个产品在开始时定好：检查/下载/清理共用，避免中途设备变化换产品 */
    snprintf(s_fwp_prod, sizeof(s_fwp_prod), "%s", prod_canon_key(fwp_pick_product()));

    if (ota_sched_busy() || fw_dl_busy() || s_fwp_post_busy) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = FW_BUSY_UPG;
        return;
    }
    if (s_sync_busy) {
        /* 设置页的在线检查任务正在拉同一份清单：直接等它结束复用结果，
         * 不再起第二个任务并发写 manifest.json。 */
        s_fwp_st = FWP_CHECK;
        return;
    }
    if (!bsp_sdcard_mounted() && !fw_store_int_mounted()) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = U_ERR_NO_SD;
        return;
    }
    if (net_wifi_state() != NET_WIFI_CONNECTED) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = U_ERR_NO_NET;
        return;
    }

    s_sync_ok   = false;
    s_sync_busy = true;
    if (xTaskCreate(fwp_sync_task, "fwp_sync", FWP_SYNC_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 2, NULL) != pdPASS) {
        s_sync_busy = false;
        s_fwp_st    = FWP_FAIL;
        s_fwp_err   = U_ERR_SYNC;
        ESP_LOGE(TAG, "固件更新：拉清单任务起不来（内部内存不够）");
        return;
    }
    s_fwp_st = FWP_CHECK;
}

static void fwp_start_dl(void)
{
    if (ota_sched_busy() || s_sync_busy || fw_dl_busy() || s_fwp_post_busy) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = FW_BUSY_UPG;
        return;
    }
    if (!bsp_sdcard_mounted() && !fw_store_int_mounted()) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = U_ERR_NO_SD;
        return;
    }
    if (net_wifi_state() != NET_WIFI_CONNECTED) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = U_ERR_NO_NET;
        return;
    }

    s_fwp_cancel_req = false;
    s_fwp_ok = s_fwp_skip = s_fwp_fail = s_fwp_pruned = 0;
    if (fw_dl_start(s_fwp_prod, NULL) != ESP_OK) {
        s_fwp_st  = FWP_FAIL;
        s_fwp_err = U_ERR_DL;
        return;
    }
    s_fwp_st = FWP_DL;
}

/* ---------------- 无卡内部存储下载确认弹窗 ----------------
 * 没插 SD 卡时固件落在内部 8 MB storage，只放得下一款产品。
 * 点"下载最新固件"先弹窗讲清规则，换产品时点名要删哪个，
 * 免得底部一行小字被忽略、下载完才发现旧固件没了。 */
static void int_dl_close(void)
{
    if (s_fwp_int_modal != NULL) {
        lv_obj_delete(s_fwp_int_modal);
        s_fwp_int_modal = NULL;
    }
}

static void int_dl_cancel_cb(lv_event_t *e)
{
    (void)e;
    int_dl_close();
}

static void int_dl_ok_cb(lv_event_t *e)
{
    (void)e;
    int_dl_close();
    fwp_start_dl();
}

static void int_dl_confirm(void)
{
    if (s_fwp_int_modal != NULL || fw_dl_busy() || ota_sched_busy()) {
        return;
    }
    const char *in_prod = fw_store_int_product();
    const bool switching = (in_prod[0] != '\0' &&
                            strcasecmp(in_prod, s_fwp_prod) != 0);

    lv_obj_t *modal = plain(lv_layer_top());
    lv_obj_set_pos(modal, 0, 0);
    lv_obj_set_size(modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(modal, lv_color_hex(0x000000), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(modal, LV_OPA_40, LV_PART_MAIN);
    lv_obj_add_flag(modal, LV_OBJ_FLAG_CLICKABLE);
    s_fwp_int_modal = modal;

    lv_obj_t *c = card(modal, (BSP_LCD_H_RES - 600) / 2,
                       (BSP_LCD_V_RES - 420) / 2, 600, 420, 24);
    text(c, i18n_t(FW_INT_DL_TITLE), UI_F_LARGE, C_TXT, 28, 20);

    /* 三条规则分点列出，每条留 56 px（最多可容两行），视觉上比整段长句清楚 */
    const i18n_str_t tips[3] = { FW_INT_TIP1, FW_INT_TIP2, FW_INT_TIP3 };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *tip = text(c, i18n_t(tips[i]), UI_F_BASE, C_SUB,
                             28, 66 + i * 56);
        lv_obj_set_width(tip, 544);
        lv_label_set_long_mode(tip, LV_LABEL_LONG_MODE_WRAP);
    }

    char impact[160];
    if (switching) {
        snprintf(impact, sizeof(impact), i18n_t(FW_INT_SWITCH_FMT),
                 in_prod, s_fwp_prod);
    } else {
        snprintf(impact, sizeof(impact), i18n_t(FW_INT_TARGET_FMT), s_fwp_prod);
    }
    lv_obj_t *imp = text(c, impact, UI_F_BASE,
                         switching ? C_ORANGE : C_BLUE, 28, 248);
    lv_obj_set_width(imp, 544);
    lv_label_set_long_mode(imp, LV_LABEL_LONG_MODE_WRAP);

    upg_confirm_btn(c, 28, 336, 260, 56, i18n_t(W_CANCEL),
                    0x8E8E93, 0x6E6E73, int_dl_cancel_cb);
    upg_confirm_btn(c, 312, 336, 260, 56, i18n_t(FW_INT_CONFIRM),
                    switching ? 0xD93025 : C_BLUE,
                    switching ? 0xA51E15 : 0x0062CC, int_dl_ok_cb);
}

static void fwp_btn_cb(lv_event_t *e)
{
    (void)e;

    if (s_fwp_st == FWP_DL) {
        if (fw_dl_busy() && !s_fwp_cancel_req) {
            s_fwp_cancel_req = true;
            fw_dl_cancel();
        }
        return;
    }
    if (s_fwp_st == FWP_READY && s_fwp_need > 0) {
        if (!bsp_sdcard_mounted()) {
            int_dl_confirm();
        } else {
            fwp_start_dl();
        }
        return;
    }
    if (s_fwp_st == FWP_FAIL) {
        s_fwp_req_check = true;
        s_fwp_st        = FWP_IDLE;
    }
}

/* 清单缓存时间 "YYYY-MM-DD HH:MM"（给详情行显示数据新鲜度） */
static bool fwp_mani_time_str(char *out, size_t cap)
{
    const uint32_t mt = fw_catalog_manifest_mtime();
    if (mt == 0) {
        return false;
    }
    time_t tt = (time_t)mt;
    struct tm tmv;
    if (localtime_r(&tt, &tmv) == NULL) {
        return false;
    }
    /* 中间缓冲给足（%04d 对极端 tm_year/int 最大值也能放下），再按调用方容量截断 */
    char tmp[64];
    int n = snprintf(tmp, sizeof(tmp), "%04d-%02d-%02d %02d:%02d",
                     tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                     tmv.tm_hour, tmv.tm_min);
    if (n <= 0 || (size_t)n >= cap) {
        return false;
    }
    memcpy(out, tmp, (size_t)n + 1);
    return true;
}

static void fwp_render_tabs(void);
static void fwp_render_cmp(void);

static void fwp_render(void)
{
    fw_dl_status_t ds;
    fw_dl_get(&ds);

    char stbuf[96]    = "";
    char detbuf[128]  = "";
    char progbuf[160] = "";
    const char *st_txt   = "-";
    const char *det_txt  = "";
    const char *prog_txt = "";
    uint32_t st_col = C_SUB;
    int  pct      = 0;
    bool bar_show = false;
    int  btn      = 0;          /* 0 隐藏 / 1 下载 / 2 重试 / 3 取消 */
    const char *btn_lbl = "";
    uint32_t btn_col = C_BLUE;

    char mtime[32];
    const bool has_mt = fwp_mani_time_str(mtime, sizeof(mtime));
    char mfbuf[96];
    if (has_mt) {
        snprintf(mfbuf, sizeof(mfbuf), i18n_t(U_MF_FMT), mtime);
    } else {
        snprintf(mfbuf, sizeof(mfbuf), "%s", i18n_t(U_MF_NONE));
    }
    /* 详情行始终带固件来源，明确这次是在和 SD 卡还是内部存储比对 */
    snprintf(detbuf, sizeof(detbuf), "%s | %s", i18n_t(fw_src_label()), mfbuf);
    det_txt = detbuf;

    switch (s_fwp_st) {
    case FWP_IDLE:
    case FWP_CHECK:
        st_txt = i18n_t(U_PLAN_SYNCING);
        st_col = C_BLUE;
        break;

    case FWP_READY:
        if (s_fwp_need > 0) {
            snprintf(stbuf, sizeof(stbuf), i18n_t(FW_NEED_FMT), s_fwp_need);
            st_txt  = stbuf;
            st_col  = C_ORANGE;
            btn     = 1;
            btn_lbl = i18n_t(FW_BTN_DL);
            btn_col = C_BLUE;
            /* 无卡换产品会删旧固件的提示改在点击下载时弹窗确认，不挤在底部小字里 */
        } else {
            st_txt = i18n_t(U_FW_LATEST);
            st_col = C_GREEN;
        }
        break;

    case FWP_DL: {
        st_txt   = i18n_t(U_DL_RUN);
        st_col   = C_BLUE;
        bar_show = true;
        btn      = 3;
        btn_lbl  = i18n_t(U_CANCEL);
        btn_col  = C_RED;

        int done = ds.ok + ds.skip + ds.fail;
        if (done > ds.n) {
            done = ds.n;
        }
        /* 进度条按"整批"算：已完成件数 + 当前件字节比例，再除以总数。
         * 原来直接用当前文件的 sent/total，下完一件立刻从 100% 掉回 0%、
         * 文件名后缀也从 1/6 变成 2/6，视觉上就是一大跳。
         * 注意 ds.cur+1 > done 才说明当前这件的字节还没计入 done：
         * dl_one 返回后 ok++ 已经发生、但下一轮循环尚未更新 cur 的那一瞬，
         * 如果不判这个条件会把同一件重复计成 100% + 100%。 */
        const bool cur_active = (ds.cur >= 0 && ds.cur + 1 > done);
        int file_pct = 0;
        if (cur_active && ds.total > 0) {
            const uint32_t sent = (ds.sent > ds.total) ? ds.total : ds.sent;
            file_pct = (int)(((uint64_t)sent * 100u) / ds.total);
            if (file_pct > 100) {
                file_pct = 100;
            }
        }
        if (ds.n > 0) {
            pct = (done * 100 + file_pct) / ds.n;
        }
        if (ds.st == FW_DL_RUNNING) {
            int n = snprintf(progbuf, sizeof(progbuf), "%s",
                             ds.cur_name[0] ? ds.cur_name : i18n_t(U_DL_FW));
            if (n < 0) {
                n = 0;
            }
            if ((size_t)n < sizeof(progbuf) && ds.total > 0) {
                n += snprintf(progbuf + n, sizeof(progbuf) - (size_t)n,
                              "   %u/%u KB",
                              (unsigned)(ds.sent / 1024u), (unsigned)(ds.total / 1024u));
            } else if ((size_t)n < sizeof(progbuf) && ds.sent > 0) {
                n += snprintf(progbuf + n, sizeof(progbuf) - (size_t)n,
                              "   %u KB", (unsigned)(ds.sent / 1024u));
            }
            if ((size_t)n < sizeof(progbuf) && ds.n > 0 && ds.cur >= 0) {
                snprintf(progbuf + n, sizeof(progbuf) - (size_t)n,
                         "   %d/%d", ds.cur + 1, ds.n);
            }
            prog_txt = progbuf;
        } else {
            pct = 100;
            prog_txt = i18n_t(U_PREPARING);
        }
        if (pct > 100) {
            pct = 100;
        } else if (pct < 0) {
            pct = 0;
        }
        break; }

    case FWP_FINISH:
        st_txt   = i18n_t(U_PREPARING);
        st_col   = C_BLUE;
        bar_show = true;
        pct      = 100;
        break;

    case FWP_DONE: {
        st_txt = i18n_t(U_FW_LATEST);
        st_col = C_GREEN;
        char purge[96] = "";
        if (ds.purged > 0) {
            snprintf(purge, sizeof(purge), i18n_t(FW_INT_PURGE_FMT),
                     ds.purged_product[0] ? ds.purged_product : "-",
                     ds.purged, (unsigned)(ds.purged_bytes / 1024u));
        }
        if (purge[0] != '\0') {
            snprintf(progbuf, sizeof(progbuf), i18n_t(FW_DONE_INT_FMT),
                     s_fwp_ok, s_fwp_skip, purge);
        } else {
            snprintf(progbuf, sizeof(progbuf), i18n_t(FW_DONE_FMT),
                     s_fwp_ok, s_fwp_skip, s_fwp_pruned);
        }
        prog_txt = progbuf;
        break; }

    case FWP_FAIL:
    default:
        st_txt  = (s_fwp_err != 0) ? i18n_t((i18n_str_t)s_fwp_err)
                                   : i18n_t(U_ERR_DL);
        st_col  = C_RED;
        btn     = 2;
        btn_lbl = i18n_t(U_RETRY);
        btn_col = C_BLUE;
        if (ds.purged > 0) {
            snprintf(progbuf, sizeof(progbuf), i18n_t(FW_INT_PURGE_FMT),
                     ds.purged_product[0] ? ds.purged_product : "-",
                     ds.purged, (unsigned)(ds.purged_bytes / 1024u));
            prog_txt = progbuf;
        }
        break;
    }

    /* 状态大字 + 颜色（颜色变了才重设样式） */
    if (s_fwp_status != NULL) {
        set_txt(s_fwp_status, st_txt);
        if (st_col != s_fwp_col_shown) {
            s_fwp_col_shown = st_col;
            lv_obj_set_style_text_color(s_fwp_status, lv_color_hex(st_col), LV_PART_MAIN);
        }
    }
    set_txt(s_fwp_detail, det_txt);
    /* 进度文字节流：下载中的 KB 数字每 400 ms 都在变，936 px 宽标签每拍重绘
     * 会加重单缓冲刷屏负担。只在换文件、整批进度跨 2% 或满 1 s 时写一次；
     * 进度条本身仍按 1% 实时更新。 */
    if (s_fwp_st == FWP_DL) {
        const int64_t now = esp_timer_get_time();
        if (s_fwp_prog_us == 0 || ds.cur != s_fwp_prog_cur ||
            pct >= s_fwp_prog_pct + 2 || (now - s_fwp_prog_us) >= 1000000) {
            set_txt(s_fwp_prog, prog_txt);
            s_fwp_prog_us  = now;
            s_fwp_prog_pct = pct;
            s_fwp_prog_cur = ds.cur;
        }
    } else {
        s_fwp_prog_us  = 0;
        s_fwp_prog_pct = -1;
        s_fwp_prog_cur = -2;
        set_txt(s_fwp_prog, prog_txt);
    }

    /* 进度条：只有下载/收尾阶段出现 */
    if (s_fwp_bar != NULL) {
        const int shown = bar_show ? 1 : 0;
        if (shown != s_fwp_bar_shown) {
            s_fwp_bar_shown = shown;
            if (bar_show) {
                lv_obj_remove_flag(s_fwp_bar, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(s_fwp_bar, LV_OBJ_FLAG_HIDDEN);
            }
        }
        if (bar_show && pct != s_fwp_bar_pct) {
            s_fwp_bar_pct = pct;
            lv_bar_set_value(s_fwp_bar, pct, LV_ANIM_OFF);
        }
    }

    /* 动作按钮：下载最新固件 / 重试 / 取消 */
    if (s_fwp_btn != NULL && btn != s_fwp_btn_kind) {
        s_fwp_btn_kind = btn;
        if (btn == 0) {
            lv_obj_add_flag(s_fwp_btn, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(s_fwp_btn, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_fwp_btn, lv_color_hex(btn_col), LV_PART_MAIN);
            set_txt(s_fwp_btn_lbl, btn_lbl);
        }
    }

    /* 说明卡：无卡时的内部存储约束已在下载确认弹窗里说明，底部不再重复提示 */
    if (s_fwp_hint != NULL) {
        lv_obj_t *hint_card = lv_obj_get_parent(s_fwp_hint);
        if (bsp_sdcard_mounted()) {
            lv_obj_remove_flag(hint_card, LV_OBJ_FLAG_HIDDEN);
            set_txt(s_fwp_hint, i18n_t(FW_HINT));
        } else {
            lv_obj_add_flag(hint_card, LV_OBJ_FLAG_HIDDEN);
        }
    }

    fwp_render_tabs();
    /* 拉清单 / 下载期间冻结对比表：保持进页时的快照，等清单落地、目录重建
     * 完成后一次性刷新。否则 400 ms 一拍里 s_sync_ok 与目录代次的变化会让
     * 整张表跳变；下载期间表内容本就不变，白算只会拖慢刷新。 */
    if (s_fwp_st != FWP_IDLE && s_fwp_st != FWP_CHECK && s_fwp_st != FWP_DL) {
        fwp_render_cmp();
    }
}

/* 切换固件更新页当前处理的产品。检查/下载/清理进行中不切：状态机按
 * s_fwp_prod 算缺件、起下载、清旧包，中途换产品会把结果算到另一款头上。 */
static void fwp_set_product(const char *key)
{
    const prod_info_t *pi = prod_by_key(prod_canon_key(key));
    if (pi == NULL || strcmp(pi->key, s_fwp_prod) == 0) {
        return;
    }
    if (s_fwp_st == FWP_CHECK || s_fwp_st == FWP_DL || s_fwp_st == FWP_FINISH) {
        return;
    }
    snprintf(s_fwp_sel, sizeof(s_fwp_sel), "%s", pi->key);
    snprintf(s_fwp_prod, sizeof(s_fwp_prod), "%s", pi->key);
    s_fwp_err        = 0;
    s_fwp_cancel_req = false;

    if (s_fwp_st == FWP_IDLE && s_fwp_req_check) {
        /* 首次检查还没发起：沿用待检查流程，fwp_begin_check 会用新产品 */
    } else if (s_sync_ok && fw_catalog_count() > 0) {
        /* 清单已就绪：直接按新产品重算缺件，不重复拉清单 */
        const int need = fw_catalog_pending_product(s_fwp_prod);
        s_fwp_need = (need > 0) ? need : 0;
        s_fwp_st   = FWP_READY;
    } else {
        s_fwp_st        = FWP_IDLE;
        s_fwp_req_check = true;
    }
    ESP_LOGI(TAG, "固件更新：切换产品 %s（缺 %d 个）", s_fwp_prod, s_fwp_need);
    fwp_render();
}

static void fwp_tab_cb(lv_event_t *e)
{
    const int idx = (int)(intptr_t)lv_event_get_user_data(e);
    const prod_info_t *pi = prod_at(idx);
    if (pi != NULL) {
        fwp_set_product(pi->key);
    }
}

/* 每 400 ms 被 refresh_cb 调一次：推进后台状态机 + 刷新子页控件 */
static void fwp_poll(void)
{
    switch (s_fwp_st) {
    case FWP_IDLE:
        if (s_fwp_req_check) {
            fwp_begin_check();
        }
        break;

    case FWP_CHECK:
        if (!s_sync_busy) {
            if (s_sync_ok) {
                const int need = fw_catalog_pending_product(s_fwp_prod);
                s_fwp_need = (need > 0) ? need : 0;
                s_fwp_st   = FWP_READY;
                ESP_LOGI(TAG, "固件更新：清单比对完成，卡上缺 %d 个固件", s_fwp_need);
            } else {
                s_fwp_st  = FWP_FAIL;
                s_fwp_err = U_ERR_SYNC;
            }
        }
        break;

    case FWP_READY:
        break;

    case FWP_DL: {
        fw_dl_status_t ds;
        fw_dl_get(&ds);
        if (ds.st != FW_DL_RUNNING && !fw_dl_busy()) {
            s_fwp_ok     = ds.ok;
            s_fwp_skip   = ds.skip;
            s_fwp_fail   = ds.fail;
            s_fwp_pruned = 0;
            s_fwp_post_busy = true;
            if (xTaskCreate(fwp_post_task, "fwp_post", FWP_POST_TASK_STACK, NULL,
                            tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
                s_fwp_post_busy = false;
                s_fwp_st  = FWP_FAIL;
                s_fwp_err = U_ERR_DL;
                ESP_LOGE(TAG, "固件更新：清理旧固件任务起不来");
            } else {
                s_fwp_st = FWP_FINISH;
            }
        }
        break; }

    case FWP_FINISH:
        if (!s_fwp_post_busy) {
            s_fwp_pruned = s_fwp_post_removed;
            const int need = fw_catalog_pending_product(s_fwp_prod);
            s_fwp_need = (need > 0) ? need : 0;
            if (s_fwp_cancel_req) {
                s_fwp_cancel_req = false;
                s_fwp_st = FWP_READY;
                ESP_LOGI(TAG, "固件更新：已取消下载，卡上仍缺 %d 个", s_fwp_need);
            } else if (s_fwp_fail > 0) {
                s_fwp_st  = FWP_FAIL;
                s_fwp_err = U_ERR_DL;
                ESP_LOGW(TAG, "固件更新：下载有 %d 个失败", s_fwp_fail);
            } else {
                s_fwp_st = FWP_DONE;
                ESP_LOGI(TAG, "固件更新完成：下载 %d，跳过 %d，清理旧固件 %d",
                         s_fwp_ok, s_fwp_skip, s_fwp_pruned);
            }
        }
        break;

    case FWP_DONE:
    case FWP_FAIL:
    default:
        break;
    }

    fwp_render();
}

/* ---------------- 线上 vs 卡上版本对比 ---------------- */

/* 产品切换条高亮：选中的填充蓝色白字，其余白底描边。只在状态变化时改样式，
 * 避免每 400 ms 重建样式触发整卡重绘。 */
static void fwp_render_tabs(void)
{
    const prod_info_t *cur = prod_by_key(s_fwp_prod);
    for (int i = 0; i < FWP_TAB_N && i < prod_count(); i++) {
        if (s_fwp_tab[i] == NULL) {
            continue;
        }
        const prod_info_t *pi = prod_at(i);
        const int on = (cur != NULL && pi != NULL && strcmp(cur->key, pi->key) == 0) ? 1 : 0;
        if (s_fwp_tab_on[i] == on) {
            continue;
        }
        s_fwp_tab_on[i] = on;
        lv_obj_set_style_bg_color(s_fwp_tab[i], lv_color_hex(on ? C_BLUE : C_CARD), LV_PART_MAIN);
        lv_obj_set_style_border_color(s_fwp_tab[i], lv_color_hex(on ? C_BLUE : C_LINE), LV_PART_MAIN);
        if (s_fwp_tab_lbl[i] != NULL) {
            lv_obj_set_style_text_color(s_fwp_tab_lbl[i],
                                        lv_color_hex(on ? 0xFFFFFF : C_SUB), LV_PART_MAIN);
        }
    }
}

/* 每行三列：线上（清单最新版本）/ 卡上（实际文件版本）/ 状态。
 * 行内容按当前产品（s_fwp_prod）的 prod_cfg 模块表动态填；产品模块数少于
 * 行上限时把多余的行隐藏掉。文字只在内容变化时写（set_txt 判重），颜色单独判重。 */
static void fwp_row_show(int i, bool show)
{
    lv_obj_t *objs[4] = { s_fwp_c_mod[i], s_fwp_c_online[i], s_fwp_c_card[i], s_fwp_c_st[i] };
    for (int k = 0; k < 4; k++) {
        if (objs[k] == NULL) {
            continue;
        }
        if (show) {
            lv_obj_remove_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
        }
    }
}

static void fwp_render_cmp(void)
{
    /* 变化时才打一行：现场看不到对比表时，先看这行有没有值，
     * 能直接区分"没刷新界面"和"目录/清单里本来就没版本"。 */
    static char s_logged[512] = "";
    char sig[512] = "";
    int  sig_n = 0;

    set_txt(s_fwp_c_card_hdr,
            bsp_sdcard_mounted() ? i18n_t(FW_CMP_CARD) : i18n_t(FW_CMP_LOCAL));

    /* 没有网络或本次拉清单失败时，缓存清单里的"线上版本"不能当成最新值展示：
     * 线上列与状态统一显示 "-"（卡上版本仍照常显示，方便现场核对卡里有什么）。 */
    const bool net_ok = s_sync_ok && (net_wifi_state() == NET_WIFI_CONNECTED);
    const prod_info_t *pi = prod_by_key(s_fwp_prod);
    if (pi == NULL) {
        pi = prod_by_key("colorscaping");
    }
    const int nmod = (pi != NULL) ? pi->nmods : 0;

    for (int i = 0; i < FWP_CMP_N; i++) {
        if (i >= nmod) {
            fwp_row_show(i, false);
            continue;
        }
        const prod_mod_t *pm = &pi->mods[i];
        fwp_row_show(i, true);

        char on[FW_MF_VER_LEN]   = "";
        char card[FW_MF_VER_LEN] = "";
        const bool has_on   = net_ok &&
                              fw_catalog_latest_ver(s_fwp_prod, pm->key,
                                                    on, sizeof(on));
        const bool has_card = fw_catalog_card_ver(s_fwp_prod, pm->key,
                                                  card, sizeof(card));

        const char *st_txt = "-";
        uint32_t col = C_SUB;
        if (!net_ok) {
            st_txt = "-";
            col = C_SUB;
        } else if (!has_on) {
            st_txt = i18n_t(FW_CMP_NO_MANIFEST);
        } else if (!has_card) {
            st_txt = i18n_t(FW_CMP_MISSING);
            col = C_ORANGE;
        } else {
            const int cmp = fw_ver_cmp(card, on);
            if (cmp == 0) {
                st_txt = i18n_t(FW_CMP_LATEST);
                col = C_GREEN;
            } else if (cmp < 0) {
                st_txt = i18n_t(FW_CMP_UPDATE);
                col = C_ORANGE;
            } else {
                st_txt = i18n_t(FW_CMP_NEWER);
                col = C_SUB;
            }
        }

        set_txt(s_fwp_c_mod[i], pm->label);
        set_txt(s_fwp_c_online[i], has_on ? on : "-");
        set_txt(s_fwp_c_card[i], has_card ? card : "-");
        set_txt(s_fwp_c_st[i], st_txt);
        if (s_fwp_c_st[i] != NULL && s_fwp_c_col[i] != col) {
            s_fwp_c_col[i] = col;
            lv_obj_set_style_text_color(s_fwp_c_st[i], lv_color_hex(col), LV_PART_MAIN);
        }

        if (sig_n < (int)sizeof(sig) - 1) {
            sig_n += snprintf(sig + sig_n, sizeof(sig) - (size_t)sig_n,
                              "%s%s:%s/%s", (i == 0) ? "" : " ",
                              pm->label,
                              has_on ? on : "-", has_card ? card : "-");
        }
    }

    if (strcmp(sig, s_logged) != 0) {
        snprintf(s_logged, sizeof(s_logged), "%s", sig);
        ESP_LOGI(TAG, "固件版本对比（%s 线上/卡上）：%s",
                 s_fwp_prod[0] ? s_fwp_prod : "-", sig);
    }
}

static void build_fw(lv_obj_t *page)
{
    /* 状态卡（184）：结论 + 清单时间 + 进度条 + 文件进度 + 动作按钮。
     * 上边距留 16 px，详情/进度行用基准字号，避免贴边和小字拥挤。 */
    lv_obj_t *c = card(page, 20, CONTENT_Y, 984, 184, 20);

    s_fwp_status = text(c, "-", UI_F_LARGE, C_SUB, 24, 16);
    lv_obj_set_width(s_fwp_status, 936);
    lv_label_set_long_mode(s_fwp_status, LV_LABEL_LONG_CLIP);

    s_fwp_detail = text(c, "", UI_F_BASE, C_SUB, 24, 52);
    lv_obj_set_width(s_fwp_detail, 936);
    lv_label_set_long_mode(s_fwp_detail, LV_LABEL_LONG_CLIP);

    s_fwp_bar = lv_bar_create(c);
    lv_obj_remove_flag(s_fwp_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_fwp_bar, 24, 84);
    lv_obj_set_size(s_fwp_bar, 936, 8);
    lv_bar_set_range(s_fwp_bar, 0, 100);
    lv_bar_set_value(s_fwp_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_radius(s_fwp_bar, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_fwp_bar, lv_color_hex(0xE9E9EE), LV_PART_MAIN);
    lv_obj_set_style_radius(s_fwp_bar, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_fwp_bar, lv_color_hex(C_BLUE), LV_PART_INDICATOR);

    s_fwp_prog = text(c, "", UI_F_BASE, C_TXT, 24, 98);
    lv_obj_set_width(s_fwp_prog, 936);
    lv_label_set_long_mode(s_fwp_prog, LV_LABEL_LONG_CLIP);

    s_fwp_btn = pw_button(c, 24, 132, 300, 44, i18n_t(FW_BTN_DL),
                          C_BLUE, 0xFFFFFF, fwp_btn_cb);
    s_fwp_btn_lbl = lv_obj_get_child(s_fwp_btn, 0);
    if (s_fwp_btn_lbl != NULL) {
        lv_obj_set_style_text_font(s_fwp_btn_lbl, UI_F_BASE, LV_PART_MAIN);
    }
    s_fwp_btn_kind  = 0;
    s_fwp_bar_shown = 1;
    s_fwp_bar_pct   = 0;
    s_fwp_prog_us   = 0;
    s_fwp_prog_pct  = -1;
    s_fwp_prog_cur  = -2;
    s_fwp_col_shown = 0xFFFFFFFFu;
    /* 初始：按钮和进度条都藏起来，由 fwp_render 按状态决定露谁 */
    lv_obj_add_flag(s_fwp_btn, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_fwp_bar, LV_OBJ_FLAG_HIDDEN);

    /* 版本对比表（232）：产品切换条 + 表头 + 可滚动模块行（ColorScaping 5 /
     * WAC Home 2 / Ventrix 3 行）。超过 5 行时在表内纵向滚动，不动页面布局。
     * 列 = 模块 / 线上 / 卡上 / 状态。 */
    lv_obj_t *t = card(page, 20, CONTENT_Y + 192, 984, 232, 20);

    /* 产品切换条：三款支持产品各有各的模块表，点哪个看哪个（下载/清旧也按它） */
    for (int i = 0; i < FWP_TAB_N && i < prod_count(); i++) {
        const prod_info_t *pi = prod_at(i);
        if (pi == NULL) {
            continue;
        }
        lv_obj_t *tb = pill(t, 24 + i * 315, 8, 306, 38, C_CARD, LV_OPA_COVER);
        lv_obj_set_style_border_width(tb, 1, LV_PART_MAIN);
        lv_obj_set_style_border_color(tb, lv_color_hex(C_LINE), LV_PART_MAIN);
        lv_obj_set_style_bg_color(tb, lv_color_hex(0xDDE3EC), LV_STATE_PRESSED);
        lv_obj_add_flag(tb, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tb, fwp_tab_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_t *lb = mk_label(tb);
        lv_label_set_text(lb, pi->name);
        lv_obj_set_style_text_font(lb, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(lb, lv_color_hex(C_SUB), LV_PART_MAIN);
        lv_obj_center(lb);
        s_fwp_tab[i]     = tb;
        s_fwp_tab_lbl[i] = lb;
        s_fwp_tab_on[i]  = -1;
    }

    text(t, i18n_t(FW_CMP_MODULE), UI_F_SMALL, C_SUB, 24, 54);
    text(t, i18n_t(FW_CMP_ONLINE), UI_F_SMALL, C_SUB, 190, 54);
    s_fwp_c_card_hdr = text(t, i18n_t(FW_CMP_CARD), UI_F_SMALL, C_SUB, 440, 54);
    text(t, i18n_t(FW_CMP_STATUS), UI_F_SMALL, C_SUB, 700, 54);
    row_sep(t, 78, 936, 24);

    lv_obj_t *rows = plain(t);
    lv_obj_set_pos(rows, 0, 84);
    lv_obj_set_size(rows, 984, 140);
    lv_obj_add_flag(rows, LV_OBJ_FLAG_CLICKABLE);   /* 滚动判定要求可点 */
    lv_obj_add_flag(rows, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(rows, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(rows, LV_SCROLLBAR_MODE_AUTO);

    for (int i = 0; i < FWP_CMP_N; i++) {
        const int y = i * 28;
        s_fwp_c_mod[i]    = text(rows, "", UI_F_BASE, C_TXT, 24, y);
        s_fwp_c_online[i] = text(rows, "-", UI_F_BASE, C_TXT, 190, y);
        s_fwp_c_card[i]   = text(rows, "-", UI_F_BASE, C_TXT, 440, y);
        s_fwp_c_st[i]     = text(rows, "-", UI_F_BASE, C_SUB, 700, y);
        s_fwp_c_col[i]    = 0xFFFFFFFFu;
        if (i < FWP_CMP_N - 1) {
            row_sep(rows, y + 26, 936, 24);
        }
    }

    /* 说明卡（68：3 行小字 × 18 行高 = 54） */
    lv_obj_t *h = card(page, 20, CONTENT_Y + 432, 984, 68, 18);
    s_fwp_hint = mk_label(h);
    lv_label_set_text(s_fwp_hint, i18n_t(FW_HINT));
    lv_obj_set_style_text_font(s_fwp_hint, UI_F_SMALL, LV_PART_MAIN);
    lv_obj_set_style_text_color(s_fwp_hint, lv_color_hex(C_SUB), LV_PART_MAIN);
    lv_obj_set_width(s_fwp_hint, 936);
    lv_label_set_long_mode(s_fwp_hint, LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_pos(s_fwp_hint, 24, 6);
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

    /* ---- 状态栏时钟：判重写，只有分钟变了才触发重绘 ---- */
    if (s_sb_clock != NULL) {
        char tbuf[16];
        sys_clock_time_str(tbuf, sizeof(tbuf));
        set_txt(s_sb_clock, tbuf);
    }

    /* ---- 公共数据 ---- */
    bool link = net_eth_link_up();
    /* 信息页网络卡与发现/升级链路保持一致：以太网优先，WiFi STA 兜底。
     * 只连 WiFi 到路由器时以太网没有 DHCP 地址，原来这里固定读 net_eth_netif()
     * 会显示 0.0.0.0 / DOWN，而设备发现与升级实际已经在走 WiFi STA。 */
    esp_netif_ip_info_t ipinfo = {0};
    bool wifi_ip = false;
    if (!net_eth_get_ip_info(&ipinfo)) {
        wifi_ip = net_wifi_get_ip_info(&ipinfo);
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

    /* 设置 → 固件更新：状态机 + 进度刷新。离开页面也继续推进（后台下载/清旧
     * 固件不因翻页中断），回来时新页面下一拍就会把结果画上。 */
    fwp_poll();

    /* 设置页"设备发现"行 + 子页：模式/自动扫描/扫描状态/诊断提示 */
    disc_refresh_ui();

    /* 文件浏览子页：扫描代次变了才重建目录列表 */
    if (s_cur == APP_FILES) {
        fl_refresh_ui();
    }

    /* 桌面两张状态卡已撤掉，APP_HOME 没有需要每拍刷新的字段了。 */

    /* ---- 设备列表 / 详情 / 升级页才需要设备快照 ----
     * 停在桌面/WiFi/关于/设置页时跳过 3.5 KB 拷贝与哈希，也跳过表未变更时的重复拷贝。 */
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
        detail_fill(s_detail_ip);
        if (s_dt_refresh_icon != NULL && s_dt_refresh_done_ms != 0 &&
            (int32_t)((uint32_t)(esp_timer_get_time() / 1000) - s_dt_refresh_done_ms) >= 0) {
            lv_obj_set_style_text_color(s_dt_refresh_icon, lv_color_hex(C_BLUE), LV_PART_MAIN);
            s_dt_refresh_done_ms = 0;
        }
    }

    /* ---- 升级页：正常 / 特殊版本共用同一张全自动页 ---- */
    if (s_cur == APP_UPGRADE) {
        upg_render_src();       /* 插拔卡 / 切模式后立刻更新来源标注 */
        if (s_special_mode) {
            /* 特殊版本：等进页面挂的那次 /sdcard/special 重扫完成才允许自动起步 */
            if (!s_upg_store_ready && fw_store_generation() != s_upg_scan_gen) {
                s_upg_store_ready = true;
            }
        } else if (!s_upg_scanned) {
            /* 进页面建一次清单索引：没有它，五颗的 target 全是"无清单"。
             * 已有缓存时 ensure() 只比一下 mtime，很便宜。 */
            s_upg_scanned = true;
            (void)fw_catalog_ensure();
        }

        /* 设备表内容变了（新设备 / 掉线 / 识别完成）才重画行。
         * 跑完一轮的结果留在行上不动 —— 那是操作员要看的结论。 */
        if (!s_upg_have_sig || sig != s_upg_sig) {
            s_upg_sig      = sig;
            s_upg_have_sig = true;
            build_upg_list();
        }

        upg_page_fill();
    } else {
        /* 离开页面：下次进来重新扫卡（用户可能刚插上卡），
         * 顺手把挂在 layer_top 上的浮层收掉，别让它飘在别的页面上。
         * 正在进行的升级会在 page_back 里被取消（不再后台继续跑）。 */
        s_upg_scanned  = false;
        s_upg_only_one = false;
        s_upg_single   = false;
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
        } else if (wifi_ip) {
            /* 以太网没插、WiFi STA 已连上路由器：链路是在线的，别显示 DOWN */
            const int8_t rssi = net_wifi_rssi();
            if (rssi > -127) {
                snprintf(ibuf, sizeof(ibuf), "%s  %d dBm", i18n_t(S_LINK_UP), (int)rssi);
            } else {
                snprintf(ibuf, sizeof(ibuf), "%s", i18n_t(S_LINK_UP));
            }
        } else {
            snprintf(ibuf, sizeof(ibuf), "%s", i18n_t(S_LINK_DOWN));
        }
        set_txt(s_in_link, ibuf);

        {
            dev_rest_status_t dst;
            dev_rest_get_status(&dst);
            char dline[48];
            snprintf(dline, sizeof(dline), i18n_t(I_DISC_FMT),
                     disc_cfg_mode_str(disc_cfg_mode()),
                     dst.scanned ? dst.last_found : 0);
            set_txt(s_in_lease, dline);
        }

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

        /* TF 卡容量：只读 bsp_sdcard 的缓存（后台心跳里刷，FATFS 遍历不进 LVGL 任务）。
         * 没插卡 / 卡在但容量读不出（exFAT）→ "-"。GB 保留一位小数，沿用 shell 的写法。 */
        {
            uint64_t tf_total = 0, tf_free = 0;
            if (bsp_sdcard_usage(&tf_total, &tf_free)) {
                const uint64_t used = tf_total > tf_free ? tf_total - tf_free : 0u;
                set_txt_fmt(s_in_sd, i18n_t(I_SDCARD_FMT),
                            (unsigned)(used / 1048576u),
                            (unsigned)((used % 1048576u) * 10u / 1048576u),
                            (unsigned)(tf_total / 1048576u),
                            (unsigned)((tf_total % 1048576u) * 10u / 1048576u));
            } else {
                set_txt(s_in_sd, "-");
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
    /* 返回胶囊放大到 132×48（原 108×40），文字用 UI_F_BASE，触控更好按。
     * y=30 让胶囊在顶部 92 px 区域内垂直居中。 */
    lv_obj_t *back = pill(page, 20, 30, 132, 48, C_CARD, LV_OPA_COVER);
    lv_obj_set_style_border_width(back, 1, LV_PART_MAIN);
    lv_obj_set_style_border_color(back, lv_color_hex(C_LINE), LV_PART_MAIN);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_set_ext_click_area(back, 8);   /* 再扩一圈触控余量 */

    lv_obj_t *bl = mk_label(back);
    lv_label_set_text(bl, i18n_t(S_BACK));
    lv_obj_set_style_text_font(bl, UI_F_BASE, LV_PART_MAIN);
    lv_obj_set_style_text_color(bl, lv_color_hex(C_BLUE), LV_PART_MAIN);
    lv_obj_center(bl);

    /* 应用内标题统一水平居中（原来跟在返回键右侧 148 px 处）。
     * 固定占满整屏宽度再居中，中英文/不同标题长度都能对到屏幕中线。 */
    lv_obj_t *tl = text(page, title, UI_F_LARGE, C_TXT, 0, 34);
    lv_obj_set_width(tl, BSP_LCD_H_RES);
    lv_obj_set_style_text_align(tl, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);

    if (chip_out != NULL) {
        /* 设备页右上角计数：放大到 UI_F_BASE（22/20），一眼能看清台数 */
        *chip_out = text(page, "", UI_F_BASE, C_SUB, 0, 46);
        lv_obj_align(*chip_out, LV_ALIGN_TOP_RIGHT, -24, 44);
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
    /* 设备页标题栏只留计数胶囊（header 里已 align 到 TOP_RIGHT -24,46）。
     * 原"立即扫描"按钮已移除：自动扫描常开，设备上电即入表，无需手动触发。 */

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
    if (s_special_mode) {
        /* 特殊版本标注：紧跟居中标题右侧。橙底白字（原先淡橙底+橙字对比度太低） */
        const char *bt = i18n_t(MODE_SPECIAL);
        const int tw = text_w(i18n_t(U_TITLE), UI_F_LARGE);
        const int bw = text_w(bt, UI_F_SMALL) + 28;
        int bx = BSP_LCD_H_RES / 2 + tw / 2 + 14;
        if (bx + bw > BSP_LCD_H_RES - 12) {
            bx = BSP_LCD_H_RES - 12 - bw;
        }
        lv_obj_t *bd = pill(s_page[APP_UPGRADE], bx, 34, bw, 36, C_ORANGE, LV_OPA_COVER);
        lv_obj_t *bl = mk_label(bd);
        lv_label_set_text(bl, bt);
        lv_obj_set_style_text_font(bl, UI_F_SMALL, LV_PART_MAIN);
        lv_obj_set_style_text_color(bl, lv_color_hex(0xFFFFFF), LV_PART_MAIN);
        lv_obj_center(bl);
    }
    /* 两套模式共用同一张全自动升级页（特殊版本只是固件源与判版规则不同） */
    build_upgrade(s_page[APP_UPGRADE]);

    header(s_page[APP_INFO], i18n_t(I_TITLE), NULL);
    build_info(s_page[APP_INFO]);

    header(s_page[APP_SETTINGS], i18n_t(SET_TITLE), NULL);
    build_settings(s_page[APP_SETTINGS]);

    /* 语言是设置下的子页：文案和字体都要跟着语言变，所以也走整页重建 */
    header(s_page[APP_LANG], i18n_t(SET_LANGUAGE), NULL);
    build_lang(s_page[APP_LANG]);

    /* 时区子页：单选 UTC 偏移，选中后写回 RTC + NVS */
    header(s_page[APP_TZ], i18n_t(SET_TIMEZONE), NULL);
    build_tz(s_page[APP_TZ]);

    /* 亮度子页：标题复用"亮度"这一条文案 */
    header(s_page[APP_BRIGHT], i18n_t(SET_BRIGHTNESS), NULL);
    build_bright(s_page[APP_BRIGHT]);

    /* WiFi 子页：标题就是 "WiFi" */
    header(s_page[APP_WIFI], i18n_t(W_WIFI), NULL);
    build_wifi(s_page[APP_WIFI]);

    /* 关于子页：应用信息 + 本机固件升级（进页面才开热点） */
    header(s_page[APP_ABOUT], i18n_t(SET_ABOUT), NULL);
    build_about(s_page[APP_ABOUT]);

    /* 固件更新子页：拉最新清单 / 下载新固件 / 删除旧固件 */
    header(s_page[APP_FW], i18n_t(SET_FW), NULL);
    build_fw(s_page[APP_FW]);

    /* 设备发现子页：mDNS / IP Scan + Auto Scan + 立即扫描 */
    header(s_page[APP_DISC], i18n_t(SET_DISCOVERY), NULL);
    build_disc(s_page[APP_DISC]);

    /* 文件浏览子页：TF 卡目录树（只读，两种模式都可进入） */
    header(s_page[APP_FILES], i18n_t(SET_FILES), NULL);
    build_files(s_page[APP_FILES]);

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
    s_in_mem_shown   = -1;
    s_flash_shown    = -1;
    s_busy_shown     = -1;
    s_lan_key        = -1;
    s_lan_drawn      = -1;      /* 图标是新建的对象，必须重画一次 */
    s_lan_fg_drawn   = 0;

    /* 这三个是新页面里的新对象，旧指针必须清掉：
     * rebuild 期间若 400 ms 定时器或滑块回调进来，写旧对象就是野指针；
     * 手势那边也会用 s_br_slider 算命中带，留着旧指针更危险。 */
    s_br_slider  = NULL;
    s_br_pct     = NULL;
    s_set_br_val = NULL;

    /* 升级页的控件都是新对象，重建后必须清掉旧指针。
     * s_upg_sel_ip 不清：那是"升哪一台"的语义，换语言重建界面不该把选择丢掉。 */
    s_upg_sb_dev  = NULL;
    s_upg_sb_done = NULL;
    s_upg_sb_todo = NULL;
    s_upg_sb_fail = NULL;
    s_upg_list    = NULL;
    s_upg_state   = NULL;
    s_upg_btn     = NULL;
    s_upg_btn_lbl = NULL;
    for (int i = 0; i < APP_DEV_MAX; i++) {
        s_upg_row_bg[i]    = NULL;
        s_upg_row_dot[i]   = NULL;
        s_upg_row_st[i]    = NULL;
        s_upg_row_pct[i]   = -1;
        s_upg_row_bgcol[i] = 0xFFFFFFFFu;
        s_upg_row_stcol[i] = 0xFFFFFFFFu;
    }
    s_upg_row_n     = 0;
    s_upg_col_shown = 0xFFFFFFFFu;
    s_upg_btn_kind  = 0;
    s_upg_sig       = 0;
    s_upg_have_sig  = false;
    /* 自动流程不因换语言而重置：正在跑的那一轮不能被打断；
     * 状态机本身（s_fwp_st 等）也不清，后面只复位新页面控件的指针和判重缓存。 */
    s_upg_entered   = false;
    s_upg_block_key = 0;
    s_upg_store_ready = true;
    s_upg_scan_gen    = 0;
    /* 确认框挂在 layer_top，重建时 screen 清理不到，必须显式拆掉 */
    upg_confirm_close();
    mode_special_close();
    s_upg_modal_back = false;
    s_upg_force_back = false;

    /* 设置页升级模式那一行是新对象，旧指针必须清掉 */
    s_mode_sw      = NULL;
    s_set_mode_val = NULL;

    s_fwp_status  = NULL;
    s_fwp_detail  = NULL;
    s_fwp_bar     = NULL;
    s_fwp_prog    = NULL;
    s_fwp_btn     = NULL;
    s_fwp_btn_lbl = NULL;
    s_fwp_btn_kind  = -1;
    s_fwp_bar_shown = -1;
    s_fwp_bar_pct   = -1;
    s_fwp_prog_us   = 0;
    s_fwp_prog_pct  = -1;
    s_fwp_prog_cur  = -2;
    s_fwp_col_shown = 0xFFFFFFFFu;
    for (int i = 0; i < FWP_CMP_N; i++) {
        s_fwp_c_mod[i]    = NULL;
        s_fwp_c_online[i] = NULL;
        s_fwp_c_card[i]   = NULL;
        s_fwp_c_st[i]     = NULL;
        s_fwp_c_col[i]    = 0xFFFFFFFFu;
    }
    for (int i = 0; i < FWP_TAB_N; i++) {
        s_fwp_tab[i]     = NULL;
        s_fwp_tab_lbl[i] = NULL;
        s_fwp_tab_on[i]  = -1;
    }

    /* 桌面状态卡已撤掉：原来这里的 s_home_* label 指针不再存在，
     * 桌面只剩四个放大图标（随主屏一起被 lv_obj_clean 删掉，无缓存指针）。 */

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

    /* 设备发现页（APP_DISC）：指针全部换新，圆点样式判重复位 */
    s_disc_val        = NULL;
    s_disc_dot_mdns   = NULL;
    s_disc_dot_ip     = NULL;
    s_disc_lbl_mdns   = NULL;
    s_disc_lbl_ip     = NULL;
    s_disc_mdns_addr_val = NULL;
    s_disc_addr_val   = NULL;
    s_disc_status     = NULL;
    s_disc_hint       = NULL;
    s_disc_ic_ip      = NULL;
    s_disc_drawn_mode = -1;
    disc_addr_close();
    /* 固件更新页的内部存储确认弹窗同样挂在 lv_layer_top，重建时显式拆掉 */
    int_dl_close();

    /* 文件浏览子页：行 label 都是新对象，判重缓存归位；扫描状态保留 */
    for (int i = 0; i < FL_ENTRY_MAX; i++) {
        s_fl_row[i] = NULL;
    }
    s_fl_path_lbl  = NULL;
    s_fl_status    = NULL;
    s_fl_list      = NULL;
    s_fl_drawn_gen = 0;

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

    /* 升级模式（正常 / 特殊）同样先读回再建界面：两套模式共用升级页，
     * 区别在判版规则与固件源 —— 特殊版要先把固件扫描源切到 SD special。 */
    mode_load();
    if (s_special_mode) {
        fw_store_set_special(true);
    }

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
