/**
 * @file  bsp_sdcard.c
 * @brief TF 卡按需挂载与容量缓存
 *
 * 板上没有卡检测（CD）脚：卡座不产生任何插拔中断，"有没有卡"只能靠试。
 *
 * 两个方向的状态判断，成本差一个数量级：
 *   - **插卡（未挂载 → 挂载）**：只能周期性试挂，没有别的办法。没卡时每次
 *     失败都要跑一遍完整的 SD 初始化（SDMMC 上电时序 + CMD0/CMD8/CMD55+ACMD41
 *     各超时一次，一两百毫秒），所以周期取 2 s：插卡后 2 s 内主页就有容量，
 *     代价只是 sd 任务在没卡时每 2 s 忙一两百毫秒（不占 UI、不占主循环）。
 *     早先改成"只被显式请求时才探"，结果是开机之后插卡永远认不出来 —— 因为
 *     bsp_sdcard_probe() 实际上没有任何调用点。
 *   - **拔卡（已挂载 → 卸载）**：每 3 s 发一次 CMD13（sdmmc_get_status），
 *     这是**真的碰总线**的一次往返，卡不在就没有响应、直接返回错误。
 *     绝对不能用 f_getfree / esp_vfs_fat_info 当探针：ff.c 的 f_getfree 在
 *     free_clst 有效时直接返回缓存（挂载时就从 FSINFO 填好了），一张盘都不读，
 *     卡拔了照样返回 ESP_OK。原来的"心跳"正是踩这个坑，所以拔卡后主页永远
 *     停在上一次容量。
 *   - **挂载/卸载本体**（do_mount / do_unmount）是重活：试挂周期、上层显式请求
 *     （bsp_sdcard_probe()、bsp_sdcard_mount_now()：`sd` 命令 / 刷固件库 / 升级前）
 *     以及开机那一次，都收敛到 sd 任务里做。
 */
#include "bsp_sdcard.h"

#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"   /* xTaskCreateWithCaps：sd_card 栈放 PSRAM */
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "esp_heap_caps.h"  /* MALLOC_CAP_SPIRAM */
#include "esp_log.h"
#include "esp_vfs_fat.h"

#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";

#define SD_LDO_CHAN      4         /* 原理图：TF 卡 IO 供电走片内 LDO_VO4 */
/* 开机后多久再做第一次探测。C6 走 SDIO、TF 卡走 SDMMC slot0，同一个主机控制器，
 * 开机阶段抢它会让 hosted 的 RPC 超时（见 sd_task 里的注释）。 */
#define SD_BOOT_DELAY_MS 10000
/* 已挂载后的探活周期。CMD13 在卡正常时是微秒级、卡拔掉时是一次命令超时，
 * 3 s 一次既能让"拔卡"在界面上一秒内可见，也不会给总线添麻烦（驱动在每笔
 * transaction 外面套了控制器级互斥，会和固件库的读写排队，不会打架）。 */
#define SD_POLL_MS       3000
/* 未挂载时的试挂周期：这是发现"插卡"的唯一手段（板上没有 CD 脚）。
 * 没卡时每次失败要跑一遍 SD 初始化，一两百毫秒，全在 sd 任务里，不影响 UI。 */
#define SD_INSERT_MS     2000

static sdmmc_card_t      *s_card    = NULL;
static sd_pwr_ctrl_handle_t s_pwr   = NULL;
static volatile bool      s_mounted = false;

static SemaphoreHandle_t  s_mtx     = NULL;   /* 挂载/卸载互斥（sd 任务是主用，命令是旁路） */
static TaskHandle_t       s_task    = NULL;   /* 唯一动 SD 总线的任务：试挂 / 探活 / 卸载 */

/* 容量缓存：只由探测方写，其他任务只读。
 * 64 位量在 32 位核上不是原子的，探测线程写一半时 UI 读到会撕成天价容量，
 * 所以读写都用 s_info_mux 这个极短的临界区包一下（不涉及任何阻塞操作）。 */
static portMUX_TYPE s_info_mux = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_total_kb  = 0;
static uint64_t s_free_kb   = 0;

/* 这些 tag 在"没插卡"时会以 E 级反复打印（每次挂载失败一条），
 * 真正的状态变化由本文件自己打。 */
static void quiet_sd_logs(void)
{
    static const char *const tags[] = {
        "sdmmc_common", "sdmmc_init", "sdmmc_io", "sdmmc_cmd",
        "sdmmc_req", "vfs_fat_sdmmc", "sdmmc_periph",
    };
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
        esp_log_level_set(tags[i], ESP_LOG_NONE);
    }
}

/* 读容量（纯数据，不参与探活）。只在已挂载时调用。
 *
 * @return false 表示 esp_vfs_fat_info() 出错（挂载点没了 / 卷坏了），容量保持原值
 */
