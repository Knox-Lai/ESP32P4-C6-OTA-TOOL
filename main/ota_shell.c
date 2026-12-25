/**
 * @file  ota_shell.c
 * @brief 串口命令行：help / dev / status / ota <n> [KB]
 *
 * 实现说明：
 * - 为什么不用 esp_console：那要多挂 console + linenoise 两个组件，
 *   而这里只需要 4 条命令。自己按行解析 30 行代码，MINIMAL_BUILD 也不会被拖大。
 * - 回显由本任务做（UART 驱动不替我们回显），否则串口里看不到自己敲的字。
 * - 升级是异步的：`ota 0` 立刻返回，用 `status` 看进度。
 */
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>           /* time set 写回 RTC：localtime_r */

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/uart.h"

/* ESP32-P4 板上有两个 USB 口：
 *   - CH343/CP210x 转串口 → UART0(GPIO37/38)，对应 sdkconfig 的主控制台；
 *   - 芯片自带 USB-Serial-JTAG（二级控制台）。
 * 两个口都能看到日志，但日志从哪个口出来 ≠ 命令从哪个口进来。
 * 只读 UART0 时，若线插在 USB-JTAG 口就会"日志一直在刷、敲键盘没反应"。
 * 这里两个通道都收，插哪个口都能用。 */
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG_ENABLED) || \
    defined(CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG)
#include "driver/usb_serial_jtag.h"
#define SHELL_HAS_USJ 1
#else
#define SHELL_HAS_USJ 0
#endif

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "app_config.h"
#include "bsp_display.h"
#include "bsp_rtc.h"
#include "bsp_sdcard.h"
#include "dev_model.h"
#include "dev_table.h"
#include "dev_rest.h"
#include "err_log.h"
#include "lwip/etharp.h"
#include "lwip/netif.h"
#include "fw_store.h"
#include "fw_catalog.h"
#include "fw_md5.h"
#include "fw_sync.h"
#include "fw_dl.h"
#include "net_wifi.h"
#include "fw_batch.h"
#include "fw_ota.h"
#include "ota_plan.h"
#include "ota_sched.h"
#include "sys_clock.h"
#include "ota_shell.h"

static const char *TAG = "shell";

#define SHELL_UART      UART_NUM_0
#define SHELL_LINE_MAX  80

/* 固件库快照缓冲。放静态而不是栈上：单条约 144 B，24 条就是 3.4 KB，
 * 而 shell 任务栈只有 APP_SHELL_TASK_STACK；命令行是单线程的，共用一份安全。 */
/* 快照缓冲不再常驻：原来 s_fw_items[32] + s_fw_cat[24] 静态占 ≈13.5 KB internal RAM，
 * 而它只在敲命令时用一瞬间。现在由各命令自己 malloc/free（失败就给一句提示）。
 * s_dev_snap 保留静态：dev/devjson/fwver/dev_ip_at 多处共用，且只有 3 KB。 */
/* 放 PSRAM（init 时申请），省下 ~4 KB 内部 .bss。 */
static dev_entry_t *s_dev_snap = NULL;

static void print_help(void)
{
    printf("\r\n"
           "可用命令（回车执行）：\r\n"
           "  help            本帮助\r\n"
           "  dev             打印设备表（编号与日志里的 [n] 一致）\r\n"
           "  dev raw         同上，并打印 model 原串的十六进制（采集真机型号用）\r\n"
           "  arp             ARP 邻居表（看设备到底有没有发包）\r\n"
           "  devjson <n> [hex] 打印 /device 原始响应（查某个字段到底有没有）\r\n"
           "  readver <n> [raw] 读 IOTM / SCM 版本（POST /device）\r\n"
           "                  raw 再附 /device 原文\r\n"
           "  readdcm <n> [elv|panel|<addr>] [raw] [hex]\r\n"
           "                  读灯具侧模组版本（POST /fixture action 3，必须带地址）\r\n"
           "                  不给地址就依次读 elv / panel 两个\r\n"
           "  readdmx <n> [action] [raw] [hex]\r\n"
           "                  读 DMX 模组（POST /dmx），action 默认 6\r\n"
           "  scmdbg <n> <action> <addr> [payload…] [raw] [hex]\r\n"
           "                  SCM 调试参数（POST /scmDebug），action 和 addr 都必填\r\n"
           "                  scmdbg 0 6 67115845 ota_ver_verify_en 0  关固件校验\r\n"
           "  status          上一次/当前升级会话的状态\r\n"
           "  ota <n> <module> <k>\r\n"
           "                  对第 n 台推固件库第 k 项，module=iotm|scm|dcm\r\n"
           "  plan <n> [产品]  自动判版：打印设备/本地/清单三方版本与结论（不下发）\r\n"
           "  plan run <n> [产品]\r\n"
           "                  只升第 n 台：按产品配置的模块顺序（ColorScaping：PANEL→ELV→DMX→SCM→IOTM）推送并回读确认\r\n"
           "  plan all        所有在线且已识别的设备批量升级（同一时刻只发一路）\r\n"
           "  plan            看本轮各台进度；plan stop 取消\r\n"
           "  fw ls           列出固件库（TF + 内部仓库，列之前先探一次 TF 卡）\r\n"
           "  fw info <n>     单个文件的路径 / 大小 / 来源\r\n"
           "  fw import <n>   把 TF 卡上的第 n 项复制进内部仓库\r\n"
           "  fw del <n>      删除内部仓库条目（不删 TF 卡）\r\n"
           "  fwcat           清单 + 本地文件合并表（版本/MD5 来自 manifest.json）\r\n"
           "  fwcat <product> 只看一个产品：colorscaping / wachome / ventrix\r\n"
           "  fwcat verify <n>\r\n"
           "                  算第 n 条 MD5 并与清单比对（几 MB 会顿几百毫秒）\r\n"
           "  fwsync          联网拉最新清单覆盖卡上缓存（HTTPS，几秒）\r\n"
           "  fwcat links [产品]  列出本地缺的固件及其完整下载地址（可直接拿去浏览器下）\r\n"
           "  fwget [产品] [模块] 按清单下载缺失的固件到卡上（产品：colorscaping/wachome/ventrix，默认 colorscaping）\r\n"
           "  fwget status   看下载进度；fwget stop 取消\r\n"
           "  dns [域名]      看 WiFi 拿到的 DNS，并试解析一个域名（排查下载失败）\r\n"
           "  model test <s>  看型号匹配结果，例：model test \"ventrix cpu\"\r\n"
           "  touch           查看触摸定标参数\r\n"
           "  touch dump      开/关原始坐标打印（定标时用）\r\n"
           "  touch cal x0 x1 y0 y1\r\n"
           "                  两点定标：raw 值分别对应屏幕 左/右/上/下 边缘\r\n"
           "  touch reset     恢复默认量程\r\n"
           "  time            查看当前时间（无 RTC，初值=编译时间）\r\n"
           "  time set YYYY-MM-DD HH:MM[:SS]\r\n"
           "                  手工校正系统时间（北京时间）\r\n"
           "  disp            显示统计：VSYNC / 整帧计数与帧率\r\n"
           "  disp solid [rrggbb]\r\n"
           "                  冻住 UI 并填纯色，判断静止画面还闪不闪\r\n"
           "  disp ui         解冻，恢复界面\r\n"
           "  disp timing [hbp hpw hfp vbp vpw vfp [MHz]]\r\n"
           "                  看/改 DPI 时序（黑边/偏移），改完重启生效\r\n"
           "  disp timing hbp 96 | vbp 13\r\n"
           "                  只改一个轴，配对端自动补偿（扫黑边用这个）\r\n"
           "  disp timing reset\r\n"
           "                  回到编译期默认时序\r\n"
           "  bl dc on|off    背光脱离 PWM 恒亮 / 恢复调光\r\n"
           "  sd              TF 卡状态与容量（顺带探测一次，插卡后敲它即可识别）\r\n"
           "  elog [行数]     查看当天升级失败日志（/sdcard/log/YYYY-MM-DD.txt，保留3个月）\r\n"
           "  wifi            WiFi 状态（开关 / 状态 / SSID / IP / 信号）\r\n"
           "  wifi on|off     开 / 关 WiFi\r\n"
           "  wifi scan       扫描并列出周边网络\r\n"
           "  wifi connect <ssid> [-p 密码]\r\n"
           "                  连接；SSID 可含空格（-p 之前的都算 SSID）\r\n"
           "  wifi disconnect 断开（保留凭据）\r\n"
           "  wifi forget [ssid] 清除保存的凭据（带 SSID 只删这一条）\r\n"
           "  lcd w <cmd> [b...]\r\n"
           "                  直接写面板寄存器（十六进制），如 lcd w C0 12\r\n"
           "\r\n");
}

static const char *fwq_str(fwq_state_t s)
{
    switch (s) {
    case FWQ_WAIT:    return "排队";
    case FWQ_SENDING: return "发送中";
    case FWQ_OK:      return "成功";
    case FWQ_SAME:    return "已最新";
    case FWQ_FAIL:    return "失败";
    case FWQ_ABORT:   return "取消";
    default:          return "?";
    }
}

static void print_status(void)
{
    fw_batch_status_t bs;
    fw_batch_get(&bs);

    if (bs.st == FW_BATCH_IDLE) {
        printf("\r\n[升级] 还没有批次\r\n\r\n");
        return;
    }

    printf("\r\n[升级] %s  %s（%u KB）Module=%s\r\n",
           (bs.st == FW_BATCH_RUNNING) ? "进行中" : "已结束",
           bs.fw_name, (unsigned)(bs.fw_size / 1024u), fw_module_str(bs.module));
    printf("  %d 台：成功 %d，已最新 %d，失败 %d，取消 %d\r\n",
           bs.n, bs.ok, bs.same, bs.fail, bs.aborted);
    if (bs.expect_ver[0] != '\0') {
        printf("  期望版本 %s%s\r\n", bs.expect_ver,
               bs.verifying ? "（正在回读确认，等设备重启上线…）" : "");
    }

    for (int i = 0; i < bs.n; i++) {
        const fwq_dev_t *d = &bs.dev[i];
        unsigned pct = d->total ? (unsigned)(((uint64_t)d->sent * 100u) / d->total) : 0;
        printf("  [%d] %u.%u.%u.%u  %-6s %3u%%  %u/%u B",
               i,
               (unsigned)((d->ip >> 0) & 0xFF), (unsigned)((d->ip >> 8) & 0xFF),
               (unsigned)((d->ip >> 16) & 0xFF), (unsigned)((d->ip >> 24) & 0xFF),
               fwq_str(d->st), pct, (unsigned)d->sent, (unsigned)d->total);
        if (d->st == FWQ_FAIL) {
            printf("  %s", (d->err == FW_OTA_ERR_DEVICE) ? fw_ota_result_str(d->result)
                                                         : fw_ota_err_str(d->err));
        }
        if (d->st == FWQ_SAME) {
            printf("  设备说已是最新（result=-5，没写 flash）");
        }
        if (d->st == FWQ_OK) {
            /* 回读结论：OK / 未生效（设备还报旧版本）/ 未上线 / 跳过 */
            switch (d->verify) {
            case FWQ_VERIFY_OK:
                printf("  回读 一致%s%s", d->ver_now[0] ? "：" : "", d->ver_now);
                break;
            case FWQ_VERIFY_MISMATCH:
                printf("  回读 **未生效**（设备报 %s）",
                       d->ver_now[0] ? d->ver_now : "?");
                break;
            case FWQ_VERIFY_OFFLINE:
                printf("  回读 读不到版本（设备没上线）");
                break;
            case FWQ_VERIFY_SKIP:
                printf("  回读 跳过（该模块版本不在 /device 里）");
                break;
            default:
                break;
            }
        }
        printf("\r\n");
    }
    printf("\r\n");
}

