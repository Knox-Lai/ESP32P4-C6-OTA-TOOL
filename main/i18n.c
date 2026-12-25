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
 *
 * 英文文案统一 Sentence case：普通单词只大写句首（如 "Device discovery"、
 * "Firmware update"），专有名词/缩写（WiFi、mDNS、IP Scan、DHCP、OTA 等）保留原写法。
 */
#include <stdbool.h>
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
/* D_FW              */ { "%u.%u.%u.%u",                                "%u.%u.%u.%u" },
/* D_FW_NONE         */ { "fw -",                                     "固件 -" },

/* DT_TITLE          */ { "Device",                                   "设备详情" },
/* 下面这些标签两列故意写成同一串：都是 /device 的字段名，
 * 技术字段名不该翻译，否则界面上又查不回文档。 */
/* DT_MODEL          */ { "systemType",                               "systemType" },
/* DT_IP             */ { "IP",                                       "IP" },
/* DT_FW_IOTM        */ { "iotmVer",                                  "iotmVer" },
/* DT_FW_SCM         */ { "scmVer",                                   "scmVer" },
/* DT_REST_VER       */ { "restVer",                                  "restVer" },
/* DT_DATE_CODE      */ { "dateCode",                                 "dateCode" },
/* DT_ACC            */ { "accessoryType",                            "accessoryType" },
/* DT_HOST           */ { "deviceName",                               "deviceName" },
/* DT_MAC            */ { "staMac",                                   "staMac" },
/* DT_AP_MAC         */ { "apMac",                                    "apMac" },
/* DT_BLE_MAC        */ { "bleMac",                                   "bleMac" },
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
/* I_SDCARD          */ { "TF CARD",                                  "TF 卡" },
/* I_SDCARD_FMT      */ { "used %u.%u / %u.%u GB",                   "已用 %u.%u / 共 %u.%u GB" },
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
/* SET_DISPLAY       */ { "Display",                                  "显示" },
/* SET_BRIGHTNESS    */ { "Brightness",                               "亮度" },
/* SET_GENERAL       */ { "General",                                  "通用" },
/* SET_LANGUAGE      */ { "Language",                                 "语言" },
/* SET_LANG_ZH       */ { "Simplified Chinese",                       "简体中文" },
/* SET_LANG_EN       */ { "English",                                  "English" },
/* SET_ABOUT         */ { "About",                                    "关于" },
/* SET_ABOUT_HINT    */ { "Serial console: type help for commands.   Swipe from the left third of the screen to go back.",
                                                                        "串口控制台输入 help 查看命令。在屏幕左侧三分之一区域内横滑可返回上一页。" },

/* H_SYS_STATUS      */ { "System",                                   "系统状态" },
/* H_CPU             */ { "CPU",                                      "CPU" },
/* H_MEM             */ { "Internal RAM",                              "内部 RAM" },
/* H_TF              */ { "TF card",                                  "TF 卡" },
/* H_TF_NONE         */ { "Not inserted",                             "未插入" },

/* SET_NETWORK       */ { "Network",                                  "网络" },
/* W_WIFI            */ { "WiFi",                                     "WiFi" },
/* W_AVAILABLE       */ { "Available networks",                       "可用网络" },
/* W_ON              */ { "On",                                       "开启" },
/* W_OFF             */ { "Off",                                      "关闭" },
/* W_SCANNING        */ { "Scanning...",                              "扫描中…" },
/* W_CONNECTING      */ { "Connecting...",                            "连接中…" },
/* W_CONNECTED       */ { "Connected",                                "已连接" },
/* W_NOT_CONNECTED   */ { "Not connected",                            "未连接" },
/* W_FAILED          */ { "Failed",                                   "连接失败" },
/* W_UNAVAILABLE     */ { "Unavailable",                              "不可用" },
/* W_OPEN            */ { "Open",                                     "开放网络" },
/* W_PASSWORD        */ { "Password",                                 "密码" },
/* W_CONNECT         */ { "Connect",                                  "连接" },
/* W_CANCEL          */ { "Cancel",                                   "取消" },
/* W_DISCONNECT      */ { "Disconnect",                               "断开" },
/* W_FORGET          */ { "Forget",                                   "忘记" },
/* W_HINT            */ { "Tap a network to connect.  Saved networks reconnect at power-on.   Wi-Fi is the uplink for firmware downloads; the Ethernet port keeps running its own DHCP server.",
                                                                        "点击网络名称连接；已保存的网络开机会自动重连。WiFi 用于从服务器下载固件，网口上的 DHCP 服务不受影响。" },
