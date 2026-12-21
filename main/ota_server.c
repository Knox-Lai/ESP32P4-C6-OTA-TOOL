/**
 * @file  ota_server.c
 * @brief 本机 OTA：SoftAP + 内嵌网页 + 原始二进制上传 + 写另一个 OTA 槽
 *
 * 为什么上传走 "POST 原始 body" 而不是 multipart/form-data：
 *   multipart 要在设备侧解析 boundary、跳过 part 头，几百行代码只为把
 *   一个文件塞进另一个文件里。前端用 XHR 直接把 File 对象当 body 发，
 *   Content-Length 就是文件大小，设备侧一个 recv 循环写 flash 即可，
 *   而且 XHR 的 upload.onprogress 自带进度，不需要额外轮询接口。
 *
 * 为什么写 flash 放在 HTTP 任务里同步做：
 *   升级页只有一个用户、一次只会有一个上传（max_open_sockets=2），
 *   再拆一个队列+工作线程只是把同样的等待挪个地方，反而多一份栈。
 *   接收循环里每 4 KB 写一次，httpd 任务的栈不会涨。
 */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_info.h"           /* APP_VERSION：和界面同一份版本号 */
#include "bsp_display.h"        /* 重启前熄屏：避开"无信号"时的那片蓝 */
#include "esp_app_desc.h"       /* project_name：网页拼文件名规范用 */
#include "esp_err.h"
#include "esp_heap_caps.h"      /* 32 KB 接收缓冲放 PSRAM，省 internal RAM */
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"          /* DHCP option 114：Captive-Portal URI */
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"       /* DNS 劫持用的 UDP socket */

#include "net_wifi.h"
#include "ota_server.h"

static const char *TAG = "ota_srv";

#define OTA_AP_PASS      "12345678"
#define OTA_AP_SSID_FMT  "WAC_OTA_TOOL_%02X%02X"

/* 单次交给 esp_ota_write 的数据量。
 *
 * 这个值直接决定升级时屏幕抖多少下：每调一次 esp_ota_write，
 * IDF 都要关一次 cache 去操作 SPI Flash，这期间 MIPI DSI 读 PSRAM 里的
 * framebuffer 会被拖慢，屏幕就是一下花/闪。
 *
 * 原来这里是 4 KB，而 httpd_req_recv 一次只返回到 1448 字节（TCP MSS），
 * 于是 1.6 MB 的固件变成 1100 多次写 —— 整个上传过程屏幕一直在抽。
 * 改成先攒满 32 KB 再写，写次数降到 50 次左右，观感从"一直闪"变成"偶尔顿"。
 * 再往大调（64 KB）单次停顿会超过 80 ms，反而更容易被看出来，32 KB 是折中。
 *
 * 缓冲必须是**内部 RAM**（spi_flash 写要求 DMA 可达，PSRAM 不满足）。
 * 原来 32 KB 是静态 .bss，现在改成首次上传时 heap_caps_malloc，
 * 常态下不占 RAM（见 ota_buf()）。 */
#define OTA_BUF_SIZE     (32 * 1024)
/* 槽大小 3 MB（见 partitions_p4.csv）。超过这个数一定写不下，
 * 与其让 esp_ota_write 写到一半返回 ESP_ERR_INVALID_SIZE，不如提前拒。 */
#define OTA_MAX_BYTES    (3 * 1024 * 1024)
/* ESP 镜像头首字节（esp_image_header_t.magic）。只做"这看起来是不是固件"的
 * 第一道粗筛 —— 真正的完整性校验在 esp_ota_end 里，见那里的注释。 */
#define OTA_IMG_MAGIC    0xE9
/* 发完响应到重启之间留的时间：让浏览器把 "校验通过" 渲染出来 */
#define OTA_REBOOT_MS    2500
/* 接收超时重试次数（手机切后台、信号抖动时会短暂断流） */
#define OTA_RECV_RETRY   5

static volatile ota_srv_state_t s_state = OTA_SRV_IDLE;
static volatile ota_srv_err_t   s_error = OTA_SRV_ERR_NONE;
static volatile int             s_prog  = 0;

static httpd_handle_t s_httpd = NULL;
static char           s_ssid[33];
static char           s_url[16] = "192.168.4.1";

/* DHCP option 114 的取值。esp_netif_dhcps_option() 的实现只存指针不拷贝，
 * 这块内存必须活到 DHCP Server 停掉为止 —— 不能是栈上的临时字符串。 */
static char s_captive_uri[32];

/* 用户还希不希望热点开着：进"关于"页置 true，离开置 false。
 *
 * 为什么要单独一个标志，而不是直接看 s_state：
 * 起热点要等 C6 的 SDIO 握手（最坏几秒），ota_boot_task 在这段时间里是
 * 阻塞的。用户完全可能点了"关于"立刻又滑回来 —— 这时从 UI 线程硬拆会和
 * 启动任务抢同一个 AP：UI 拆完、任务接着把热点开起来，页面早就不在了，
 * 热点就一直挂着。改成"UI 只表达意愿、启动任务自己收尾"。 */
static volatile bool s_want_on = false;

/* ota_boot_task 是否还在跑。既防止重复创建任务，也让 stop() 知道
 * "现在能不能拆"（任务在跑就交给任务拆）。 */
static volatile bool s_boot_alive = false;

/* 接收缓冲：只在一次上传期间需要，**首次上传时才申请**，之后一直留着复用。
 *
 * 为什么不放静态 .bss：32 KB 常驻在整机 internal RAM 里太贵（main 静态本来就有
 * 125 KB，整个 .dram0.bss 才 143 KB）。改成惰性申请后，"没人用本机 OTA"的
 * 常态下这 32 KB 是回到堆里的。
 *
 * 为什么不放 PSRAM：spi_flash 写要求缓冲可被 DMA 访问，PSRAM 不满足，
 * esp_ota_write 会走内部拷一份的慢路径甚至失败 —— 这点别动。
 *
 * 拿不到 32 KB 就退让到 8 KB：写次数变多、屏幕更抖，但升级能完成。 */
static uint8_t *s_buf;
static size_t   s_buf_len;

