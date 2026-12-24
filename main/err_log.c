/**
 * @file  err_log.c
 * @brief 升级失败日志落地：/sdcard/log/YYYY-MM-DD.txt，一天一个，保留 3 个月
 *
 * 线程模型：
 *   - 调用方（ota_sched / fw_batch）只把格式化好的一行投进队列，0 超时、不阻塞；
 *   - 唯一后台任务 err_log_task 负责 SD 挂载检查、按天建文件、追加写、过期清理。
 *     队列 64 × 384 B 放 PSRAM，不挤内部 RAM（本机内部 RAM 余量紧张）。
 *
 * 为什么文件名直接用日期、清理也只按文件名日期算：
 *   板上没有 RTC 纽扣电池，开机先读 RX8025（VL=1 时退回编译时间），有 WiFi 再
 *   SNTP 校准。文件 mtime 可能跟着时钟跳变，而文件名是写入时按本地日期生成的，
 *   用「文件名日期 < 今天减 3 个自然月」做保留判据，既准确又不会误删 log 目录里
 *   用户放的其它文件（必须是严格的 YYYY-MM-DD.txt 才参与清理）。
 */
#include "err_log.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>   /* unlink */

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"   /* xQueueCreateWithCaps */
#include "freertos/queue.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "bsp_sdcard.h"
#include "sys_clock.h"

static const char *TAG = "err_log";

#define ERR_LOG_DIR           "/sdcard/log"
#define ERR_LOG_RETENTY_MON   3         /* 记录保留 3 个自然月 */
#define ERR_LOG_LINE_MAX      512       /* 单条记录（中英双列，含 CRLF）上限 */
#define ERR_LOG_QUEUE_LEN     64
#define ERR_LOG_TASK_STACK    5120      /* FATFS + opendir 需要的栈，与 sd_card 同档 */
#define ERR_LOG_POLL_MS       60000u    /* 无日志时每分钟检查一次跨天/过期清理 */
/* 开机避让：bsp_sdcard.c 的 SD_BOOT_DELAY_MS=10000，C6 SDIO bringup 期间
 * 抢 SDMMC 会让 WiFi RPC 超时，所以 12 s 内本模块不主动试挂卡。 */
#define ERR_LOG_BOOT_GUARD_MS 12000u

typedef struct {
    char line[ERR_LOG_LINE_MAX];
} err_log_msg_t;

static QueueHandle_t s_q         = NULL;
static char          s_today[16] = "";  /* 上次执行过期清理时的本地日期 "YYYY-MM-DD" */
static bool          s_cleaned = false;
static uint32_t      s_drop_ms = 0;     /* 队列满/写失败的限频告警时间戳 */

static const char *stage_str(err_log_stage_t stage)
{
    switch (stage) {
    case ERR_LOG_STAGE_SEND:    return "发送失败 / Send failed";
    case ERR_LOG_STAGE_VERIFY:  return "复核失败 / Verify failed";
    case ERR_LOG_STAGE_ANALYZE: return "判版失败 / Plan failed";
    case ERR_LOG_STAGE_BLOCKED: return "升级受阻 / Blocked";
    default:                    return "升级失败 / Failed";
    }
}

/* 中文失败原因 → 英文对照表。按「最长匹配」逐段替换，保留原串中的版本号、
 * IP、错误码与 ASCII 内容；未收录的中文原样留在英文列，不会丢信息。
 * 覆盖 ota_plan / ota_sched / fw_batch / fw_ota 产出的 note 文案。 */
typedef struct {
    const char *cn;
    const char *en;
} err_log_phrase_t;

