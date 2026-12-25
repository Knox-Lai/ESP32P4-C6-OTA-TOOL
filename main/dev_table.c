/**
 * @file  dev_table.c
 * @brief 设备表实现
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_attr.h"      /* EXT_RAM_BSS_ATTR：设备表放 PSRAM */
#include "esp_log.h"
#include "esp_timer.h"

#include "app_config.h"
#include "dev_table.h"

static const char *TAG = "dev_table";

EXT_RAM_BSS_ATTR static dev_entry_t s_table[APP_DEV_MAX];
static SemaphoreHandle_t s_lock = NULL;
static volatile uint32_t s_gen = 1;

/* ------------------------------------------------------------------ */
/* 内部：调用前必须已持锁                                               */
/* ------------------------------------------------------------------ */

static inline void lock(void)
{
    if (s_lock) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

static inline void unlock(void)
{
    if (s_lock) {
        xSemaphoreGive(s_lock);
    }
}

/* 与 dev_rest / dev_discovery 同一个时钟源：last_seen_ms 全部由这个基准写入，
 * 不混用 tick 计数，否则两边的毫秒数对不上，淘汰会算错。
 * 名字不带 now_ms：refresh_online_locked 的形参就叫 now_ms。 */
static inline uint32_t tbl_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static dev_entry_t *find_ip_locked(uint32_t ip_net)
{
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used && s_table[i].ip == ip_net) {
            return &s_table[i];
        }
    }
    return NULL;
}

static dev_entry_t *find_mac_locked(const uint8_t mac[6])
{
    static const uint8_t zero[6] = {0};
    if (mac == NULL || memcmp(mac, zero, 6) == 0) {
        return NULL;   /* 全 0 MAC 不参与匹配 */
    }
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used && memcmp(s_table[i].mac, mac, 6) == 0) {
            return &s_table[i];
        }
    }
    return NULL;
}

static dev_entry_t *find_uid_locked(const uint8_t uid[DEV_UID_LEN])
{
    static const uint8_t zero[DEV_UID_LEN] = {0};
    if (uid == NULL || memcmp(uid, zero, DEV_UID_LEN) == 0) {
        return NULL;
    }
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used && s_table[i].identified &&
            memcmp(s_table[i].id.uid, uid, DEV_UID_LEN) == 0) {
            return &s_table[i];
        }
    }
    return NULL;
}

/** 占一个空槽；满了就回收「离线且最久没消息」的那一个 */
static dev_entry_t *alloc_locked(void)
{
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (!s_table[i].used) {
            return &s_table[i];
        }
    }

    dev_entry_t *victim = NULL;
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (!s_table[i].online) {
            if (victim == NULL || s_table[i].last_seen_ms < victim->last_seen_ms) {
                victim = &s_table[i];
            }
        }
    }
    if (victim) {
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                 victim->mac[0], victim->mac[1], victim->mac[2],
                 victim->mac[3], victim->mac[4], victim->mac[5]);
        ESP_LOGW(TAG, "设备表已满，回收离线槽（%s）", mac);
        memset(victim, 0, sizeof(*victim));
    }
    return victim;
}

/* 淘汰离线超过 TTL 的槽。返回删掉的个数（=0 表示表没动）。
 *
 * 时钟从 offline_since_ms（判离线那一刻）起算，不是 last_seen_ms：
 * 后者是"最后一次成功应答"，拿它算会把判灰前的那一轮心跳也吃进 1.5 s TTL 里，
 * 界面上灰色时间会被进一步压缩。
 *
 * 只在 !online 时考虑：在线条目绝不删，判定依据仍是 miss 计数，
 * 与"掉线"语义完全一致。 */
