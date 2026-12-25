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
    D_FW,                 /* "%u.%u.%u.%u" */
    D_FW_NONE,

    /* 设备详情。标签直接用 /device 的字段名（英文中文都是同一串），
     * 这样界面上的字能直接和协议文档对上，不会出现文档里查不到的译名 */
    DT_TITLE,
    DT_MODEL,          /* systemType */
    DT_IP,             /* nwkState.ipAddr */
    DT_FW_IOTM,        /* iotmVer 主控固件 */
    DT_FW_SCM,         /* scmVer 子板固件 */
    DT_REST_VER,       /* restVer */
    DT_DATE_CODE,      /* dateCode */
    DT_ACC,            /* accessoryType */
    DT_HOST,           /* deviceName */
    DT_MAC,            /* staMac */
    DT_AP_MAC,         /* apMac */
    DT_BLE_MAC,        /* bleMac */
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
    I_SDCARD,             /* TF(microSD) 卡容量行标签 */
    I_SDCARD_FMT,         /* "used %u.%u / %u.%u GB"：已用 / 共，GB 保留一位小数 */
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

    /* 升级页：固件选择 + 多设备批量
     * 同样追加在末尾。这些汉字都已在中文字库子集里（未新增码点），
     * 改文案时仍然要按 tools/fontgen/gen_fonts.py 的 --range 核对。 */
    U_FW_TITLE,           /* "固件" */
    U_FW_EMPTY,           /* "没有固件文件" */
    U_PICK_FMT,           /* "已选 %d 台" */
    U_START_N,            /* "开始升级（%d 台）" */
    U_CANCEL,             /* "取消" */
    U_WAIT_Q,             /* "等待" */
    U_UPGRADING,          /* "升级中" */
    U_PICK_HINT,          /* "请先选择设备" */
    U_SUM_FMT,
    U_LATEST,             /* "已是最新"：设备回的 result=-5（与当前镜像相同） */
    U_DL,                 /* "下载"：卡里缺固件时的下载按钮 */
    U_DL_RUN,             /* "下载中" */
    U_DL_DONE,            /* "下载完成" */
    U_DL_FAIL,            /* "下载失败" */            /* "成功 %d  失败 %d" */

    /* 升级页右卡的"版本对比"块（设备当前 vs TF 卡上的包）。
     * 新增汉字：更、低、确、认 —— 加完必须重跑 tools/fontgen/gen_fonts.py，
     * 否则这四个字在 16/22/30 三档字库里都没有字形，屏上直接空白。 */
    U_VER_NOW,            /* "当前" */
    U_VER_CARD,           /* "卡上" */
    U_VER_NEW,            /* "可升级" */
    U_VER_LOW,            /* "版本更低，请确认" */
    U_CONFIRM,            /* "确认" */

    /* 降级那一路：卡上包比设备旧时，给一个"下载最新"的出口，并把
     * "再点一次按的是什么"写在界面上（只换按钮文字，用户不知道在确认啥）。
     * 新增汉字：降、级、刷、写、即 —— 同样要重跑 tools/fontgen/gen_fonts.py。 */
    U_DL_NEW,             /* "下载最新" */
    U_DG_WARN,            /* "版本更低，升级会降级刷写" */
    U_DG_TIP,             /* "再点一次按钮即确认降级" */
    U_DG_CONFIRM,         /* "确认降级" */

    /* 两级版本对比的第二级：卡上这个包 vs 清单（线上）里的最新版本。
     * 第一级（卡上 vs 设备）用上面那组，两件事不能混：
     *   卡上 0196、设备 0149、线上 0201 → "可升级"是对的，"卡上最新"是错的。
     * 新增汉字：线、非 —— 加完要重跑 tools/fontgen/gen_fonts.py。 */
    U_VER_ONLINE,         /* "线上" */
    U_CARD_OLD,           /* "非最新"：卡上落后于线上 */
    U_CARD_OK,            /* "最新"：卡上就是线上那个版本 */
    /* 卡上和设备一样、但线上还有更新的。这时候说"已是最新"是错的：
     * 设备确实没得升，可"最新"这个词属于线上那个版本。 */
    U_VER_ONLINE_NEW,     /* "线上有新版" */

    /* 回读确认那几十秒要说的话。
     * 推送完 HTTP 200 只说明"设备收下了"，真正算不算成功要看设备重启后
     * 报回的版本；这一组文案覆盖"等它起来"和四种回读结论。 */
    U_WAIT_FOR,           /* "等待"（后面跟期望版本） */
    U_STILL,              /* "仍是"（后面跟设备实际报回的版本） */
    U_NOT_APPLIED,        /* "未生效"：设备在线，但版本没变 */
    U_NOT_CONFIRMED,      /* "未确认"：一直没上线，读不到 */
    U_DEV_OFFLINE,        /* "设备未上线" */
    U_NOT_VERIFIED,       /* "未校验"：机型/文件名推不出版本，没法比对 */

    /* OTA 失败原因（升级页那一行小字）。
     * fw_ota_err_str / fw_ota_result_str 返回的是**固定中文**，只适合串口日志；
     * 英文界面用的是 ASCII 字库，直接塞进去就是"一串方块"。屏幕这一侧必须走 i18n。
     * 新增汉字：参 或 读 连 响 应 异 拒 绝 执 镜 像 校 验 置 区 找 过 写 入 返 码 */
    O_ERR_ARG,            /* "参数或文件无效" */
    O_ERR_FILE,           /* "读文件失败" */
    O_ERR_CONN,           /* "连不上设备" */
    O_ERR_HTTP,           /* "响应异常" */
    O_ERR_DEVICE,         /* "设备拒绝" */
    O_ERR_TIMEOUT,        /* "等响应超时" */
    O_ERR_UNKNOWN,        /* "未知错误" */
    O_RES_NONE,           /* "无响应" */
    O_RES_DEVFAIL,        /* "设备执行失败" */
    O_RES_NOSTART,        /* "更新未启动" */
    O_RES_IMGBAD,         /* "镜像校验失败" */
    O_RES_FINISH,         /* "结束失败" */
    O_RES_SETBOOT,        /* "设置启动分区失败" */
    O_RES_BUSY,           /* "已有升级在进行" */
    O_RES_NOPART,         /* "找不到升级分区" */
    O_RES_TOOBIG,         /* "镜像过大" */
    O_RES_START,          /* "启动更新失败" */
    O_RES_ARG,            /* "参数无效" */
    O_RES_WRITE,          /* "写入失败" */
    O_RES_UNKNOWN,        /* "未知返回码" */

    /* 自动升级（Phase 4A）：进页面询问固件来源 + 五模块计划队列 + 行状态。
     * 新增汉字：拉、取、使、需、析、计、划、模、块、清、单、缺、高、更、问、目
     * —— 加完必须重跑 tools/fontgen/gen_fonts.py，否则这些字在屏上是空白。 */
    U_ASK_SYNC,           /* "拉取线上最新固件？" */
    U_ASK_SYNC_HINT,      /* 两行说明：会更新清单、只补本机缺的；选本地则不走网络 */
    U_ASK_FETCH,          /* "拉取最新固件" */
    U_ASK_LOCAL,          /* "使用本地固件" */
    U_PLAN_SUM_FMT,       /* "需升级 %d 个模块" */
    U_PLAN_NONE,          /* "无需升级" */
    U_PLAN_ANALYZING,     /* "分析中…" */
    U_PLAN_SYNCING,       /* "拉取清单中…" */
    U_PLAN_DONE,          /* "升级完成" */
    U_PLAN_SUM2_FMT,      /* "成功 %d  已最新 %d  未执行 %d  失败 %d" */
    U_MF_FMT,             /* "清单 %s"（%s = 缓存时间） */
    U_MF_NONE,            /* "无清单" */
    U_SYNC_OK,            /* "清单已更新" */
    U_SYNC_FAIL,          /* "拉取失败，用本地清单" */
    U_DL_FW,              /* "下载固件"：卡上缺、清单里有 */
    U_ST_PENDING,         /* "待升级" */
    U_ST_NOFW,            /* "缺固件" */
    U_ST_HIGHER,          /* "版本更高" */
    U_ST_VERUNK,          /* "版本未知" */
    U_ST_NOMF,            /* "无清单" */
    U_ST_PAUSED,          /* "已暂停" */

    /* 升级页（2026-12 全自动版）：顶部状态栏 + 行内一句话状态 + 提示浮层。
     * 卡片上的"五行模块队列 / 版本号 / 模块名"全部撤掉 —— 给普通操作员用，
     * 只看"插了几台、升到哪了、有几台红的"，细节去串口 plan 看。 */
    U_PENDING_UP,         /* "待升级"（行内状态：还没轮到这一台） */
    U_SB_DEV_FMT,         /* "接入 %d 台" */
    U_SB_DONE_FMT,        /* "完成 %d" */
    U_SB_TODO_FMT,        /* "待升级 %d" */
    U_SB_FAIL_FMT,        /* "失败 %d" */
    U_MSG_TITLE,          /* "提示"（浮层小标题） */
    U_MSG_OK,             /* "知道了" */
    U_ERR_NO_SD,          /* "未检测到 SD 卡…" */
    U_ERR_NO_NET,         /* "网络未连接…" */
    U_ERR_SYNC,           /* "拉取失败，请检查网络" */
    U_ERR_DL,             /* "固件下载失败" */
    U_AUTO_WAIT,          /* "等待设备接入…" */
    U_PREPARING,          /* "准备中…" */
    U_VERIFYING,          /* "确认中…"（发完等设备重启上线并回读版本） */
    U_ALL_DONE,           /* "全部升级完成" */
    U_FAIL_N_FMT,         /* "%d 台未成功，请重试" */
    U_RETRY,              /* "重试"（跑失败/被拦下后重新走一遍询问） */
    U_FW_LATEST,          /* "已是最新固件"（卡上固件逐条比对清单后无缺件） */

    /* 设置 → 固件更新（2026-12：线上拉取/下载/清理旧固件从升级页搬来）。
     * 新增汉字：删 除 稍 包 服 务 器 线 清 —— 加完要重跑 tools/fontgen/gen_fonts.py。 */
    SET_FW,               /* 行标题 / 子页标题："固件更新" */
    FW_NEED_FMT,          /* "需要拉取最新固件：缺 %d 个包" */
    FW_BTN_DL,            /* "下载最新固件" */
    FW_DONE_FMT,          /* "已下载 %d，跳过 %d，删除旧固件 %d" */
    FW_BUSY_UPG,          /* "设备正在升级，请稍后再试" */
    FW_HINT,              /* 子页说明：拉清单 → 补缺件 → 删旧版本 */

    /* 设置 → 设备发现（mDNS / IP Scan，依据 mdns_device_discovery_development_plan.md）。
     * 新增汉字：加完要重跑 tools/fontgen/gen_fonts.py。 */
    SET_DISCOVERY,        /* 设置页网络卡行标题 / 子页标题："设备发现" */
    DISC_SEC_MODE,    /* 子页分组："发现方式" */
    DISC_LBL_MDNS,       /* "mDNS" */
    DISC_LBL_IPSCAN,     /* "IP Scan" */
    DISC_AUTO,            /* "自动扫描" */
    DISC_SCAN_NOW,        /* "立即扫描" */
    DISC_ON,              /* "开启" */
    DISC_OFF,             /* "关闭" */
    DISC_SCANNING,        /* "扫描中…" */
    DISC_NOT_SCANNED,     /* "尚未扫描" */
    DISC_FOUND_FMT,       /* "已发现 %d 台" */
    DISC_NO_ANSWER,       /* "未收到 mDNS 应答" */
    DISC_NO_IP,           /* "等待以太网 DHCP 地址" */
    DISC_HINT_MDNS,       /* mDNS 失败/使用提示 */
    DISC_HINT_IPSCAN,     /* IP Scan 说明 */
    I_DISC,               /* 信息页行标签："设备发现" */
    I_DISC_FMT,           /* 信息页取值："%s · %d 台" */
    DISC_ADDR_LBL,        /* "DHCP 主机地址"（IP Scan 下方子行 + 编辑浮层标题） */
    DISC_MDNS_ADDR_LBL,   /* "DHCP 地址"（mDNS 下方子行：路由器分配的本机地址） */
    DISC_ADDR_NONE,       /* mDNS 子行未拿到地址时显示："未分配" */
    DISC_ADDR_AUTO,       /* "自动 (DHCP)"（保留文案，当前默认用固定地址） */
    DISC_ADDR_TIP,        /* DHCP 主机地址输入浮层说明（4 段 IPv4） */
    DISC_ADDR_BAD,        /* "IPv4 地址无效" */
    DISC_SAVE,            /* "保存" */
    DISC_WAIT_LINK,       /* IP Scan 下等待以太网链路 */

    /* 设置 → 固件更新：线上（清单）与 TF 卡版本对比表 */
    FW_CMP_MODULE,        /* "模块" */
    FW_CMP_ONLINE,        /* "线上" */
    FW_CMP_CARD,          /* "卡上" */
    FW_CMP_STATUS,        /* "状态" */
    FW_CMP_LATEST,        /* "已最新" */
    FW_CMP_UPDATE,        /* "需更新" */
    FW_CMP_MISSING,       /* "未下载" */
    FW_CMP_NEWER,         /* "高于线上" */
    FW_CMP_NO_MANIFEST,   /* "无清单" */

    /* 设置 → 升级模式：正常版本 / 特殊版本（追加在末尾，避免枚举整体移位） */
    SET_UPG_MODE,         /* "升级模式"（设置页开关行） */
    MODE_NORMAL,          /* "正常版本" */
    MODE_SPECIAL,         /* "特殊版本" */
    O_ERR_VERIFY_OFF,     /* "关闭固件校验失败"（特殊版本刷写前置动作失败） */

    /* 设置页"固件"分组与固件更新行右侧的在线检查结果（追加在末尾） */
    SET_FIRMWARE,         /* "固件"分组标题（固件更新 + 升级模式） */
    FW_CHK_RUNNING,       /* "检查中…" */
    FW_CHK_AVAIL_FMT,     /* "有 %d 个可更新" */
    FW_CHK_LATEST,        /* "已是最新" */

    /* 升级页：左下角正在推送的固件 + 升级中返回/取消的二次确认（追加在末尾） */
    U_PUSH_FMT,           /* "正在推送 %s %d%% · %s"（固件文件名、百分比、设备名） */
    U_CANCEL_TITLE,       /* "取消升级？" */
    U_CANCEL_MSG,         /* "正在升级中，取消会中断当前任务。" */
    U_KEEP_UPG,           /* "继续升级"（确认框左键） */
    U_CANCEL_UPG,         /* "取消升级"（确认框右键） */

    /* 设置 → 文件（TF 卡目录浏览器，两种模式常驻，追加在末尾避免枚举移位）。
     * 只用现有字库里已有的汉字：文件 / 目录 / 上层 / 空 / 未检测到 / 只读 等。 */
    SET_FILES,            /* 设置页行标题 / 子页标题："文件" */
    FL_PARENT,            /* ".."（返回上一层） */
    FL_UPPER,             /* "上层" 徽标（列表首行） */
    FL_EMPTY,             /* "空目录" */
    FL_NO_SD,             /* "未检测到 TF 卡" */
    FL_HINT,              /* 子页说明："只读浏览，不改动卡上文件" */
    FL_COUNT_FMT,         /* "%d 项" */

    /* 设置 → 时区（追加在末尾避免枚举移位）。显示名 "UTC+8" 等是 ASCII，
     * 只用现有字库里已有的汉字：时区 / 选择 / 本机 / 立即生效 等。 */
    SET_TIMEZONE,         /* 设置页行标题 / 子页标题："时区" */
    TZ_HINT,              /* 子页说明：切换后立即写回 RTC 并保存 */

    /* 切换到特殊版本时的三条须知确认框（追加在末尾避免枚举移位） */
    MODE_SPECIAL_TITLE,   /* "切换到特殊版本？" */
    MODE_SPECIAL_TIP1,    /* "特殊版本下不论版本高低都可以进行升级" */
    MODE_SPECIAL_TIP2,    /* "固件将来自 SD 卡的 special 目录" */
    MODE_SPECIAL_TIP3,    /* "对应模块的文件夹下只能放一个固件" */

    /* 无 SD 卡内部存储升级 + 固件来源标注（追加在末尾避免枚举移位） */
    SRC_SD_FW,            /* "文件来源：SD 卡 firmware" */
    SRC_SD_SPECIAL,       /* "文件来源：SD 卡 special" */
    SRC_INT,              /* "文件来源：内部存储" */
    FW_INT_TIP1,          /* 弹窗分点 1：无卡，固件保存在内部存储 */
    FW_INT_TIP2,          /* 弹窗分点 2：内部存储仅放一款产品 */
    FW_INT_TIP3,          /* 弹窗分点 3：切换产品请重新下载 */
    FW_INT_SWITCH_FMT,    /* "将清除 %s 的固件以下载 %s" */
    FW_INT_PURGE_FMT,     /* "已清除 %s 的 %d 个固件（%u KB）" */
    FW_DONE_INT_FMT,      /* "已下载 %d，跳过 %d；%s" */
    FW_CMP_LOCAL,         /* 对比表"内部"列头（无卡时用） */
    U_ERR_NO_FW,          /* "没有可用固件" */
    FW_INT_DL_TITLE,      /* 点击下载时的内部存储确认弹窗标题 */
    FW_INT_TARGET_FMT,    /* "将下载 %s 的固件" */
    FW_INT_CONFIRM,       /* 弹窗确认按钮 "继续下载" */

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
/* 34 px 只有一个用途：详情页 deviceName / systemType 那两格（UI_TXT_XLARGE）。
 * 中文没有对应档，缺字由 i18n_font 里的 fallback 落到 zh_30 —— 全字库 36 px
 * 要多吃约 900 KB，而这两格的值实际都是 ASCII。 */
