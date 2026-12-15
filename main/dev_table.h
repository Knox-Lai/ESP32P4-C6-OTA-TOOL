/**
 * @file  dev_table.h
 * @brief 设备表：MAC / IP / 身份（UID、型号、硬件版本、固件版本、Flash、能力）
 *
 * 注意 dev_identity_t 是**私有协议**的 44 字节定长身份包，里面有些字段
 * WAC REST 规范根本没有（硬件版本、Flash 容量、能力位、UID）。REST 通道
 * 把它们留 0，UI 也不显示；REST 独有的 accessoryType 单独存在 dev_entry_t.acc_type。
 *
 * 设计要点：
 * - 固定槽位数组（APP_DEV_MAX），不动态分配，杜绝长时间运行后的碎片问题；
 * - 三种来源都会落到同一张表里：
 *     ① DHCP 租约事件（已知 MAC + IP，身份未知）—— 被动发现
 *     ② QUERY_INFO / DISCOVER 的应答（补全身份）
 *     ③ ANNOUNCE（设备主动上报，静态 IP 设备也能进表）
 * - 内建互斥：DHCP 事件回调、UDP 收包任务、轮询任务、日志任务分属四个上下文。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#include "dev_model.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEV_UID_LEN            16
#define DEV_MODEL_LEN          16
#define DEV_IDENTITY_WIRE_LEN  44   /* 线上固定 44 字节，见 dev_identity_serialize */

typedef struct {
    uint8_t  uid[DEV_UID_LEN];
    char     model[DEV_MODEL_LEN + 1];  /* 补 0 结尾，方便直接打印 */
    uint16_t hw_ver;                    /* 高字节主版本，低字节次版本：0x0102 = 1.2 */
    uint8_t  fw_ver[4];                 /* major.minor.patch.build */
    uint32_t flash_size;                /* 字节 */
    uint16_t caps;                      /* 能力位域，见 DEV_CAP_* */
} dev_identity_t;

/* caps 位域（设备端自报，工具侧按位判断，未知位一律忽略） */
#define DEV_CAP_RESUME          (1u << 0)  /* 支持断点续传 */
#define DEV_CAP_SHA256          (1u << 1)  /* 支持整包 SHA-256 校验 */
#define DEV_CAP_DUAL_BANK       (1u << 2)  /* 支持 A/B 双分区回滚 */

typedef struct {
    bool     used;
    bool     online;                    /* miss 计数派生，连续 2 次无应答判离线 */
    bool     identified;                /* id 字段是否有效 */
    bool     probe_notified;            /* 已提示过“有 DHCP 但不应答发现协议”，只提示一次 */
    uint8_t  mac[6];                    /* 全 0 表示未知（静态 IP 设备） */
    uint32_t ip;                        /* 网络字节序，可直接用于 sockaddr_in */
    char     hostname[33];              /* REST 用 /device 的 deviceName；私有协议用 DHCP 主机名 */
    /**
     * 外接模块类型，取自 /device 的 accessoryType（文档：0=none，1=0-10V ADC，2=DMX）。
     * 0xFF = 设备没报告。私有协议没有这个字段，走私有通道时保持 0xFF。
     * 单独放这里而不是塞进 dev_identity_t：后者是 44 字节定长线上格式，不能加字段。
     */
    uint8_t  acc_type;
    /**
     * SCM 子模块固件版本，取自 /device 的 scmVer（如 "03.43"）。
     * 一台设备可能同时有 IOTM（主控）和 SCM（子板）两颗固件，主控版本在
     * id.fw_ver 里，这里存子板那份。全 0 表示设备没报这个字段。
     */
    uint8_t  scm_ver[4];

    /**
     * iotmVer / scmVer 的**原串**，设备怎么写就怎么存（"01.04.0192" / "03.43"）。
     *
     * 为什么不能只留 id.fw_ver[4] / scm_ver[4]：那两个是解析成数字的版本，
     * 用来比较大小；显示必须用原串。三段式 "01.04.0192" 按 major.minor.
     * patch.build 解析后是 [1,4,0,192]，再拼回去变成 "1.4.0.192" ——
     * 既丢了前导零，又凭空多出一段，和固件清单里的写法对不上。
     */
    char     iotm_ver[16];
    char     scm_ver_raw[16];

    /* 下面四项都是 /device 直接给出的原值，界面按文档字段名原样显示。
     * 全部为"没报"时保持 0/空串，UI 画 "-"。 */
    uint8_t  ap_mac[6];                 /* apMac：WiFi AP 口 MAC，全 0 = 没报 */
    uint8_t  ble_mac[6];                /* bleMac：BLE MAC，全 0 = 没报 */
    char     date_code[11];             /* dateCode："yyyy-mm-dd"（文档要求 10 字符） */
    char     rest_ver[8];               /* restVer："2.00" */

    /**
     * controller 外挂模组的固件版本。三个来源不同（2026-12-09 真机实测）：
     *
     *   ELV        <- POST /fixture {"action":3,"addr":167772157}  → detail.fwVer
     *   PANEL      <- POST /fixture {"action":3,"addr":134217729}  → detail.fwVer
     *   DMX        <- POST /dmx     {"action":6}                   → fwVer / dmxVer
     *
     * /device 只给 iotmVer 和 scmVer，这三项拿不到；由 dev_rest 的
     * read_controller_ver() 在设备识别后读一次并写入。
     *
     * RGBWW（mod_rgbww）**不再上界面**：它是 controller 后面接的灯具，
     * 不属于这台设备，只留着给 /batchOTA 那条后备诊断用。
     *
     * 空串 = 没查过 / 模组没插 / 设备没报。
     */
    char     mod_rgbww[16];
    char     mod_dmx[16];
    char     mod_elv[16];
    char     mod_panel[16];
    /** 已经问过一次 controller 模组版本。不问第二次，避免每轮多打三次请求。 */
    bool     mod_ver_asked;
    /** 问过几轮。读到值 → 一轮就够；读不到（刚重启、模组还没握手完）→ 允许
     *  再试，但到 MOD_VER_MAX_TRIES 就按"真读不到"收手，别每 8 s 白打三个请求。 */
    uint8_t  mod_ver_tries;

    dev_identity_t id;
    fw_model_t model_id;                /* 白名单匹配结果，apply_identity 时算一次（不参与线上格式） */
    uint32_t first_seen_ms;
    uint32_t last_seen_ms;              /* 最后一次收到应答的时刻 */
    uint32_t next_poll_ms;
    uint8_t  miss;                      /* 连续未应答次数，收到应答清零 */
    /**
     * 判离线的时刻，0 = 在线（或还没判过）。
     * 淘汰按这个时间算，不按 last_seen_ms：last_seen 是"最后一次成功应答"，
     * 用它会让 TTL 把判灰前的 8 s 也算进去，界面上灰色一闪就没。
     */
    uint32_t offline_since_ms;
} dev_entry_t;

