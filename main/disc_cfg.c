/**
 * @file  disc_cfg.c
 * @brief 设备发现配置：NVS 读写 + 内存缓存
 */
#include "disc_cfg.h"

#include <stdint.h>
#include <string.h>

#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "disc_cfg";

#define DISC_NS       "disc"
#define DISC_KEY_MODE "mode"
#define DISC_KEY_AUTO "auto"
#define DISC_KEY_IP   "ip"

#define DISC_ADDR_MAX 16

static volatile uint8_t s_mode = DISC_MODE_MDNS;
static volatile uint8_t s_auto = 1;
static char s_ipscan_addr[DISC_ADDR_MAX];      /* 默认 DISC_IPSCAN_ADDR_DEFAULT */

void disc_cfg_init(void)
{
    s_mode = DISC_MODE_MDNS;
    s_auto = 1;
    memcpy(s_ipscan_addr, DISC_IPSCAN_ADDR_DEFAULT, sizeof(DISC_IPSCAN_ADDR_DEFAULT));

    nvs_handle_t h;
    if (nvs_open(DISC_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "未找到发现配置，使用默认：mDNS + 自动扫描");
        return;
    }

    uint8_t v = 0;
    if (nvs_get_u8(h, DISC_KEY_MODE, &v) == ESP_OK && v < DISC_MODE_MAX) {
        s_mode = v;
    }
    if (nvs_get_u8(h, DISC_KEY_AUTO, &v) == ESP_OK) {
        s_auto = v ? 1 : 0;
    }
    char ip[DISC_ADDR_MAX] = {0};
    size_t ip_len = sizeof(ip);
    if (nvs_get_str(h, DISC_KEY_IP, ip, &ip_len) == ESP_OK && ip[0] != '\0') {
        uint32_t tmp = 0;
        if (disc_cfg_ipv4_parse(ip, &tmp)) {
            memcpy(s_ipscan_addr, ip, sizeof(s_ipscan_addr));
            s_ipscan_addr[DISC_ADDR_MAX - 1] = '\0';
        } else {
            ESP_LOGW(TAG, "NVS 中的 IP Scan 地址无效（%s），使用默认 %s",
                     ip, DISC_IPSCAN_ADDR_DEFAULT);
        }
    }
    nvs_close(h);

    ESP_LOGI(TAG, "发现配置：mode=%s auto=%s ipscan=%s",
             disc_cfg_mode_str((disc_mode_t)s_mode), s_auto ? "on" : "off",
             s_ipscan_addr[0] ? s_ipscan_addr : "auto");
}

disc_mode_t disc_cfg_mode(void)
{
    uint8_t v = s_mode;
    return (v < DISC_MODE_MAX) ? (disc_mode_t)v : DISC_MODE_MDNS;
}

bool disc_cfg_auto_scan(void)
{
    return s_auto != 0;
}

void disc_cfg_set_mode_mem(disc_mode_t mode)
{
    if ((unsigned)mode < DISC_MODE_MAX) {
        s_mode = (uint8_t)mode;
    }
}

void disc_cfg_set_auto_mem(bool on)
{
    s_auto = on ? 1 : 0;
}

esp_err_t disc_cfg_save(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(DISC_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "打开 NVS 失败：%s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u8(h, DISC_KEY_MODE, (uint8_t)disc_cfg_mode());
    if (err == ESP_OK) {
        err = nvs_set_u8(h, DISC_KEY_AUTO, disc_cfg_auto_scan() ? 1 : 0);
    }
    if (err == ESP_OK) {
        err = nvs_set_str(h, DISC_KEY_IP, s_ipscan_addr);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "保存发现配置失败：%s", esp_err_to_name(err));
    }
    return err;
}

const char *disc_cfg_mode_str(disc_mode_t mode)
{
    return (mode == DISC_MODE_IP_SCAN) ? "IP Scan" : "mDNS";
}

const char *disc_cfg_ipscan_addr(void)
{
    return s_ipscan_addr;
}

bool disc_cfg_ipv4_parse(const char *s, uint32_t *out_host)
{
    if (s == NULL || out_host == NULL) {
        return false;
    }

    uint32_t parts[4];
    const char *p = s;
    for (int i = 0; i < 4; i++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        uint32_t v = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10u + (uint32_t)(*p - '0');
            if (++digits > 3 || v > 255u) {
                return false;
            }
            p++;
        }
        parts[i] = v;
        if (i < 3) {
            if (*p != '.') {
                return false;
            }
            p++;
        }
    }
    if (*p != '\0') {
        return false;
    }
    /* 0.x.x.x / 255.x.x.x 不是可扫描的单播网段 */
    if (parts[0] == 0u || parts[0] == 255u) {
        return false;
    }

    *out_host = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

void disc_cfg_set_ipscan_addr_mem(const char *addr)
{
    if (addr == NULL || addr[0] == '\0') {
        memset(s_ipscan_addr, 0, sizeof(s_ipscan_addr));
        memcpy(s_ipscan_addr, DISC_IPSCAN_ADDR_DEFAULT, sizeof(DISC_IPSCAN_ADDR_DEFAULT));
        return;
    }

    uint32_t tmp = 0;
    if (!disc_cfg_ipv4_parse(addr, &tmp) || strlen(addr) >= DISC_ADDR_MAX) {
        return;     /* 非法地址不改内存值 */
    }
    memset(s_ipscan_addr, 0, sizeof(s_ipscan_addr));
    memcpy(s_ipscan_addr, addr, strlen(addr));
}