extern const lv_font_t ui_font_en_34;

/* iconfont 子集：桌面 App 图标（40 px，字形已做视觉归一化）
 * 与状态栏/列表小图标（24 px） */
extern const lv_font_t ui_icon_40;
extern const lv_font_t ui_icon_24;
extern const lv_font_t ui_icon_96;   /* 仅桌面四个 App 码位：图标放大到 216 组件尺寸用 */

/**
 * 四档界面字号。中文和英文各取适合自己字面的号数：
 *   英文 SF Pro Text      14 / 20 / 28 / 34
 *   中文 PingFang SC Regular 16 / 22 / 30 / （34 的缺字回退到 30）
 * 汉字的字面比拉丁小、笔画密，和拉丁用同一个 px 会显小，所以中文抬 2 px。
 *
 * XLARGE 是唯一中英不完全对称的一档：它只有 ASCII 字形（34 px），
 * 中文靠 fallback 画成 30 px。原因见 ui_font_en_34 的声明处。
 */
typedef enum {
    UI_TXT_SMALL = 0,   /* 标签、副文字 */
    UI_TXT_BASE,        /* 行值、按钮文字 */
    UI_TXT_LARGE,       /* 大数值、进度百分比 */
    UI_TXT_XLARGE,      /* 详情页标题值：34 px ASCII，中文缺字回退 30 px */
} ui_txt_size_t;

