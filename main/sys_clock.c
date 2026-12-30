#include "sys_clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_sntp.h"
#include "nvs.h"

#include "bsp_rtc.h"
#include "net_wifi.h"

static const char *TAG = "clock";

/* ---- 可选时区表 ----
 * POSIX TZ 的偏移方向与日常写法相反：本地 = UTC - offset，
 * 所以 UTC+8 要写 "UTC-8"，UTC-5 写 "UTC+5"。半区同理 "UTC-5:30"。
 * 存进 NVS 的是索引（u8），不是字符串 —— 换表时只要保持顺序稳定即可。
 * 显示名用 ASCII（"UTC+8"），中英文字库都含，不需要动字库子集。
 *
 * region/region_en 是中英文地区标注（含夏令时提示），iana 是对应的 IANA
 * 时区名；三者都只是**展示用**，走时仍按本行固定偏移，不做自动 DST 切换。
 * 有夏令时的地区在冬令档标注"夏令选哪一档"，用户按季节手动切。
 * ⚠ 新增/删除行会挪动索引，导致老设备 NVS 里的时区错位 —— 不允许。 */
typedef struct {
    const char *label;      /* 界面显示，如 "UTC+8" */
    const char *posix;      /* setenv("TZ") 用，如 "UTC-8" */
    int16_t     offs_min;   /* 相对 UTC 的偏移分钟数，东为正 */
    const char *region;     /* 中文地区标注，NULL 表示无 */
    const char *region_en;  /* 英文地区标注（ASCII，英文字库可渲染） */
    const char *iana;       /* IANA 时区名，NULL 表示无 */
} sys_tz_t;