static uint8_t *ota_buf(size_t *cap)
{
    if (s_buf == NULL) {
        s_buf = heap_caps_malloc(OTA_BUF_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        s_buf_len = OTA_BUF_SIZE;
        if (s_buf == NULL) {
            s_buf = heap_caps_malloc(8 * 1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            s_buf_len = 8 * 1024;
            if (s_buf == NULL) {
                ESP_LOGE(TAG, "接收缓冲申请失败（32 KB / 8 KB 都不行）");
                return NULL;
            }
            ESP_LOGW(TAG, "内部内存紧张，接收缓冲退让到 8 KB（上传时屏幕会更抖）");
        }
    }
    if (cap != NULL) {
        *cap = s_buf_len;
    }
    return s_buf;
}

/* ---------------- 内嵌页面 ----------------
 *
 * 分三段：前段（结构 + CSS）→ 版本号（运行时才知道）→ 后段（控件 + 脚本）。
 * 不用 snprintf 拼整页：整页 5 KB 放在栈上太重，还要转义 CSS 里的 %。
 *
 * 中英双语走前端字典（T 对象）+ 右上角切换按钮，语言存 localStorage。
 * 这是给手机浏览器看的现场工具页，同一台设备可能被中英文两种手机打开，
 * 所以默认跟 navigator.language 走、用户也能手动切，和界面的语言设置无关。
 * HTML 里的默认文案是中文，脚本解析到 body 末尾时立刻按语言覆盖一遍。
 *
 * 和界面上的关于页一样，这里也不再显示运行槽和编译时间：前者是内部实现
 * 细节，后者容易被当成"上次升级时间"。真正有意义的是当前版本号。
 */
static const char HTML_1[] =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">"
    "<meta name=\"theme-color\" content=\"#f2f2f7\">"
    "<title>WAC OTA TOOL</title><style>"
    ":root{color-scheme:light}"
    "*{box-sizing:border-box}"
    "body{margin:0;padding:24px 16px 40px;background:#f2f2f7;color:#1c1c1e;"
    "font:16px/1.5 -apple-system,\"PingFang SC\",\"Helvetica Neue\",sans-serif}"
    ".card{max-width:460px;margin:0 auto;background:#fff;border-radius:20px;padding:24px;"
    "box-shadow:0 1px 3px rgba(0,0,0,.06)}"
    ".hd{display:flex;align-items:center;justify-content:space-between;gap:12px}"
    "h1{margin:0;font-size:22px}"
    ".sub{margin:6px 0 18px;color:#8e8e93;font-size:13px}"
    /* min-height 让"未选/已选"两种状态一样高，选中时页面不跳一下。 */
    ".pick{display:flex;flex-direction:column;justify-content:center;min-height:76px;"
    "margin:18px 0 12px;border:1.5px dashed #c7c7cc;border-radius:14px;"
    "padding:14px 16px;text-align:center;color:#0a84ff;font-weight:600}"
    ".pick input{display:none}"
    /* 选中文件后的状态：虚线变实线、底色淡淡泛蓝、左对齐，
     * 文件名单独一行（长名字折行不断词），下面一行小字放大小和提示。 */
    ".pick.has{border-style:solid;border-color:#0a84ff;background:#f7faff;"
    "text-align:left;color:#1c1c1e}"
    ".pick.has>#pick{display:none}"
    ".pick .meta{display:none}"
    ".pick.has .meta{display:block}"
    ".meta b{display:block;font-weight:600;font-size:14px;line-height:1.35;"
    "word-break:break-all}"
    ".meta i{display:block;font-style:normal;font-size:12px;color:#8e8e93;margin-top:3px}"
    ".meta i.bad{color:#ff3b30}"
    "button{width:100%;border:0;border-radius:14px;padding:14px;font-size:16px;"
    "font-weight:600;color:#fff;background:#0a84ff;font-family:inherit}"
    "button:disabled{background:#c7c7cc}"
    "#lang{width:auto;flex:none;padding:6px 14px;border-radius:999px;font-size:13px;"
    "background:#eef4ff;color:#0a84ff}"
    "#bar{height:8px;border-radius:4px;background:#e9e9ee;margin:16px 0 8px;overflow:hidden}"
    "#bar>i{display:block;height:100%;width:0;background:#0a84ff;border-radius:4px;"
    "transition:width .18s}"
    "#msg{margin:0;font-size:13px;color:#8e8e93;min-height:20px}"
    ".tip{margin:18px 0 0;font-size:12px;color:#8e8e93;line-height:1.6}"
    /* 选中「同版本 / 旧版本」时的框体状态：橙色实线 + 米黄底，
     * 和红色的"文件太大"区分开 —— 后者是硬错误，这个只是提醒。 */
    ".pick.warn{border-color:#ff9f0a;background:#fffaf0}"
    /* 文件名不合规：红色，和"太大/不是 bin"同一档，属于直接拒绝的状态。 */
    ".pick.bad{border-color:#ff3b30;background:#fff5f5}"
    ".meta i.old{color:#c93400}"
    /* 版本确认弹窗。手机浏览器上 confirm() 的样式各平台不一（iOS 会带
     * 域名前缀），自己画一个和卡片同风格的，文案也能跟着语言切换。 */
    ".mask{position:fixed;inset:0;background:rgba(0,0,0,.45);display:none;"
    "align-items:center;justify-content:center;padding:24px;z-index:9}"
    ".mask.on{display:flex}"
    ".dlg{width:100%;max-width:340px;background:#fff;border-radius:18px;"
    "padding:22px 20px 16px;box-shadow:0 12px 40px rgba(0,0,0,.24);text-align:center}"
    ".dlg h2{margin:0 0 8px;font-size:17px}"
    ".dlg p{margin:0 0 18px;font-size:13.5px;line-height:1.55;color:#3c3c43;"
    "word-break:break-word}"
    ".dlg .row{display:flex;gap:10px}"
    ".dlg button{flex:1;padding:12px;font-size:15px}"
    ".dlg button.ghost{background:#eeeef2;color:#0a84ff}"
    "</style></head><body><div class=\"card\">"
    "<div class=\"hd\"><h1 id=\"h1\">固件升级</h1>"
    "<button id=\"lang\" type=\"button\">EN</button></div>"
    "<p class=\"sub\">WAC OTA TOOL · <span id=\"ver\">当前版本</span> <b id=\"cur\">";

static const char HTML_2[] =
    "</b></p>"
    /* 工程名单独一段，由 index_get() 运行时注入。文件名规范是
     * “<工程名>_v<主>.<次>[.<修订>].bin”，把工程名硬写进脚本的话，以后改
     * project() 就得记得同步这里，漏一次就是“所有文件都被拒”。
     * hidden 只是不显示，textContent 照样读得到。 */
    "<span id=\"pn\" hidden>";

static const char HTML_3[] =
    "</span>"
    "<div class=\"mask\" id=\"mask\"><div class=\"dlg\">"
    "<h2 id=\"dt\"></h2><p id=\"db\"></p><div class=\"row\">"
    "<button class=\"ghost\" id=\"dc\" type=\"button\"></button>"
    "<button id=\"do\" type=\"button\"></button>"
    "</div></div></div>"
    "<label class=\"pick\" id=\"box\"><input type=\"file\" id=\"f\" "
    "accept=\".bin,application/octet-stream\">"
    "<span id=\"pick\">选择 .bin 固件</span>"
    "<span class=\"meta\"><b id=\"fname\"></b><i id=\"fsize\"></i></span></label>"
    "<button id=\"go\" type=\"button\" disabled>上传并升级</button>"
    "<div id=\"bar\"><i></i></div><p id=\"msg\"></p>"
    "<p class=\"tip\" id=\"tip\">上传完成后设备会校验镜像并自动重启（约 10 秒）。"
    "过程中请不要关闭页面或断开热点；校验不通过时当前固件不受影响。</p>"
    "</div><script>"
    "(function(){"
    "var T={"
    "zh:{h1:'固件升级',ver:'当前版本',pick:'选择 .bin 固件',go:'上传并升级',"
    "repick:'点此重新选择',nobin:'请选择 .bin 固件文件',"
    "big:'超过 3 MB，装不进 OTA 分区',"
    "w1:'与当前运行版本相同',w2:'低于当前运行版本 ',"
    "same:'版本相同',old:'版本更旧',"
    "sameB:'设备正在运行 {v}，选中的固件也是 {v}。继续只会重刷同一份固件。',"
    "oldB:'设备正在运行 {v}，选中的固件是 {old}。继续会把版本降级。',"
    "cancel:'取消',cont:'仍要上传',"
    "badt:'文件名不符',badn:'文件名不符合规范',ok:'知道了',"
    "badB:'文件名需为 {name}_v<主>.<次>[.<修订>].bin，例如 {name}_v1.4.bin。"
    "请重命名后再选择。',"
    "up:'正在上传 ',done:'校验通过，设备正在重启…约 10 秒后可重新连接路由器',"
    "fail:'失败：',net:'网络中断，请重新连接热点后重试',"
    "tip:'上传完成后设备会校验镜像并自动重启（约 10 秒）。"
    "过程中请不要关闭页面或断开热点；校验不通过时当前固件不受影响。'},"
    "en:{h1:'Firmware update',ver:'current version',pick:'choose .bin firmware',"
    "go:'upload and install',repick:'tap to choose another',"
    "nobin:'Please choose a .bin firmware file',"
    "big:'over 3 MB, will not fit the OTA slot',"
    "w1:'same as running version',w2:'older than running version ',"
    "same:'Same version',old:'Older version',"
    "sameB:'The device runs {v} and the selected image is also {v}. "
    "Continuing only reflashes the same build.',"
    "oldB:'The device runs {v} but the selected image is {old}. "
    "Continuing will downgrade it.',"
    "cancel:'Cancel',cont:'Upload anyway',"
    "badt:'Wrong file name',badn:'file name does not match the rule',ok:'OK',"
    "badB:'The file must be named {name}_v<major>.<minor>[.<patch>].bin, "
    "for example {name}_v1.4.bin. Rename it and choose again.',"
    "up:'Uploading ',"
    "done:'Verified, rebooting… reconnect in about 10 seconds',fail:'Failed: ',"
    "net:'Connection lost. Reconnect to the hotspot and retry.',"
    "tip:'The device verifies the image and reboots automatically (about 10 s). "
    "Keep this page open and the hotspot connected. "
    "If verification fails, the current firmware is left untouched.'}};"
    "var K=['h1','ver','pick','go','tip'];"
    "function $(i){return document.getElementById(i);}"
    "var lang='zh';"
    "try{var s=localStorage.getItem('ota_lang');"
    "if(s==='zh'||s==='en'){lang=s;}"
    "else if(!/^zh/i.test(navigator.language||'')){lang='en';}}catch(e){}"
    "var f=$('f'),go=$('go'),msg=$('msg'),bar=document.querySelector('#bar>i'),"
    "box=$('box'),fname=$('fname'),fsize=$('fsize');"
    "var MAXB=3*1024*1024;"
    "function fmt(n){if(n>=1048576){return (n/1048576).toFixed(2)+' MB';}"
    "if(n>=1024){return Math.round(n/1024)+' KB';}return n+' B';}"
    /* 版本号比大小：v1.0.10 > v1.0.9，按字符串比会反。归一成
     * 主*1000000 + 次*1000 + 修订 的整数；版本号支持两级（v1.4）和
     * 三级（v1.0.2），缺省修订按 0 算；解析不出（自定义版本串）
     * 返回 -1，调用方当成"无法判断"，不做任何提示。 */
    "function vnum(s){var m=/(\\d+)\\.(\\d+)(?:\\.(\\d+))?/.exec(s||'');"
    "return m?parseInt(m[1],10)*1000000+parseInt(m[2],10)*1000"
    "+(m[3]?parseInt(m[3],10):0):-1;}"
    "var PN=$('pn').textContent.trim(),CURV=$('cur').textContent.trim(),"
    "CUR=vnum(CURV),warn=0,selVer='',bad=0;"
    /* 文件名规范：<工程名>_v<主>.<次>[.<修订>].bin（大小写不敏感）。
     * 工程名来自注入的 #pn，不写死；万一没注入，就直接放行 ——
     * 拦错人的代价比漏拦大，格式本身服务端还会做镜像校验。 */
    "function nameOk(n){"
    "if(!PN){return true;}"
    "var b=PN+'_v',e='.bin';"
    "if(n.length<=b.length+e.length){return false;}"
    "if(n.substr(0,b.length).toLowerCase()!==b.toLowerCase()){return false;}"
    "if(n.substr(n.length-e.length).toLowerCase()!==e.toLowerCase()){return false;}"
    "return /^\\d+\\.\\d+(?:\\.\\d+)?$/.test(n.substring(b.length,n.length-e.length));}"
    /* 只负责把当前选择画到框里，不碰文件 —— 换语言时也调它，
     * 这样不会因为重新解析而把确认弹窗再弹一遍。
     * 上传中（f.disabled）不改 go.disabled / msg，否则会把按钮重新
     * 点亮、把进度文字冲掉。 */
    "function render(){var file=f.files[0];"
    "if(!file){box.className='pick';fname.textContent='';"
    "fsize.textContent='';fsize.className='';"
    "if(!f.disabled){go.disabled=true;msg.textContent='';}return;}"
    "var isBin=/[.]bin$/i.test(file.name),tooBig=file.size>MAXB,note;"
    "box.className='pick has'+(bad?' bad':(warn?' warn':''));"
    "fname.textContent=file.name;"
    "if(bad){note=T[lang].badn;}"
    "else if(tooBig){note=T[lang].big;}"
    "else if(warn){note=T[lang]['w'+warn]+(warn>1?selVer:'');}"
    "else{note=T[lang].repick;}"
    "fsize.textContent=fmt(file.size)+' · '+note;"
    "fsize.className=(bad||tooBig)?'bad':(warn?'old':'');"
    "if(!f.disabled){go.disabled=!!(bad||!isBin||tooBig);"
    "msg.textContent=bad?T[lang].badn:(!isBin?T[lang].nobin"
    ":(tooBig?T[lang].big:''));}}"
    /* 版本确认框。{v} 是设备当前版本，{old} 是选中的版本，
     * 分两次替换，两条文案里的占位符不会互相干扰。 */
    "function ask(t,v){var z=T[lang],one=(t===3);"
    "$('dt').textContent=one?z.badt:(t===1?z.same:z.old);"
    "$('db').textContent=(one?z.badB:(t===1?z.sameB:z.oldB))"
    ".split('{v}').join(CURV).split('{old}').join(v).split('{name}').join(PN);"
    "$('dc').textContent=z.cancel;$('do').textContent=one?z.ok:z.cont;"
    /* t=3（文件名不符）只有一个"知道了"，没有"仍要继续"这个选项。 */
    "$('dc').style.display=one?'none':'';"
    "$('mask').className='mask on';}"
    "function closeDlg(){$('mask').className='mask';}"
    /* 读镜像头拿版本：镜像起始 +24 是 esp_image_header_t，+8 是第一个
     * 段头，再往后就是 esp_app_desc_t —— magic 0xABCD5432 在 +0，
     * version 在 +16（定长 32 字节）。只切前 96 字节，不用把 1.6 MB
     * 读进内存，选完文件立刻就能判。 */
    "function check(file){"
    "if(CUR<0||!window.FileReader||file.size<96){return;}"
    "var r=new FileReader();"
    "r.onload=function(){"
    "if(f.files[0]!==file){return;}"      /* 期间又换了一次文件，丢弃旧结果 */
    "try{var d=new DataView(r.result);"
    "if(d.getUint32(32,true)!==0xABCD5432){return;}"   /* 不是本工具镜像 */
    "var u=new Uint8Array(r.result,48,32),v='';"
    "for(var i=0;i<32&&u[i];i++){v+=String.fromCharCode(u[i]);}"
    "var n=vnum(v);if(n<0){return;}"
    "selVer=v;warn=(n===CUR)?1:(n<CUR?2:0);"
    "if(warn){ask(warn,v);}"
    "render();"
    "}catch(e){}};"
    "r.readAsArrayBuffer(file.slice(0,96));}"
    /* 选中文件后把名字、大小、版本提示写进框里。只看占位文案分不清是
     * 哪一份，同目录里几个版本并存时尤其容易传错。 */
    "function picked(){var file=f.files[0];warn=0;selVer='';bad=0;"
    "if(file&&!nameOk(file.name)){bad=1;}"
    "render();"
    "if(!file){return;}"
    "if(bad){ask(3,'');return;}"      /* 名字不合规就直接拦下，不读镜像 */
    "check(file);}"
    "function apply(l){var t=T[l];for(var i=0;i<K.length;i++){$(K[i]).textContent=t[K[i]];}"
    "$('lang').textContent=(l==='zh'?'EN':'中文');"
    "document.documentElement.lang=(l==='zh'?'zh-CN':'en');"
    "if(box){render();}}"
    "apply(lang);"
    "$('lang').addEventListener('click',function(){"
    "lang=(lang==='zh'?'en':'zh');"
    "try{localStorage.setItem('ota_lang',lang);}catch(e){}"
    "apply(lang);});"
    "f.addEventListener('change',function(){bar.style.width='0%';picked();});"
    /* 取消 = 清掉这次选择（iOS 上 input 的 value 可以直接置空）；
     * 继续 = 保留选择，框里留一条橙色提醒，防止自己忘了选的是旧版。 */
    "$('dc').addEventListener('click',function(){closeDlg();"
    "f.value='';warn=0;selVer='';render();});"
    /* 文件名不符时唯一的出口：关掉提示、清空这次选择，逼用户改名重选。 */
    "$('do').addEventListener('click',function(){closeDlg();"
    "if(bad){f.value='';bad=0;warn=0;selVer='';render();}});"
    "go.addEventListener('click',function(){"
    "var file=f.files[0];if(!file||bad){return;}"
    "go.disabled=true;f.disabled=true;msg.textContent=T[lang].up+'0%';"
    "var xhr=new XMLHttpRequest();"
    "xhr.open('POST','/upload',true);"
    "xhr.upload.onprogress=function(e){"
    "if(e.lengthComputable){var p=Math.round(e.loaded*100/e.total);"
    "bar.style.width=p+'%';msg.textContent=T[lang].up+p+'%';}};"
    "xhr.onload=function(){"
    "if(xhr.status===200){bar.style.width='100%';msg.textContent=T[lang].done;}"
    "else{msg.textContent=T[lang].fail+(xhr.responseText||('HTTP '+xhr.status));"
    "go.disabled=false;f.disabled=false;}};"
    "xhr.onerror=function(){msg.textContent=T[lang].net;"
    "go.disabled=false;f.disabled=false;};"
    "xhr.send(file);});"
    "})();"
    "</script></body></html>";

/* ---------------- HTTP 处理 ---------------- */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, HTML_1);
    /* 用界面同一份 APP_VERSION（app_info.h），不用 esp_app_get_description()->version：
     * 后者在没配 PROJECT_VER 时是 git describe 的结果（"99f20c6-dirty"），
     * 手机上看只会觉得版本号乱码。 */
    httpd_resp_sendstr_chunk(req, APP_VERSION);
    httpd_resp_sendstr_chunk(req, HTML_2);
    /* 工程名：网页拿它拼文件名规范（<工程名>_v<主>.<次>[.<修订>].bin）。
     * 走 esp_app_desc 而不是写死字面量，改 project() 之后自动跟上。 */
    httpd_resp_sendstr_chunk(req, esp_app_get_description()->project_name);
    httpd_resp_sendstr_chunk(req, HTML_3);

    /* NULL = 结束分块传输。前面任何一段失败都无所谓：
     * 浏览器要么拿到完整页面，要么看到连接断开，重连即可。 */
    return httpd_resp_sendstr_chunk(req, NULL);
}