static int expire_locked(uint32_t now_ms)
{
    int n = 0;
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (!s_table[i].used || s_table[i].online ||
            s_table[i].offline_since_ms == 0) {
            continue;
        }
        if ((uint32_t)(now_ms - s_table[i].offline_since_ms) < APP_DEV_OFFLINE_TTL_MS) {
            continue;
        }

        if (s_table[i].identified) {
            ESP_LOGW(TAG, "设备离线后 %u s 未恢复，移出设备表：%s（%s）",
                     (unsigned)(APP_DEV_OFFLINE_TTL_MS / 1000u),
                     dev_mac_str(s_table[i].mac),
                     s_table[i].hostname[0] ? s_table[i].hostname : "未命名");
        } else {
            ESP_LOGI(TAG, "离线后 %u s 未恢复，移出设备表：%08" PRIx32 "（非 OTA 设备）",
                     (unsigned)(APP_DEV_OFFLINE_TTL_MS / 1000u), s_table[i].ip);
        }
        memset(&s_table[i], 0, sizeof(s_table[i]));
        s_gen++;
        n++;
    }
    return n;
}

static void refresh_online_locked(uint32_t now_ms)
{
    /* 先淘汰长期离线的槽，再刷新 online。
     *
     * 顺序不能反：下面"状态没变就 continue"会把一直是离线的槽跳过去，
     * 淘汰放在后面就永远轮不到它们。 */
    (void)expire_locked(now_ms);

    /* 两条判定线，语义不同，日志级别也不同：
     *   已识别设备：连续 APP_DEV_OFFLINE_MISS 次心跳无应答 -> 真掉线，W 级；
     *   未识别设备：它压根不响应该协议（典型是 PC 或非 OTA 设备），
     *               只把 online 置 false 并降频，不能报“离线”，否则任何一台
     *               插上网线的电脑都会刷一条警告，真正的问题反而被淹掉。 */
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (!s_table[i].used) {
            continue;
        }
        bool was = s_table[i].online;
        s_table[i].online = (s_table[i].miss < APP_DEV_OFFLINE_MISS) ||
                            ((int32_t)(s_table[i].grace_until_ms - now_ms) > 0);
        if (was == s_table[i].online) {
            continue;
        }

        if (!s_table[i].online) {
            s_table[i].offline_since_ms = now_ms;   /* 淘汰的计时钟从这里开始 */
            if (s_table[i].identified) {
                /* 已识别设备掉线：降级为复探，留一条“复活”通道 */
                s_table[i].next_poll_ms = now_ms + APP_OFFLINE_PROBE_MS;
                ESP_LOGW(TAG, "设备离线：%s（连续 %u 次心跳无应答），改用 %d s 探测",
                         dev_mac_str(s_table[i].mac), (unsigned)s_table[i].miss,
                         APP_OFFLINE_PROBE_MS / 1000);
            } else {
                s_table[i].next_poll_ms = now_ms + APP_IDENTIFY_SLOW_MS;
                if (!s_table[i].probe_notified) {
                    s_table[i].probe_notified = true;
                    ESP_LOGI(TAG, "%08" PRIx32 " 上有主机应答 DHCP，但不响应设备发现协议"
                                   "（多为 PC / 非 OTA 设备），%d s 探测一次即可",
                             s_table[i].ip, APP_IDENTIFY_SLOW_MS / 1000);
                }
            }
        } else {
            s_table[i].offline_since_ms = 0;
            if (s_table[i].identified) {
                /* 离线期的复探探到了：补一条恢复日志，否则只有离线警告、没有闭环 */
                ESP_LOGI(TAG, "设备恢复在线：%s", dev_mac_str(s_table[i].mac));
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 公开接口                                                            */
/* ------------------------------------------------------------------ */

esp_err_t dev_table_init(void)
{
    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    memset(s_table, 0, sizeof(s_table));
    ESP_LOGI(TAG, "设备表就绪：%d 槽", APP_DEV_MAX);
    return ESP_OK;
}

void dev_table_clear(void)
{
    lock();
    memset(s_table, 0, sizeof(s_table));
    s_gen++;
    unlock();
}

uint32_t dev_table_generation(void)
{
    return s_gen;
}

int dev_table_count(void)
{
    int n = 0;
    lock();
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used) {
            n++;
        }
    }
    unlock();
    return n;
}

int dev_table_online_count(void)
{
    /* 只数「已识别 + 在线」。
     *
     * 表里还有两类条目不能算进来：
     *   ① 拿到 DHCP 租约但从不响应发现协议的主机（PC / 手机 / 打印机）——
     *      它们 18 s 宽限期过后就会 online=false，再过 1.5 s 达到 TTL 被淘汰；
     *   ② 真设备掉线后的旧记录。
     * 之前这里只判 online，结果"共 N 台"恒大于实际台数，用户看不懂。 */
    int n = 0;
    lock();
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used && s_table[i].identified && s_table[i].online) {
            n++;
        }
    }
    unlock();
    return n;
}