/* raw=true 时额外打印 model 的原串十六进制 —— 用来采集三型真机到底报什么，
 * 采到之后补 dev_model.c 的别名表即可，不用改协议。 */
static void print_devices(bool raw)
{
    dev_entry_t snap[APP_DEV_MAX];
    int n = dev_table_snapshot(snap, APP_DEV_MAX);

    if (n == 0) {
        printf("\r\n[设备] 表为空（PC/设备接入后自动出现）\r\n\r\n");
        return;
    }

    printf("\r\n[设备] 共 %d 台\r\n", n);
    for (int i = 0; i < n; i++) {
        const dev_entry_t *e = &snap[i];
        printf("  [%d] %u.%u.%u.%u  %s  %-10s %s",
               i,
               (unsigned)((e->ip >> 0) & 0xFF), (unsigned)((e->ip >> 8) & 0xFF),
               (unsigned)((e->ip >> 16) & 0xFF), (unsigned)((e->ip >> 24) & 0xFF),
               dev_mac_str(e->mac),
               e->hostname[0] ? e->hostname : "-",
               e->online ? "ONLINE " : "OFFLINE");
        if (e->identified) {
            printf("  model='%s' hw=%u.%u fw=%u.%u.%u.%u",
                   e->id.model,
                   (unsigned)(e->id.hw_ver >> 8), (unsigned)(e->id.hw_ver & 0xFF),
                   e->id.fw_ver[0], e->id.fw_ver[1], e->id.fw_ver[2], e->id.fw_ver[3]);
            if (e->model_id != FW_MODEL_UNKNOWN) {
                printf("  [%s]", dev_model_canon(e->model_id));
            }
            printf("\r\n");
            if (raw) {
                printf("        model hex:");
                for (int k = 0; k < DEV_MODEL_LEN; k++) {
                    printf(" %02x", (unsigned char)e->id.model[k]);
                }
                printf("\r\n");
            }
        } else {
            printf("  身份未知\r\n");
        }
    }
    printf("\r\n");
}

static bool parse_mod(const char *s, fw_module_t *out)
{
    for (int i = 0; i < FW_MOD_COUNT; i++) {
        const fw_module_t m = (fw_module_t)i;
        if (strcasecmp(s, fw_module_key(m)) == 0 ||
            strcasecmp(s, fw_module_str(m)) == 0 ||
            fw_store_module_eq(s, fw_module_key(m))) {
            /* 第三条认别名：清单里 panel 模块叫 ctrl_panel，两个写法都能敲 */
            *out = m;
            return true;
        }
    }
    return false;
}

/* ota <n> <module> <k>
 *
 * 同步执行：串口命令本来就等结果，直接调 fw_ota_run 最直观。
 * 会阻塞到设备回 result —— 几 MB 的镜像在 100M 下几秒内回。
 */
static void cmd_ota(int argc, char **argv)
{
    if (argc < 3) {
        printf("\r\n用法：ota <n> <module> <k>\r\n"
               "  ota 0 scm 0     对设备表第 0 台推固件库第 0 项，Module=SCM\r\n"
               "  module 取 iotm / scm / dcm，k 用 fw ls 查\r\n\r\n");
        return;
    }

    const int idx = atoi(argv[0]);
    fw_module_t mod;
    if (!parse_mod(argv[1], &mod)) {
        printf("\r\nmodule 只能是 iotm / scm / dcm / dmx / elv / panel\r\n\r\n");
        return;
    }
    const int file_idx = atoi(argv[2]);

    dev_entry_t snap[APP_DEV_MAX];
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    if (idx < 0 || idx >= n) {
        printf("\r\n没有第 %d 台（当前 %d 台，先 dev 看一下）\r\n\r\n", idx, n);
        return;
    }

    const dev_entry_t *e = &snap[idx];
    if (e->ip == 0) {
        printf("\r\n第 %d 台没有 IP\r\n\r\n", idx);
        return;
    }

    fw_store_scan();
    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    if (items == NULL) {
        printf("\r\n内存不足：申请固件表失败\r\n\r\n");
        return;
    }
    const int cnt = fw_store_snapshot(items, FW_STORE_MAX);
    if (file_idx < 0 || file_idx >= cnt) {
        printf("\r\n没有第 %d 项固件（当前 %d 项，先 fw ls）\r\n\r\n", file_idx, cnt);
        free(items);
        return;
    }

    const fw_item_t it = items[file_idx];    /* 拷一份，马上把表还掉 */
    free(items);

    printf("\r\n推送 %s（%u KB）→ %u.%u.%u.%u  Module=%s\r\n",
           it.name, (unsigned)(it.size / 1024u),
           (unsigned)((e->ip >> 0) & 0xFF), (unsigned)((e->ip >> 8) & 0xFF),
           (unsigned)((e->ip >> 16) & 0xFF), (unsigned)((e->ip >> 24) & 0xFF),
           fw_module_str(mod));

    fw_ota_req_t req = {
        .ip      = e->ip,
        .module  = mod,
        .address = 0,
        .path    = it.path,
        .prog    = NULL,
        .ud      = NULL,
        .abort   = NULL,
    };
    fw_ota_res_t res;
    esp_err_t err = fw_ota_run(&req, &res);
    if (err == ESP_OK) {
        printf("[结果] 成功，%u ms\r\n\r\n", (unsigned)res.ms);
    } else {
        printf("[结果] %s（HTTP %d，result=%d %s）\r\n\r\n",
               fw_ota_err_str(res.err), res.http_status, res.result,
               fw_ota_result_str(res.result));
    }
}

/* plan —— 自动判版 + 单台/批量升级（开发文档 v1.2 §5.4 Phase 4A，§5.5~5.8 Phase 4B）
 *
 * 和 ota 的区别：ota 是"人指定包 + 模块"，plan 是"工具自己判断该刷哪颗、什么版本"。
 * 打印的 run / local / target 三列就是文档 §5.2 的三方版本。 */

static void plan_usage(void)
{
    printf("\r\n[计划] 还没有计划\r\n"
           "  plan <n> [产品]       只判版：打印三方版本与每颗的结论（不下发）\r\n"
           "  plan run <n> [产品]   只升第 n 台：按产品配置的模块顺序推送\r\n"
           "  plan all              所有在线且已识别的设备批量升级\r\n"
           "  plan                  看本轮各台进度；plan stop 取消\r\n"
           "  产品可省略：按设备型号推（colorscaping / ventrix）\r\n\r\n");
}

static void plan_print_one(int i, const ota_plan_status_t *ps)
{
    const char *s = (ps->st == OTA_PLAN_ANALYZING) ? "判版中"
                  : (ps->st == OTA_PLAN_RUNNING)   ? "执行中"
                  : (ps->st == OTA_PLAN_ABORTED)   ? "已取消"
                                                   : "已结束";

    printf("  [%d] %u.%u.%u.%u  %s  产品=%s  状态=%s  清单=%s",
           i,
           (unsigned)((ps->ip >> 0) & 0xFF), (unsigned)((ps->ip >> 8) & 0xFF),
           (unsigned)((ps->ip >> 16) & 0xFF), (unsigned)((ps->ip >> 24) & 0xFF),
           ps->dev_name[0] ? ps->dev_name : "-",
           ps->product[0] ? ps->product : "-", s,
           ps->manifest_ok ? "可用" : "不可用");
    if (ps->elapsed_ms != 0) {
        printf("  用时 %u s", (unsigned)(ps->elapsed_ms / 1000));
    }
    printf("\r\n");
    printf("       待升级 %d / 成功 %d / 已最新 %d / 受阻 %d / 失败 %d / 未知 %d\r\n",
           ps->todo, ps->ok, ps->uptodate, ps->blocked, ps->failed, ps->unknown);

    for (int k = 0; k < ps->n; k++) {
        const ota_task_t *t = &ps->task[k];
        printf("    %d) %-5s run=%-10s local=%-10s target=%-10s  %s",
               k, fw_module_str(t->module),
               t->ver_run[0] ? t->ver_run : "-",
               t->ver_local[0] ? t->ver_local : "-",
               t->ver_target[0] ? t->ver_target : "-",
               ota_plan_task_str(t->st));
        if (t->st == OTA_T_SENDING && t->total != 0) {
            printf(" %u%% %u/%u B",
                   (unsigned)(((uint64_t)t->sent * 100u) / t->total),
                   (unsigned)t->sent, (unsigned)t->total);
        }
        if (t->note[0] != '\0') {
            printf("（%s）", t->note);
        }
        printf("\r\n");
    }
}

static void plan_print(void)
{
    ota_sched_status_t ss;
    ota_sched_status(&ss);
    const int n = ota_sched_count();

    if (n == 0 && ss.st == OTA_SCHED_IDLE) {
        plan_usage();
        return;
    }

    const char *s = (ss.st == OTA_SCHED_ANALYZING) ? "判版中"
                  : (ss.st == OTA_SCHED_RUNNING)   ? "执行中"
                  : (ss.st == OTA_SCHED_ABORTED)   ? "已取消"
                                                   : "已结束";
    printf("\r\n[批量] %s  %d 台（已判版 %d / 已结束 %d）"
           "  成功 %d / 无需升级 %d / 有失败或未确认 %d",
           s, ss.ndev, ss.analyzed, ss.finished,
           ss.dev_ok, ss.uptodate, ss.dev_bad);
    if (ss.cur >= 0) {
        printf("  正在发 [%d]", ss.cur);
    }
    if (ss.elapsed_ms != 0) {
        printf("  用时 %u s", (unsigned)(ss.elapsed_ms / 1000));
    }
    printf("\r\n\r\n");

    ota_plan_status_t ps;
    for (int i = 0; i < n; i++) {
        if (ota_sched_at(i, &ps)) {
            plan_print_one(i, &ps);
            printf("\r\n");
        }
    }
}