/* 连上热点后系统会自己探几个固定地址（Android /generate_204、iOS
 * /hotspot-detect.html、Windows /connecttest.txt …），只要这些请求的响应
 * 不是"预期的那一份"，系统就会弹"登录到网络"并把页面推给用户。
 *
 * 所以除了 / 和 /upload，其余一切 URI 都 302 到升级页 —— 手机一弹出就给
 * 到正确页面，不用手输 192.168.4.1。这个 handler 必须注册在最后。 */
static esp_err_t captive_redirect(httpd_req_t *req)
{
    char loc[40];
    snprintf(loc, sizeof(loc), "http://%s/", s_url);

    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", loc);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "redirecting to the update page");
}

static esp_err_t reply_msg(httpd_req_t *req, const char *status, const char *msg)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, msg);
}

/* 重启任务：给浏览器留出渲染"校验通过"的时间 */
static void ota_reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(OTA_REBOOT_MS));
    ESP_LOGI(TAG, "重启进入新固件");

    /* 先熄屏再复位。
     *
     * esp_restart 之后 DSI 停止扫描，面板会在"无信号"状态下显示成一片蓝
     * （重启时看到的那块蓝屏就是它）。把背光关掉，整个重启过程就是干净的
     * 黑屏；新固件把首帧画进 FB 之后，ui_app_start() 自己再把背光点亮。
     *
     * 显示没起来时 ledc 未配置，这个调用会返回错误 —— 复位前的收尾动作，
     * 失败也无所谓。 */
    (void)bsp_display_brightness_set(0);
    vTaskDelay(pdMS_TO_TICKS(30));      /* 等占空比真的落到 0 再复位 */
    esp_restart();
}