static bool refresh_info(void)
{
    uint64_t total = 0;
    uint64_t freeb = 0;
    if (esp_vfs_fat_info(BSP_SD_MOUNT_POINT, &total, &freeb) != ESP_OK) {
        return false;
    }
    /* 典型失败：卡是 exFAT/NTFS，FATFS 挂上了但读不出容量 —— 卡是好的，别卸载 */
    taskENTER_CRITICAL(&s_info_mux);
    s_total_kb = total / 1024;
    s_free_kb  = freeb / 1024;
    taskEXIT_CRITICAL(&s_info_mux);
    return true;
}

/* 探活：CMD13 (SEND_STATUS)。一次真实的总线往返，卡在就几微秒，卡不在就是
 * 命令超时 —— 这是"卡没了"唯一可靠的软件判据。
 *
 * 为什么不用 stat()：FATFS 对**根目录**的 stat 往往直接用卷对象里的信息返回，
 * 不产生磁盘读 —— 卡拔掉之后它照样返回成功。
 *
 * 为什么不用 f_getfree() / esp_vfs_fat_info()：同理，而且更隐蔽 —— ff.c 里
 * `if (fs->free_clst <= fs->n_fatent - 2) { *nclst = fs->free_clst; }` 直接
 * 返回缓存，全程不读盘。free_clst 在挂载时由 FSINFO 填好，所以它永远"成功"，
 * 拿来当心跳等于什么都没测。
 *
 * 并发安全：sdmmc 驱动在每一笔 transaction 外面套了控制器级互斥
 * （esp_driver_sdmmc/sd_trans_sdmmc.c），所以这条 CMD13 与固件库扫描、
 * 固件下载的读写只会排队，不会插进别人的多块传输里。
 */
static bool card_alive(void)
{
    if (s_card == NULL) {
        return false;
    }
    return sdmmc_get_status(s_card) == ESP_OK;
}

