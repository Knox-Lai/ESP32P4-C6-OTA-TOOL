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
    /**
     * apply_device() 已经成功走完过一次完整 /device 解析。
     * mDNS 兜底识别（apply_mdns_only）时保持 false，快速轮还要再补一次 /device。
     * 不用 rest_ver 是否非空来判断：有的型号（如 WAC Home）不一定报 restVer，
     * 按 restVer 判会让快速轮每拍都给它重发一次 /device，白白占住发现循环。
     */
    bool     rest_full;
    uint8_t  mac[6];                    /* 全 0 表示未知（静态 IP 设备） */
    uint32_t ip;                        /* 网络字节序，可直接用于 sockaddr_in */
    /**
     * 设备显示名（UI「型号 | 设备名」里的设备名）。写入优先级（高 → 低）：
     *   1) /device 的 deviceName（缺失时退而取 name）
     *   2) mDNS 实例名（如 WAC_WH_566BDB / STRUT_FA1CDC / WAC_CS_7E2FD0）
     *   3) DHCP 租约带的主机名
     *   4) 型号前缀 + STA MAC 后 3 字节（WAC_CS_ / WAC_WH_ / STRUT_）
     * 见 dev_rest.c apply_device()；租约事件不会覆盖已有的高优先级名字。
     */
    char     hostname[33];              /* REST 用 /device 的 deviceName；私有协议用 DHCP 主机名 */
    /**
     * 外接模块类型，取自 /device 的 accessoryType（文档：0=none，1=0-10V ADC，2=DMX）。
     * 0xFF = 设备没报告。私有协议没有这个字段，走私有通道时保持 0xFF。
     * 单独放这里而不是塞进 dev_identity_t：后者是 44 字节定长线上格式，不能加字段。
     */
    uint8_t  acc_type;
    /**
     * mDNS SRV 记录里广告的服务端口（设备文档为 443）。
     * 只作为发现结果保留并打日志；真机实测 REST/OTA 实际在 HTTP 80 上提供，
     * 通信层仍按已实测规则连 80（见 dev_rest.c 的端口说明）。
     */
    uint16_t service_port;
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
    /**
     * WAC SLS（systemType=WAC_SLS，归在 WAC Home 产品下）的 HOST 版本，
     * 取自 /device 的 hostVer（原串，如 "01.02.0029"）。该型号只报 iotmVer
     * 和 hostVer，设备详情页软件版本两格就显示这两项。
     */
    char     host_ver[16];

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
     *   DMX        <- POST /dmx     {"action":6}                   → fwVer / dmxVer，另读 addr
     *                  （Ventrix 的 DMX 地址不固定，存进 dmx_addr 供升级用；
     *                   ColorScaping 的 DMX 地址固定，见 FW_ADDR_DMX）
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
    /**
     * Ventrix 的 DMX 模组地址（POST /ota 的 Address 头），取自
     * `POST /dmx {"action":6}` 响应里的 addr 字段。Ventrix 每块 DMX 模组的
     * 地址不固定，升级时必须用现场读到的值；ColorScaping 用 prod_cfg 里的
     * 固定 FW_ADDR_DMX，忽略这个字段。0 = 没读到 / 没插模块。
     */
    uint32_t dmx_addr;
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
     * mDNS 兜底在线后的探测宽限期截止时刻（0 = 无宽限）。
     * 设备刚上电时 mDNS 往往比 httpd 先起来：apply_mdns_only 先把设备标成在线，
     * 紧接着 probe_alive 的 TCP 80 单次失败会立刻把它判离线；TTL 移出表后
     * 下一次 mDNS 又加回来，界面反复"掉线几次"。
     * 宽限期内 miss 照记但不转离线；/device 一旦读通（apply_identity）清 0，
     * 之后拔线仍按 APP_DEV_OFFLINE_MISS 次失败快速判离线。
     * 除启动宽限外，/device 超时（TCP 可达、HTTP 慢）也会把截止时刻推到
     * APP_HTTP_SLOW_GRACE_MS 之后（dev_table_note_http_slow），避免一次慢响应
     * 让紧随其后的 TCP 判活失败级联成离线。
     */
    uint32_t grace_until_ms;
    /**
     * 判离线的时刻，0 = 在线（或还没判过）。
     * 淘汰按这个时间算，不按 last_seen_ms：last_seen 是"最后一次成功应答"，
     * 用它会让 TTL 把判灰前的一轮心跳时间也算进去，界面上灰色一闪就没。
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
 * @brief 按稳定身份（dev_table_stable_id 的口径）查设备，用于跨 IP 追踪同一台。
 *
 * 设备重启换 IP 后，旧条目会被移出、以新 IP 重建；此时按旧 IP 查不到，
 * 而 e->mac 可能未填（静态 IP 设备）或与 stable id 不同。本函数遍历设备表，
 * 逐条算 stable_id 与 sid 比较，是"是不是同一台设备"的统一判定口径。
 * 返回静态数组内指针，生命周期 = 程序运行期；字段值可能被其它任务改。
 */
dev_entry_t *dev_table_find_stable_id(const uint8_t sid[6]);

/**
 * @brief 取设备的稳定身份（6 字节），用于跨 IP 复用判断"是不是同一台设备"。
 *
 * 取值优先级：REST 的 staMac（存在 id.uid 前 6 字节且后 10 字节为 0）→
 * 设备表里的 MAC（DHCP 租约）→ id.uid 前 6 字节。都没有时输出全 0。
 * 升级页长期停留、拔插换新设备时，DHCP 会把旧 IP 马上分给新设备；
 * 调度器/界面比对计划必须用这份身份，不能只看 IP。
 */