/* W_NO_AP           */ { "No network found.  Scan again.",            "未发现网络，请重新扫描。" },
/* W_SAVED           */ { "Saved",                                    "已保存" },
/* W_SCAN            */ { "Scan",                                     "扫描" },
/* W_KNOWN           */ { "Known networks",                           "已知网络" },
/* W_OTHER           */ { "Other networks",                           "其他网络" },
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
/* AB_DEVICE         */ { "Device",                                     "设备信息" },
/* AB_VERSION        */ { "Current version",                            "当前版本" },
/* AB_PRODUCT        */ { "Product",                                    "产品名称" },
/* AB_SELF_OTA       */ { "Local update",                               "本机固件升级" },
/* AB_AP_SSID        */ { "Hotspot",                                    "无线热点" },
/* AB_AP_PASS        */ { "Password",                                   "热点密码" },
/* AB_AP_URL         */ { "Web page",                                   "网页地址" },
/* AB_ST_STARTING    */ { "Starting hotspot...",                        "正在启动热点…" },
/* AB_ST_WAIT        */ { "Waiting for phone...",                       "等待手机连接…" },
/* AB_ST_UPLOAD      */ { "Receiving firmware...",                      "正在接收固件…" },
/* AB_ST_VERIFY      */ { "Verifying image...",                         "正在校验固件…" },
/* AB_ST_DONE        */ { "Done, rebooting...",                         "升级完成，正在重启…" },
/* AB_ST_FAIL        */ { "Update failed",                              "升级失败" },
/* AB_ERR_AP         */ { "Hotspot failed: WiFi unavailable",           "热点启动失败：WiFi 不可用" },
/* AB_ERR_HTTP       */ { "Web server failed",                          "网页服务启动失败" },
/* AB_ERR_NO_PART    */ { "No OTA slot available",                      "没有可用的 OTA 分区" },
/* AB_ERR_BEGIN      */ { "Cannot open OTA slot",                       "无法打开 OTA 分区" },
/* AB_ERR_WRITE      */ { "Write failed, try again",                    "写入失败，请重试" },
/* AB_ERR_IMAGE      */ { "Invalid image, not for this device",         "固件不匹配本机" },
/* AB_TIP            */ { "- Join the hotspot and open the address above in a phone browser\n- Pick the .bin file and upload it\n- Do not power off during the update",
                         "• 连接上方热点，用手机浏览器打开地址\n• 选择 .bin 固件文件并上传\n• 升级过程中请勿断电" },
/* W_UNNAMED         */ { "(no name)",                                  "(无名称)" },
/* U_FW_TITLE        */ { "Firmware",                                   "固件" },
/* U_FW_EMPTY        */ { "No .bin on TF card",                         "没有固件文件" },
/* U_PICK_FMT        */ { "%d selected",                                "已选 %d 台" },
/* U_START_N         */ { "Start (%d)",                                 "开始升级（%d 台）" },
/* U_CANCEL          */ { "Cancel",                                     "取消" },
/* U_WAIT_Q          */ { "Waiting",                                    "等待" },
/* U_UPGRADING       */ { "Updating",                                   "升级中" },
/* U_PICK_HINT       */ { "select devices first",                       "请先选择设备" },
/* U_SUM_FMT         */ { "ok %d   fail %d",                            "成功 %d   失败 %d" },
/* U_LATEST          */ { "up to date",                                 "已是最新" },
/* U_DL              */ { "Download",                                   "下载" },
/* U_DL_RUN          */ { "Downloading",                                "下载中" },
/* U_DL_DONE         */ { "download done",                              "下载完成" },
/* U_DL_FAIL         */ { "download failed",                            "下载失败" },