static const err_log_phrase_t k_phrases[] = {
    /* 整句类（长句优先命中） */
    {"该产品 OTA 通道待确认，暂不自动升级", "Product OTA channel unconfirmed, auto upgrade suspended"},
    {"该产品 OTA 通道待确认 / 清单无此模块", "Product OTA channel unconfirmed / module missing in manifest"},
    {"该模块 OTA 通道待适配，不自动下发", "Module OTA channel not adapted, not sending"},
    {"设备没报这个模块的版本，不能自动决策", "Device did not report version for this module, cannot decide automatically"},
    {"设备版本高于清单目标，默认不降级", "Device version higher than manifest target, downgrade skipped by default"},
    {"清单里没有这个产品的这个模块", "Module not found for this product in manifest"},
    {"特殊版本只支持已适配产品/模块，跳过", "Special firmware only supports adapted products/modules, skipped"},
    {"复核超时：设备在线但没读到版本", "Verify timeout: device online but version unreadable"},
    {"复核超时：设备没重新上线", "Verify timeout: device did not come back online"},
    {"与当前运行固件 MD5 相同，跳过", "MD5 same as running firmware, skipped"},
    {"result=0，同设备后续失败未复核", "result=0, subsequent failures on this device not verified"},
    {"result=0，待复核", "result=0, pending verification"},
    {"已发完但没回响应，待复核", "Sent but no response, pending verification"},
    {"设备回 -5：与当前镜像相同", "Device returned -5: same as current image"},
    {"用户取消，未完成复核", "Cancelled by user, verification not completed"},
    {"设备不在表里，判不了版", "Device not in table, cannot build plan"},
    {"设备没报 DMX 地址，不能自动下发", "Device did not report DMX address, cannot auto-send"},
    {"固件目录快照申请失败", "Failed to acquire firmware catalog snapshot"},
    {"没有可用的固件清单", "No available firmware manifest"},
    {"设备报的版本串解析不了", "Cannot parse device version string"},
    {"设备已是目标版本，跳过", "Device already at target version, skipped"},
    {"已升级过该包，跳过", "This package already upgraded, skipped"},
    {"复核超时不一致：", "Verify timeout, mismatch: "},
    {"复核：设备已上线（包名无版本号）", "Verified: device online (no version in filename)"},
    {"复核：版本与目标一致", "Verified: version matches target"},
    {"等待重启后重读：", "Waiting for reboot to re-read: "},
    {"特殊版本：关闭固件校验失败", "Special firmware: failed to disable firmware verification"},
    {"设备拒绝：", "Device rejected: "},
    {"发送被取消", "Send cancelled"},
    {"前序模块失败，已暂停", "Previous module failed, paused"},
    /* 短语 / 后缀类（保留嵌入的设备名、模块 key、版本号、状态码） */
    {"卡上没有 ", "No "},
    {"清单没给 ", "Manifest has no MD5 for "},
    {" 的 MD5，无法校验", ", cannot verify"},
    {" 的固件，跳过", " firmware on SD card, skipped"},
    {" 的固件", " firmware on SD card"},
    {" 校验通过", " verification passed"},
    {" 文件为 0 字节", " file is 0 bytes"},
    {" MD5 不符", " MD5 mismatch"},
    {" ≠ 目标 ", " != target "},
    {" 版本推不出来", " version cannot be derived"},
    {" 版本 ", " version "},
    {"（状态码 ", " (HTTP status "},
    {"，已强制断开连接", ", connection forcibly closed"},
    {"本地 ", "Local "},
    {"特殊版本：", "Special firmware: "},
    {"参数或文件无效", "Invalid argument or file"},
    {"读文件失败", "Failed to read file"},
    {"连不上设备", "Cannot connect to device"},
    {"响应异常", "Abnormal response"},
    {"设备拒绝", "Device rejected"},
    {"等响应超时", "Response timeout"},
    {"关闭校验失败", "Failed to disable verification"},
    {"未知错误", "Unknown error"},
    {"无响应", "No response"},
    {"设备执行失败", "Device execution failed"},
    {"更新未启动", "Update not started"},
    {"镜像校验失败", "Image verification failed"},
    {"结束失败", "Finalize failed"},
    {"与当前镜像相同", "Same as current image"},
    {"设置启动分区失败", "Failed to set boot partition"},
    {"已有升级在进行", "Upgrade already in progress"},
    {"找不到升级分区", "Upgrade partition not found"},
    {"镜像过大", "Image too large"},
    {"启动更新失败", "Failed to start update"},
    {"成功", "Success"},
    {"已取消", "Cancelled"},
    {"：", ": "},
    {"，", ", "},
    {"（", " ("},
    {"）", ")"},
};

static const char *match_phrase(const char *s, size_t *len)
{
    const char *best = NULL;
    size_t      best_len = 0;
    for (size_t i = 0; i < sizeof(k_phrases) / sizeof(k_phrases[0]); i++) {
        const size_t n = strlen(k_phrases[i].cn);
        if (n > best_len && strncmp(s, k_phrases[i].cn, n) == 0) {
            best_len = n;
            best = k_phrases[i].en;
        }
    }
    *len = best_len;
    return best;
}