int dev_table_offline_count(void)
{
    /* 已识别但心跳断了 —— 这是唯一值得提醒的"掉线"，卡片右上角用 */
    int n = 0;
    lock();
    for (int i = 0; i < APP_DEV_MAX; i++) {
        if (s_table[i].used && s_table[i].identified && !s_table[i].online) {
            n++;
        }
    }
    unlock();
    return n;
}

void dev_table_stable_id(const dev_entry_t *e, uint8_t out[6])
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, 6);
    if (e == NULL) {
        return;
    }
    static const uint8_t zero_tail[DEV_UID_LEN - 6] = {0};
    static const uint8_t zero6[6] = {0};
    if (e->identified &&
        memcmp(e->id.uid + 6, zero_tail, sizeof(zero_tail)) == 0 &&
        memcmp(e->id.uid, zero6, 6) != 0) {
        memcpy(out, e->id.uid, 6);       /* REST：staMac 在 uid 前 6 字节 */
        return;
    }
    if (memcmp(e->mac, zero6, 6) != 0) {
        memcpy(out, e->mac, 6);
        return;
    }
    if (e->identified) {
        memcpy(out, e->id.uid, 6);
    }
}

dev_entry_t *dev_table_find_mac(const uint8_t mac[6])
{
    lock();
    dev_entry_t *e = find_mac_locked(mac);
    unlock();
    return e;
}

dev_entry_t *dev_table_find_ip(uint32_t ip_net)
{
    lock();
    dev_entry_t *e = find_ip_locked(ip_net);
    unlock();
    return e;
}

dev_entry_t *dev_table_find_uid(const uint8_t uid[DEV_UID_LEN])
{
    lock();
    dev_entry_t *e = find_uid_locked(uid);
    unlock();
    return e;
}

dev_entry_t *dev_table_find_stable_id(const uint8_t sid[6])
{
    static const uint8_t zero[6] = {0};
    if (sid == NULL || memcmp(sid, zero, 6) == 0) {
        return NULL;
    }
    lock();
    dev_entry_t *found = NULL;
    for (int i = 0; i < APP_DEV_MAX; i++) {
        dev_entry_t *e = &s_table[i];
        if (!e->used) {
            continue;
        }
        uint8_t this_sid[6];
        dev_table_stable_id(e, this_sid);
        if (memcmp(this_sid, sid, 6) == 0) {
            /* 设备重启换 IP 时，旧 IP 条目可能还没过期，表里会同时有两条
             * 同身份记录。优先取在线且 last_seen 最新的那条，避免复核追到
             * 已经不通的旧地址（2026-12-23 WAC Home 现场复现）。 */
            if (found == NULL ||
                (e->online && !found->online) ||
                (e->online == found->online &&
                 e->last_seen_ms > found->last_seen_ms)) {
                found = e;
            }
        }
    }
    unlock();
    return found;
}