#define UI_F_SMALL  i18n_font(UI_TXT_SMALL)
#define UI_F_BASE   i18n_font(UI_TXT_BASE)
#define UI_F_LARGE  i18n_font(UI_TXT_LARGE)
#define UI_F_XLARGE i18n_font(UI_TXT_XLARGE)

/* ---------------- 图标码位（iconfont.ttf 的 UTF-8 编码） ---------------- */
#define ICO_LINK        "\xEE\x98\xB1"   /* e631 网络接口（以太网口） */
#define ICO_DISCONNECT  "\xEE\x9F\xA1"   /* e7e1 disconnect  */
#define ICO_DEVICES     "\xEE\xAE\xB7"   /* ebb7 设备管理     */
#define ICO_UPLOAD      "\xEE\x9F\x99"   /* e7d9 cloud-upload（底部浮条的工具图标） */
#define ICO_UPGRADE     "\xEE\x9C\xA7"   /* e727 云端同步（云 + 向下箭头，桌面升级 App） */
#define ICO_DUAL_MODE   "\xEE\x98\x92"   /* e612 双模式切换（设置页"升级模式"行） */
#define ICO_INFO        "\xEE\x9A\x9E"   /* e69e information */
#define ICO_SETTINGS    "\xEE\xAE\x8D"   /* eb8d 设置        */
#define ICO_LANG        "\xEE\x99\x94"   /* e654 多语言（设置里的"语言"行） */
#define ICO_REFRESH     "\xEE\x99\x95"   /* e655 刷新（设备详情页右上角，强制重读版本） */
#define ICO_LANG_EN     "\xEE\xAF\xA0"   /* ebe0 英文        */
#define ICO_LANG_ZH     "\xEE\xAF\xA2"   /* ebe2 中文        */
#define ICO_BRIGHT      "\xEE\x9A\x9B"   /* e69b brightness1（太阳左半填充，24 px 下比空心的 e698 更有分量） */
#define ICO_WIFI        "\xEE\x9F\xA0"   /* e7e0 wifi（状态栏 / 设置里的 WiFi 行） */
#define ICO_MDNS        "\xEE\x9A\x97"   /* e697 buy-webhosting-step1-dns（设备发现 mDNS 方式） */
#define ICO_FIND        "\xEE\x98\x8B"   /* e60b faxianshebei（设置页“设备发现”行） */
#define ICO_FILE        "\xEE\x98\x8E"   /* e60e 文件（设置页“文件”行；design/icon/iconfont.css 的 icon-weibiaoti--） */
#define ICO_TZ          "\xEE\x94\x81"   /* e501 时区管理（iconfont 的 icon-shiquguanli，专用于设置页“时区”行） */
#define ICO_DHCP        "\xEE\x9A\x94"   /* e694 DHCP（IP Scan 单选行 / IP Scan 地址行） */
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

/* e60c xialajiantou（下拉箭头 ▼，文件页目录展开态）；
 * e60d 由 gen_fonts.py 从 e60c 顺时针旋转 90° 派生（右向箭头 ▶，收起态）。
 * 两者通过 UI_F_LARGE 字体的 fallback 链落到 ui_icon_24 显示。 */
#define ICO_CARET_DOWN  "\xEE\x98\x8C"
#define ICO_CARET_RIGHT "\xEE\x98\x8D"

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