/** 把中文原因逐段译成英文；未命中的字节（含 UTF-8 汉字、数字、英文）原样保留 */
static void english_reason(char *dst, size_t cap, const char *src)
{
    size_t k = 0;
    const char *p = src;
    while (*p != '\0' && k + 1 < cap) {
        size_t n = 0;
        const char *en = match_phrase(p, &n);
        if (en != NULL && n > 0) {
            for (size_t j = 0; en[j] != '\0' && k + 1 < cap; j++) {
                dst[k++] = en[j];
            }
            p += n;
        } else {
            dst[k++] = *p++;
        }
    }
    dst[k] = '\0';
}

/* 队列满 / 写盘失败时限频告警（60 s 最多一条，别刷屏） */
static bool warn_ready(void)
{
    const uint32_t now = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (s_drop_ms != 0 && (uint32_t)(now - s_drop_ms) < 60000u) {
        return false;
    }
    s_drop_ms = now;
    return true;
}

/* 把 reason 里的换行、竖线换成空格，保证「一行一条、竖线分列」的格式不被破坏 */
static void sanitize(char *dst, size_t cap, const char *src)
{
    size_t k = 0;
    if (src != NULL) {
        for (size_t i = 0; src[i] != '\0' && k + 1 < cap; i++) {
            const char c = src[i];
            dst[k++] = (c == '\r' || c == '\n' || c == '|') ? ' ' : c;
        }
    }
    dst[k] = '\0';
}

/* 本地时间（sys_clock 已设好 TZ，RTC/SNTP 校准后的时间） */
static void local_now(time_t *epoch, struct tm *tm)
{
    *epoch = (time_t)sys_clock_epoch();
    localtime_r(epoch, tm);
}