/* 升级页版本对比块。英文列故意写短：这两行右侧还要放版本号，
 * 标签占太宽会把值挤出去（值靠右对齐，标签只占左边一截）。 */
/* U_VER_NOW         */ { "device running",                             "设备当前运行" },
/* U_VER_CARD        */ { "TF card",                                    "TF卡" },
/* U_VER_NEW         */ { "newer",                                      "可升级" },
/* U_VER_LOW         */ { "older than device",                          "版本更低" },
/* U_CONFIRM         */ { "Confirm",                                    "确认" },

/* 降级：卡上包比设备旧。第二条是"再点一次到底确认什么"的说明 ——
 * 只把按钮从"开始升级"改成"确认"，没人知道在确认什么。 */
/* U_DL_NEW          */ { "Get latest",                                 "下载最新" },
/* U_DG_WARN         */ { "older than device; upgrade will downgrade",   "版本更低，升级会降级刷写" },
/* U_DG_TIP          */ { "tap again to confirm downgrade",              "再点一次按钮即确认降级" },
/* U_DG_CONFIRM      */ { "Downgrade",                                  "确认降级" },

/* 第二级对比：卡上 vs 线上（清单） */
/* U_VER_ONLINE      */ { "online",                                     "线上" },
/* U_CARD_OLD        */ { "not latest",                                 "非最新" },
/* U_CARD_OK         */ { "latest",                                     "最新" },
/* U_VER_ONLINE_NEW  */ { "newer online",                               "线上有新版" },

/* 回读确认：等设备重启上线 + 四种结论。英文列都很短，这一行下面还压着
 * 文件名/版本号，长了会被 440 宽裁掉。 */
/* U_WAIT_FOR        */ { "waiting for",                                "等待" },
/* U_STILL           */ { "still",                                      "仍是" },
/* U_NOT_APPLIED     */ { "not applied",                                "未生效" },
/* U_NOT_CONFIRMED   */ { "unconfirmed",                                "未确认" },
/* U_DEV_OFFLINE     */ { "device is offline",                          "设备未上线" },
/* U_NOT_VERIFIED    */ { "not verified",                               "未校验" },

/* OTA 失败原因。英文列尽量短：这一行下面还压着文件名/耗时，太长会截断。
 * 中文列和服务端 result 码的官方说法对齐，串口日志里那套中文保持不动。 */
/* O_ERR_ARG         */ { "bad file or args",                           "参数或文件无效" },
/* O_ERR_FILE        */ { "cannot read file",                           "读文件失败" },
/* O_ERR_CONN        */ { "cannot connect",                             "连不上设备" },
/* O_ERR_HTTP        */ { "bad response",                               "响应异常" },
/* O_ERR_DEVICE      */ { "device refused",                             "设备拒绝" },
/* O_ERR_TIMEOUT     */ { "no response in time",                        "等响应超时" },
/* O_ERR_UNKNOWN     */ { "unknown error",                              "未知错误" },
/* O_RES_NONE        */ { "no reply from device",                       "无响应" },
/* O_RES_DEVFAIL     */ { "device failed",                              "设备执行失败" },
/* O_RES_NOSTART     */ { "update not started",                         "更新未启动" },
/* O_RES_IMGBAD      */ { "image check failed",                         "镜像校验失败" },
/* O_RES_FINISH      */ { "finish failed",                              "结束失败" },
/* O_RES_SETBOOT     */ { "set boot slot failed",                       "设置启动分区失败" },
/* O_RES_BUSY        */ { "update already running",                     "已有升级在进行" },
/* O_RES_NOPART      */ { "no OTA slot",                                "找不到升级分区" },
/* O_RES_TOOBIG      */ { "image too large",                            "镜像过大" },
/* O_RES_START       */ { "start update failed",                        "启动更新失败" },
/* O_RES_ARG         */ { "invalid argument",                           "参数无效" },
/* O_RES_WRITE       */ { "write failed",                               "写入失败" },
/* O_RES_UNKNOWN     */ { "unknown result",                             "未知返回码" },