static const sys_tz_t k_tz[] = {
    { "UTC-12",    "UTC+12",    -720, "国际日期变更线西", "International Date Line West", "Etc/GMT+12" },
    { "UTC-11",    "UTC+11",    -660, "美属萨摩亚",              "Samoa",                    "Pacific/Pago_Pago" },
    { "UTC-10",    "UTC+10",    -600, "美国夏威夷",              "Hawaii",                   "Pacific/Honolulu" },
    { "UTC-9",     "UTC+9",     -540, "阿拉斯加时间（冬令；夏令选 UTC-8）", "Alaska (Standard)", "America/Anchorage" },
    { "UTC-8",     "UTC+8",     -480, "太平洋时间（美国和加拿大，冬令；夏令选 UTC-7）", "Pacific Time (US & Canada)", "America/Los_Angeles" },
    { "UTC-7",     "UTC+7",     -420, "山地时间（美国和加拿大，冬令；夏令选 UTC-6）", "Mountain Time (US & Canada)", "America/Denver" },
    { "UTC-6",     "UTC+6",     -360, "中部时间（美国和加拿大，冬令；夏令选 UTC-5）", "Central Time (US & Canada)", "America/Chicago" },
    { "UTC-5",     "UTC+5",     -300, "东部时间（美国和加拿大，冬令；夏令选 UTC-4）", "Eastern Time (US & Canada)", "America/New_York" },
    { "UTC-4",     "UTC+4",     -240, "大西洋时间（加拿大）/ 东部夏令时", "Atlantic Time (Canada) / Eastern DST", "America/New_York" },
    { "UTC-3:30",  "UTC+3:30",  -210, "加拿大纽芬兰（冬令）",    "Newfoundland (Standard)",  "America/St_Johns" },
    { "UTC-3",     "UTC+3",     -180, "巴西圣保罗",              "Sao Paulo",                "America/Sao_Paulo" },
    { "UTC-2",     "UTC+2",     -120, "格陵兰",          "Greenland",                "Etc/GMT+2" },
    { "UTC-1",     "UTC+1",      -60, "葡萄牙亚速尔（冬令）",    "Azores (Standard)",        "Atlantic/Azores" },
    { "UTC+0",     "UTC0",          0, "英国伦敦（冬令；夏令选 UTC+1）", "London (Standard) / GMT", "Europe/London" },
    { "UTC+1",     "UTC-1",        60, "英国伦敦（夏令）/ 中欧冬令",      "London (DST) / Central Europe (Standard)", "Europe/London" },
    { "UTC+2",     "UTC-2",       120, "中欧夏令 / 南非",        "Central Europe (DST) / South Africa", "Europe/Berlin" },
    { "UTC+3",     "UTC-3",       180, "俄罗斯莫斯科",           "Moscow",                   "Europe/Moscow" },
    { "UTC+3:30",  "UTC-3:30",    210, "伊朗德黑兰",             "Tehran",                   "Asia/Tehran" },
    { "UTC+4",     "UTC-4",       240, "阿联酋迪拜",             "Dubai",                    "Asia/Dubai" },
    { "UTC+4:30",  "UTC-4:30",    270, "阿富汗喀布尔",           "Kabul",                    "Asia/Kabul" },
    { "UTC+5",     "UTC-5",       300, "巴基斯坦卡拉奇",         "Karachi",                  "Asia/Karachi" },
    { "UTC+5:30",  "UTC-5:30",    330, "印度新德里",             "New Delhi",                "Asia/Kolkata" },
    { "UTC+5:45",  "UTC-5:45",    345, "尼泊尔加德满都",         "Kathmandu",                "Asia/Kathmandu" },
    { "UTC+6",     "UTC-6",       360, "孟加拉达卡",             "Dhaka",                    "Asia/Dhaka" },
    { "UTC+6:30",  "UTC-6:30",    390, "缅甸仰光",               "Yangon",                   "Asia/Yangon" },
    { "UTC+7",     "UTC-7",       420, "泰国曼谷 / 印尼西部",     "Bangkok / Western Indonesia", "Asia/Bangkok" },
    { "UTC+8",     "UTC-8",       480, "中国大陆及港澳台地区",   "China Mainland / HK / Macau / Taiwan", "Asia/Shanghai" },  /* 默认 */
    { "UTC+9",     "UTC-9",       540, "日本东京 / 韩国首尔",     "Tokyo / Seoul",            "Asia/Tokyo" },
    { "UTC+9:30",  "UTC-9:30",    570, "澳大利亚中部（ Darwin ）", "Central Australia (Darwin)", "Australia/Darwin" },
    { "UTC+10",    "UTC-10",      600, "澳大利亚悉尼（冬令；夏令选 UTC+11）", "Sydney (Standard)", "Australia/Sydney" },
    { "UTC+10:30", "UTC-10:30",   630, "澳大利亚诺福克岛（冬令）", "Norfolk Island (Standard)", "Australia/Lord_Howe" },
    { "UTC+11",    "UTC-11",      660, "澳大利亚悉尼（夏令）/ 所罗门", "Sydney (DST) / Solomon Islands", "Australia/Sydney" },
    { "UTC+12",    "UTC-12",      720, "新西兰奥克兰（冬令；夏令选 UTC+13）", "Auckland (Standard)", "Pacific/Auckland" },
    { "UTC+13",    "UTC-13",      780, "新西兰奥克兰（夏令）",   "Auckland (DST)",           "Pacific/Auckland" },
    { "UTC+14",    "UTC-14",      840, "基里巴斯圣诞岛",         "Kiritimati",               "Pacific/Kiritimati" },
};
#define TZ_COUNT      ((int)(sizeof(k_tz) / sizeof(k_tz[0])))
#define TZ_DEFAULT    26                    /* k_tz 里 UTC+8 的下标 */
#define TZ_NVS_NS     "ui"
#define TZ_NVS_KEY    "tz"

static int s_tz = TZ_DEFAULT;                /* 当前时区索引 */