static esp_err_t upload_post(httpd_req_t *req)
{
    if (s_state == OTA_SRV_UPLOAD || s_state == OTA_SRV_VERIFY || s_state == OTA_SRV_DONE) {
        return reply_msg(req, "409 Conflict", "已有一次升级在进行");
    }
    if (req->content_len == 0) {
        return reply_msg(req, "400 Bad Request", "没有收到固件数据");
    }
    if (req->content_len > OTA_MAX_BYTES) {
        ESP_LOGW(TAG, "固件太大：%u 字节 > 槽容量 %u", (unsigned)req->content_len,
                 (unsigned)OTA_MAX_BYTES);
        return reply_msg(req, "413 Payload Too Large", "固件超过 3 MB，装不进 OTA 分区");
    }

    /* 接收缓冲按需申请（internal，DMA 可用）。拿不到就别开始，免得写到一半失败。 */
    size_t   buf_cap = 0;
    uint8_t *buf     = ota_buf(&buf_cap);
    if (buf == NULL) {
        return reply_msg(req, "500 Internal Server Error", "内存不足，无法接收固件");
    }

    /* 写"当前没在跑"的那个槽。只有一个槽或分区表不对时返回 NULL。 */
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (part == NULL) {
        ESP_LOGE(TAG, "没有可写的 OTA 分区（分区表里得有 ota_0 / ota_1）");
        s_error = OTA_SRV_ERR_NO_PART;
        s_state = OTA_SRV_FAIL;
        return reply_msg(req, "500 Internal Server Error", "没有可用的 OTA 分区");
    }

    ESP_LOGI(TAG, "开始接收固件：%u 字节 → %s (0x%08" PRIx32 ")",
             (unsigned)req->content_len, part->label, part->address);

    /* 先把状态切到"接收中"，再去 begin。
     *
     * esp_ota_begin 会擦除与镜像等长的区域（1.6 MB 约 3 秒），这段全是 flash
     * 擦除操作，屏幕本来就会发花。若状态还停在 WAIT（"等待手机连接…"），
     * 用户看到的就是"屏在闪、界面毫无反应"，很像卡死；切到 UPLOAD 之后
     * 至少进度条和状态行是"正在接收固件…"，能对上。 */
    s_prog  = 0;
    s_error = OTA_SRV_ERR_NONE;
    s_state = OTA_SRV_UPLOAD;

    /* 立刻熄屏，不等 UI 那个 400 ms 的轮询：紧接着的 esp_ota_begin 要擦
     * 1.6 MB（约 3 秒），这 3 秒的持续花屏最扎眼（见 OTA_BUF_SIZE 的注释）。
     * 失败的几条路径由 UI 在状态变 FAIL 时恢复背光（见 ui_app.c 的 OTA 刷新段），
     * 成功则一直黑到重启，新固件画完首帧自己点亮。 */
    (void)bsp_display_brightness_set(0);

    esp_ota_handle_t otah = 0;
    esp_err_t err      = ESP_OK;
    bool     begun     = false;      /* esp_ota_begin 是否已经调过 */
    int      remaining = (int)req->content_len;
    const int total    = (int)req->content_len;
    int      last_pct  = -1;
    int      timeouts  = 0;
    size_t   fill      = 0;          /* buf 里已经攒了多少字节 */

    while (remaining > 0 || fill > 0) {
        /* 攒满缓冲或收完了才落盘：httpd_req_recv 一次只给 1~2 KB
         * （TCP MSS），每收一小段就 esp_ota_write 一次的话，1.6 MB 会变成
         * 上千次 flash 操作，屏幕在整个上传过程里持续抽 —— 详见 OTA_BUF_SIZE。 */
        if (fill < buf_cap && remaining > 0) {
            size_t room = buf_cap - fill;
            int    want = ((size_t)remaining < room) ? remaining : (int)room;
            int    got  = httpd_req_recv(req, (char *)buf + fill, want);

            if (got == HTTPD_SOCK_ERR_TIMEOUT) {
                /* 手机切后台或信号抖动：给几次机会，别立刻把半截镜像留在槽里 */
                if (++timeouts > OTA_RECV_RETRY) {
                    ESP_LOGW(TAG, "接收超时 %d 次，放弃", OTA_RECV_RETRY);
                    if (begun) {
                        esp_ota_abort(otah);
                    }
                    s_error = OTA_SRV_ERR_WRITE;
                    s_state = OTA_SRV_FAIL;
                    return reply_msg(req, "500 Internal Server Error", "上传超时，请重试");
                }
                continue;
            }
            if (got <= 0) {
                ESP_LOGW(TAG, "接收中断（已收 %d / %d）", total - remaining, total);
                if (begun) {
                    esp_ota_abort(otah);
                }
                s_error = OTA_SRV_ERR_WRITE;
                s_state = OTA_SRV_FAIL;
                return reply_msg(req, "500 Internal Server Error", "上传中断，请重试");
            }
            timeouts   = 0;
            fill      += (size_t)got;
            remaining -= got;
            continue;
        }

        /* 第一次落盘前才 begin，并且先看一眼镜像头。
         *
         * esp_ota_begin 按镜像长度擦除整块区域；为一个 .jpg、一个 .fwp
         * 或分区表 bin 白擦 3 秒不值得，而且这类错误原本要等 esp_ota_end
         * 才报 —— 用户得先把 1.6 MB 传完。ESP 镜像头首字节恒为 0xE9
         * （分区表是 0xAA 0x50），一眼就能分开。 */
        if (!begun) {
            if (fill == 0 || buf[0] != OTA_IMG_MAGIC) {
                ESP_LOGW(TAG, "不是 ESP 镜像：首字节 0x%02X", fill ? buf[0] : 0);
                s_error = OTA_SRV_ERR_IMAGE;
                s_state = OTA_SRV_FAIL;
                return reply_msg(req, "400 Bad Request",
                                 "这不是固件文件（应以 0xE9 开头），请选择 .bin");
            }
            /* 顺手把镜像里的版本读到日志里。手机端选文件时已经弹过
             * "同版本 / 旧版本"的确认，这里是为了 curl 之类绕过网页的
             * 上传也能在串口里追溯 —— 只打印，不拦截：强制重刷同版本
             * 或主动降级都是合法操作，网页那边让用户确认过了。
             *
             * 偏移 32 起是 esp_app_desc_t（镜像头 24 + 段头 8），
             * magic 0xABCD5432 在 +0，version 在 +16。首次 recv 一般
             * 就是 1 KB 以上，fill 不足 96 时跳过，不影响主流程。 */
            if (fill >= 96) {
                uint32_t magic = 0;
                memcpy(&magic, buf + 32, sizeof(magic));
                if (magic == 0xABCD5432u) {
                    char up_ver[33];
                    memcpy(up_ver, buf + 32 + 16, 32);
                    up_ver[32] = '\0';
                    if (strcmp(up_ver, APP_VERSION) == 0) {
                        ESP_LOGW(TAG, "上传镜像版本 %s（与本机相同，重刷）", up_ver);
                    } else {
                        ESP_LOGI(TAG, "上传镜像版本 %s（本机 %s）", up_ver, APP_VERSION);
                    }
                }
            }
            err = esp_ota_begin(part, req->content_len, &otah);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "esp_ota_begin 失败：%s", esp_err_to_name(err));
                s_error = OTA_SRV_ERR_BEGIN;
                s_state = OTA_SRV_FAIL;
                return reply_msg(req, "500 Internal Server Error", "无法打开 OTA 分区");
            }
            begun = true;
        }

        err = esp_ota_write(otah, buf, fill);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write 失败：%s（剩余 %d 字节）",
                     esp_err_to_name(err), remaining);
            esp_ota_abort(otah);
            s_error = OTA_SRV_ERR_WRITE;
            s_state = OTA_SRV_FAIL;
            return reply_msg(req, "500 Internal Server Error", "写入 flash 失败");
        }
        fill = 0;

        int pct = (int)(((int64_t)(total - remaining) * 100) / total);
        if (pct != last_pct) {
            last_pct = pct;
            s_prog   = pct;
        }
    }

    /* esp_ota_end 做的是完整镜像校验（esp_image_verify，VERIFY 模式）：
     *   - 镜像头 magic = 0xE9、段数、SPI 模式/容量；
     *   - 芯片型号与最小晶圆版本（bootloader_common_check_chip_validity）——
     *     拿别的型号的固件来会在这里被拒；
     *   - 每个段的地址/长度合法性，以及整镜像的校验和（checksum 字节）；
     *   - 镜像尾部附带的 SHA-256（hash_appended）。
     * 所以截断的、改坏的、别的芯片的 bin 都过不去。
     * 但它**不**比对 project name，也不验签名（本工程没开 Secure Boot），
     * 结构合法但内容不对的镜像只能靠首次启动失败后的回滚兜住。 */
    s_state = OTA_SRV_VERIFY;
    err = esp_ota_end(otah);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "镜像校验失败：%s", esp_err_to_name(err));
        s_error = OTA_SRV_ERR_IMAGE;
        s_state = OTA_SRV_FAIL;
        if (err == ESP_ERR_OTA_VALIDATE_FAILED) {
            return reply_msg(req, "400 Bad Request", "固件校验失败：不是本机的固件或被截断");
        }
        return reply_msg(req, "500 Internal Server Error", "固件校验失败");
    }

    err = esp_ota_set_boot_partition(part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "切换启动分区失败：%s", esp_err_to_name(err));
        s_error = OTA_SRV_ERR_IMAGE;
        s_state = OTA_SRV_FAIL;
        return reply_msg(req, "500 Internal Server Error", "无法切换启动分区");
    }

    s_prog  = 100;
    s_state = OTA_SRV_DONE;
    ESP_LOGI(TAG, "升级成功：下次从 %s 启动，%d ms 后重启", part->label, OTA_REBOOT_MS);

    /* 先把响应发出去，再重启 —— 否则浏览器只会看到连接被重置，
     * 用户不知道到底成没成功。 */
    esp_err_t resp = reply_msg(req, "200 OK", "OK");

    BaseType_t ok = xTaskCreate(ota_reboot_task, "ota_reboot", 2048, NULL, 5, NULL);
    if (ok != pdPASS) {
        /* 起不了任务就直接重启，总不能升级完还停在旧固件上 */
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    }

    return resp;
}