/** @brief 建表并初始化互斥量（在 app_main 早期调用一次） */
esp_err_t dev_table_init(void);

/** @brief 清空整表 */
void dev_table_clear(void);

/** @brief 已用槽位数 */
int dev_table_count(void);

/** @brief 变更代数：每次设备表内容/在线状态变化时递增，用于 O(1) 跳过无变化快照 */
uint32_t dev_table_generation(void);

/** @brief 当前在线的 OTA 设备台数（已识别 + 心跳正常），桌面"设备"卡片用 */
int dev_table_online_count(void);

/** @brief 已识别但心跳断了的台数（真掉线），桌面卡片右上角提示用 */
int dev_table_offline_count(void);

/* ---------- 查找（返回静态数组内指针，生命周期 = 程序运行期；字段值可能被其它任务改） ---------- */

dev_entry_t *dev_table_find_mac(const uint8_t mac[6]);
dev_entry_t *dev_table_find_ip(uint32_t ip_net);
dev_entry_t *dev_table_find_uid(const uint8_t uid[DEV_UID_LEN]);

/**
 * @brief DHCP 租约事件入口：按 MAC 匹配，没有则按 IP 匹配，再没有则占新槽。
 * @param hostname  可为 NULL
 * @note  命中已有槽时会更新 IP（设备换地址）与 hostname，不清空已识别的身份。
 */
dev_entry_t *dev_table_upsert_lease(const uint8_t mac[6], uint32_t ip_net, const char *hostname);

/** @brief 为「不在 DHCP 租约表里的设备」占一个槽（来源 IP，MAC 未知） */
dev_entry_t *dev_table_claim_ip(uint32_t ip_net, const char *why);

/** @brief 收到身份应答：写入 id、清 miss、置 online/identified，并刷新 last_seen */
void dev_table_apply_identity(dev_entry_t *e, const dev_identity_t *id, uint32_t now_ms);

/**
 * @brief /device 里除身份之外还需要的字段，全部是"原值"，NULL 表示设备没报。
 * @note  字段多了之后逐个传参容易错位，统一走结构体；调用方用 designated
 *        initializer 只填关心的几项即可（其余自动为 0/NULL）。
 */
typedef struct {
    const char    *name;        /* deviceName */
    int            acc_type;    /* accessoryType，<0 表示没报（存 0xFF） */
    const uint8_t *scm_ver;     /* scmVer 4 段 */
    const char    *iotm_ver;    /* iotmVer 原串，UI 显示用 */
    const char    *scm_ver_raw; /* scmVer 原串，UI 显示用 */
    const uint8_t *ap_mac;      /* apMac 6 字节 */
    const uint8_t *ble_mac;     /* bleMac 6 字节 */
    const char    *date_code;   /* dateCode "yyyy-mm-dd" */
    const char    *rest_ver;    /* restVer "x.xx" */
} dev_rest_extra_t;