/* U_ASK_SYNC        */ { "Fetch the latest firmware online?",
                                                                    "是否从线上拉取最新固件？" },
/* U_ASK_SYNC_HINT   */ { "", "" },   /* 旧的两行说明已撤掉（现场嫌长），保留占位 */
/* U_ASK_FETCH       */ { "Fetch latest",                               "拉取最新固件" },
/* U_ASK_LOCAL       */ { "Use local files",                            "使用本地固件" },
/* U_PLAN_SUM_FMT    */ { "%d module(s) to upgrade",                    "需升级 %d 个模块" },
/* U_PLAN_NONE       */ { "all up to date",                             "无需升级" },
/* U_PLAN_ANALYZING  */ { "Analyzing...",                               "分析中…" },
/* U_PLAN_SYNCING    */ { "Fetching manifest...",                       "拉取清单中…" },
/* U_PLAN_DONE       */ { "Upgrade finished",                           "升级完成" },
/* U_PLAN_SUM2_FMT   */ { "ok %d   current %d   skipped %d   failed %d",
                                                                        "成功 %d   已最新 %d   未执行 %d   失败 %d" },
/* U_MF_FMT          */ { "manifest %s",                                "清单 %s" },
/* U_MF_NONE         */ { "no manifest",                                "无清单" },
/* U_SYNC_OK         */ { "manifest updated",                           "清单已更新" },
/* U_SYNC_FAIL       */ { "fetch failed, using local",                  "拉取失败，用本地清单" },
/* U_DL_FW           */ { "Download files",                             "下载固件" },
/* U_ST_PENDING      */ { "pending",                                    "待升级" },
/* U_ST_NOFW         */ { "no file",                                    "缺固件" },
/* U_ST_HIGHER       */ { "newer on device",                            "版本更高" },
/* U_ST_VERUNK       */ { "version ?",                                  "版本未知" },
/* U_ST_NOMF         */ { "no target",                                  "无清单" },
/* U_ST_PAUSED       */ { "paused",                                     "已暂停" },

/* 升级页（全自动）：看板上只留普通人看得懂的字。英文只有 ASCII，别写 · 或 →。 */
/* U_PENDING_UP      */ { "pending",                                    "待升级" },
/* U_SB_DEV_FMT      */ { "online %d",                                  "接入 %d 台" },
/* U_SB_DONE_FMT     */ { "done %d",                                    "完成 %d" },
/* U_SB_TODO_FMT     */ { "pending %d",                                 "待升级 %d" },
/* U_SB_FAIL_FMT     */ { "failed %d",                                  "失败 %d" },
/* U_MSG_TITLE       */ { "Notice",                                     "提示" },
/* U_MSG_OK          */ { "OK",                                         "知道了" },
/* U_ERR_NO_SD       */ { "No SD card.  Insert a card and try again.",
                                                                    "未检测到 SD 卡，插卡后再试" },
/* U_ERR_NO_NET      */ { "No network.  Cannot fetch firmware online.",
                                                                    "网络未连接，无法拉取线上固件" },
/* U_ERR_SYNC        */ { "Fetch failed.  Check the network.",
                                                                    "拉取失败，请检查网络" },
/* U_ERR_DL          */ { "Download failed.  Check network / SD card.",
                                                                    "固件下载失败，请检查网络或 SD 卡" },
/* U_AUTO_WAIT       */ { "Waiting for devices...",                     "等待设备接入…" },
/* U_PREPARING       */ { "Preparing...",                               "准备中…" },
/* U_VERIFYING       */ { "Verifying...",                               "确认中…" },
/* U_ALL_DONE        */ { "All units upgraded",                         "全部升级完成" },
/* U_FAIL_N_FMT      */ { "%d unit(s) failed, please retry",            "%d 台未成功，请重试" },
/* U_RETRY           */ { "Retry",                                      "重试" },
/* U_FW_LATEST       */ { "Firmware already up to date",                "已是最新固件" },