static const httpd_uri_t URI_INDEX = {
    .uri     = "/",
    .method  = HTTP_GET,
    .handler = index_get,
};

static const httpd_uri_t URI_UPLOAD = {
    .uri     = "/upload",
    .method  = HTTP_POST,
    .handler = upload_post,
};

/* 兜底：任何其它 URI 都带去升级页（captive portal）。HTTP_ANY 是有意的 ——
 * 探测请求什么方法都可能有。必须最后注册；通配匹配靠 config.uri_match_fn，
 * 默认的 uri_match_simple 只做 strcmp，不认"斜杠 + 星号"这种模板。 */
static const httpd_uri_t URI_CAPTIVE = {
    .uri     = "/*",
    .method  = HTTP_ANY,
    .handler = captive_redirect,
};

/* ---------------- DNS 劫持 ----------------
 *
 * 只做 DHCP option 114 不够：手机做连通性探测时是先解析域名的
 * （connectivitycheck.gstatic.com / captive.apple.com / www.msftconnecttest.com），
 * 解析失败就直接判定"没有网络"，连 HTTP 请求都不会发出来，自然也看不到
 * 我们返回的 302。所以这里起一个 53 端口的迷你 DNS：所有 A 查询一律答
 * 192.168.4.1，其余查询（AAAA 等）答"没有记录"。
 *
 * 只在升级页打开期间运行；关热点时跟着停。
 */