/* ---- SNTP 对时（常驻任务，纯事件驱动）----
 * 板上没装纽扣电池，RTC 每次断电都会丢时间；开机首次连上 WiFi 对一次，
 * 之后每次切换网络重新连上再对一次（net_wifi 进入 CONNECTED 时 kick）。
 * 成功后把时间写回 RTC（清 VL），之后即使断网也能靠 RTC 走时。
 * 不做周期重试：对时失败就保持当前时间，等下一次网络连接。 */
#define SNTP_SERVER        "ntp.aliyun.com"
#define SNTP_WAIT_MS       40000    /* 开机等首次连上 WiFi 的提示阈值 */
#define SNTP_SYNC_MS       15000    /* 连上后等 NTP 应答 */
#define SNTP_KICK_MIN_MS   5000     /* 两次对时的最小间隔，防抖动重连刷 NTP */
#define SNTP_TASK_WAIT_MS  3600000  /* 通知等待上限（超时不触发对时，仅防永久阻塞） */
#define SNTP_TASK_STACK    4096

static TaskHandle_t s_sntp_task = NULL;

static const char *const k_wday[7] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static const char *const k_mon[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/* 公历日期 -> 1970-01-01 起的天数（Howard Hinnant 算法，无时区问题） */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2u);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2u ? -3 : 9)) + 2u) / 5u + d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static int month_from_name(const char *s)
{
    for (int i = 0; i < 12; i++) {
        if (strncmp(s, k_mon[i], 3) == 0) {
            return i + 1;
        }
    }
    return 1;
}

/* 打印用的 tm（本地时间） */
static void now_tm(struct tm *out)
{
    time_t t = time(NULL);
    localtime_r(&t, out);
}

int64_t sys_clock_epoch(void)
{
    return (int64_t)time(NULL);
}

bool sys_clock_set(int year, int mon, int day, int hour, int min, int sec)
{
    if (year < 2020 || year > 2099 || mon < 1 || mon > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) {
        return false;
    }

    int64_t utc = days_from_civil(year, (unsigned)mon, (unsigned)day) * 86400 +
                  (int64_t)hour * 3600 + (int64_t)min * 60 + sec -
                  (int64_t)k_tz[s_tz].offs_min * 60;

    struct timeval tv = {
        .tv_sec  = (time_t)utc,
        .tv_usec = 0,
    };
    if (settimeofday(&tv, NULL) != 0) {
        return false;
    }

    return true;
}

static uint32_t sntp_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

/** @brief 由 net_wifi 在进入 CONNECTED 时调用：非阻塞唤醒对时任务 */
void sys_clock_sntp_kick(void)
{
    if (s_sntp_task != NULL) {
        xTaskNotifyGive(s_sntp_task);
    }
}

/* 做一轮 SNTP：成功后由 esp_sntp 调 settimeofday，再把本地时间写回 RTC。
 * WiFi 是这台机器的出网通道（以太网是升级通道），所以只在 CONNECTED 时做。 */
static bool sntp_sync_once(void)
{
    ESP_LOGI(TAG, "WiFi 已上线，开始 SNTP 对时（%s）", SNTP_SERVER);
    esp_sntp_stop();            /* 清掉上一轮可能残留的 lwIP sntp 状态 */
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, SNTP_SERVER);
    esp_sntp_init();

    const uint32_t t1 = sntp_now_ms();
    bool ok = false;
    while (sntp_now_ms() - t1 < SNTP_SYNC_MS) {
        if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            ok = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    esp_sntp_stop();

    if (!ok) {
        ESP_LOGW(TAG, "SNTP 对时超时，保持当前时间（切换网络后会再对时）");
        return false;
    }

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    const bsp_rtc_time_t rt = {
        .year = tm.tm_year + 1900,
        .mon  = tm.tm_mon + 1,
        .day  = tm.tm_mday,
        .hour = tm.tm_hour,
        .min  = tm.tm_min,
        .sec  = tm.tm_sec,
        .wday = tm.tm_wday,
    };

    char buf[32];
    sys_clock_full_str(buf, sizeof(buf));
    ESP_LOGI(TAG, "SNTP 对时成功：%s", buf);

    if (bsp_rtc_present()) {
        bsp_rtc_write(&rt);     /* 写回 RTC，清 VL；失败只记日志不影响系统时钟 */
    }
    return true;
}