/* 设置 → 固件更新。英文列只能写 ASCII，别出现 % 以外的符号。 */
/* SET_FW            */ { "Firmware update",                            "固件更新" },
/* FW_NEED_FMT       */ { "Needs update: %d firmware file(s) missing",
                                                                    "需要拉取最新固件：缺 %d 个包" },
/* FW_BTN_DL         */ { "Download latest firmware",                  "下载最新固件" },
/* FW_DONE_FMT       */ { "Downloaded %d, skipped %d, removed old %d",
                                                                    "已下载 %d，跳过 %d，删除旧固件 %d" },
/* FW_BUSY_UPG       */ { "Upgrade in progress, try again later",      "设备正在升级，请稍后再试" },
/* FW_HINT           */ { "- Fetch the latest manifest online\n- Download missing firmware\n- Remove old versions on the TF card",
                                                                    "• 从线上拉取最新固件清单\n• 下载缺少的固件\n• 删除卡上旧版本的固件" },

/* 设置 → 设备发现（mDNS / IP Scan）。英文列只能写 ASCII。 */
/* SET_DISCOVERY     */ { "Device discovery",                          "设备发现" },
/* DISC_SEC_MODE */ { "Discovery mode",                            "发现方式" },
/* DISC_LBL_MDNS    */ { "mDNS",                                      "mDNS" },
/* DISC_LBL_IPSCAN  */ { "IP Scan",                                   "IP Scan" },
/* DISC_AUTO         */ { "Auto scan",                                 "自动扫描" },
/* DISC_SCAN_NOW     */ { "Scan now",                                  "立即扫描" },
/* DISC_ON           */ { "On",                                        "开启" },
/* DISC_OFF          */ { "Off",                                       "关闭" },
/* DISC_SCANNING     */ { "Scanning...",                               "扫描中…" },
/* DISC_NOT_SCANNED  */ { "Not scanned yet",                           "尚未扫描" },
/* DISC_FOUND_FMT    */ { "%d device(s) found",                        "已发现 %d 台" },
/* DISC_NO_ANSWER    */ { "No mDNS response",                          "未收到 mDNS 应答" },
/* DISC_NO_IP        */ { "Waiting for Ethernet DHCP",                 "等待以太网 DHCP 地址" },
/* DISC_HINT_MDNS    */ { "- mDNS relies on multicast; keep tool and devices on the same LAN\n- Switches or APs that block multicast cause no response\n- Switch to IP Scan when there is no response",
                                                                    "• mDNS 依赖组播，工具与设备需在同一局域网\n• 交换机或 AP 阻断组播时会收不到应答\n• 收不到应答时请切换到 IP Scan" },
/* DISC_HINT_IPSCAN  */ { "- With a DHCP IP, scans the tool's own subnet over TCP 80 (no multicast or ICMP)\n- Without a DHCP IP, uses the DHCP host address as static IP and runs a DHCP server for devices\n- Both modes scan only the /24 subnet",
                                                                    "• 已从路由器获得 IP 时，直接扫描本机所在网段（TCP 80，不依赖组播与 ICMP）\n• 未获得 DHCP 地址时，用 DHCP 主机地址作静态 IP 并启动 DHCP Server 给直连设备分配\n• 两种模式都只扫描 /24 网段的 TCP 80" },
/* I_DISC            */ { "Discovery",                                 "设备发现" },
/* I_DISC_FMT        */ { "%s, %d",                                    "%s，%d 台" },
/* DISC_ADDR_LBL     */ { "DHCP host address",                            "DHCP 主机地址" },
/* DISC_MDNS_ADDR_LBL*/ { "DHCP address",                                "DHCP 地址" },
/* DISC_ADDR_NONE    */ { "Not assigned",                                "未分配" },
/* DISC_ADDR_AUTO    */ { "Auto (DHCP)",                               "自动 (DHCP)" },
/* DISC_ADDR_TIP     */ { "The tool's own address as DHCP host in IP Scan. Used as static IP with a DHCP server only when no router DHCP address is available.",
                                                                    "IP Scan 时本机作为 DHCP 主机的地址；仅在未从路由器获得 DHCP 地址时，用作静态 IP 并启动 DHCP Server。" },