static void cmd_plan(int argc, char **argv)
{
    if (argc >= 1 && strcmp(argv[0], "stop") == 0) {
        ota_sched_cancel();
        printf("\r\n已请求取消（正在发的包会在块边界停下）\r\n\r\n");
        return;
    }

    /* plan all —— 全自动批量（设备由扫描结果挑） */
    if (argc >= 1 && strcmp(argv[0], "all") == 0) {
        if (ota_sched_busy()) {
            printf("\r\n已有任务在跑：plan 看进度，plan stop 取消\r\n\r\n");
            return;
        }
        const esp_err_t err = ota_sched_start(NULL, 0);
        if (err != ESP_OK) {
            printf("\r\n启动失败：%s（没有在线且已识别的设备？先 dev 看一下）\r\n\r\n",
                   esp_err_to_name(err));
            return;
        }
        printf("\r\n已开始批量：先逐台判版，再一轮一轮发（同一时刻只发一路）\r\n"
               "进度看 plan，取消用 plan stop\r\n\r\n");
        return;
    }

    bool run = false;
    int a = 0;
    if (argc >= 1 && strcmp(argv[0], "run") == 0) {
        run = true;
        a = 1;
    }
    if (argc <= a) {
        plan_print();
        return;
    }

    const int idx = atoi(argv[a]);
    const char *product = (argc > a + 1) ? argv[a + 1] : NULL;

    dev_entry_t snap[APP_DEV_MAX];
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    if (idx < 0 || idx >= n) {
        printf("\r\n没有第 %d 台（当前 %d 台，先 dev 看一下）\r\n\r\n", idx, n);
        return;
    }
    if (snap[idx].ip == 0) {
        printf("\r\n第 %d 台还没有 IP（等 DHCP 或先 readver %d）\r\n\r\n", idx, idx);
        return;
    }
    if (ota_sched_busy()) {
        printf("\r\n已有任务在跑：plan 看进度，plan stop 取消\r\n\r\n");
        return;
    }
    if (!snap[idx].identified) {
        printf("\r\n第 %d 台身份未知：读不到型号/版本，先 readver %d 识别一次\r\n\r\n",
               idx, idx);
        return;
    }

    if (run) {
        const uint32_t ip = snap[idx].ip;
        const esp_err_t err = ota_sched_start(&ip, 1);
        if (err != ESP_OK) {
            printf("\r\n启动失败：%s\r\n\r\n", esp_err_to_name(err));
            return;
        }
        printf("\r\n已开始：先判版，再按产品配置的模块顺序执行（ColorScaping：PANEL→ELV→DMX→SCM→IOTM）\r\n"
               "进度看 plan，取消用 plan stop\r\n\r\n");
        return;
    }

    /* plan <n>：同步判版（串口任务里做，几秒），只打印不下发 */
    ota_plan_status_t ps;
    const esp_err_t err = ota_plan_build(&ps, snap[idx].ip, product);
    if (err != ESP_OK) {
        printf("\r\n判版失败：%s（设备不在表里？）\r\n\r\n", esp_err_to_name(err));
        return;
    }
    ota_plan_log(&ps);
    printf("\r\n");
    plan_print_one(idx, &ps);
    printf("\r\n");
}

/* 触摸定标：把 GT911 的原始坐标量程映射到 1024x600。
 * 现场用法：touch dump 打开打印 -> 点四个角记 raw -> touch cal x0 x1 y0 y1。 */
static void cmd_touch(int argc, char **argv)
{
    if (!bsp_display_ready()) {
        printf("\r\n显示/触摸未初始化，无法定标\r\n\r\n");
        return;
    }

    if (argc >= 1 && strcmp(argv[0], "dump") == 0) {
        bool on = !bsp_display_touch_dump_state();
        bsp_display_touch_dump(on);
        printf("\r\n原始坐标打印已%s：点屏幕，看日志里的 raw=(x,y)\r\n\r\n",
               on ? "打开" : "关闭");
        return;
    }

    if (argc >= 1 && strcmp(argv[0], "reset") == 0) {
        bsp_display_touch_cal_reset();
        printf("\r\n已恢复默认量程（0~%d / 0~%d）\r\n\r\n", BSP_TOUCH_RAW_X, BSP_TOUCH_RAW_Y);
        return;
    }

    if (argc >= 1 && strcmp(argv[0], "cal") == 0) {
        if (argc < 5) {
            printf("\r\n用法：touch cal <x0> <x1> <y0> <y1>\r\n\r\n");
            return;
        }
        int x0 = atoi(argv[1]);
        int x1 = atoi(argv[2]);
        int y0 = atoi(argv[3]);
        int y1 = atoi(argv[4]);

        if (x0 < 0 || y0 < 0 || x1 <= x0 || y1 <= y0 || x1 > 65535 || y1 > 65535) {
            printf("\r\n参数不合法：需 0 <= x0 < x1、0 <= y0 < y1\r\n\r\n");
            return;
        }

        if (bsp_display_touch_cal_set((uint16_t)x0, (uint16_t)x1,
                                      (uint16_t)y0, (uint16_t)y1) == ESP_OK) {
            printf("\r\n已应用：raw_x %d~%d、raw_y %d~%d -> 0~%d / 0~%d。点几个位置验证一下\r\n\r\n",
                   x0, x1, y0, y1, BSP_LCD_H_RES - 1, BSP_LCD_V_RES - 1);
        } else {
            printf("\r\n应用失败，看日志\r\n\r\n");
        }
        return;
    }

    uint16_t x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    bsp_display_touch_cal_get(&x0, &x1, &y0, &y1);

    printf("\r\n[触摸] raw_x %u~%u -> 0~%d，raw_y %u~%u -> 0~%d\r\n",
           x0, x1, BSP_LCD_H_RES - 1, y0, y1, BSP_LCD_V_RES - 1);
    printf("  原始坐标打印：%s\r\n", bsp_display_touch_dump_state() ? "开" : "关");
    printf("  定标：touch dump 打开打印 -> 点四角记 raw -> touch cal x0 x1 y0 y1\r\n\r\n");
}

static void cmd_time(int argc, char **argv)
{
    char buf[40];

    if (argc == 0) {
        sys_clock_full_str(buf, sizeof(buf));
        printf("\r\n[时间] %s（CST-8，开机读 RTC，有 WiFi 自动 SNTP 对时）\r\n", buf);
        printf("  校正：time set 2026-11-05 16:30（同时写回 RTC）\r\n\r\n");
        return;
    }

    if (strcmp(argv[0], "set") != 0 || argc < 3) {
        printf("\r\n用法：time              查看当前时间\r\n"
               "      time set 2026-11-05 16:30[:00]\r\n\r\n");
        return;
    }

    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (sscanf(argv[1], "%d-%d-%d", &y, &mo, &d) != 3) {
        printf("\r\n日期格式应为 YYYY-MM-DD\r\n\r\n");
        return;
    }
    int n = sscanf(argv[2], "%d:%d:%d", &h, &mi, &se);
    if (n < 2) {
        printf("\r\n时间格式应为 HH:MM 或 HH:MM:SS\r\n\r\n");
        return;
    }

    if (!sys_clock_set(y, mo, d, h, mi, se)) {
        printf("\r\n设置失败：参数超出范围（年份 2020~2099）\r\n\r\n");
        return;
    }

    /* 同步写回 RTC，断电后（装了电池）也能保持 */
    if (bsp_rtc_present()) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        const bsp_rtc_time_t rt = {
            .year = tm.tm_year + 1900, .mon = tm.tm_mon + 1, .day = tm.tm_mday,
            .hour = tm.tm_hour, .min = tm.tm_min, .sec = tm.tm_sec, .wday = tm.tm_wday,
        };
        bsp_rtc_write(&rt);
    }

    sys_clock_full_str(buf, sizeof(buf));
    printf("\r\n[时间] 已设置：%s\r\n\r\n", buf);
}

/* ---------------- TF 卡 ---------------- */

/* sd          当前状态（挂载点 / 容量），顺带探测一次
 * 没有后台轮询了，敲 sd 就是"现在去探一下卡"
 */
static void cmd_sd(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* 探测是这里的主动作：没插卡时这条路要跑完 SDMMC 初始化（几百毫秒），
     * 串口命令可以接受。插卡后敲一条就能看到容量，不用重启。 */
    esp_err_t err = bsp_sdcard_mount_now();
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        printf("\r\n[TF] 挂载失败：%s\r\n"
               "     常见原因：没插卡 / 不是 FAT32 / 卡座接触不良\r\n\r\n",
               esp_err_to_name(err));
        return;
    }

    if (!bsp_sdcard_mounted()) {
        printf("\r\n[TF] 未挂载（没插卡）\r\n\r\n");
        return;
    }

    uint64_t tk = 0;
    uint64_t fk = 0;
    if (!bsp_sdcard_usage(&tk, &fk)) {
        printf("\r\n[TF] 已挂载 %s，容量还没读出来（等下一次刷新）\r\n\r\n",
               BSP_SD_MOUNT_POINT);
        return;
    }

    const uint64_t used = tk > fk ? tk - fk : 0;
    printf("\r\n[TF] %s  已用 %u.%u / %u.%u GB，剩余 %u MB\r\n\r\n",
           BSP_SD_MOUNT_POINT,
           (unsigned)(used / 1048576u), (unsigned)((used % 1048576u) * 10u / 1048576u),
           (unsigned)(tk / 1048576u), (unsigned)((tk % 1048576u) * 10u / 1048576u),
           (unsigned)(fk / 1024u));
}

/* ---------------- 显示诊断（闪屏定位用） ---------------- */

/* disp                     打印 VSYNC / 整帧计数
 * disp solid [rrggbb]      冻住 UI 并填纯色（RGB565），用于"静止画面还闪吗"
 * disp ui                  解冻恢复界面
 * disp timing [6~7 个数]   看/改 DPI 时序（黑边就是这套参数不对），改完重启生效
 * disp timing reset        回到编译期默认值
 */