dev_entry_t *dev_table_upsert_lease(const uint8_t mac[6], uint32_t ip_net, const char *hostname)
{
    lock();

    dev_entry_t *e = find_mac_locked(mac);
    if (e == NULL) {
        /* 同一台设备可能先以「身份应答」进表（MAC 未知），再收到租约事件 */
        e = find_ip_locked(ip_net);
    }
    if (e == NULL) {
        e = alloc_locked();
    }
    if (e == NULL) {
        unlock();
        ESP_LOGE(TAG, "设备表已满且无可回收槽，丢弃 %08" PRIx32, ip_net);
        return NULL;
    }

    if (!e->used) {
        memset(e, 0, sizeof(*e));
        e->used = true;
        e->acc_type = 0xFF;     /* 未报告；REST 解析到 accessoryType 后才覆盖 */
        e->first_seen_ms = 0;   /* 由调用者首轮 poll_pass 补上真实时刻 */
    }
    if (mac) {
        memcpy(e->mac, mac, 6);
    }
    const bool was_online = e->online;
    e->ip = ip_net;
    e->online = true;
    e->offline_since_ms = 0;   /* 租约回来 = 又在线，清掉淘汰计时钟 */
    e->miss = 0;
    if (hostname && hostname[0]) {
        /* 名字优先级（高→低）：deviceName > mDNS 实例名 > DHCP 主机名 > 默认名。
         * 租约事件不覆盖已有名字：DHCP 续租/重连回调比识别晚到很常见，
         * 之前无条件 strncpy 会把设备自报的 deviceName 冲成 DHCP 主机名；
         * 只有空名（或占位 "-"）时才用租约主机名填。 */
        if (e->hostname[0] == '\0' || strcmp(e->hostname, "-") == 0) {
            strncpy(e->hostname, hostname, sizeof(e->hostname) - 1);
            e->hostname[sizeof(e->hostname) - 1] = '\0';
        }
    }
    e->next_poll_ms = 0;   /* 立刻探测一次 */
    /* 租约事件说明这台设备刚在网络上出现过，算一次"收到消息"：
     * 不写的话新建槽的 last_seen 是 0，淘汰逻辑会一直跳过它。 */
    e->last_seen_ms = tbl_now_ms();
    /* DHCP 租约同样比 httpd 先到：刚租到地址/重新插回时给一段启动宽限，
     * 避免 httpd 就绪前 TCP 单次失败把它立刻判离线（与 mDNS 兜底同一套）。 */
    if (!was_online) {
        e->grace_until_ms = e->last_seen_ms + APP_IDENTIFY_GRACE_MS;
    }
    s_gen++;

    unlock();
    return e;
}

dev_entry_t *dev_table_claim_ip(uint32_t ip_net, const char *why)
{
    lock();
    dev_entry_t *e = find_ip_locked(ip_net);
    if (e == NULL) {
        e = alloc_locked();
        if (e) {
            memset(e, 0, sizeof(*e));
            e->used = true;
            e->acc_type = 0xFF;
            e->ip = ip_net;
            e->online = true;
            e->last_seen_ms = tbl_now_ms();   /* 见 upsert_lease：占槽即有活动 */
            s_gen++;
            ESP_LOGI(TAG, "新设备进表（%s）：%08" PRIx32, why ? why : "未知来源", ip_net);
        }
    }
    unlock();
    return e;
}

void dev_table_apply_identity(dev_entry_t *e, const dev_identity_t *id, uint32_t now_ms)
{
    if (e == NULL || id == NULL) {
        return;
    }

    lock();
    /* 身份变了 = 换了设备（IP 被别人抢走），清掉旧身份重新填 */
    if (e->identified && memcmp(e->id.uid, id->uid, DEV_UID_LEN) != 0) {
        ESP_LOGW(TAG, "IP %08" PRIx32 " 上的设备已更换（UID 变化），刷新身份", e->ip);
        /* 旧设备的 /device 完整读取结果作废：换设备后快速轮必须重新读一次 */
        e->rest_full = false;
    }
    e->id = *id;
    e->model_id = dev_model_match(id->model);   /* 只算一次，UI/匹配都用它 */
    e->identified = true;
    e->online = true;
    e->offline_since_ms = 0;   /* 复活：淘汰的计时钟清零 */
    e->grace_until_ms = 0;     /* 有完整身份/设备信息了，不再需要启动宽限 */
    e->miss = 0;
    e->next_poll_ms = 0;   /* 从离线状态复活时，立刻恢复高频心跳 */
    e->last_seen_ms = now_ms;
    if (e->first_seen_ms == 0) {
        e->first_seen_ms = now_ms;
    }
    s_gen++;
    unlock();
}