/* 常驻对时任务：完全由 net_wifi 的联网通知驱动，开机首次连上和每次
 * 切换网络重新连上各对一次；不做周期重试。 */
static void sntp_task(void *arg)
{
    (void)arg;
    uint32_t last_try_ms = 0;
    bool boot_warned = false;

    for (;;) {
        const bool first = (last_try_ms == 0);
        const uint32_t wait = first ? SNTP_WAIT_MS : SNTP_TASK_WAIT_MS;
        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait)) == 0) {
            if (first && !boot_warned) {
                ESP_LOGW(TAG, "%.0f s 内没等到 WiFi 上线，暂不对时",
                         SNTP_WAIT_MS / 1000.0f);
                boot_warned = true;
            }
            continue;
        }
        if (net_wifi_state() != NET_WIFI_CONNECTED) {
            continue;
        }
        const uint32_t now = sntp_now_ms();
        if (!first && now - last_try_ms < SNTP_KICK_MIN_MS) {
            vTaskDelay(pdMS_TO_TICKS(SNTP_KICK_MIN_MS - (now - last_try_ms)));
            if (net_wifi_state() != NET_WIFI_CONNECTED) {
                continue;
            }
        }
        sntp_sync_once();
        last_try_ms = sntp_now_ms();
    }
}

int sys_tz_count(void)
{
    return TZ_COUNT;
}

int sys_tz_get(void)
{
    return s_tz;
}

const char *sys_tz_label(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        idx = TZ_DEFAULT;
    }
    return k_tz[idx].label;
}

const char *sys_tz_region(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        return NULL;
    }
    return k_tz[idx].region;
}

const char *sys_tz_region_en(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        return NULL;
    }
    return k_tz[idx].region_en;
}

const char *sys_tz_iana(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        return NULL;
    }
    return k_tz[idx].iana;
}

int sys_tz_offset_min(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        idx = TZ_DEFAULT;
    }
    return k_tz[idx].offs_min;
}

int sys_tz_default(void)
{
    return TZ_DEFAULT;
}

/* NVS 写在独立任务里做：nvs_commit 会叠加调用者栈，别在 LVGL 事件回调里直接跑。
 * 时区索引用 u8 存，和语言共用 namespace "ui"。 */
static void tz_save_task(void *arg)
{
    const uint8_t idx = (uint8_t)(intptr_t)arg;
    nvs_handle_t h;
    esp_err_t err = nvs_open(TZ_NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_u8(h, TZ_NVS_KEY, idx);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "时区已保存为 %s%s", k_tz[idx].label,
             err == ESP_OK ? "" : "（NVS 失败，仅本次生效）");
    vTaskDelete(NULL);
}