static void cmd_disp(int argc, char **argv)
{
    if (argc == 0 || strcmp(argv[0], "stat") == 0) {
        bsp_display_stats();
        printf("\r\n  判据：vsync 和 frame 都该接近 60 Hz。只有 vsync 没有 frame\r\n"
               "        = DMA 卡住；两个都远低于 60 = 面板低频或时钟没配好。\r\n\r\n");
        return;
    }

    /* 时序调节：左边黑边 = hbp 偏大，底部黑边 = vbp 偏大。
     * DPI 配置只在面板创建时读一次，所以改完必须重启。 */
    if (strcmp(argv[0], "timing") == 0) {
        if (argc >= 2 && strcmp(argv[1], "reset") == 0) {
            esp_err_t err = bsp_display_timing_reset();
            printf("\r\n[时序] %s（重启生效）\r\n\r\n",
                   (err == ESP_OK) ? "已擦除 NVS，回到默认值" : esp_err_to_name(err));
            return;
        }

        int t[7] = {0};
        bsp_display_timing_get(t);

        static const char *const TN[7] = {"hbp", "hpw", "hfp", "vbp", "vpw", "vfp", "MHz"};
        bool changed = false;

        /* 简写：disp timing hbp 96 —— 只调一个值，配对的那一端自动补上同样的量
         * （hbp↔hfp、vbp↔vfp），行/场总长不变，帧率才不动。
         * 扫黑边时一次只改一个轴，才看得出是哪一边的问题。 */
        if (argc >= 3 && (strcmp(argv[1], "hbp") == 0 || strcmp(argv[1], "hfp") == 0 ||
                          strcmp(argv[1], "vbp") == 0 || strcmp(argv[1], "vfp") == 0)) {
            int idx, pair;
            if (strcmp(argv[1], "hbp") == 0)      { idx = 0; pair = 2; }
            else if (strcmp(argv[1], "hfp") == 0) { idx = 2; pair = 0; }
            else if (strcmp(argv[1], "vbp") == 0) { idx = 3; pair = 5; }
            else                                 { idx = 5; pair = 3; }

            const int v = atoi(argv[2]);
            const int d = v - t[idx];
            if (v < 0 || t[pair] - d < 0) {
                printf("\r\n[时序] %s=%d 会把 %s 顶成负数，拒绝\r\n\r\n",
                       TN[idx], v, TN[pair]);
                return;
            }
            t[idx]  = v;
            t[pair] -= d;
            changed = true;
        } else if (argc >= 7) {               /* hbp hpw hfp vbp vpw vfp [mhz] */
            for (int i = 0; i < 6; i++) {
                t[i] = atoi(argv[i + 1]);
            }
            if (argc >= 8) {
                t[6] = atoi(argv[7]);
            }
            changed = true;
        }

        if (changed) {
            esp_err_t err = bsp_display_timing_set(t);
            if (err != ESP_OK) {
                printf("\r\n[时序] 参数不合法（%s），没有写入\r\n\r\n", esp_err_to_name(err));
                return;
            }
            printf("\r\n[时序] 已写入 NVS，重启生效\r\n");
        }

        const int ht = BSP_LCD_H_RES + t[0] + t[1] + t[2];
        const int vt = BSP_LCD_V_RES + t[3] + t[4] + t[5];
        const uint32_t fps10 = (uint32_t)(((uint64_t)t[6] * 10000000ULL) / ((uint64_t)ht * vt));
        printf("  H %d/%d/%d（总 %d）  V %d/%d/%d（总 %d）  %d MHz  ->  %u.%u Hz\r\n",
               t[0], t[1], t[2], ht, t[3], t[4], t[5], vt, t[6],
               (unsigned)(fps10 / 10), (unsigned)(fps10 % 10));
        printf("  扫左边黑边：disp timing hbp 96     扫底部黑边：disp timing vbp 13\r\n"
               "  一次只改一个轴、步长 hbp 8 / vbp 4；黑边不再变窄就是到物理边框了，别再减。\r\n"
               "  配对端会自动补偿，总长与帧率不变。左黑边→hbp 减，底黑边→vbp 减；\r\n"
               "  若黑边换到右边/顶部（内容被裁），说明过头了，往回加一半。\r\n"
               "  完整写法：disp timing <hbp> <hpw> <hfp> <vbp> <vpw> <vfp> [MHz]；\r\n"
               "  disp timing reset 回到默认（屏不亮时先 reset 再重启）\r\n\r\n");
        return;
    }

    if (strcmp(argv[0], "solid") == 0) {
        uint16_t color = 0x8410;                           /* 默认中灰 */
        if (argc >= 2) {
            color = (uint16_t)strtoul(argv[1], NULL, 16);
        }
        if (bsp_display_ui_freeze(true) != ESP_OK) {
            printf("\r\n冻结 UI 失败\r\n\r\n");
            return;
        }
        if (bsp_display_fill(color) != ESP_OK) {
            printf("\r\n填色失败\r\n\r\n");
            bsp_display_ui_freeze(false);
            return;
        }
        printf("\r\n[显示] 已填 0x%04X 并冻结 UI。现在屏幕上不会有任何重写，\r\n"
               "       盯着看 30 秒：还闪 -> 背光/面板/DSI，与 LVGL 无关；\r\n"
               "       不闪 -> 是刷新引起的撕裂。 disp ui 恢复\r\n\r\n", color);
        return;
    }

    if (strcmp(argv[0], "ui") == 0) {
        bsp_display_ui_freeze(false);
        printf("\r\n[显示] 界面已恢复\r\n\r\n");
        return;
    }

    printf("\r\n用法：disp [stat] | disp solid [rrggbb] | disp ui\r\n"
           "      disp timing [hbp hpw hfp vbp vpw vfp [MHz]] | disp timing reset\r\n\r\n");
}

/* bl dc on|off   背光脱离 PWM 恒亮 / 恢复调光，用来判断闪是不是 PWM 引起的 */
static void cmd_bl(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[0], "dc") == 0) {
        bool on = (strcmp(argv[1], "on") == 0);
        if (bsp_display_backlight_dc(on) != ESP_OK) {
            printf("\r\n切换失败\r\n\r\n");
            return;
        }
        printf("\r\n[背光] %s。若此时闪消失，问题在 20 kHz PWM 与行扫描的拍频。\r\n\r\n",
               on ? "已切成恒亮（无 PWM）" : "已恢复 PWM 调光");
        return;
    }

    printf("\r\n用法：bl dc on | bl dc off\r\n\r\n");
}

/* lcd w <cmd> [b0 b1 ...]   直接写面板寄存器（调 VCOM / 帧率，无需重编译） */
static void cmd_lcd(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[0], "w") != 0) {
        printf("\r\n用法：lcd w <cmd> [b0 b1 ...]   例：lcd w C0 12 34\r\n"
               "      参数是十六进制，可带 0x 前缀\r\n\r\n");
        return;
    }

    uint8_t cmd = (uint8_t)strtoul(argv[1], NULL, 16);
    uint8_t params[8];
    int n = 0;
    for (int i = 2; i < argc && n < (int)sizeof(params); i++) {
        params[n++] = (uint8_t)strtoul(argv[i], NULL, 16);
    }

    if (bsp_display_lcd_write(cmd, params, (size_t)n) != ESP_OK) {
        printf("\r\n写入失败\r\n\r\n");
        return;
    }

    printf("\r\n[面板] 已写 cmd=0x%02X", cmd);
    for (int i = 0; i < n; i++) {
        printf(" %02X", params[i]);
    }
    printf("\r\n\r\n");
}

/* ---------------- 固件仓库命令 ---------------- */

/* 把 argv[from..] 用空格拼成一个串（型号名带空格，没法靠 strtok 保留） */
static void join_args(int argc, char **argv, int from, char *out, size_t cap)
{
    size_t len = 0;

    out[0] = '\0';
    for (int i = from; i < argc && len + 1 < cap; i++) {
        if (len != 0) {
            out[len++] = ' ';
        }
        int m = snprintf(out + len, cap - len, "%s", argv[i]);
        if (m < 0 || (size_t)m >= cap - len) {
            break;
        }
        len += (size_t)m;
    }
}

static void fw_print_list(void)
{
    fw_store_scan();

    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    if (items == NULL) {
        printf("\r\n内存不足：申请固件表失败\r\n\r\n");
        return;
    }
    int n = fw_store_snapshot(items, FW_STORE_MAX);

    if (n == 0) {
        printf("\r\n[固件] 0 项\r\n"
               "  按文档摆：.bin 放 %s/<product>/，清单放 %s/manifest.json\r\n"
               "  旧目录 %s 和 firmware/ 里的旧清单也认，插卡后自动出现\r\n\r\n",
               FW_STORE_FW_ROOT, BSP_SD_MOUNT_POINT, FW_STORE_SD_DIR);
        free(items);
        return;
    }

    printf("\r\n[固件] 共 %d 项\r\n", n);
    for (int i = 0; i < n; i++) {
        const fw_item_t *it = &items[i];
        printf("  [%d] %-5s  %5u KB  %-12s %-8s %s\r\n",
               i, fw_src_str(it->src), (unsigned)((it->size + 1023u) / 1024u),
               (it->product[0] != '\0') ? it->product : "-",
               (it->module[0] != '\0') ? it->module : "-", it->name);
    }

    uint64_t free_b = 0;
    if (fw_store_space(FW_SRC_FLASH, &free_b)) {
        printf("  内部仓库剩余 %u KB", (unsigned)(free_b / 1024u));
    } else {
        printf("  内部仓库未挂载");
    }
    if (fw_store_space(FW_SRC_SD, &free_b)) {
        printf("；TF 剩余 %u KB\r\n\r\n", (unsigned)(free_b / 1024u));
    } else {
        printf("；TF 未挂载\r\n\r\n");
    }
    free(items);
}

static void fw_print_info(int idx)
{
    fw_store_scan();

    fw_item_t *items = malloc(sizeof(fw_item_t) * FW_STORE_MAX);
    if (items == NULL) {
        printf("\r\n内存不足：申请固件表失败\r\n\r\n");
        return;
    }
    int n = fw_store_snapshot(items, FW_STORE_MAX);
    if (idx < 0 || idx >= n) {
        printf("\r\n没有第 %d 项（当前 %d 项）\r\n\r\n", idx, n);
        free(items);
        return;
    }

    const fw_item_t it = items[idx];
    free(items);

    printf("\r\n[固件 %d] %s\r\n", idx, it.path);
    printf("  名称   %s\r\n", it.name);
    printf("  来源   %s\r\n", fw_src_str(it.src));
    printf("  大小   %u 字节（%u KB）\r\n",
           (unsigned)it.size, (unsigned)((it.size + 1023u) / 1024u));
    printf("  时间   %u（epoch 秒）\r\n", (unsigned)it.mtime);
    printf("  说明   裸 .bin，无内嵌型号/版本；下发时用 Module 头指定类型\r\n\r\n");
}

static void cmd_fw(int argc, char **argv)
{
    const char *sub = (argc >= 1) ? argv[0] : "ls";

    if (strcmp(sub, "ls") == 0) {
        /* 不做后台轮询后，"列固件库"就是最自然的探测时机：先同步探一次卡
         * （插卡 → 挂上，拔卡 → 卸载），再重扫，列表才是当前真实内容。 */
        (void)bsp_sdcard_mount_now();
        fw_store_scan();
        fw_print_list();
        return;
    }

    if (strcmp(sub, "info") == 0) {
        if (argc < 2) {
            printf("\r\n用法：fw info <n>\r\n\r\n");
            return;
        }
        fw_print_info(atoi(argv[1]));
        return;
    }

    if (strcmp(sub, "import") == 0) {
        if (argc < 2) {
            printf("\r\n用法：fw import <n>   把 TF 卡上的第 n 项复制进内部仓库\r\n\r\n");
            return;
        }
        char msg[64];
        esp_err_t err = fw_store_import(atoi(argv[1]), msg, sizeof(msg));
        printf("\r\n[导入] %s%s%s\r\n\r\n", msg,
               (err == ESP_OK) ? "" : "：", (err == ESP_OK) ? "" : esp_err_to_name(err));
        return;
    }

    if (strcmp(sub, "del") == 0) {
        if (argc < 2) {
            printf("\r\n用法：fw del <n>   只允许删内部仓库的条目\r\n\r\n");
            return;
        }
        esp_err_t err = fw_store_remove(atoi(argv[1]));
        if (err == ESP_ERR_INVALID_STATE) {
            printf("\r\n[删除] 该条目在 TF 卡上，工具不删用户的卡\r\n\r\n");
        } else if (err != ESP_OK) {
            printf("\r\n[删除] 失败：%s\r\n\r\n", esp_err_to_name(err));
        } else {
            printf("\r\n[删除] 已删除\r\n\r\n");
        }
        return;
    }

    printf("\r\n用法：fw ls | fw info <n> | fw import <n> | fw del <n>\r\n\r\n");
}