void dev_table_mdns_present(dev_entry_t *e, uint32_t now_ms, bool grant_grace)
{
    if (e == NULL) {
        return;
    }

    lock();
    const bool was_online = e->online;
    if (!was_online) {
        e->online = true;
        e->offline_since_ms = 0;
        e->miss = 0;
        e->next_poll_ms = 0;
        s_gen++;
    } else if (e->miss != 0) {
        /* 在线设备收到真实 mDNS 应答：证明它还活着，清掉 HTTP 忙期间的
         * TCP 判活失败累计，避免慢 httpd 被误判离线（Ventrix 反复掉线）。 */
        e->miss = 0;
    }
    if (grant_grace || !was_online) {
        e->grace_until_ms = now_ms + APP_IDENTIFY_GRACE_MS;
    }
    e->last_seen_ms = now_ms;
    unlock();
}

void dev_table_note_http_slow(dev_entry_t *e, uint32_t now_ms)
{
    if (e == NULL) {
        return;
    }

    lock();
    const uint32_t until = now_ms + APP_HTTP_SLOW_GRACE_MS;
    if ((int32_t)(until - e->grace_until_ms) > 0) {
        e->grace_until_ms = until;
    }
    unlock();
}

void dev_table_apply_rest_extra(dev_entry_t *e, const dev_rest_extra_t *x)
{
    if (e == NULL || x == NULL) {
        return;
    }

    lock();
    if (x->name != NULL && x->name[0] != '\0') {
        /* deviceName 比 DHCP 主机名更可信（是设备自己报的），覆盖掉 */
        strncpy(e->hostname, x->name, sizeof(e->hostname) - 1);
        e->hostname[sizeof(e->hostname) - 1] = '\0';
    }
    s_gen++;
    if (x->acc_type >= 0 && x->acc_type <= 0xFF) {
        e->acc_type = (uint8_t)x->acc_type;
    }
    if (x->scm_ver != NULL) {
        memcpy(e->scm_ver, x->scm_ver, sizeof(e->scm_ver));
    }
    if (x->iotm_ver != NULL) {
        strncpy(e->iotm_ver, x->iotm_ver, sizeof(e->iotm_ver) - 1);
        e->iotm_ver[sizeof(e->iotm_ver) - 1] = '\0';
    }
    if (x->scm_ver_raw != NULL) {
        strncpy(e->scm_ver_raw, x->scm_ver_raw, sizeof(e->scm_ver_raw) - 1);
        e->scm_ver_raw[sizeof(e->scm_ver_raw) - 1] = '\0';
    }
    if (x->host_ver != NULL) {
        strncpy(e->host_ver, x->host_ver, sizeof(e->host_ver) - 1);
        e->host_ver[sizeof(e->host_ver) - 1] = '\0';
    }
    if (x->ap_mac != NULL) {
        memcpy(e->ap_mac, x->ap_mac, sizeof(e->ap_mac));
    }
    if (x->ble_mac != NULL) {
        memcpy(e->ble_mac, x->ble_mac, sizeof(e->ble_mac));
    }
    if (x->date_code != NULL) {
        strncpy(e->date_code, x->date_code, sizeof(e->date_code) - 1);
        e->date_code[sizeof(e->date_code) - 1] = '\0';
    }
    if (x->rest_ver != NULL) {
        strncpy(e->rest_ver, x->rest_ver, sizeof(e->rest_ver) - 1);
        e->rest_ver[sizeof(e->rest_ver) - 1] = '\0';
    }
    if (x->service_port > 0 && x->service_port <= 0xFFFF) {
        e->service_port = (uint16_t)x->service_port;
    }
    unlock();
}