static esp_err_t do_mount(void)
{
    if (s_mounted) {
        return ESP_OK;
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot         = SDMMC_HOST_SLOT_0;      /* Slot 0 走 IO MUX，不必显式指定引脚 */
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    if (s_pwr == NULL) {
        const sd_pwr_ctrl_ldo_config_t ldo = { .ldo_chan_id = SD_LDO_CHAN };
        if (sd_pwr_ctrl_new_on_chip_ldo(&ldo, &s_pwr) != ESP_OK) {
            s_pwr = NULL;                       /* 建不出来就退回默认供电，仍可试挂载 */
        }
    }
    host.pwr_ctrl_handle = s_pwr;

    const sdmmc_slot_config_t slot = {
        .cd    = SDMMC_SLOT_NO_CD,              /* 板上没有卡检测脚 */
        .wp    = SDMMC_SLOT_NO_WP,
        .width = 4,
        .flags = 0,
    };

    const esp_vfs_fat_sdmmc_mount_config_t mcfg = {
        .format_if_mount_failed = false,        /* 绝不动用户的卡 */
        .max_files              = 4,
        .allocation_unit_size   = 16 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount(BSP_SD_MOUNT_POINT, &host, &slot, &mcfg, &s_card);
    if (err == ESP_OK) {
        s_mounted = true;
        (void)refresh_info();                   /* 挂上就取一次容量，UI 立刻有值 */
    }
    return err;
}

static void do_unmount(void)
{
    if (!s_mounted) {
        return;
    }
    /* 卸载失败也要把状态清掉：卡都拔了，挂着也没用。但要打一条 —— 卸载不成
     * 意味着 VFS 还占着 /sdcard，下一次挂载会报 already registered。 */
    const esp_err_t err = esp_vfs_fat_sdcard_unmount(BSP_SD_MOUNT_POINT, s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "卸载 %s 失败：%s", BSP_SD_MOUNT_POINT, esp_err_to_name(err));
    }
    s_card     = NULL;
    s_mounted  = false;
    taskENTER_CRITICAL(&s_info_mux);
    s_total_kb = 0;
    s_free_kb  = 0;
    taskEXIT_CRITICAL(&s_info_mux);
}

/* 一次完整探测。调用者必须已持有 s_mtx。
 * 没挂载 → 试挂；已挂载 → CMD13 探活（不碰文件系统），拔了就地卸载。 */
static esp_err_t probe_locked(void)
{
    if (!s_mounted) {
        esp_err_t err = do_mount();
        if (err != ESP_OK) {
            /* 不打印：没插卡是常态，上层只看返回值 */
            return err;
        }
        ESP_LOGI(TAG, "TF 卡已挂载 %s", BSP_SD_MOUNT_POINT);
        return ESP_OK;
    }

    if (!card_alive()) {
        ESP_LOGW(TAG, "TF 卡已拔出");
        do_unmount();
        return ESP_ERR_NOT_FOUND;
    }
    (void)refresh_info();       /* 卡在，顺手刷一次容量 */
    return ESP_OK;
}

esp_err_t bsp_sdcard_mount_now(void)
{
    if (s_mtx == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    esp_err_t err = probe_locked();
    xSemaphoreGive(s_mtx);
    return err;
}

void bsp_sdcard_probe(void)
{
    if (s_task != NULL) {
        xTaskNotifyGive(s_task);
    }
}

void bsp_sdcard_unmount(void)
{
    if (s_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    do_unmount();
    xSemaphoreGive(s_mtx);
}

bool bsp_sdcard_mounted(void)
{
    return s_mounted;
}

bool bsp_sdcard_usage(uint64_t *total_kb, uint64_t *free_kb)
{
    if (!s_mounted) {
        return false;
    }

    uint64_t t = 0;
    uint64_t f = 0;
    taskENTER_CRITICAL(&s_info_mux);
    t = s_total_kb;
    f = s_free_kb;
    taskEXIT_CRITICAL(&s_info_mux);

    if (t == 0) {
        return false;           /* 卡在但容量读不出（exFAT/NTFS） */
    }
    if (total_kb != NULL) {
        *total_kb = t;
    }
    if (free_kb != NULL) {
        *free_kb = f;
    }
    return true;
}

/* 没挂载时每 SD_INSERT_MS 试挂一次（发现插卡的唯一手段）；已挂载时每
 * SD_POLL_MS 用 CMD13 探活一次（发现拔卡的唯一手段），顺带刷容量。
 * 挂载/卸载/试挂全在这个任务里做，别让 UI 或 shell 任务承担。 */
static void sd_task(void *arg)
{
    (void)arg;

    /* 开机先让路：TF 卡走 SDMMC slot0，C6 的 SDIO 走 slot1，两者归同一个
     * 主机控制器管。hosted 在开机那几秒正做 CP 复位 + bringup，这时候去挂
     * TF 卡会和它抢控制器与 GPIO，现场表现就是 esp_wifi_init / esp_wifi_start
     * 的 RPC 5 s 无响应（`no response uid=4 msg_id=280`），WiFi 直接判不可用。
     * 等开机那阵子过去再探，代价只是主页 TF 那一行晚 10 s 出结果。 */
    vTaskDelay(pdMS_TO_TICKS(SD_BOOT_DELAY_MS));

    (void)bsp_sdcard_mount_now();       /* 开机唯一一次自动探测 */

    for (;;) {
        /* 两个周期的量级不同：试挂（未挂载）是重活，探活（已挂载）是轻活。
         * 这里读 s_mounted 不加锁 —— 读到的值最多旧一个周期，最坏情况是
         * 多等 1 s 才换周期，没有正确性问题。 */
        const TickType_t wait = s_mounted ? pdMS_TO_TICKS(SD_POLL_MS)
                                          : pdMS_TO_TICKS(SD_INSERT_MS);

        /* 有通知 = 上层显式要求探测（sd 命令 / 刷固件库 / 升级前），做完整探测 */
        if (ulTaskNotifyTake(pdTRUE, wait) > 0) {
            (void)bsp_sdcard_mount_now();
            continue;
        }

        if (xSemaphoreTake(s_mtx, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!s_mounted) {
            /* 没卡：周期性试挂。失败是常态，不打印、不重试。 */
            if (do_mount() == ESP_OK) {
                ESP_LOGI(TAG, "TF 卡已挂载 %s（插卡检测）", BSP_SD_MOUNT_POINT);
            }
        } else if (!card_alive()) {
            ESP_LOGW(TAG, "TF 卡已拔出（心跳检测）");
            do_unmount();
        } else {
            (void)refresh_info();
        }

        xSemaphoreGive(s_mtx);
    }
}

esp_err_t bsp_sdcard_init(void)
{
    if (s_mtx == NULL) {
        s_mtx = xSemaphoreCreateMutex();
        if (s_mtx == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    quiet_sd_logs();

    /* 栈 5 KB：SD 初始化链路（sdmmc_init_*）与 FATFS 挂载都在这个任务里跑。
     * 常驻任务、不在中断上下文取栈内存，栈放 PSRAM 省内部 RAM。 */
    if (xTaskCreateWithCaps(sd_task, "sd_card", 5120, NULL,
                            tskIDLE_PRIORITY + 1, &s_task,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        s_task = NULL;
        ESP_LOGW(TAG, "TF 卡任务创建失败");
        return ESP_ERR_NO_MEM;
    }

    /* 开机那次探测由 sd_task 自己延迟发起（避让 C6 的 SDIO bringup），
     * 这里不再立刻投一次请求。 */
    return ESP_OK;
}