/* ---------------- 固件目录（清单 + 本地文件合并） ----------------
 *
 * Phase 1 前两步的现场验证入口：
 *   - TF 卡上的 /firmware/<product>/ 布局认不认得出来；
 *   - manifest.json 读没读到、六个模块有没有各自对上文件；
 *   - 本地文件与清单的 MD5 是否一致（verify 才算，免得每次列表都等几秒）。
 */
static const char *md5_state_str(fw_md5_state_t s)
{
    switch (s) {
    case FW_MD5_OK:  return "ok";
    case FW_MD5_BAD: return "BAD";
    default:         return "-";
    }
}

/* "12 分钟前" / "3 小时前" / "2 天前"：离线时清单的新鲜度是唯一线索 */
static void age_str(uint32_t secs, char *buf, size_t cap)
{
    if (secs < 60) {
        snprintf(buf, cap, "刚刚");
    } else if (secs < 3600) {
        snprintf(buf, cap, "%u 分钟前", (unsigned)(secs / 60));
    } else if (secs < 86400) {
        snprintf(buf, cap, "%u 小时前", (unsigned)(secs / 3600));
    } else {
        snprintf(buf, cap, "%u 天前", (unsigned)(secs / 86400));
    }
}

/* 清单状态一行：有清单就说"多久以前拉的"，没有就明说现在是离线裸跑 */
static void print_manifest_state(void)
{
    if (!fw_catalog_manifest_ok()) {
        printf("\r\n[清单] 没有：没联网、卡上也没有 %s/" FW_STORE_MANI_NAME "\r\n"
               "        现在只按文件名列固件（版本/MD5 显示 -），升级照样能做：\r\n"
               "        左边选设备、下面选 IOTM/SCM/DCM，点开始即可\r\n",
               BSP_SD_MOUNT_POINT);
        return;
    }

    char age[24] = "时间未知";
    const uint32_t mt = fw_catalog_manifest_mtime();
    const int64_t now = sys_clock_epoch();
    if (mt != 0 && now > (int64_t)mt) {
        age_str((uint32_t)(now - (int64_t)mt), age, sizeof(age));
    }

    printf("\r\n[清单] %s（%s拉取，离线可用）\r\n", fw_catalog_manifest_path(), age);

    if (mt != 0 && now > (int64_t)mt && (uint32_t)(now - (int64_t)mt) > 86400u) {
        printf("        已经超过一天没更新了：联网后敲 fwsync 拉一次最新版本\r\n");
    }
}

static void fwcat_list(const fw_cat_entry_t *cat, int n, const char *product)
{
    print_manifest_state();

    if (n == 0) {
        printf("[固件目录] 0 条\r\n"
               "  不需要联网：把 .bin 拷到 %s/<product>/ 就能用\r\n"
               "  想要版本/MD5 才需要清单（%s/manifest.json，可联网 fwsync 拉）\r\n"
               "  product = colorscaping / wachome / ventrix\r\n\r\n",
               FW_STORE_FW_ROOT, BSP_SD_MOUNT_POINT);
        return;
    }

    printf("[固件目录] %d 条", n);
    if (product != NULL) {
        printf("（只列 %s；手拖进旧目录/卡根的文件不属于任何产品，不在此列）", product);
    }
    printf("\r\n  #  产品          模块          版本        大小      MD5  文件\r\n");

    for (int i = 0; i < n; i++) {
        const fw_cat_entry_t *e = &cat[i];
        /* ventrix 的 dcm/dcm2 两个 key 的 type 都是 dcm，key 才是区分点；
         * 两者不一致时显示成 "dcm2/dcm"，免得以为重复了。 */
        char mod[24];
        if (e->type[0] != '\0' && strcasecmp(e->module, e->type) != 0) {
            snprintf(mod, sizeof(mod), "%s/%s", e->module, e->type);
        } else {
            snprintf(mod, sizeof(mod), "%s", e->module);
        }

        printf("  %-2d %-12s  %-12s  %-11s %5uKB  %-3s  %s%s\r\n",
               i,
               (e->product[0] != '\0') ? e->product : "-",
               (mod[0] != '\0') ? mod : "-",
               (e->version[0] != '\0') ? e->version : "-",
               (unsigned)((e->size + 1023u) / 1024u),
               md5_state_str(e->md5_state),
               e->name,
               e->has_file ? "" : "   <- 本地缺文件");
    }

    printf("  清单有、本地缺 %d 条（这批要等下载同步那一步）\r\n\r\n",
           fw_catalog_pending());
}

/* fwcat links：把"本地缺"的条目连同完整下载地址打出来。
 * 现场最常见的用法：卡里没固件、又懒得开电脑 —— 直接把 URL 复制出去。 */
static void fwcat_links(const fw_cat_entry_t *cat, int n, const char *product)
{
    int shown = 0;

    printf("\r\n[可下载] %s\r\n", (product != NULL) ? product : "清单里全部");
    for (int i = 0; i < n; i++) {
        const fw_cat_entry_t *e = &cat[i];
        if (e->has_file) {
            continue;
        }
        if (e->link[0] == '\0') {
            continue;
        }

        char url[192];
        if (!fw_link_to_url(e->link, url, sizeof(url))) {
            continue;
        }

        printf("  %-12s %-11s %-11s %s\r\n",
               (e->product[0] != '\0') ? e->product : "-",
               (e->module[0] != '\0') ? e->module : "-",
               (e->version[0] != '\0') ? e->version : "-",
               url);
        shown++;
    }

    if (shown == 0) {
        printf("  （没有缺的，或者清单里没给 link）\r\n"
               "  清单没有的话先敲 fwsync\r\n\r\n");
        return;
    }
    printf("  共 %d 条；也可以直接敲 fwget%s%s 让工具自己下\r\n\r\n",
           shown,
           (product != NULL) ? " " : "",
           (product != NULL) ? product : "");
}

static void fwcat_verify(const fw_cat_entry_t *cat, int n, int idx)
{
    if (idx < 0 || idx >= n) {
        printf("\r\n没有第 %d 条（当前 %d 条，先敲 fwcat 看列表）\r\n\r\n", idx, n);
        return;
    }

    printf("\r\n校验 %s（%u KB）…\r\n", cat[idx].name,
           (unsigned)((cat[idx].size + 1023u) / 1024u));

    char hex[FW_MD5_HEX_LEN];
    fw_md5_state_t st = FW_MD5_UNKNOWN;
    esp_err_t err = fw_catalog_verify(idx, hex, sizeof(hex), &st);

    if (err != ESP_OK) {
        printf("[校验] 失败：%s%s\r\n\r\n", esp_err_to_name(err),
               (err == ESP_ERR_NOT_FOUND) ? "（这条没有本地文件）" : "");
        return;
    }

    printf("  实际  %s\r\n", hex);
    printf("  清单  %s\r\n",
           (cat[idx].md5[0] != '\0') ? cat[idx].md5 : "（清单没给）");
    printf("  结果  %s\r\n\r\n",
           (st == FW_MD5_OK) ? "一致"
           : (st == FW_MD5_BAD) ? "不一致 —— 这份文件不能用来升级"
                                : "清单没给 MD5，只算出了摘要");
}

static void cmd_fwcat(int argc, char **argv)
{
    /* 列之前先同步探一次卡再重扫：插卡后不用重启，和 fw ls 一样的行为 */
    (void)bsp_sdcard_mount_now();
    fw_store_scan();

    const bool verify = (argc >= 1 && strcmp(argv[0], "verify") == 0);
    const bool links  = (argc >= 1 && strcmp(argv[0], "links") == 0);

    if (verify && argc < 2) {
        printf("\r\n用法：fwcat verify <n>    n 就是列表里的 # 列\r\n\r\n");
        return;
    }

    if (fw_catalog_refresh() == ESP_ERR_NOT_FOUND) {
        printf("\r\n[固件目录] 0 条：既没有清单也没有固件，先放文件\r\n\r\n");
        return;
    }

    /* 目录表临时申请：24 条 ≈ 7 KB，命令结束就还（原来是常驻静态 .bss） */
    fw_cat_entry_t *cat = malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX);
    if (cat == NULL) {
        printf("\r\n内存不足：申请固件目录失败\r\n\r\n");
        return;
    }

    if (verify) {
        const int n = fw_catalog_snapshot(cat, FW_CAT_MAX, NULL);
        fwcat_verify(cat, n, atoi(argv[1]));
    } else if (links) {
        const char *product = (argc >= 2) ? argv[1] : "colorscaping";
        const int n = fw_catalog_snapshot(cat, FW_CAT_MAX, product);
        print_manifest_state();
        fwcat_links(cat, n, product);
    } else {
        const char *product = (argc >= 1) ? argv[0] : NULL;
        const int n = fw_catalog_snapshot(cat, FW_CAT_MAX, product);
        fwcat_list(cat, n, product);
    }
    free(cat);
}

/* 重建目录并打表：fwsync 成功后复用同一套逻辑 */
static void fwcat_show(void)
{
    if (fw_catalog_refresh() == ESP_ERR_NOT_FOUND) {
        printf("\r\n[固件目录] 0 条\r\n\r\n");
        return;
    }

    fw_cat_entry_t *cat = malloc(sizeof(fw_cat_entry_t) * FW_CAT_MAX);
    if (cat == NULL) {
        printf("\r\n内存不足：申请固件目录失败\r\n\r\n");
        return;
    }
    const int n = fw_catalog_snapshot(cat, FW_CAT_MAX, NULL);
    fwcat_list(cat, n, NULL);
    free(cat);
}

/* dns [host]：打印 WiFi 拿到的 DNS 服务器，并可选地试解析一个域名。
 * 现场"WiFi 有 IP 但域名解析不了"时，这条能直接分清是没给 DNS 还是 DNS 不通。 */