#define OTA_DNS_PORT     53
#define OTA_DNS_TTL_SEC  60

static volatile bool s_dns_run  = false;
static int           s_dns_sock = -1;
static uint32_t      s_dns_ip   = 0;      /* 热点地址，网络字节序 */

static void dns_task(void *arg)
{
    (void)arg;

    uint8_t  pkt[512];
    uint8_t  resp[512];
    struct sockaddr_in from;
    socklen_t          flen;

    while (s_dns_run) {
        flen = sizeof(from);
        int n = recvfrom(s_dns_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);
        if (n < 13) {
            continue;                   /* 超时（<0）或不是查询包 */
        }
        if ((pkt[2] & 0x80) != 0) {
            continue;                   /* QR=1：别人回的应答，不理 */
        }

        /* 跳过 QNAME：一串「长度字节 + 标签」，以 0 结尾（压缩指针极少见） */
        int i = 12;
        bool name_done = false;
        while (i < n) {
            uint8_t l = pkt[i];
            if (l == 0) {
                i++;
                name_done = true;
                break;
            }
            if ((l & 0xC0) == 0xC0) {
                i += 2;
                name_done = true;
                break;
            }
            i += l + 1;
        }
        if (!name_done || i + 4 > n) {
            continue;                   /* 没有完整的 QTYPE/QCLASS */
        }

        const uint16_t qtype = (uint16_t)((pkt[i] << 8) | pkt[i + 1]);
        const int      qlen  = i + 4 - 12;   /* 问题段总长（含 QTYPE/QCLASS） */

        memcpy(resp, pkt, (size_t)(12 + qlen));
        resp[2]  = 0x85;                /* QR=1 AA=1 RD=1（权威应答） */
        resp[3]  = 0x80;                /* RA=1 RCODE=0（没有错误） */
        resp[6]  = 0;
        resp[7]  = (qtype == 1) ? 1 : 0;/* ANCOUNT */
        resp[8]  = 0;
        resp[9]  = 0;
        resp[10] = 0;
        resp[11] = 0;                   /* 不附加任何记录 */

        int len = 12 + qlen;
        if (qtype == 1) {               /* A 查询：指回问题里的域名 + 热点地址 */
            resp[len++] = 0xC0;
            resp[len++] = 0x0C;
            resp[len++] = 0x00;         /* TYPE = A */
            resp[len++] = 0x01;
            resp[len++] = 0x00;         /* CLASS = IN */
            resp[len++] = 0x01;
            resp[len++] = 0x00;         /* TTL */
            resp[len++] = 0x00;
            resp[len++] = 0x00;
            resp[len++] = OTA_DNS_TTL_SEC;
            resp[len++] = 0x00;         /* RDLENGTH = 4 */
            resp[len++] = 0x04;
            memcpy(&resp[len], &s_dns_ip, 4);
            len += 4;
        }

        (void)sendto(s_dns_sock, resp, (size_t)len, 0, (struct sockaddr *)&from, flen);
    }

    if (s_dns_sock >= 0) {
        close(s_dns_sock);
        s_dns_sock = -1;
    }
    ESP_LOGI(TAG, "DNS 劫持已停止");
    vTaskDelete(NULL);
}