/* DISC_ADDR_BAD     */ { "Invalid IPv4 address",                      "IPv4 地址无效" },
/* DISC_SAVE         */ { "Save",                                      "保存" },
/* DISC_WAIT_LINK    */ { "Waiting for Ethernet link",                 "等待以太网链路" },

/* 设置 → 固件更新：线上 vs TF 卡版本对比 */
/* FW_CMP_MODULE      */ { "Module",                                   "模块" },
/* FW_CMP_ONLINE      */ { "Online",                                   "线上" },
/* FW_CMP_CARD        */ { "TF card",                                  "卡上" },
/* FW_CMP_STATUS      */ { "Status",                                   "状态" },
/* FW_CMP_LATEST      */ { "Up to date",                               "已最新" },
/* FW_CMP_UPDATE      */ { "Update",                                   "需更新" },
/* FW_CMP_MISSING     */ { "Not downloaded",                           "未下载" },
/* FW_CMP_NEWER       */ { "Newer",                                    "高于线上" },
/* FW_CMP_NO_MANIFEST */ { "No manifest",                              "无清单" },

/* 设置 → 升级模式（特殊版本 = 只从 TF 卡 special 目录取固件、按模块单刷、关闭固件校验） */
/* SET_UPG_MODE      */ { "Upgrade mode",                              "升级模式" },
/* MODE_NORMAL       */ { "Normal",                                    "正常版本" },
/* MODE_SPECIAL      */ { "Special",                                   "特殊版本" },
/* O_ERR_VERIFY_OFF  */ { "Disable verify failed",                     "关闭固件校验失败" },

/* 设置页"固件"分组 + 固件更新行右侧在线检查结果 */
/* SET_FIRMWARE      */ { "Firmware",                                  "固件" },
/* FW_CHK_RUNNING    */ { "Checking...",                               "检查中…" },
/* FW_CHK_AVAIL_FMT  */ { "%d update(s) available",                    "有 %d 个可更新" },
/* FW_CHK_LATEST     */ { "Up to date",                                "已是最新" },

/* 升级页：左下角正在推送的固件 + 升级中返回/取消的二次确认 */
/* U_PUSH_FMT        */ { "Pushing %s %d%%  %s",                        "正在推送 %s %d%% · %s" },  /* %s=固件文件名 %d=百分比 %s=设备名 */
/* U_CANCEL_TITLE    */ { "Cancel upgrade?",                            "取消升级？" },
/* U_CANCEL_MSG      */ { "Upgrade in progress. Cancelling will stop the current task.",
                                                                        "正在升级中，取消会中断当前任务。" },
/* U_KEEP_UPG        */ { "Keep upgrading",                             "继续升级" },
/* U_CANCEL_UPG      */ { "Cancel upgrade",                             "取消升级" },

/* 设置 → 文件（TF 卡目录浏览器，两种模式常驻） */
/* SET_FILES         */ { "Files",                                      "文件" },
/* FL_PARENT         */ { "..",                                         ".." },
/* FL_UPPER          */ { "Up",                                         "上层" },
/* FL_EMPTY          */ { "Empty folder",                               "空目录" },
/* FL_NO_SD          */ { "No TF card detected",                        "未检测到 TF 卡" },
/* FL_HINT           */ { "Read-only browsing. Card files are not modified.",
                                                                        "只读浏览，不改动卡上文件" },
/* FL_COUNT_FMT      */ { "%d items",                                   "%d 项" },

/* 设置 → 时区 */
/* SET_TIMEZONE      */ { "Time zone",                                  "时区" },
/* TZ_HINT           */ { "Takes effect at once; saved to RTC and NVS.",
                                                                        "切换后立即生效，并保存到 RTC" },