static void cmd_dns(int argc, char **argv)
{
    esp_netif_t *n = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (n == NULL) {
        printf("\r\n[DNS] WiFi netif 不存在\r\n\r\n");
        return;
    }

    printf("\r\n[DNS]\r\n");
    const esp_netif_dns_type_t types[2] = { ESP_NETIF_DNS_MAIN, ESP_NETIF_DNS_BACKUP };
    const char *names[2] = { "主", "备" };
    for (int i = 0; i < 2; i++) {
        esp_netif_dns_info_t d;
        if (esp_netif_get_dns_info(n, types[i], &d) == ESP_OK) {
            char buf[16];
            esp_ip4addr_ntoa(&d.ip.u_addr.ip4, buf, sizeof(buf));
            printf("  %s   %s\r\n", names[i], (buf[0] != '\0') ? buf : "-");
        } else {
            printf("  %s   (没拿到)\r\n", names[i]);
        }
    }

    if (argc >= 1) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        struct addrinfo *r = NULL;
        const int rc = getaddrinfo(argv[0], "443", &hints, &r);
        if (rc == 0 && r != NULL) {
            char ip[16];
            struct sockaddr_in *sa = (struct sockaddr_in *)r->ai_addr;
            ip[0] = '\0';
            esp_ip4addr_ntoa((const esp_ip4_addr_t *)&sa->sin_addr, ip, sizeof(ip));
            printf("  解析   %s -> %s\r\n", argv[0], ip);
            freeaddrinfo(r);
        } else {
            printf("  解析   %s 失败（EAI %d）\r\n", argv[0], rc);
            if (r != NULL) {
                freeaddrinfo(r);
            }
        }
    } else {
        printf("  用法   dns <域名> 可再试解析一个域名\r\n");
    }
    printf("\r\n");
}

/* ---------------- 下载固件（卡里没有就自己拉） ---------------- */

static void print_dl_status(void)
{
    fw_dl_status_t ds;
    fw_dl_get(&ds);

    if (ds.st == FW_DL_IDLE) {
        printf("\r\n[下载] 还没有批次\r\n\r\n");
        return;
    }

    printf("\r\n[下载] %s  产品=%s  模块=%s\r\n",
           (ds.st == FW_DL_RUNNING) ? "进行中" : "已结束",
           (ds.product[0] != '\0') ? ds.product : "(全部)",
           (ds.module[0] != '\0') ? ds.module : "(全部)");
    printf("  %d 条：成功 %d，跳过 %d，失败 %d\r\n", ds.n, ds.ok, ds.skip, ds.fail);

    if (ds.cur >= 0 && ds.st == FW_DL_RUNNING) {
        printf("  正在下 [%d/%d] %s  %u KB\r\n", ds.cur + 1, ds.n, ds.cur_name,
               (unsigned)(ds.sent / 1024u));
    }
    if (ds.last_err[0] != '\0') {
        printf("  最近错误：%s\r\n", ds.last_err);
    }
    printf("\r\n");
}

/* fwget [产品] [模块] / fwget status / fwget stop */
static void cmd_fwget(int argc, char **argv)
{
    if (argc >= 1 && strcmp(argv[0], "status") == 0) {
        print_dl_status();
        return;
    }
    if (argc >= 1 && strcmp(argv[0], "stop") == 0) {
        if (!fw_dl_busy()) {
            printf("\r\n没有正在进行的下载\r\n\r\n");
            return;
        }
        fw_dl_cancel();
        printf("\r\n已请求取消（正在传的那条会中断，tmp 删掉）\r\n\r\n");
        return;
    }

    const char *product = (argc >= 1) ? argv[0] : "colorscaping";
    const char *module  = (argc >= 2) ? argv[1] : NULL;

    /* 先探卡：下到哪、能不能写，都取决于卡在不在 */
    (void)bsp_sdcard_mount_now();

    fw_dl_status_t cur;
    fw_dl_get(&cur);
    if (cur.st == FW_DL_RUNNING) {
        printf("\r\n已经在下载了：fwget status 看进度，fwget stop 取消\r\n\r\n");
        return;
    }

    const esp_err_t err = fw_dl_start(product, module);
    if (err != ESP_OK) {
        fw_dl_get(&cur);
        printf("\r\n启动下载失败：%s%s%s\r\n\r\n", esp_err_to_name(err),
               (cur.last_err[0] != '\0') ? " — " : "", cur.last_err);
        return;
    }

    printf("\r\n开始下载 %s / %s\r\n"
           "  每条固件会打一行日志；进度看 fwget status，取消用 fwget stop\r\n\r\n",
           product, (module != NULL) ? module : "(全部缺的)");
}

/* 拉最新清单：清单是维护方随时会改的线上文件，不拉就只能用本地的旧缓存。
 * 没网不是错误路径 —— 打完原因就继续用卡上的东西。 */
static void cmd_fwsync(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* 先探卡：缓存写卡还是写内部存储取决于卡在不在 */
    (void)bsp_sdcard_mount_now();

    char net[96];
    const fw_sync_err_t net_state = fw_sync_net_check(net, sizeof(net));

    printf("\r\n[同步] 拉固件清单（HTTPS，最多 %d 秒）\r\n", FW_SYNC_TIMEOUT_MS / 1000);
    printf("  网络   %s%s\r\n", (net_state == FW_SYNC_OK) ? "" : "不可用： ", net);

    fw_sync_res_t r;
    const esp_err_t err = fw_sync_manifest(&r);

    if (err == ESP_OK) {
        printf("  地址   %s\r\n", r.url);
        printf("  结果   已写入 %s（%s）\r\n", r.saved_path, r.detail);
        printf("  大小   %u 字节", (unsigned)r.bytes);
        if (r.plain_bytes != 0 && r.plain_bytes != r.bytes) {
            printf("（压缩）→ %u 字节", (unsigned)r.plain_bytes);
        }
        printf("，耗时 %u ms\r\n", (unsigned)r.elapsed_ms);
    } else {
        printf("  地址   %s\r\n", (r.url[0] != '\0') ? r.url : "(没发出去)");
        printf("  结果   失败：%s\r\n", fw_sync_err_str(r.err));
        if (r.http_status != 0) {
            printf("  HTTP   %d（收到 %u 字节）\r\n", r.http_status, (unsigned)r.bytes);
        }
        printf("  原因   %s\r\n", (r.detail[0] != '\0') ? r.detail : "-");
        printf("  建议   %s\r\n", fw_sync_err_hint(r.err));
        printf("  处置   继续用卡上的固件和上次缓存的清单，升级不受影响\r\n");
    }

    /* 不管成没成，都把"现在能用什么"摆出来 */
    fw_store_scan();
    fwcat_show();
}

/* 型号匹配自测：改 dev_model.c 的别名表后，不用烧三台设备也能验证 */
static void cmd_model(int argc, char **argv)
{
    if (argc < 2 || strcmp(argv[0], "test") != 0) {
        printf("\r\n用法：model test <字符串>    例：model test \"ventrix  cpu\"\r\n\r\n");
        return;
    }

    char s[48];
    join_args(argc, argv, 1, s, sizeof(s));

    fw_model_t m = dev_model_match(s);
    if (m == FW_MODEL_UNKNOWN) {
        printf("\r\n'%s' → 未命中白名单（升级不受影响，只是不自动匹配）\r\n\r\n", s);
    } else {
        printf("\r\n'%s' → %s（枚举 %d）\r\n\r\n", s, dev_model_canon(m), (int)m);
    }
}

/* ---------------- WiFi（无触屏时的配网入口） ----------------
 * 串口不做引号解析（strtok 按空格切），所以带空格的 SSID 用
 * "把 -p 之前的全部参数拼成 SSID" 的方式传：
 *     wifi connect My Home Net -p 12345678
 *     wifi connect Guest                    ← 开放网络，省略 -p
 */
static void join_range(int argc, char **argv, int from, int to, char *out, size_t cap)
{
    out[0] = '\0';
    size_t len = 0;
    for (int i = from; i < to && i < argc; i++) {
        int m = snprintf(out + len, cap - len, (len == 0) ? "%s" : " %s", argv[i]);
        if (m < 0 || (size_t)m >= cap - len) {
            break;
        }
        len += (size_t)m;
    }
}

static void cmd_wifi(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n[WiFi] 开关=%s  状态=%s\r\n",
               net_wifi_enabled() ? "开" : "关", net_wifi_state_str());
        if (net_wifi_ssid()[0] != '\0') {
            printf("       SSID=\"%s\"  IP=%s  RSSI=%d dBm\r\n",
                   net_wifi_ssid(), net_wifi_ip(), (int)net_wifi_rssi());
        }
        printf("\r\n");
        return;
    }

    const char *sub = argv[0];

    if (strcmp(sub, "on") == 0 || strcmp(sub, "off") == 0) {
        bool on = (strcmp(sub, "on") == 0);
        esp_err_t err = net_wifi_set_enabled(on);
        printf("\r\n[WiFi] %s%s\r\n\r\n", on ? "已打开" : "已关闭",
               err == ESP_OK ? "" : "（失败，看日志）");
        return;
    }

    if (strcmp(sub, "scan") == 0) {
        if (!net_wifi_enabled()) {
            printf("\r\nWiFi 没打开，先 wifi on\r\n\r\n");
            return;
        }
        esp_err_t err = net_wifi_scan_start();
        if (err != ESP_OK) {
            printf("\r\n扫描启动失败：%s\r\n\r\n", esp_err_to_name(err));
            return;
        }

        /* 扫描 2~4 s，最多等 8 s；期间让出 CPU，别把 shell 任务卡死 */
        for (int i = 0; i < 40 && net_wifi_scanning(); i++) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }

        net_wifi_ap_t aps[NET_WIFI_SCAN_MAX];
        int n = net_wifi_scan_get(aps, NET_WIFI_SCAN_MAX);
        printf("\r\n[扫描] %d 个网络\r\n", n);
        for (int i = 0; i < n; i++) {
            printf("  [%2d] %-32s %4d dBm  %-4s%s\r\n",
                   i, aps[i].ssid, (int)aps[i].rssi,
                   aps[i].authmode == 0 ? "open" : "wpa",
                   aps[i].saved ? "  (saved)" : "");
        }
        printf("\r\n");
        return;
    }

    if (strcmp(sub, "connect") == 0) {
        if (argc < 2) {
            printf("\r\n用法：wifi connect <ssid> [-p 密码]\r\n\r\n");
            return;
        }

        int pidx = -1;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "-p") == 0) {
                pidx = i;
                break;
            }
        }

        char ssid[NET_WIFI_SSID_MAX] = {0};
        char pass[NET_WIFI_PASS_MAX] = {0};
        join_range(argc, argv, 1, pidx > 0 ? pidx : argc, ssid, sizeof(ssid));
        if (pidx > 0) {
            join_range(argc, argv, pidx + 1, argc, pass, sizeof(pass));
        }

        esp_err_t err = net_wifi_connect(ssid, pass, true);
        printf("\r\n[WiFi] 连接 \"%s\"%s：%s\r\n\r\n", ssid,
               pass[0] ? "（带密码）" : "（开放）",
               err == ESP_OK ? "已下发，用 wifi 看结果" : esp_err_to_name(err));
        return;
    }

    if (strcmp(sub, "disconnect") == 0) {
        net_wifi_disconnect();
        printf("\r\n[WiFi] 已断开（凭据保留）\r\n\r\n");
        return;
    }

    if (strcmp(sub, "forget") == 0) {
        if (argc >= 1) {
            /* 带 SSID = 只删这一条（界面上长按已知网络行的等价入口）；
             * 不带参数 = 清整表，旧行为不变。 */
            char ssid[NET_WIFI_SSID_MAX] = {0};
            join_range(argc, argv, 0, argc, ssid, sizeof(ssid));
            esp_err_t err = net_wifi_forget_one(ssid);
            printf("\r\n[WiFi] %s \"%s\"%s\r\n\r\n",
                   err == ESP_OK ? "已忘记" : "忘记失败", ssid,
                   err == ESP_OK ? "" : esp_err_to_name(err));
            return;
        }
        net_wifi_forget();
        printf("\r\n[WiFi] 已清除保存的 SSID / 密码\r\n\r\n");
        return;
    }

    printf("\r\n用法：wifi | wifi on|off | wifi scan | wifi connect <ssid> [-p 密码]"
           " | wifi disconnect | wifi forget [ssid]\r\n\r\n");
}