void dev_table_stable_id(const dev_entry_t *e, uint8_t out[6]);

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
 * @brief mDNS 探测到设备（快速探测轮 / 兜底识别都会调）。
 * @param grant_grace true = 新建/刚识别的兜底项，给一次启动宽限期；
 *                    false = 已存在的项，只在离线时复活并给宽限，在线时当作
 *                            一次存活应答（清 miss + 刷新 last_seen）
 * @note  mDNS 应答本身证明设备网络在线，但没有 /device 的完整信息。离线状态
 *        （或已被移出表后重新入表）要先置回 online，避免界面一直灰着等 2 s 复探；
 *        宽限期内即使 httpd 还没起，probe_alive 的 TCP 失败也不会把它判离线。
 *        在线时收到真实 mDNS 应答也清 miss：设备 httpd 偶发忙（/device 超时）
 *        时，TCP 80 判活可能连吃失败，不能因此把仍在应答 mDNS 的设备判离线。
 */
void dev_table_mdns_present(dev_entry_t *e, uint32_t now_ms, bool grant_grace);

/**
 * @brief 设备 TCP 可达但 /device 超时/读失败：给一段"HTTP 忙"宽限。
 * @note  宽限内 TCP 判活失败只记 miss 不转离线（见 APP_HTTP_SLOW_GRACE_MS）。
 *        已过期或更晚的宽限才覆盖，不会缩短已有的启动宽限。内部持锁。
 */
void dev_table_note_http_slow(dev_entry_t *e, uint32_t now_ms);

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
    const char    *host_ver;    /* hostVer 原串，WAC SLS 的 HOST 版本 */
    const uint8_t *ap_mac;      /* apMac 6 字节 */
    const uint8_t *ble_mac;     /* bleMac 6 字节 */
    const char    *date_code;   /* dateCode "yyyy-mm-dd" */
    const char    *rest_ver;    /* restVer "x.xx" */
    int            service_port;/* mDNS SRV 端口，<=0 表示本次没带 */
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
    uint32_t    dmx_addr;   /* Ventrix /dmx action 6 读到的动态地址；0 = 保持原值 */
} dev_mod_ver_t;

void dev_table_apply_mod_ver(dev_entry_t *e, const dev_mod_ver_t *v);

/** @brief 标记"这台已经问过 /batchOTA"，避免每轮重复请求 */
void dev_table_mark_mod_ver_asked(dev_entry_t *e);

/** @brief 标记该槽已成功读取过一次完整 /device（apply_device 末尾调用） */
void dev_table_mark_rest_full(dev_entry_t *e);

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
 * @brief 记一次"该槽有应答"：清零连续 miss 并刷新 last_seen。
 * @note  TCP 判活成功时必须调用。之前只有 /device HTTP 成功才清 miss，
 *        导致"失败一次、成功一次、再失败两次"这种非连续失败也会累加到阈值，
 *        把正常设备误判离线（IP Scan 后尤其明显）。
 */
void dev_table_note_alive(dev_entry_t *e, uint32_t now_ms);

/**
 * @brief 未识别条目一次 REST 直探失败：记 miss（可能转离线）+ 排下一次重探。
 *
 * 与 dev_table_note_miss 的区别：后者只管记 miss / 判离线，不碰 next_poll_ms
 * （已识别设备的心跳由 poll_identified 按 APP_REST_POLL_MS 统一驱动）。
 * 未识别槽由 probe_unknown 每拍巡检、按槽自己的 next_poll_ms 到点才发，
 * 所以失败后必须在这里排期：
 *   - 仍在线：快档 APP_IDENTIFY_RETRY_MS × APP_IDENTIFY_FAST_TRIES 次，之后
 *     APP_IDENTIFY_SLOW_MS 慢档（覆盖"租约先到、httpd 晚几秒才起"的窗口）；
 *   - 判离线：APP_OFFLINE_PROBE_MS（2 s，与 note_miss 的复活复探节奏一致）。
 */
void dev_table_note_identify_miss(dev_entry_t *e, uint32_t now_ms);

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
 * @brief 淘汰离线超过 APP_DEV_OFFLINE_TTL_MS（1.5 s）的条目。
 * @return 本次删掉的个数；0 = 表没动（不会递增 s_gen，UI 不白重建）
 *
 * @note  REST 真机路径下 APP_DISC_LEGACY=0，poll_pass 不编译，要靠 REST 的
 *        sweep 任务每拍调这个函数，否则淘汰永远不触发。函数幂等，两条通道
 *        都调没有副作用。
 */
int dev_table_expire(uint32_t now_ms);

/**
 * @brief 拷贝一份快照，供打印/UI 使用（避免持锁渲染）。
 * @note  顺序已排好：先按产品分组（ColorScaping → Ventrix → WAC Home →
 *        未知/未识别），组内按 IPv4 地址升序（a.b.c.d）。
 */
int dev_table_snapshot(dev_entry_t *out, int max);

/* ---------- 身份字段的线上序列化（固定 44 字节，大端） ---------- */

size_t dev_identity_serialize(const dev_identity_t *id, uint8_t *out, size_t cap);
bool   dev_identity_parse(const uint8_t *buf, size_t len, dev_identity_t *id);

/** @brief 把 MAC 格式化成 "aa:bb:cc:dd:ee:ff"（4 个静态缓冲轮转，可连续用 4 次） */
const char *dev_mac_str(const uint8_t mac[6]);

#ifdef __cplusplus
}
#endif