void dev_table_apply_mod_ver(dev_entry_t *e, const dev_mod_ver_t *v)
{
    if (e == NULL || v == NULL) {
        return;
    }

    lock();
    if (v->rgbww != NULL) {
        strncpy(e->mod_rgbww, v->rgbww, sizeof(e->mod_rgbww) - 1);
        e->mod_rgbww[sizeof(e->mod_rgbww) - 1] = '\0';
    }
    if (v->dmx != NULL) {
        strncpy(e->mod_dmx, v->dmx, sizeof(e->mod_dmx) - 1);
        e->mod_dmx[sizeof(e->mod_dmx) - 1] = '\0';
    }
    if (v->elv != NULL) {
        strncpy(e->mod_elv, v->elv, sizeof(e->mod_elv) - 1);
        e->mod_elv[sizeof(e->mod_elv) - 1] = '\0';
    }
    if (v->panel != NULL) {
        strncpy(e->mod_panel, v->panel, sizeof(e->mod_panel) - 1);
        e->mod_panel[sizeof(e->mod_panel) - 1] = '\0';
    }
    if (v->dmx_addr != 0) {
        e->dmx_addr = v->dmx_addr;
    }
    s_gen++;
    unlock();
}

void dev_table_mark_mod_ver_asked(dev_entry_t *e)
{
    if (e == NULL) {
        return;
    }
    lock();
    e->mod_ver_asked = true;
    unlock();
}

void dev_table_mark_rest_full(dev_entry_t *e)
{
    if (e == NULL) {
        return;
    }
    lock();
    e->rest_full = true;
    unlock();
}

bool dev_table_mod_ver_tried(dev_entry_t *e, bool got)
{
    if (e == NULL) {
        return true;
    }
    lock();
    /* 读到三颗 → 一轮就够；只读到一部分（刚重启、剩下的还没握手完）→ 再试；
     * 试满 DEV_MOD_VER_MAX_TRIES 轮仍然不齐 → 按"设备就是没报"收手，
     * 否则每 8 s 白打三个 HTTP，设备刚重启时这点余量最金贵。 */
    if (got || ++e->mod_ver_tries >= DEV_MOD_VER_MAX_TRIES) {
        e->mod_ver_asked = true;
    }
    const bool done = e->mod_ver_asked;
    unlock();
    return done;
}

void dev_table_invalidate_mod_ver(dev_entry_t *e)
{
    if (e == NULL) {
        return;
    }
    lock();
    e->mod_ver_asked = false;
    e->mod_ver_tries = 0;
    e->mod_rgbww[0] = '\0';
    e->mod_dmx[0]   = '\0';
    e->mod_elv[0]   = '\0';
    e->mod_panel[0] = '\0';
    e->dmx_addr     = 0;
    unlock();
}

/* 调用前必须已持锁。note_miss / note_identify_miss 共用这一段。 */
static void note_miss_locked(dev_entry_t *e, uint32_t now_ms)
{
    if (e->miss < 0xFF) {
        e->miss++;
    }

    /* 未识别条目刚进表（15 s 内）第一次失败先不算：
     * 真设备的 DHCP 租约一到就会触发一次立刻探测，而那一刻 httpd 可能还没起来
     * （尤其刚重启时）。APP_DEV_OFFLINE_MISS=1 之下，这一次失败就会判离线、
     * 1.5 s 后删条目 —— 设备页会"闪一下又回来"。
     * PC 不受影响：它也会被立即探一次，但每次失败都记 miss，宽限期一过就
     * 置离线，1.5 s 后照样被淘汰。 */
    /* 两段宽限，都只在"设备刚出现、httpd 还没就绪"的窗口内生效：
     *   - 未识别条目：进表 APP_IDENTIFY_GRACE_MS 内不判离线；
     *   - mDNS 兜底识别的条目：mDNS 先响应、httpd 晚几秒才起（真机实测 10 s+），
     *     宽限期内 probe_alive 的 TCP 单次失败不转离线，否则会被 1.5 s TTL
     *     移出表再被 mDNS 加回来，界面反复掉线。 */
    const bool unid_grace = !e->identified &&
                            (uint32_t)(now_ms - e->last_seen_ms) < APP_IDENTIFY_GRACE_MS;
    const bool mdns_grace = (int32_t)(e->grace_until_ms - now_ms) > 0;
    const bool grace = unid_grace || mdns_grace;

    if (e->online && !grace && e->miss >= APP_DEV_OFFLINE_MISS) {
        e->online = false;
        e->offline_since_ms = now_ms;      /* 淘汰的计时钟从这里开始 */
        e->next_poll_ms = now_ms + APP_OFFLINE_PROBE_MS;
        s_gen++;
        if (e->identified) {
            ESP_LOGW(TAG, "设备离线：%s（REST /device 连续 %u 次失败），改用 %d s 复探",
                     dev_mac_str(e->mac), (unsigned)e->miss, APP_OFFLINE_PROBE_MS / 1000);
        } else {
            ESP_LOGI(TAG, "未识别条目离线：%08" PRIx32 "，%d s 复探",
                     e->ip, APP_OFFLINE_PROBE_MS / 1000);
        }
    }
}