/* ARP 邻居表。
 *
 * 用来回答"设备到底有没有发包"这个只有链路层能回答的问题：
 *   表里有设备 IP  → 链路通、IP 也够得着，识别不了就是 HTTP 层的问题；
 *   表是空的      → 设备一个包都没发过来（上电慢 / 网线 / 交换机 / 端口协商）；
 *   表里有别的网段 → 设备带着旧 IP 没重新 DHCP，得让它重新拿地址。
 */
static void print_arp(void)
{
    ip4_addr_t *ip = NULL;
    struct netif *nif = NULL;
    struct eth_addr *eth = NULL;
    int n = 0;

    printf("\r\n[ARP] 邻居表\r\n");

    for (size_t i = 0; etharp_get_entry(i, &ip, &nif, &eth); i++) {
        if (ip == NULL || eth == NULL) {
            continue;
        }
        printf("  %-15s  %02x:%02x:%02x:%02x:%02x:%02x",
               ip4addr_ntoa(ip),
               eth->addr[0], eth->addr[1], eth->addr[2],
               eth->addr[3], eth->addr[4], eth->addr[5]);
        if (nif != NULL) {
            printf("  %s", nif->name);
        }
        printf("\r\n");
        n++;
    }

    if (n == 0) {
        printf("  （空）设备一个包都没发过来：先查网线/交换机/设备是否上电\r\n");
    }
    printf("\r\n");
}

/* 查模块版本：POST /batchOTA {"action":0}
 *
 * /device 只给 iotmVer 和 scmVer，DCM(RGBWW)/DMX/ELV/CTRL_PANEL 这四个
 * 只有这个接口拿得到。先手动确认设备支不支持，再决定界面怎么展示。 */
/* 取设备表第 n 台的 IP；失败时把原因打出来并返回 0 */
static uint32_t dev_ip_at(int idx)
{
    dev_entry_t *snap = s_dev_snap;
    const int n = dev_table_snapshot(snap, APP_DEV_MAX);
    if (idx < 0 || idx >= n) {
        printf("\r\n没有第 %d 台（当前 %d 台，先 dev 看一下）\r\n\r\n", idx, n);
        return 0;
    }
    if (snap[idx].ip == 0) {
        printf("\r\n第 %d 台没有 IP\r\n\r\n", idx);
        return 0;
    }
    return snap[idx].ip;
}

static void cmd_fwver(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n用法：fwver <n> [hex]\r\n"
               "  fwver 0        打印 /batchOTA 的原始响应体\r\n"
               "  fwver 0 hex    再加一份十六进制转储（确认没有被截断/加工）\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    printf("\r\n查询 %d.%d.%d.%d 的模块版本…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF));

    const int dump = (argc >= 2 && strcmp(argv[1], "hex") == 0) ? 2 : 1;
    esp_err_t err = dev_rest_probe_mod_ver(ip, dump);
    printf("[结果] %s%s\r\n\r\n", esp_err_to_name(err),
           (err == ESP_OK) ? "（已写入设备表，回设备详情页看）" : "");
}

/* 读 IOTM / SCM 版本：POST /device，只取 iotmVer / scmVer
 *
 * 这两个是主控和子板自己的版本，/device 直接给，不需要地址，也不需要
 * /batchOTA 那套镜像表。读完会顺手落表，详情页两格同步刷新。 */
static void cmd_readver(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n用法：readver <n> [raw]\r\n"
               "  readver 0       读 IOTM / SCM 版本（POST /device）\r\n"
               "  readver 0 raw   附带 /device 原始响应\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    const int dump = (argc >= 2 && strcmp(argv[1], "raw") == 0) ? 1 : 0;

    printf("\r\n请求 %d.%d.%d.%d 的 /device…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF));

    const esp_err_t err = dev_rest_probe_ver(ip, dump);
    printf("[结果] %s\r\n\r\n", esp_err_to_name(err));
}

/* 读 DCM 版本：POST /fixture {"action":3,"addr":N}
 *
 * 和 readver 的区别：DCM（灯具/驱动的模组）不报自己的版本，得按**地址**
 * 一个个问。地址高字节是模块段号，实测拿到的是：
 *   elv   167772157 = 0x09FFFFFD   → detail.fwVer = 05.84
 *   panel 134217729 = 0x08000001   → detail.fwVer = 05.23
 * 地址整体当不透明 ID，原样当 number 发出去，不拼、不换字节序。
 *
 * DMX **不在这里**：它挂在 controller 后面当总线模组，不是一盏灯，
 * 把 action 3 打在 0x0600DE33 上只回 55 字节、没有版本字段 —— 走 readdmx。 */
typedef struct {
    const char *name;
    uint32_t    addr;
} dcm_target_t;

static const dcm_target_t DCM_TARGETS[] = {
    {"elv",   167772157u},
    {"panel", 134217729u},
};

/* 用 sizeof 派生，以后加目标不用同步改宏 */
#define DCM_TARGET_NUM  ((int)(sizeof(DCM_TARGETS) / sizeof(DCM_TARGETS[0])))
#define READDCM_MAX     8       /* 命令行最多接这么多个地址 */

static void cmd_readdcm(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n用法：readdcm <n> [elv|panel|<addr>] [raw] [hex]\r\n"
               "  readdcm 0            依次读 elv / panel 两个地址\r\n"
               "  readdcm 0 elv        只读 ELV（167772157 = 0x09FFFFFD）\r\n"
               "  readdcm 0 100742608  读任意地址（十进制；0x60135D0 也认）\r\n"
               "  readdcm 0 raw        额外打印响应原文和键清单\r\n"
               "  readdcm 0 hex        再加一份十六进制转储\r\n"
               "  预置地址：elv 167772157 / panel 134217729；DMX 用 readdmx\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    uint32_t    want[READDCM_MAX];
    const char *wname[READDCM_MAX];
    int  nw   = 0;
    int  dump = 0;

    for (int i = 1; i < argc && nw < READDCM_MAX; i++) {
        const char *a = argv[i];

        /* raw 是"再加原文"，不能把已经要的 hex 降级 */
        if (strcmp(a, "raw") == 0) {
            if (dump < 1) {
                dump = 1;
            }
            continue;
        }
        if (strcmp(a, "hex") == 0) {
            dump = 2;
            continue;
        }

        bool hit = false;
        for (int k = 0; k < DCM_TARGET_NUM; k++) {
            /* panal 是拼写常见错误，一起认 */
            const bool alias = (strcmp(DCM_TARGETS[k].name, "panel") == 0 &&
                                strcmp(a, "panal") == 0);
            if (strcmp(a, DCM_TARGETS[k].name) == 0 || alias) {
                want[nw] = DCM_TARGETS[k].addr;
                wname[nw++] = DCM_TARGETS[k].name;
                hit = true;
                break;
            }
        }
        if (hit) {
            continue;
        }

        char *end = NULL;
        const unsigned long v = strtoul(a, &end, 0);
        if (end != a && *end == '\0') {
            want[nw] = (uint32_t)v;
            wname[nw++] = "自定义";
        } else {
            printf("  “%s” 不认识：要 dmx / elv / panel，或一个十进制地址\r\n", a);
        }
    }

    /* 一个目标都没给 = 三个都读 */
    if (nw == 0) {
        for (int k = 0; k < DCM_TARGET_NUM; k++) {
            want[nw] = DCM_TARGETS[k].addr;
            wname[nw++] = DCM_TARGETS[k].name;
        }
    }

    printf("\r\n目标 %d.%d.%d.%d 的 %d 个 DCM 地址…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF), nw);

    for (int i = 0; i < nw; i++) {
        printf("\r\n[%d/%d] %s  addr=%lu (0x%08lX)\r\n", i + 1, nw, wname[i],
               (unsigned long)want[i], (unsigned long)want[i]);
        const esp_err_t err = dev_rest_probe_fixture(ip, want[i], dump);
        printf("       -> %s\r\n", esp_err_to_name(err));
    }
    printf("\r\n");
}

/* 读 DMX 模组：POST /dmx {"action":N}
 *
 * DMX 不走 /fixture：真机把 action 3 打在 DMX 的段地址（0x0600DE33）上
 * 只回 55 字节、一个版本字段都没有 —— 它是挂在 controller 后面的总线模组，
 * 不是一盏灯，版本由 /dmx 这个端点单独给。
 *
 * action 由命令行给，默认 6（实测能读到版本的那个）；文档没写全取值，
 * 所以这里不限制范围，2B 之类的扩展值也能直接试。 */
#define READDMX_DEFAULT_ACTION  6

static void cmd_readdmx(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n用法：readdmx <n> [action] [raw] [hex]\r\n"
               "  readdmx 0           读 DMX 模组（默认 action 6，POST /dmx）\r\n"
               "  readdmx 0 3         换一个 action\r\n"
               "  readdmx 0 6 raw     额外打印响应原文和键清单\r\n"
               "  readdmx 0 6 hex     再加一份十六进制转储\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    int action = READDMX_DEFAULT_ACTION;
    int dump   = 0;
    bool has_action = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "raw") == 0) {
            if (dump < 1) {
                dump = 1;
            }
            continue;
        }
        if (strcmp(argv[i], "hex") == 0) {
            dump = 2;
            continue;
        }

        char *end = NULL;
        const long v = strtol(argv[i], &end, 0);
        if (end != argv[i] && *end == '\0' && !has_action) {
            action = (int)v;
            has_action = true;
        } else {
            printf("  “%s” 不是 action，也不认识（要一个整数）\r\n", argv[i]);
        }
    }

    printf("\r\n请求 %d.%d.%d.%d 的 /dmx（action=%d）…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF), action);

    const esp_err_t err = dev_rest_probe_dmx(ip, action, dump);
    printf("[结果] %s\r\n\r\n", esp_err_to_name(err));
}