static esp_err_t dns_start(void)
{
    if (s_dns_run) {
        return ESP_OK;
    }

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        ESP_LOGW(TAG, "DNS socket 创建失败（errno %d）", errno);
        return ESP_FAIL;
    }

    /* 关掉再开（快速进出关于页）时端口可能还被上一个任务占着 */
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    /* 0.5 s 超时：让 recvfrom 周期性回到循环顶部检查 s_dns_run，
     * 停止时最多晚 0.5 s 退出，不需要跨任务 close 打断阻塞。 */
    struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr = { 0 };
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(OTA_DNS_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "DNS 绑定 %d 端口失败（errno %d）", OTA_DNS_PORT, errno);
        close(fd);
        return ESP_FAIL;
    }

    s_dns_ip   = inet_addr(net_wifi_ap_ip());
    s_dns_sock = fd;
    s_dns_run  = true;

    if (xTaskCreate(dns_task, "ota_dns", 3072, NULL, 4, NULL) != pdPASS) {
        s_dns_run = false;
        close(fd);
        s_dns_sock = -1;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "DNS 劫持已启动：所有 A 记录 → %s", net_wifi_ap_ip());
    return ESP_OK;
}

static void dns_stop(void)
{
    s_dns_run = false;      /* 任务在 0.5 s 内自己收尾并 close */
}

/* ---------------- 启动 / 停止 ---------------- */

/* 幂等拆除：网页服务 / DNS / 热点各自判空，重复调用无害。
 * UI 线程和启动任务都可能走到这里（谁最后拿着"拆除权"谁调），所以必须幂等。 */