/**
 * @brief 写入 REST 通道独有的字段（/device）：deviceName、accessoryType、
 *        scmVer、apMac、bleMac、dateCode、restVer。
 * @param x  各字段原值；为 NULL 的项保持原有值不变
 * @note  私有协议没有这些字段，只有 dev_rest.c 调用。内部持锁。
 */
void dev_table_apply_rest_extra(dev_entry_t *e, const dev_rest_extra_t *x);

/**
 * @brief 写入 `POST /batchOTA {"action":0}` 里除 IOTM/SCM 外的模块版本。
 * @param v  NULL 项保持原值；空串表示"设备明确没报这一项"
 * @note  只被 dev_rest.c 调用。内部持锁。
 */
typedef struct {
    const char *rgbww;      /* DCM 按灯型细分后的那一款（colorscaping 是 RGBWW） */
    const char *dmx;
    const char *elv;
    const char *panel;
} dev_mod_ver_t;

void dev_table_apply_mod_ver(dev_entry_t *e, const dev_mod_ver_t *v);

/** @brief 标记"这台已经问过 /batchOTA"，避免每轮重复请求 */
void dev_table_mark_mod_ver_asked(dev_entry_t *e);

/** 模组版本最多试几轮。读到空不一次就放弃：设备刚重启时 httpd 先起、
 *  controller 跟模组握手晚几秒，那一刻 /fixture 会回 200 但没有 fwVer。 */
#define DEV_MOD_VER_MAX_TRIES  3

/**
 * @brief 记录一轮模组版本读取尝试。
 * @param got 这一轮是否三颗都读到了（只读到一部分也算 false）
 * @return true = 以后别再问了（读到了，或已经试满 DEV_MOD_VER_MAX_TRIES 轮）
 */
bool dev_table_mod_ver_tried(dev_entry_t *e, bool got);

/**
 * @brief 清掉"已问过"标记并作废已缓存的模块版本。
 * @note  设备升级完必须调一次，否则详情页会一直显示升级前的版本。
 */
void dev_table_invalidate_mod_ver(dev_entry_t *e);

/**
 * @brief 记一次"该槽没应答"（REST 通道用，替代私有协议的 miss 累加）。
 * @note  连续 APP_DEV_OFFLINE_MISS 次后置 online=false 并打一条 W 级日志。
 *        与 dev_table_poll_pass 的 miss 语义一致，所以两条通道可以共用同一套离线判定。
 */
void dev_table_note_miss(dev_entry_t *e, uint32_t now_ms);

/**
 * @brief 轮询一轮：对到期的槽调用 cb。
 * @param cb  返回下次轮询间隔（ms）；返回 0 表示本次不探测
 * @note  内部持锁，cb 里不要做阻塞操作（只做一次 sendto 是安全的）。
 */
typedef uint32_t (*dev_poll_cb_t)(const dev_entry_t *e, uint32_t now_ms);
void dev_table_poll_pass(uint32_t now_ms, dev_poll_cb_t cb);

/** @brief 按 miss 计数刷新 online 标志（poll_pass 结尾会自动调用一次，一般不必手动调） */
void dev_table_refresh_online(uint32_t now_ms);

/**
 * @brief 淘汰离线超过 APP_DEV_OFFLINE_TTL_MS（20 s）的条目。
 * @return 本次删掉的个数；0 = 表没动（不会递增 s_gen，UI 不白重建）
 *
 * @note  REST 真机路径下 APP_DISC_LEGACY=0，poll_pass 不编译，要靠 REST 的
 *        sweep 任务每拍调这个函数，否则淘汰永远不触发。函数幂等，两条通道
 *        都调没有副作用。
 */
int dev_table_expire(uint32_t now_ms);

/** @brief 拷贝一份快照，供打印/UI 使用（避免持锁渲染） */
int dev_table_snapshot(dev_entry_t *out, int max);

/* ---------- 身份字段的线上序列化（固定 44 字节，大端） ---------- */

size_t dev_identity_serialize(const dev_identity_t *id, uint8_t *out, size_t cap);
bool   dev_identity_parse(const uint8_t *buf, size_t len, dev_identity_t *id);

/** @brief 把 MAC 格式化成 "aa:bb:cc:dd:ee:ff"（4 个静态缓冲轮转，可连续用 4 次） */
const char *dev_mac_str(const uint8_t mac[6]);

#ifdef __cplusplus
}
#endif