/* SCM 调试参数：POST /scmDebug
 *
 * 样例（Postman 里"关闭固件校验"那条，即让降级包能被写进去）：
 *   {"action":6,"addr":67115845,"payload":"ota_ver_verify_en 0"}
 * 三个字段一一对应到命令行；payload 允许多个词，用空格拼回去再发。
 *
 * action 3 读 / 4 设是文档写明的，6 是文档外、真机实测可用的调试通道
 * （和 readdmx 一样不校验范围，让设备自己回话）。
 *
 * action 和 addr **都必填**、顺序与 JSON 一致：地址可能是"0x04 段 + 序号"，
 * 每台不同，不给默认值 —— 有默认值就永远说不清第一个数字是 action 还是 addr。 */
#define SCMDBG_PAYLOAD_MAX     96

static void cmd_scmdbg(int argc, char **argv)
{
    if (argc < 3) {
        printf("\r\n用法：scmdbg <n> <action> <addr> [payload…] [raw] [hex]\r\n"
               "  scmdbg 0 6 67115845 ota_ver_verify_en 0\r\n"
               "      关掉 SCM 固件校验（就是 Postman 那条；addr 照设备填）\r\n"
               "  scmdbg 0 3 67115845\r\n"
               "      读回：action 3，payload 为空\r\n"
               "  scmdbg 0 4 0x04001B45 09 01 23\r\n"
               "      设置：action 4 + 自定义地址（十进制 / 0x 都认）\r\n"
               "  scmdbg 0 6 67115845 ota_ver_verify_en 0 raw\r\n"
               "      额外打印响应原文和键清单（hex 再加十六进制转储）\r\n"
               "  action：3 读 / 4 设 / 6 真机调试通道\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    char *end = NULL;
    const long action_l = strtol(argv[1], &end, 0);
    if (end == argv[1] || *end != '\0') {
        printf("\r\n“%s” 不是 action，要一个整数（3 读 / 4 设 / 6 调试通道）\r\n\r\n",
               argv[1]);
        return;
    }

    const unsigned long addr_l = strtoul(argv[2], &end, 0);
    if (end == argv[2] || *end != '\0') {
        printf("\r\n“%s” 不是 addr，要一个整数（十进制或 0x04001B45 这种）\r\n\r\n",
               argv[2]);
        return;
    }

    const int      action = (int)action_l;
    const uint32_t addr   = (uint32_t)addr_l;

    /* action / addr 之后全是 payload，尾巴上的 raw / hex 当开关。
     * 不看 raw/hex 出现在第几位 —— payload 里什么都可能有，只认尾巴。 */
    int i    = 3;
    int last = argc;
    int dump = 0;

    while (last > i) {
        if (strcmp(argv[last - 1], "hex") == 0) {
            dump = 2;
        } else if (strcmp(argv[last - 1], "raw") == 0) {
            if (dump < 1) {
                dump = 1;
            }
        } else {
            break;
        }
        last--;
    }

    char payload[SCMDBG_PAYLOAD_MAX];
    /* join_args 的第二参数是"上界"：把 last 当 argc 传，它就在 payload 末尾停 */
    join_args(last, argv, i, payload, sizeof(payload));

    printf("\r\n请求 %d.%d.%d.%d 的 /scmDebug（action=%d, addr=%lu / 0x%08lX）…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF),
           action, (unsigned long)addr, (unsigned long)addr);
    printf("  payload \"%s\"（%u 字节）%s\r\n", payload,
           (unsigned)strlen(payload),
           (payload[0] == '\0') ? "：参数为空，设备按查询处理" : "");

    const esp_err_t err = dev_rest_probe_scm(ip, action, addr, payload, dump);
    printf("[结果] %s\r\n\r\n", esp_err_to_name(err));
}

/* 打印设备 /device 的原始响应体：确认某个字段到底有没有、叫什么 */
static void cmd_devjson(int argc, char **argv)
{
    if (argc < 1) {
        printf("\r\n用法：devjson <n> [hex]\r\n"
               "  devjson 0      打印第 0 台的 /device 原始响应体\r\n"
               "  devjson 0 hex  再加一份十六进制转储\r\n\r\n");
        return;
    }

    const uint32_t ip = dev_ip_at(atoi(argv[0]));
    if (ip == 0) {
        return;
    }

    printf("\r\n请求 %d.%d.%d.%d 的 /device…\r\n",
           (int)((ip >> 0) & 0xFF), (int)((ip >> 8) & 0xFF),
           (int)((ip >> 16) & 0xFF), (int)((ip >> 24) & 0xFF));

    const int dump = (argc >= 2 && strcmp(argv[1], "hex") == 0) ? 2 : 1;
    esp_err_t err = dev_rest_probe_device(ip, dump);
    printf("[结果] %s\r\n\r\n", esp_err_to_name(err));
}

static void handle_line(char *line)
{
    /* 拆参数：最多 9 段（lcd w 要 1 个命令字 + 8 个参数） */
    char *argv[10] = {0};
    int argc = 0;
    char *p = strtok(line, " \t");
    char *cmd = p;
    while (p != NULL && argc < 10) {
        p = strtok(NULL, " \t");
        if (p != NULL) {
            argv[argc++] = p;
        }
    }

    if (cmd == NULL) {
        return;
    }

    if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0) {
        print_help();
    } else if (strcmp(cmd, "dev") == 0) {
        print_devices(argc >= 1 && strcmp(argv[0], "raw") == 0);
    } else if (strcmp(cmd, "arp") == 0) {
        print_arp();
    } else if (strcmp(cmd, "readver") == 0) {
        cmd_readver(argc, argv);
    } else if (strcmp(cmd, "readdcm") == 0) {
        cmd_readdcm(argc, argv);
    } else if (strcmp(cmd, "readdmx") == 0) {
        cmd_readdmx(argc, argv);
    } else if (strcmp(cmd, "scmdbg") == 0) {
        cmd_scmdbg(argc, argv);
    } else if (strcmp(cmd, "fwver") == 0) {
        /* 不在 help 里宣传了：读版本已经收敛到 readver / readdcm 两条，
         * 这条留作 /batchOTA 的后备诊断（设备走过 /updateImage 才有镜像表）。
         * readdcm 在真机上跑通之后可以连同 dev_rest_probe_mod_ver 一起删。 */
        cmd_fwver(argc, argv);
    } else if (strcmp(cmd, "devjson") == 0) {
        cmd_devjson(argc, argv);
    } else if (strcmp(cmd, "fw") == 0) {
        cmd_fw(argc, argv);
    } else if (strcmp(cmd, "fwcat") == 0) {
        cmd_fwcat(argc, argv);
    } else if (strcmp(cmd, "fwsync") == 0) {
        cmd_fwsync(argc, argv);
    } else if (strcmp(cmd, "fwget") == 0) {
        cmd_fwget(argc, argv);
    } else if (strcmp(cmd, "dns") == 0) {
        cmd_dns(argc, argv);
    } else if (strcmp(cmd, "model") == 0) {
        cmd_model(argc, argv);
    } else if (strcmp(cmd, "status") == 0) {
        print_status();
    } else if (strcmp(cmd, "ota") == 0) {
        cmd_ota(argc, argv);
    } else if (strcmp(cmd, "plan") == 0) {
        cmd_plan(argc, argv);
    } else if (strcmp(cmd, "touch") == 0) {
        cmd_touch(argc, argv);
    } else if (strcmp(cmd, "time") == 0) {
        cmd_time(argc, argv);
    } else if (strcmp(cmd, "disp") == 0) {
        cmd_disp(argc, argv);
    } else if (strcmp(cmd, "sd") == 0) {
        cmd_sd(argc, argv);
    } else if (strcmp(cmd, "elog") == 0) {
        err_log_dump(argc >= 1 ? atoi(argv[0]) : 20);
    } else if (strcmp(cmd, "wifi") == 0) {
        cmd_wifi(argc, argv);
    } else if (strcmp(cmd, "bl") == 0) {
        cmd_bl(argc, argv);
    } else if (strcmp(cmd, "lcd") == 0) {
        cmd_lcd(argc, argv);
    } else {
        printf("\r\n未知命令 '%s'，输入 help 查看\r\n\r\n", cmd);
    }
}

static void shell_task(void *arg)
{
    char line[SHELL_LINE_MAX];
    int  len = 0;
    bool src_logged = false;

    printf("\r\n[命令] 输入 help 查看（回车执行）\r\n");

    while (true) {
        uint8_t c = 0;
        int n = uart_read_bytes(SHELL_UART, &c, 1, pdMS_TO_TICKS(20));
        const char *src = "UART0";

#if SHELL_HAS_USJ
        if (n <= 0) {
            /* UART0 没数据就轮到 USB-JTAG；两段各 20 ms，打字感觉不到延迟 */
            n   = usb_serial_jtag_read_bytes(&c, 1, pdMS_TO_TICKS(20));
            src = "USB-JTAG";
        }
#endif
        if (n <= 0) {
            continue;
        }
        if (!src_logged) {
            src_logged = true;
            printf("\r\n[命令] 已从 %s 收到输入\r\n", src);
        }

        if (c == '\r' || c == '\n') {
            if (len > 0) {
                line[len] = '\0';
                printf("\r\n");
                handle_line(line);
                len = 0;
            }
            continue;
        }
        if (c == 0x7F || c == 0x08) {
            if (len > 0) {
                len--;
                printf("\b \b");
            }
            continue;
        }
        if (c >= 0x20 && c < 0x7F && len < SHELL_LINE_MAX - 1) {
            line[len++] = (char)c;
            printf("%c", c);            /* 回显，否则看不到自己敲的字 */
        }
    }
}

esp_err_t ota_shell_init(void)
{
    if (s_dev_snap == NULL) {
        s_dev_snap = heap_caps_calloc(APP_DEV_MAX, sizeof(dev_entry_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_dev_snap == NULL) {
            s_dev_snap = calloc(APP_DEV_MAX, sizeof(dev_entry_t));
        }
        if (s_dev_snap == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    /* 控制台 UART 的驱动可能已被别处装过（返回非 OK 也不影响 read），
     * 所以这里不校验返回值，只看能不能读。 */
    esp_err_t err = uart_driver_install(SHELL_UART, 2048, 0, 0, NULL, 0);
    ESP_LOGI(TAG, "UART%d 驱动：%s", SHELL_UART, esp_err_to_name(err));

#if SHELL_HAS_USJ
    /* 二级控制台可能已经装过 USJ 驱动，重复 install 会返回非 OK，
     * 但 RX 环形缓冲已经存在，read_bytes 照样能拿到数据。 */
    usb_serial_jtag_driver_config_t usj = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    usj.rx_buffer_size = 1024;
    err = usb_serial_jtag_driver_install(&usj);
    ESP_LOGI(TAG, "USB-Serial-JTAG 驱动：%s", esp_err_to_name(err));
#endif

    BaseType_t ok = xTaskCreate(shell_task, "ota_shell", APP_SHELL_TASK_STACK, NULL,
                                tskIDLE_PRIORITY + 2, NULL);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "命令行就绪：help / dev / status / ota <n> [KB] / touch");
    return ESP_OK;
}