/* 切换到特殊版本时的三条须知确认框 */
/* MODE_SPECIAL_TITLE */ { "Switch to Special version?",                "切换到特殊版本？" },
/* MODE_SPECIAL_TIP1  */ { "1. Upgrade allowed regardless of version in Special mode",
                                                                        "1. 特殊版本下不论版本高低都可以进行升级" },
/* MODE_SPECIAL_TIP2  */ { "2. Firmware comes from the special folder on the SD card",
                                                                        "2. 切换为 special，固件将来自 SD 卡的 special 目录" },
/* MODE_SPECIAL_TIP3  */ { "3. Put only one firmware file in each module folder",
                                                                        "3. 对应模块的文件夹下只能放一个固件" },

/* 无 SD 卡内部存储升级 + 固件来源标注（英文保持纯 ASCII） */
/* SRC_SD_FW          */ { "File source: SD card firmware",              "文件来源：SD 卡 firmware" },
/* SRC_SD_SPECIAL     */ { "File source: SD card special",               "文件来源：SD 卡 special" },
/* SRC_INT            */ { "File source: Internal storage",              "文件来源：内部存储" },
/* FW_INT_TIP1        */ { "1. No SD card inserted. Firmware will be saved to internal storage",
                                                                        "1. 当前没有 SD 卡，固件将保存在内部存储" },
/* FW_INT_TIP2        */ { "2. Internal storage holds all firmware for only one product",
                                                                        "2. 内部存储的大小只能够存储一款产品的所有固件" },
/* FW_INT_TIP3        */ { "3. To switch products, download again",
                                                                        "3. 如果要切换产品请重新下载" },
/* FW_INT_SWITCH_FMT  */ { "Will remove %s firmware to download %s",     "将清除 %s 的固件以下载 %s" },
/* FW_INT_PURGE_FMT   */ { "Removed %s firmware: %d file(s) (%u KB)",
                                                                        "已清除 %s 的 %d 个固件（%u KB）" },
/* FW_DONE_INT_FMT    */ { "Downloaded %d, skipped %d; %s",              "已下载 %d，跳过 %d；%s" },
/* FW_CMP_LOCAL       */ { "Internal",                                   "内部" },
/* U_ERR_NO_FW        */ { "No firmware available",                      "没有可用固件" },
/* FW_INT_DL_TITLE    */ { "Internal storage holds one product",         "内部存储仅保留一款产品" },
/* FW_INT_TARGET_FMT  */ { "Download %s firmware",                       "将下载 %s 的固件" },
/* FW_INT_CONFIRM     */ { "Download",                                   "继续下载" },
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

/**
 * UI_TXT_XLARGE 专用字体：34 px ASCII + 缺字回退到 30 px 中文全字库。
 *
 * 为什么不按语言分开：中文没有 36 px 档 —— 全字库要多吃约 900 KB，而 app
 * 分区只剩约 1 MB。XLARGE 目前只用于详情页 deviceName / systemType 两格，
 * 它们的值（WAC_CS_7E2FD0 / colorscaping）都是 ASCII；只有当设备被改过中文名
 * 时才会走到 fallback，那时画 30 px 中文，既不出方框、也不会比标签还小。
 *
 * 结构体是拷贝而不是改原字体：ui_font_en_34 是 const，字模数组仍指向它，
 * 这里只多存一份 lv_font_t 头和 fallback 指针（约 100 字节）。
 */
static lv_font_t s_font_xl;
static bool      s_font_xl_ready;

static const lv_font_t *font_xl(void)
{
    if (!s_font_xl_ready) {
        s_font_xl = ui_font_en_34;
        s_font_xl.fallback = &ui_font_zh_30;
        s_font_xl_ready = true;
    }
    return &s_font_xl;
}

const lv_font_t *i18n_font(ui_txt_size_t size)
{
    /* 这一档中英共用，所以在语言分支之前就返回 */
    if (size == UI_TXT_XLARGE) {
        return font_xl();
    }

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