bool sys_tz_set(int idx)
{
    if (idx < 0 || idx >= TZ_COUNT) {
        return false;
    }
    if (idx == s_tz) {
        return true;
    }

    /* 1) 先切 TZ 再折算：time(NULL) 是 UTC，不变；变的是 localtime_r 的显示。 */
    s_tz = idx;
    setenv("TZ", k_tz[idx].posix, 1);
    tzset();

    /* 2) RTC 里存的是本地时间。换时区后必须按新时区重写一遍，
     *    否则下次开机用新的 offs 去折算旧时区的墙上时间，会差一个时差。 */
    if (bsp_rtc_present()) {
        const time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        const bsp_rtc_time_t rt = {
            .year = tm.tm_year + 1900,
            .mon  = tm.tm_mon + 1,
            .day  = tm.tm_mday,
            .hour = tm.tm_hour,
            .min  = tm.tm_min,
            .sec  = tm.tm_sec,
            .wday = tm.tm_wday,
        };
        bsp_rtc_write(&rt);
    }

    char buf[32];
    sys_clock_full_str(buf, sizeof(buf));
    ESP_LOGI(TAG, "时区切换为 %s：现在 %s", k_tz[idx].label, buf);

    if (xTaskCreate(tz_save_task, "ui_tz", 3072, (void *)(intptr_t)idx,
                    tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
        ESP_LOGW(TAG, "创建时区保存任务失败，本次切换不会持久化");
    }
    return true;
}

void sys_clock_init(void)
{
    /* 时区要在读 RTC 之前定好：RTC 存的是本地时间，折算成 UTC 要用它。
     * NVS 由 app_main 在调用本函数前初始化。 */
    nvs_handle_t h;
    if (nvs_open(TZ_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, TZ_NVS_KEY, &v) == ESP_OK && v < TZ_COUNT) {
            s_tz = v;
        }
        nvs_close(h);
    }
    setenv("TZ", k_tz[s_tz].posix, 1);
    tzset();
    ESP_LOGI(TAG, "时区：%s（NVS）", k_tz[s_tz].label);

    /* 1) 优先读 RTC —— 有电池且对过时，这是最准的初值 */
    bsp_rtc_init();
    bsp_rtc_time_t rt;
    bool from_rtc = false;
    if (bsp_rtc_present() && bsp_rtc_read(&rt) == ESP_OK) {
        if (sys_clock_set(rt.year, rt.mon, rt.day, rt.hour, rt.min, rt.sec)) {
            char buf[32];
            sys_clock_full_str(buf, sizeof(buf));
            ESP_LOGI(TAG, "系统时钟初值 = RTC %s", buf);
            from_rtc = true;
        }
    }

    /* 2) RTC 无效（无电池/未对过）→ 退回编译时间 */
    if (!from_rtc) {
        const char *d = __DATE__;   /* "Nov  5 2026" */
        const char *t = __TIME__;   /* "16:22:44" */

        int mon = month_from_name(d);
        int day = atoi(d + 4);
        int year = atoi(d + 7);
        int hh = atoi(t);
        int mm = atoi(t + 3);
        int ss = atoi(t + 6);

        if (!sys_clock_set(year, mon, day, hh, mm, ss)) {
            ESP_LOGW(TAG, "编译时间解析失败，时钟保持 1970");
            return;
        }

        char buf[32];
        sys_clock_full_str(buf, sizeof(buf));
        ESP_LOGW(TAG, "系统时钟初值 = 编译时间 %s（RTC 无效，等待 WiFi 对时）", buf);
    }

    /* 3) 起常驻 SNTP 对时任务：开机首次联网与每次切换网络各对一次。
     *    不管初值来自 RTC 还是编译时间都做：开机对一次是硬性要求。 */
    if (xTaskCreate(sntp_task, "sntp", SNTP_TASK_STACK, NULL,
                    tskIDLE_PRIORITY + 2, &s_sntp_task) != pdPASS) {
        s_sntp_task = NULL;
        ESP_LOGW(TAG, "SNTP 任务创建失败，时钟保持当前值");
    }
}

void sys_clock_time_str(char *buf, size_t n)
{
    struct tm t;
    now_tm(&t);
    snprintf(buf, n, "%02d:%02d", t.tm_hour, t.tm_min);
}

void sys_clock_date_str(char *buf, size_t n)
{
    struct tm t;
    now_tm(&t);
    int wd = (t.tm_wday >= 0 && t.tm_wday < 7) ? t.tm_wday : 0;
    snprintf(buf, n, "%02d-%02d %s", t.tm_mon + 1, t.tm_mday, k_wday[wd]);
}

void sys_clock_full_str(char *buf, size_t n)
{
    struct tm t;
    now_tm(&t);
    int wd = (t.tm_wday >= 0 && t.tm_wday < 7) ? t.tm_wday : 0;
    snprintf(buf, n, "%04d-%02d-%02d %s %02d:%02d:%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, k_wday[wd],
             t.tm_hour, t.tm_min, t.tm_sec);
}