void dev_table_note_miss(dev_entry_t *e, uint32_t now_ms)
{
    if (e == NULL) {
        return;
    }

    lock();
    note_miss_locked(e, now_ms);
    unlock();
}

void dev_table_note_alive(dev_entry_t *e, uint32_t now_ms)
{
    if (e == NULL) {
        return;
    }

    lock();
    e->last_seen_ms = now_ms;
    e->miss = 0;
    unlock();
}

void dev_table_note_identify_miss(dev_entry_t *e, uint32_t now_ms)
{
    if (e == NULL) {
        return;
    }

    lock();
    note_miss_locked(e, now_ms);
    /* 重探排期（见头文件注释）。宽限期内 miss 虽在涨但 online 仍为 true，
     * 所以按 miss 档位走快慢档；判离线后一律按 APP_OFFLINE_PROBE_MS（2 s）等复活。 */
    const uint32_t iv = e->online
        ? ((e->miss < APP_IDENTIFY_FAST_TRIES) ? APP_IDENTIFY_RETRY_MS
                                               : APP_IDENTIFY_SLOW_MS)
        : APP_OFFLINE_PROBE_MS;
    e->next_poll_ms = now_ms + iv;
    unlock();
}

void dev_table_poll_pass(uint32_t now_ms, dev_poll_cb_t cb)
{
    if (cb == NULL) {
        return;
    }

    lock();
    for (int i = 0; i < APP_DEV_MAX; i++) {
        dev_entry_t *e = &s_table[i];
        if (!e->used || e->ip == 0) {
            continue;
        }
        if (now_ms < e->next_poll_ms) {
            continue;
        }
        if (e->first_seen_ms == 0) {
            e->first_seen_ms = now_ms;
        }

        uint32_t interval = cb(e, now_ms);   /* 只做一次 sendto，不阻塞 */
        if (interval > 0) {
            e->next_poll_ms = now_ms + interval;
            if (e->miss < 0xFF) {
                e->miss++;
            }
        }
    }
    refresh_online_locked(now_ms);
    unlock();
}

void dev_table_refresh_online(uint32_t now_ms)
{
    lock();
    refresh_online_locked(now_ms);
    s_gen++;
    unlock();
}

int dev_table_expire(uint32_t now_ms)
{
    lock();
    const int n = expire_locked(now_ms);
    unlock();
    return n;
}

/* ---- 快照排序：产品分组 → IPv4 地址升序 ---------------------------- */
/*
 * 分组顺序：ColorScaping → Ventrix → WAC Home，
 * 未识别条目（以及白名单外型号）排最后。组内按 IP 的 a.b.c.d 数值升序。
 * 只在快照里排，不动 s_table 槽位：设备表的查找/复用逻辑全按槽位，
 * 排序放到表里会打乱 alloc 回收等行为的稳定预期。
 */
static int entry_rank(const dev_entry_t *e)
{
    if (!e->used || !e->identified) {
        return 3;
    }
    switch (e->model_id) {
    case FW_MODEL_CS_XFMR: return 0;   /* ColorScaping */
    case FW_MODEL_VENTRIX: return 1;   /* Ventrix */
    case FW_MODEL_WAC_GW:  return 2;   /* WAC Home */
    default:               return 3;   /* UNKNOWN / 白名单外型号 */
    }
}

/* ip 是网络字节序：内存里首字节是 a（ESP32 小端下位于最低 8 位）。
 * 先把 a 折到高位，比较结果才等于人读的 192.168.1.2 < 192.168.1.10。 */