static void ota_teardown(void)
{
    if (s_httpd != NULL) {
        httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    dns_stop();
    net_wifi_ap_stop();
    s_prog = 0;
    /* 不动 s_error：调用方可能刚设好失败原因（比如 httpd 起不来），
     * 在这里清掉的话界面就只剩一句"升级失败"，看不出到底哪一步坏了。 */
}

static void ota_boot_task(void *arg)
{
    (void)arg;
    s_boot_alive = true;

    esp_err_t err = net_wifi_ap_start(s_ssid, OTA_AP_PASS);

    /* 先看"还要不要开"，再处理错误：等 C6 握手的这几秒里用户很可能已经
     * 退回设置页了，此时 stop() 只置了 s_want_on、没敢硬拆。热点既然
     * 已经起来了，就得由这里收掉，否则就成了"一直开着"。 */
    if (!s_want_on) {
        if (err == ESP_OK) {
            ota_teardown();
        }
        s_state      = OTA_SRV_IDLE;
        s_boot_alive = false;
        ESP_LOGI(TAG, "启动过程中已离开关于页，热点随即关闭");
        vTaskDelete(NULL);
        return;
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "升级热点启动失败：%s", esp_err_to_name(err));
        s_error      = OTA_SRV_ERR_AP;
        s_state      = OTA_SRV_FAIL;
        s_boot_alive = false;
        vTaskDelete(NULL);
        return;
    }
    snprintf(s_url, sizeof(s_url), "%.15s", net_wifi_ap_ip());

    /* 告诉 DHCP 客户端"这个网段有强制门户"。手机拿到 option 114 就会在
     * 连上热点后直接弹登录页，不用等它自己探测失败。设失败不影响升级主流程。 */
    esp_netif_t *ap = net_wifi_ap_netif();
    if (ap != NULL) {
        snprintf(s_captive_uri, sizeof(s_captive_uri), "http://%s/", s_url);
        esp_err_t e = esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET,
                                             ESP_NETIF_CAPTIVEPORTAL_URI,
                                             s_captive_uri, strlen(s_captive_uri));
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "DHCP option 114 设置失败：%s（靠 DNS 劫持兜底）",
                     esp_err_to_name(e));
        }
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_open_sockets  = 2;          /* 一个手机够用，少占一个 socket */
    cfg.lru_purge_enable  = true;       /* 手机反复重连时不至于耗尽句柄 */
    cfg.max_uri_handlers  = 4;
    cfg.stack_size        = 8192;       /* 上传循环 + printf，默认 4 KB 偏紧 */
    cfg.recv_wait_timeout = 30;         /* 上传 1.5 MB 要几十秒，别用默认 5 s */
    cfg.send_wait_timeout = 30;
    /* 让上面那条通配路由生效。默认的 uri_match_simple 只做 strcmp，
     * 不认"斜杠 + 星号"的模板写法。 */
    cfg.uri_match_fn      = httpd_uri_match_wildcard;

    err = httpd_start(&s_httpd, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务启动失败：%s", esp_err_to_name(err));
        s_httpd = NULL;
        s_error = OTA_SRV_ERR_HTTP;
        s_state = OTA_SRV_FAIL;
        ota_teardown();                  /* 热点已经起来了，一起收掉 */
        s_boot_alive = false;
        vTaskDelete(NULL);
        return;
    }

    httpd_register_uri_handler(s_httpd, &URI_INDEX);
    httpd_register_uri_handler(s_httpd, &URI_UPLOAD);
    httpd_register_uri_handler(s_httpd, &URI_CAPTIVE);   /* 必须最后注册 */

    /* DNS 起不来只是少了个"自动弹窗"，手动开浏览器照样能用，所以不判失败 */
    (void)dns_start();

    /* 先放开"启动中"这个锁，再看意愿：这样 stop() 无论在我们前面还是后面
     * 跑，都一定有一方负责拆除（两方都拆也无害，teardown 是幂等的）。 */
    s_boot_alive = false;
    if (!s_want_on) {
        ota_teardown();
        s_state = OTA_SRV_IDLE;
        ESP_LOGI(TAG, "启动过程中已离开关于页，热点随即关闭");
        vTaskDelete(NULL);
        return;
    }

    s_state = OTA_SRV_WAIT;
    ESP_LOGI(TAG, "升级页就绪：连热点 \"%s\"（密码 %s）→ 浏览器打开 http://%s",
             s_ssid, OTA_AP_PASS, s_url);
    vTaskDelete(NULL);
}

esp_err_t ota_server_start(void)
{
    /* 已经开着、或者启动任务还在跑：只表达"要开着"的意愿。
     * 注意条件里必须带上 s_boot_alive —— 进出太快时 state 可能已被 stop()
     * 清成 IDLE，但任务还在跑，这时候再建一个会和新任务抢同一个 AP。 */
    if (s_state != OTA_SRV_IDLE || s_boot_alive) {
        s_want_on = true;
        return ESP_OK;
    }

    /* 热点名带 MAC 后两字节：同一现场多台工具时不会撞名 */
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        (void)esp_read_mac(mac, ESP_MAC_BASE);
    }
    snprintf(s_ssid, sizeof(s_ssid), OTA_AP_SSID_FMT, mac[4], mac[5]);

    s_error   = OTA_SRV_ERR_NONE;
    s_prog    = 0;
    s_want_on = true;
    s_state   = OTA_SRV_STARTING;

    /* 起热点要等 C6 的 SDIO 握手（最坏几秒），不能放在 LVGL 任务里 */
    if (xTaskCreate(ota_boot_task, "ota_boot", 4096, NULL, 5, NULL) != pdPASS) {
        s_state   = OTA_SRV_IDLE;
        s_want_on = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void ota_server_stop(void)
{
    /* 顺序很重要：先撤意愿，再判断要不要动手拆。
     * 启动任务在阻塞中时只置标志，让它自己在下一个检查点收尾。 */
    s_want_on = false;

    if (s_state == OTA_SRV_IDLE) {
        return;
    }
    /* 正在写 flash 时不能拆：httpd_stop 会掐掉上传任务，
     * 留一个半截镜像在槽里（下次开机会被 rollback 挡住，但没必要冒这个险）。 */
    if (s_state == OTA_SRV_UPLOAD || s_state == OTA_SRV_VERIFY) {
        s_want_on = true;                /* 恢复意愿，免得传完后被自己误关 */
        ESP_LOGW(TAG, "升级进行中，忽略关闭请求");
        return;
    }
    if (s_boot_alive) {
        /* 还在起热点：从 UI 线程硬拆会和任务抢 AP，交给任务自己收 */
        ESP_LOGI(TAG, "热点正在启动，退出后由启动任务自行关闭");
        return;
    }

    /* 网页服务 → DNS → 热点，逆着启动顺序拆；三步都判空，可重复调用 */
    ota_teardown();

    s_state = OTA_SRV_IDLE;
    s_error = OTA_SRV_ERR_NONE;
    ESP_LOGI(TAG, "升级页已关闭，热点已停");
}

bool ota_server_running(void)
{
    return s_state != OTA_SRV_IDLE;
}

ota_srv_state_t ota_server_state(void)
{
    return s_state;
}

ota_srv_err_t ota_server_error(void)
{
    return s_error;
}

int ota_server_progress(void)
{
    return s_prog;
}

const char *ota_server_ssid(void)
{
    return s_ssid;
}

const char *ota_server_pass(void)
{
    return OTA_AP_PASS;
}

const char *ota_server_url(void)
{
    return s_url;
}