static int days_in_month(int y, int m)
{
    static const int k_days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) {
        return 0;
    }
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0))) {
        return 29;
    }
    return k_days[m - 1];
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int parse_num(const char *s, int len)
{
    int v = 0;
    for (int i = 0; i < len; i++) {
        if (!is_digit(s[i])) {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

/** 严格匹配 "YYYY-MM-DD.txt"，返回 YYYYMMDD 整数；任何其它文件返回 false */
static bool parse_day_file(const char *name, int *yyyymmdd)
{
    if (name == NULL || strlen(name) != 14 ||
        name[4] != '-' || name[7] != '-' || strcmp(name + 10, ".txt") != 0) {
        return false;
    }
    const int y = parse_num(name + 0, 4);
    const int m = parse_num(name + 5, 2);
    const int d = parse_num(name + 8, 2);
    if (y < 2000 || y > 2099 || m < 1 || m > 12 || d < 1 || d > days_in_month(y, m)) {
        return false;
    }
    if (yyyymmdd != NULL) {
        *yyyymmdd = y * 10000 + m * 100 + d;
    }
    return true;
}

/** 今天往前推 3 个自然月（日号按目标月天数截断，如 3-31 → 12-31） */
static int cutoff_yyyymmdd(int y, int m, int d)
{
    const int total = y * 12 + (m - 1) - ERR_LOG_RETENTY_MON;
    const int cy = total / 12;
    const int cm = total % 12 + 1;
    int       cd = d;
    const int maxd = days_in_month(cy, cm);
    if (cd > maxd) {
        cd = maxd;
    }
    return cy * 10000 + cm * 100 + cd;
}

/** 删除 /sdcard/log 下日期早于 3 个月前的 YYYY-MM-DD.txt */
static void cleanup_expired(int y, int m, int d)
{
    DIR *dir = opendir(ERR_LOG_DIR);
    if (dir == NULL) {
        return;     /* log 目录还没建（当天还没有失败记录），不算异常 */
    }

    const int cutoff = cutoff_yyyymmdd(y, m, d);
    int removed = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        int fdate = 0;
        if (!parse_day_file(ent->d_name, &fdate) || fdate >= cutoff) {
            continue;
        }
        char path[128];
        /* 精度限定避免 -Werror=format-truncation（dirent.d_name 可达 255 B） */
        snprintf(path, sizeof(path), "%s/%.*s", ERR_LOG_DIR, 64, ent->d_name);
        if (unlink(path) == 0) {
            removed++;
            ESP_LOGI(TAG, "清理过期失败日志：%s（保留 %d 个月，截止 %.4d-%.2d-%.2d）",
                     ent->d_name, ERR_LOG_RETENTY_MON,
                     cutoff / 10000, (cutoff / 100) % 100, cutoff % 100);
        } else {
            ESP_LOGW(TAG, "清理失败 %s：%s", path, strerror(errno));
        }
    }
    closedir(dir);

    if (!s_cleaned || removed > 0) {
        ESP_LOGI(TAG, "失败日志检查完成：%s（保留 %d 个月，本次清理 %d 个）",
                 s_today, ERR_LOG_RETENTY_MON, removed);
    }
}

/* 确保 SD 卡可用；开机 12 s 内不主动挂载，避免和 C6 SDIO bringup 抢 SDMMC */
static bool ensure_sd(void)
{
    if (bsp_sdcard_mounted()) {
        return true;
    }
    const uint32_t boot_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (boot_ms < ERR_LOG_BOOT_GUARD_MS) {
        return false;
    }
    return bsp_sdcard_mount_now() == ESP_OK;
}

/** 追加一条记录到「行首日期」对应的文件；文件为空时写表头 */
static void write_line(const char *line)
{
    /* 按「行首日期」落盘，跨零点也能保证每条进当天的 txt */
    char dated[15];
    snprintf(dated, sizeof(dated), "%.10s.txt", line);
    int fdate = 0;
    if (!parse_day_file(dated, &fdate)) {
        ESP_LOGW(TAG, "日志记录日期非法，丢弃：%.16s", line);
        return;
    }

    if (mkdir(ERR_LOG_DIR, 0755) != 0 && errno != EEXIST) {
        if (warn_ready()) {
            ESP_LOGW(TAG, "建日志目录 %s 失败：%s", ERR_LOG_DIR, strerror(errno));
        }
        return;
    }

    char path[128];
    snprintf(path, sizeof(path), "%s/%s", ERR_LOG_DIR, dated);

    struct stat st;
    const bool need_header = (stat(path, &st) != 0 || st.st_size == 0);

    FILE *f = fopen(path, "a");
    if (f == NULL) {
        if (warn_ready()) {
            ESP_LOGW(TAG, "打开失败日志 %s 失败：%s", path, strerror(errno));
        }
        return;
    }
    if (need_header) {
        fprintf(f, "# OTA 升级失败日志 / OTA Upgrade Failure Log  日期/Date=%.10s  时区/TZ=%s  保留/Retention=%d 个月/%d months\n",
                dated, sys_tz_label(sys_tz_get()),
                ERR_LOG_RETENTY_MON, ERR_LOG_RETENTY_MON);
        fprintf(f, "# 格式/Format: 时间/Time | IP | MAC | 设备名/Device | 型号/Model | 产品/Product | 模块/Module | 阶段/Stage | 失败原因(中文)/Reason (CN) | Failure Reason (EN)\n");
    }
    fputs(line, f);
    fclose(f);
}

static void err_log_task(void *arg)
{
    (void)arg;

    for (;;) {
        err_log_msg_t msg;
        const BaseType_t got = xQueueReceive(s_q, &msg, pdMS_TO_TICKS(ERR_LOG_POLL_MS));

        if (!ensure_sd()) {
            /* 卡没挂上：消息留在队列里，等插卡/挂载成功后再写 */
            continue;
        }

        time_t epoch;
        struct tm tm;
        local_now(&epoch, &tm);
        int y = tm.tm_year + 1900;
        int m = tm.tm_mon + 1;
        int d = tm.tm_mday;
        /* 限幅后再格式化，防止时钟异常时越界，也消除 format-truncation 告警 */
        if (y < 2000 || y > 2099) y = 2026;
        if (m < 1 || m > 12) m = 1;
        if (d < 1 || d > days_in_month(y, m)) d = 1;
        char today[32];
        snprintf(today, sizeof(today), "%.4d-%.2d-%.2d", y, m, d);

        /* 开机首次可用、以及每次跨天时清理三个月前的日志 */
        if (!s_cleaned || strcmp(s_today, today) != 0) {
            cleanup_expired(y, m, d);
            snprintf(s_today, sizeof(s_today), "%.10s", today);
            s_cleaned = true;
        }

        if (got == pdTRUE) {
            write_line(msg.line);
        }
    }
}

esp_err_t err_log_init(void)
{
    if (s_q != NULL) {
        return ESP_OK;
    }
    /* 队列本体放 PSRAM：64 × 384 B ≈ 24 KB，不占内部 RAM */
    s_q = xQueueCreateWithCaps(ERR_LOG_QUEUE_LEN, sizeof(err_log_msg_t),
                               MALLOC_CAP_SPIRAM);
    if (s_q == NULL) {
        s_q = xQueueCreate(ERR_LOG_QUEUE_LEN, sizeof(err_log_msg_t));
    }
    if (s_q == NULL) {
        ESP_LOGE(TAG, "日志队列创建失败");
        return ESP_ERR_NO_MEM;
    }
    /* 常驻日志任务：只在 FATFS 上追加写文件，栈放 PSRAM 省内部 RAM */
    if (xTaskCreateWithCaps(err_log_task, "err_log", ERR_LOG_TASK_STACK, NULL,
                            tskIDLE_PRIORITY + 1, NULL,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "日志后台任务创建失败");
        vQueueDeleteWithCaps(s_q);
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "升级失败日志已启用：%s/YYYY-MM-DD.txt（保留 %d 个月）",
             ERR_LOG_DIR, ERR_LOG_RETENTY_MON);
    return ESP_OK;
}

void err_log_fail(err_log_stage_t stage, uint32_t ip, const uint8_t mac[6],
                  const char *dev_name, const char *model, const char *product,
                  const char *module, const char *reason)
{
    if (s_q == NULL) {
        return;
    }

    time_t epoch;
    struct tm tm;
    local_now(&epoch, &tm);

    char mac_str[20];
    if (mac != NULL && (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0) {
        snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    } else {
        strcpy(mac_str, "-");
    }

    char why[112];
    sanitize(why, sizeof(why), reason);
    if (why[0] == '\0') {
        strcpy(why, "-");
    }

    char why_en[176];
    english_reason(why_en, sizeof(why_en), why);
    if (why_en[0] == '\0') {
        strcpy(why_en, "-");
    }

    char line[ERR_LOG_LINE_MAX];
    const int n = snprintf(line, sizeof(line),
                           "%04d-%02d-%02d %02d:%02d:%02d | %u.%u.%u.%u | %s | %s | %s | %s | %s | %s | %s | %s\r\n",
                           tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                           tm.tm_hour, tm.tm_min, tm.tm_sec,
                           (unsigned)(ip & 0xFF), (unsigned)((ip >> 8) & 0xFF),
                           (unsigned)((ip >> 16) & 0xFF), (unsigned)((ip >> 24) & 0xFF),
                           mac_str,
                           (dev_name != NULL && dev_name[0]) ? dev_name : "-",
                           (model != NULL && model[0]) ? model : "-",
                           (product != NULL && product[0]) ? product : "-",
                           (module != NULL && module[0]) ? module : "-",
                           stage_str(stage), why, why_en);
    if (n <= 0 || n >= (int)sizeof(line)) {
        return;
    }

    if (xQueueSend(s_q, line, 0) != pdTRUE) {
        if (warn_ready()) {
            ESP_LOGW(TAG, "失败日志队列已满，丢弃一条：%s", why);
        }
    }
}

void err_log_dump(int lines)
{
    time_t epoch;
    struct tm tm;
    local_now(&epoch, &tm);
    int y = tm.tm_year + 1900;
    int m = tm.tm_mon + 1;
    int d = tm.tm_mday;
    if (y < 2000 || y > 2099) y = 2026;
    if (m < 1 || m > 12) m = 1;
    if (d < 1 || d > days_in_month(y, m)) d = 1;

    const int cutoff = cutoff_yyyymmdd(y, m, d);
    char path[128];
    snprintf(path, sizeof(path), "%s/%.4d-%.2d-%.2d.txt",
             ERR_LOG_DIR, y, m, d);
    printf("\r\n[失败日志 / Failure Log] 目录/Dir=%s  今天/Today=%s  保留/Retention=%d months（早于/before %.4d-%.2d-%.2d 清理/cleanup）\r\n",
           ERR_LOG_DIR, path, ERR_LOG_RETENTY_MON,
           cutoff / 10000, (cutoff / 100) % 100, cutoff % 100);

    if (lines <= 0) {
        printf("\r\n");
        return;
    }

    FILE *f = fopen(path, "r");
    if (f == NULL) {
        printf("  今天暂无失败记录 / No failure records today\r\n\r\n");
        return;
    }
    /* 两遍扫描，只用一行 512 B 缓冲（中英双列），不占 shell 任务栈 */
    char buf[512];
    int total = 0;
    while (fgets(buf, sizeof(buf), f) != NULL) {
        total++;
    }
    const int from = (total > lines) ? (total - lines) : 1;
    rewind(f);
    int ln = 0;
    while (fgets(buf, sizeof(buf), f) != NULL) {
        ln++;
        if (ln >= from) {
            printf("  %s", buf);
        }
    }
    fclose(f);
    printf("  共 %d 行，以上为最后 %d 行 / Total %d lines, last %d shown\r\n\r\n",
           total, total - from + 1, total, total - from + 1);
}