static uint32_t ip_sort_key(uint32_t ip_net)
{
    return ((ip_net & 0x000000FFu) << 24) |
           ((ip_net & 0x0000FF00u) << 8)  |
           ((ip_net & 0x00FF0000u) >> 8)  |
           ((ip_net & 0xFF000000u) >> 24);
}

static bool entry_before(const dev_entry_t *a, const dev_entry_t *b)
{
    const int ra = entry_rank(a);
    const int rb = entry_rank(b);
    if (ra != rb) {
        return ra < rb;
    }
    const uint32_t ka = ip_sort_key(a->ip);
    const uint32_t kb = ip_sort_key(b->ip);
    if (ka != kb) {
        return ka < kb;
    }
    return false;   /* 相等：插入排序保持原槽位先后（稳定） */
}

int dev_table_snapshot(dev_entry_t *out, int max)
{
    int n = 0;
    if (out == NULL || max <= 0) {
        return 0;
    }
    lock();
    for (int i = 0; i < APP_DEV_MAX && n < max; i++) {
        if (s_table[i].used) {
            out[n++] = s_table[i];
        }
    }
    unlock();

    /* 槽位最多 APP_DEV_MAX(16) 个，插入排序足够且稳定 */
    for (int i = 1; i < n; i++) {
        const dev_entry_t key = out[i];
        int j = i - 1;
        while (j >= 0 && entry_before(&key, &out[j])) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* 身份序列化：固定 44 字节，大端                                       */
/* ------------------------------------------------------------------ */

size_t dev_identity_serialize(const dev_identity_t *id, uint8_t *out, size_t cap)
{
    if (id == NULL || out == NULL || cap < DEV_IDENTITY_WIRE_LEN) {
        return 0;
    }
    memset(out, 0, DEV_IDENTITY_WIRE_LEN);

    memcpy(out + 0, id->uid, DEV_UID_LEN);

    size_t mlen = strnlen(id->model, DEV_MODEL_LEN);
    memcpy(out + 16, id->model, mlen);                 /* 不足部分补 0 */

    out[32] = (uint8_t)(id->hw_ver >> 8);
    out[33] = (uint8_t)(id->hw_ver & 0xFF);

    memcpy(out + 34, id->fw_ver, 4);

    out[38] = (uint8_t)(id->flash_size >> 24);
    out[39] = (uint8_t)(id->flash_size >> 16);
    out[40] = (uint8_t)(id->flash_size >> 8);
    out[41] = (uint8_t)(id->flash_size);

    out[42] = (uint8_t)(id->caps >> 8);
    out[43] = (uint8_t)(id->caps & 0xFF);

    return DEV_IDENTITY_WIRE_LEN;
}

bool dev_identity_parse(const uint8_t *buf, size_t len, dev_identity_t *id)
{
    if (buf == NULL || id == NULL || len < DEV_IDENTITY_WIRE_LEN) {
        return false;
    }
    memset(id, 0, sizeof(*id));

    memcpy(id->uid, buf + 0, DEV_UID_LEN);
    memcpy(id->model, buf + 16, DEV_MODEL_LEN);
    id->model[DEV_MODEL_LEN] = '\0';

    id->hw_ver = (uint16_t)(((uint16_t)buf[32] << 8) | buf[33]);
    memcpy(id->fw_ver, buf + 34, 4);
    id->flash_size = ((uint32_t)buf[38] << 24) | ((uint32_t)buf[39] << 16) |
                     ((uint32_t)buf[40] << 8) | (uint32_t)buf[41];
    id->caps = (uint16_t)(((uint16_t)buf[42] << 8) | buf[43]);
    return true;
}

const char *dev_mac_str(const uint8_t mac[6])
{
    static char buf[4][18];
    static int idx = 0;

    char *p = buf[idx];
    idx = (idx + 1) & 3;
    if (mac == NULL) {
        snprintf(p, 18, "--:--:--:--:--:--");
    } else {
        snprintf(p, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    return p;
}
