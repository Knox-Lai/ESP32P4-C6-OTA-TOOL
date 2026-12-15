# ESP32-P4 Ethernet OTA 工具 —— 固件工程

**版本 v1.0.2**（唯一来源：`main/app_info.h` 的 `APP_VERSION`，界面关于页、设备网页、
产物文件名三处都从这里派生）

一台带 1024×600 MIPI 屏的掌上工具：网口做 DHCP Server，自动发现同链路上的
colorscaping 灯具，按芯片（IOTM / SCM / DMX / ELV / PANEL）从 TF 卡挑包、
逐个 Basic OTA 下发，并用**回读版本**确认真升级成功了才报成功。

v1.0.2 已实现：

| 能力 | 入口 |
|---|---|
| 设备自动发现（mDNS + `POST /device` + DHCP 租约兜底） | 主页设备计数 / 设备页 |
| 五颗芯片版本读取（`/device`、`/fixture action 3`、`/dmx action 6`） | 设备详情页 |
| TF 卡三层固件库 `firmware/<product>/<module>/*.bin` 扫描与挑包 | 升级页 |
| 进页面询问"拉取线上最新固件 / 使用本地固件"（离线也能升） | 升级页弹窗 |
| 运行版本 / 卡上版本 / 线上目标三方比对 → 五模块自动计划队列 | 升级页五行队列 · 串口 `plan` |
| 卡上缺件按需补下（.tmp + MD5 + rename，只下本机缺的那几颗） | 升级页「下载固件」 |
| 按 `PANEL → ELV → DMX → SCM → IOTM` 自动执行 + 整轮回读确认 | 升级页「这台」 |
| 多设备批量升级：每台一个队列，单路 POST，一台等重启时先发下一台 | 升级页「全部 N 台」· 串口 `plan all` |
| 失败隔离：单台失败只暂停该台，其余继续；取消后重跑即恢复 | 升级页「取消」· `plan stop` |
| 串口命令行（`dev` / `status` / `fwcat` / `fwsync` / `fwget` / `plan` / `dns`） | UART 调试口 |
| 本机自升级（网页上传 .bin，A/B 双槽） | 设置 → 关于 → 固件升级 |

## 目录

```
firmware/
├── CMakeLists.txt            # 含 MINIMAL_BUILD ON；APP_VERSION → PROJECT_VER → 产物名
├── sdkconfig.defaults
├── partitions_p4.csv         # 自定义分区表：偏移 0x10000，app 3MB + storage 11MB
├── build.bat                 # 双击/命令行入口（绕过 PowerShell 执行策略）
├── build.ps1                 # 实际干活的脚本（激活环境 + 编译，可选 -Flash/-Port）
├── tools/test_fw_base/       # 宿主回归：不烧板子直接跑固件库/清单/挑包逻辑
└── main/
    ├── CMakeLists.txt
    ├── idf_component.yml     # espressif/ip101（PHY 驱动）+ lvgl + esp-tls
    ├── app_config.h          # 所有可调参数：引脚 / 网段 / 地址池 / 发现周期 / 超时
    ├── app_info.h            # 工具名 + APP_VERSION（唯一版本出处）
    │
    ├── net_eth.c/.h          # EMAC + IP101 + esp_netif 装配（静态 192.168.31.1）
    ├── net_dhcps.c/.h        # DHCP Server + 启动自检 + 租约日志
    ├── net_wifi.c/.h         # C6 侧 WiFi STA（只做外网出口，供清单/固件下载）
    │
    ├── dev_table.c/.h        # 设备表（16 槽）+ 身份/模块版本字段
    ├── dev_rest.c/.h         # REST 发现：mDNS + POST /device + controller 模组版本
    ├── dev_model.c/.h        # 型号显示名归一
    ├── dev_discovery.c/.h    # 私有 UDP 发现（默认关闭，仅自家从机/模拟器）
    │
    ├── bsp_sdcard.c/.h       # TF 卡挂载 + 3 s 心跳（拔卡后界面不再显示旧容量）
    ├── bsp_display.c/.h      # MIPI 屏 + GT911 触摸
    │
    ├── fw_store.c/.h         # 固件库：三层目录扫描、命名解析、快照
    ├── fw_store_pick.c       # 挑包评分、模块别名归一（ctrl_panel == panel）
    ├── fw_manifest.c/.h      # manifest.json 解析、版本串比较、link 拼 URL
    ├── fw_catalog.c/.h       # 清单 × 本地文件对账（哪些待下载、线上最新版本）
    ├── fw_sync.c/.h          # 清单拉取（gzip + tinfl 流式解压）
    ├── fw_dl.c/.h            # 固件下载：独立任务 + .tmp + MD5 + rename
    ├── fw_md5.c/.h           # MD5（下载校验用）
    │
    ├── fw_ota.c/.h           # 单台 Basic OTA：ota-stream 推送 + result 解析
    ├── fw_batch.c/.h         # 批量编排：状态机 + 回读确认（verify_devices）
    ├── ota_server.c/.h       # 本机网页（上传自升级 / 状态页）
    ├── ota_frame.c/.h        # 私有通道帧格式（12B 头 + CRC32），默认关闭
    ├── ota_shell.c/.h        # 串口命令行
    │
    ├── ui_app.c/.h           # LVGL 全部界面（主页/设备/升级/设置/关于）
    ├── i18n.c/.h             # 中英文案表（屏幕文本一律走 i18n_t()）
    ├── fonts/                # 预生成字库 ui_font_zh_16/22/30、en_14/34
    └── app_main.c            # 启动顺序编排 + 周期状态自检
```

PC 侧配套（**在上级目录，不在本仓库内**）：
- `../tools/fontgen/gen_fonts.py` —— 从 `i18n.c` 自动提取字符集重生成字库
- `../tools/cs_sim.py` —— colorscaping 设备模拟器（WAC REST：`/device` `/fixture` `/ota`）
- `../tools/build/_chk.py` —— 单文件编译校验（用 `compile_commands.json` 的真实命令）

> 字体源 ttf（`design/PingFangSC-main`、`design/MIsans`，共 170 MB）不入库，
> 只有重跑 `gen_fonts.py` 才需要。预生成的字库 `main/fonts/*.c` 已入库，正常构建不需要它们。

## 编译与烧写

**这台机器装了 3 套 IDF，必须先激活对的那一套**（否则会报 `xtensa-esp32-elf-gcc was not found`，详见下节）：

| 用途 | 路径 |
|---|---|
| **本工程使用** | IDF `D:\esp\.espressif\v6.1\esp-idf` |
| 配套工具链 | `C:\Espressif\tools`（`riscv32-esp-elf\esp-15.2.0_20251204`） |
| 配套 Python | `C:\Espressif\tools\python\v6.1\venv` |
| 环境激活脚本 | `C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1` |

推荐直接用工程自带脚本（自动激活环境、只在目标不对时才 set-target）：

```powershell
cd E:\ESP32P4\ESP32P4-colorscaping\firmware
.\build.bat                 # 只编译（务必用 .bat，见下）
.\build.bat -Flash          # 编译 + 烧写 + 串口监视 (COM69)
.\build.bat -Flash -Port COM12
```

> **为什么用 `build.bat` 而不是直接 `.\build.ps1`**：本机 PowerShell 执行策略是 Restricted，
> 直接跑 `.ps1` 会报 “禁止运行脚本”，连 IDF 激活脚本都 dot-source 不了。
> `.bat` 用 `-ExecutionPolicy Bypass` 启动 PowerShell，不改系统策略。

手工等价命令：

```powershell
. "C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1"   # 注意前面的点，必须 dot-source
cd E:\ESP32P4\ESP32P4-colorscaping\firmware
idf.py set-target esp32p4   # 已有正确 sdkconfig 时可跳过；会清空 sdkconfig 与 build
idf.py build
idf.py -p COM69 flash monitor
```

> 不要用 `D:\esp\v6.0.2\esp-idf\export.bat`：环境变量里的 `IDF_PATH`/`IDF_TOOLS_PATH`
> 是旧的（指向 v6.0.2 + `D:\Espressif`），会让 v6.1 去配一个 6.0 的 python env。

首次构建会从组件仓库拉取 `espressif/ip101`（IP101 PHY 驱动自 IDF v6.0 起已移出 IDF 主仓库），已拉过一次，`dependencies.lock` 里锁的是 `ip101 1.1.0` + `idf 6.1.0`。

需要 IDF **v6.1.0**（与开发板自带示例一致；`esp_eth_mac_new_esp32()` / `esp_eth_phy_new_ip101()` 在 v6.x 下可用）。

### 为什么报 `xtensa-esp32-elf-gcc was not found`

ESP32-P4 是 **RISC-V**，编译器是 `riscv32-esp-elf-gcc`；报 xtensa 说明构建系统当时把目标当成了默认的 `esp32`。
该文案来自 VS Code 的 ESP-IDF 插件（v2.3.0，`IdfToolNotFound`），它的工具名是按目标名拼的：

```js
case "esp32": case "esp32s2": case "esp32s3": return `xtensa-${target}-elf-gcc`;
default:                                     return `riscv32-esp-elf-gcc`;
```

触发条件是**插件的工作区根目录里读不到 `sdkconfig`**（当时工作区是 `ESP32P4-colorscaping/`，而 `sdkconfig` 在 `firmware/` 下），目标回落成 `esp32`。
**解决：把 `firmware/` 单独作为文件夹打开**（或用上面脚本从命令行编），不要用上层目录当工作区。

### 两个真正卡住构建的坑（都已修）

**坑 1：分区表偏移 0x8000 装不下 P4 的 bootloader。**

这是最初编译失败的真实原因，报错发生在 bootloader 打包阶段、`sections.ld` 之后：

```
Error: Bootloader binary size 0x6140 bytes is too large for partition table offset 0x8000.
Bootloader binary can be maximum 0x6000 (24576) bytes unless the partition table offset
is increased in the Partition Table section of the project configuration menu.
```

P4 的 bootloader 实测 **0x6140 = 24896 字节**，而 0x8000 偏移只给它留 0x6000 = 24576 字节，**超 320 字节**。
开发板自带 `ethernet` 示例里 `CONFIG_PARTITION_TABLE_OFFSET=0x10000` 就是为了这个，不是随手填的。

修正后同一项检查变成（实测输出）：

```
Bootloader binary size 0x6140 bytes. 0x7ec0 bytes (57%) free.
```

**坑 2：没开 MINIMAL_BUILD，整个 IDF 都编进镜像。**

IDF 默认编译**全部组件**（wifi / bt / openthread / lvgl…），ninja 任务 747 个，构建 4 分钟以上，
镜像体积也会被撑到 MB 级。demo 工程顶层 CMakeLists 有一行我们漏了：

```cmake
idf_build_set_property(MINIMAL_BUILD ON)
```

加上后只编 main 及其依赖，任务数降到 185 个，镜像 **0x5b080 = 364 KB**。

### 当前分区布局（`partitions_p4.csv`，偏移 0x10000）

| 分区 | 偏移 | 大小 | 用途 |
|---|---|---|---|
| （分区表） | 0x10000 | 4K | 占用 0x10000~0x11000 |
| nvs | 0x11000 | 24K | 参数存储（界面语言、WiFi 凭据） |
| otadata | 0x17000 | 8K | 两个 OTA 槽的选择记录（IDF 固定 8K） |
| phy_init | 0x19000 | 4K | 射频校准数据 |
| ota_0 | 0x20000 | 3M | 应用 A（原来的 factory 位置，镜像 1.6 MB 左右） |
| ota_1 | 0x320000 | 3M | 应用 B（本机 OTA 写到"当前没在跑"的那个） |
| storage | 0x620000 | 8M | 内部固件仓库（FAT + 磨损均衡，存导入的待升级 `.bin`） |

`main` 组件依赖变化（新增 `esp_http_server` / `app_update`）后 `idf.py build` 会自动重新 configure，
不需要 `fullclean`。

> 早期那个 `partitions.csv`（0x8000 布局）已作废，不要再用；`sdkconfig` 指向的是 `partitions_p4.csv`。

#### 换过这张表之后怎么烧

分区表从「factory + storage」变成「ota_0 + ota_1」是**一次性**的破坏性变更，第一次务必全擦：

```bat
idf.py erase-flash
idf.py flash monitor
```

之后日常重新烧录（`idf.py flash`）有两个坑：

1. **otadata 不会被重置**。如果设备上一次本机 OTA 写的是 `ota_1`，你在 USB 上把新固件烧进
   `ota_0`，bootloader 仍然从 `ota_1` 启动 —— 看起来像"烧了没生效"。要烧回 A 槽就顺带擦掉
   otadata：`esptool.py erase_region 0x17000 0x2000`，或者干脆 `idf.py erase-flash`。
2. `idf.py flash` 烧的是分区表里**第一个 app 分区**（现在是 `ota_0`），这一点和以前烧 factory 时
   地址相同（0x20000），不用改参数。

#### ⚠ `erase-flash` 擦不掉 C6：WiFi 凭据在另一片 flash 上

P4 本身没有射频，WiFi 由板载 ESP32-C6 通过 SDIO（esp_hosted）提供，
**两颗芯片各挂一片独立 flash**。`idf.py erase-flash` 只擦 P4 那片 16 MB
（nvs 在 0x11000），C6 里那份 STA 配置原样留着。

而 `esp_wifi_init()` 会把 `nvs_enable = 1` 一起下发给 C6
（`WIFI_INIT_CONFIG_DEFAULT()` 里就是 `CONFIG_ESP_WIFI_NVS_ENABLED=y`），
C6 于是在 init 时把自己 NVS 里那条配置读回驱动，`WIFI_EVENT_STA_START` 一到
就自动关联 —— 现象就是「P4 全擦了、固件也是新编的，开机照样连上以前的 WiFi，
界面还有 IP 和 RSSI」，而 host 侧 `s_have_cfg` 一直是 false、从未下发过凭据。

`main/net_wifi.c` 的处理：

| 场景 | 行为 |
|---|---|
| 开机时本机无凭据（`!s_have_cfg`） | `clear_peer_cfg()`：`esp_wifi_restore()` 经 RPC 落到 C6 的 `req_wifi_restore()` 清掉对端配置；失败则下发占位 SSID（`\001__net_wifi_unset__`）并**落盘**覆盖 |
| 用户点「忘记网络」 | 清本机 NVS 之外，`peer_cfg_forget_live()` 同时清对端，否则下次开机又被带回去 |

对应日志：

```
I wifi: 本机无凭据，已清空对端（C6）保存的 WiFi 配置
W wifi: 清空对端 WiFi 配置失败：ESP_ERR_NOT_SUPPORTED，改用占位配置覆盖
```

C6 上跑的是 esp_hosted 2.3.2 的 slave 固件（host 侧组件 3.0.10，版本不匹配），
老版本未必实现 restore 这条 RPC，所以两条路都留着。占位配置会写进 C6 的 NVS，
把旧凭据覆盖掉，之后开机它连的是一个不存在的开放网络（NO_AP_FOUND），
不会再去碰真 AP。


## 本机 OTA（设置 → 关于 → 固件升级）

工具可以给自己刷机，不需要连 USB：

1. 屏幕进入 **设置 → 关于**（整张卡片可点），热点随之开启；
2. 手机连 `WAC_OTA_TOOL_XXXX`，密码 `12345678`；
3. **正常情况下手机会自己弹出升级页**（见下面的强制门户）；没弹就浏览器手动打开
   `http://192.168.4.1`；
4. 页面右上角可切中英文，选 `.bin`，点「Upload and install / 上传并升级」；
   选中后虚线框会变成实线框，里面直接显示**文件名 + 大小**，再点一次可换文件；
   **文件名必须是 `<工程名>_v<主>.<次>.<修订>.bin`**（如 `esp32p4_otatool_v1.0.2.bin`），
   不合规会弹窗说明并清空选择，按钮保持禁用；
   选中的固件**版本与当前相同或更旧**时会再弹一次确认框（可取消，也可「仍要升级」，
   继续后框体变橙色并标注版本差）；
   超过 3 MB 或不是 `.bin` 时标红并禁用按钮；
5. 页面显示上传进度，设备校验镜像后自动重启（约 10 s）。
   **上传一开始设备屏幕就会主动熄灭**，属正常现象（原因见下表「熄屏」一行）；
   升级失败或取消会立刻恢复，成功则一直黑到新固件画出首帧。

实现要点：

| 环节 | 做法 |
|---|---|
| 热点 | `net_wifi_ap_start()` 切 APSTA，STA 连接保留；IP 固定 192.168.4.1，DHCP 由 AP netif 自带 |
| 自动弹窗 | DHCP option 114 给出门户地址 + 53 端口迷你 DNS（所有 A 记录答 192.168.4.1）+ 除 `/`、`/upload` 外一律 302 回升级页，三件套凑齐手机才会弹"登录到网络" |
| 前端拦截 | 选中文件后只切前 96 字节，按 `esp_app_desc`（镜像偏移 32，magic `0xABCD5432`）读版本号：文件名不符 `<工程名>_vX.Y.Z.bin` 直接拦下，版本 ≤ 当前则弹确认框。工程名由 `index_get()` 从 `esp_app_desc.project_name` 注入（`#pn`），不写死 |
| 上传 | `POST /upload`，body 就是原始 .bin（不走 multipart），先攒满 32 KB 再 `esp_ota_write()` 一次 |
| 熄屏 | 上传/校验期间 `bsp_display_brightness_set(0)`。屏是 1024×600 RGB565，单帧缓冲 1.2 MB 内部 RAM 装不下，只能放 PSRAM；而 P4 的 PSRAM 与 flash 共用 MSPI，每次 `esp_ota_write` 关 cache 时 DSI 取不到帧，屏幕必花一下。攒大块只能把「一直抽」降到「偶尔顿」，只要 framebuffer 在 PSRAM 就消不掉 —— 所以直接关背光盖住。失败/取消由 UI 恢复成用户亮度（`s_bright`），成功则保持黑到新固件首帧 |
| 目标槽 | `esp_ota_get_next_update_partition()` —— 永远写"当前没在跑"的那个 |
| 粗筛 | 收到前 32 KB 先看镜像头首字节是不是 `0xE9`，不是就直接 400，不擦 flash（分区表是 `0xAA 0x50`，一眼就能分开） |
| 校验 | `esp_ota_end()` → `esp_image_verify()`：magic / 段数 / 芯片型号与最小晶圆版本 / 每段地址长度 / 整镜像 checksum / 尾部 SHA-256。**不比对 project name，也不验签名**（未开 Secure Boot） |
| 兜底 | 结构合法但内容不对的镜像能通过校验，靠下面这条回滚挡住 |
| 回滚 | `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`；新固件首次启动由 `app_main` 确认，起不来自动回滚 |
| 退出 | 离开"关于"页即 `ota_server_stop()`；上传/校验期间禁止返回 |

关于强制门户（captive portal）的三件事，缺一件手机就不会自动跳：

- **DHCP option 114**（`esp_netif_dhcps_option(..., ESP_NETIF_CAPTIVEPORTAL_URI, ...)`）：
  直接告诉客户端"这个网段有门户"。注意这个接口只存指针不拷贝，URI 得放在静态区。
- **DNS 劫持**：手机探测前会先解析 `connectivitycheck.gstatic.com` / `captive.apple.com`
  之类的域名，解析失败就直接判定"没网"，连 HTTP 都不会发。所以 53 端口上有个迷你
  DNS，A 查询一律答热点地址，AAAA 等答空。
- **HTTP 302**：`static const httpd_uri_t URI_CAPTIVE = { .uri = "/*", .method = HTTP_ANY }`
  必须最后注册，并且要把 `cfg.uri_match_fn` 设成 `httpd_uri_match_wildcard` ——
  默认的 `uri_match_simple` 只做 strcmp，不认通配模板。

命令行等价操作（rssi/进度看不到，但方便批量）：

```bash
# 上传 build/ 下带版本号的那份（版本号取自 main/app_info.h 的 APP_VERSION）
curl --data-binary @build/esp32p4_otatool_v1.0.2.bin http://192.168.4.1/upload
```

`idf.py build` 会同时产出两份内容相同的 app 镜像：`build/esp32p4_otatool.bin`
（原文件名，`idf.py flash` / `flasher_args.json` 仍指向它）和
`build/esp32p4_otatool_<版本>.bin`（专给网页上传用，多版本对照时不会认错）。

热点起不来时界面会显示「热点启动失败：WiFi 不可用」——最常见的原因是 C6 上的 hosted
slave 固件没编进 AP 模式（`esp_wifi_set_mode(WIFI_APSTA)` 返回 `ESP_ERR_NOT_SUPPORTED`），
这种情况只能改用网线 + 现有以太网升级通道。

## 设备发现（REST / mDNS，默认通道）

真设备（`systemType` = `strut` / `colorscaping` / `gen3fan`）跑的是
WAC IoT Unified REST（`docs/IoT_Interface.docx`），发现和读身份都按它的规范来：

```
mDNS 查 _easylink._tcp  →  hostname / port(443) / TXT(Protocol, MAC, Firmware Ver)
        ↓ mdns_query_a
      IPv4
        ↓ POST /device  {"query":true}  Content-Type: application/json
   200 + {"result":"0", "systemType":..., "iotmVer":..., ...}
        ↓
   dev_table（按 staMac / IP 合并）
```

- 重扫 30 s 一次（`APP_REST_SCAN_MS`），已识别设备 8 s 重读一次 `/device` 当心跳
  （`APP_REST_POLL_MS`），1 次失败即判离线（`APP_DEV_OFFLINE_MISS`）。任务起来 1 s 后先各跑一轮，
  不等满一个周期。
- **`query` 必须发布尔 `true`**。文档把 `query` 标成 `Any` 并说 "the value will not
  be used"，但真机固件做了类型校验：`{"query":1}` 会回
  `{"result":"-100","status":"expect boolean value of [true] as only valid input"}`，
  `{"query":true}` 才返回完整信息。文档此处与实现不一致，以实测为准。
- 端口先按 mDNS 广告的 443 走 HTTPS，失败再退 80 —— 文档 `591` 行写 HTTP 80、
  `594` 行 mDNS 又广告 443，两处自相矛盾，只能实测。设备用自签证书，
  代码里关掉了证书链与 CN 校验。
- TXT 里的 `Protocol` 只做前缀校验（`com.waclighting*`）。文档写死 `com.waclighting.strut`，
  但同一套 easylink 服务也用在 colorscaping 上，卡太死会把真设备挡在门外。
- `/device` 读不到（连不上 / 非 200 / 字段对不上）时，用 mDNS 自身信息兜底认设备：
  实例名前缀 → 型号、TXT `Firmware Ver` → IOTM 版本、TXT `MAC` → MAC。
  已经识别过的条目不覆盖，避免心跳偶发超时把详细数据冲掉。

**字段映射（UI 只画 `/device` 真能返回的字段）**

设备详情页在**同一张卡片里分左右两列**，共 11 项。标签直接用文档字段名（中英文都是同一串），
界面上看到什么，就能在 `IoT_Interface.docx` 里 grep 到什么：

| 位 | 标签 | 来源字段 | 说明 |
|---|---|---|---|
| 左 1 | `deviceName` | `deviceName` | 设备自报名字，覆盖 DHCP 主机名 |
| 左 2 | `systemType` | `systemType` | 名字照文档抄：`strut`→`Strut CPU`（文档 "Supported Devices" 表里的正式名）、`colorscaping`/`gen3fan` 文档只给了枚举值，原样显示 |
| 左 3 | `iotmVer` | `iotmVer` | 主控固件。`xx.xx.xxxx` 是 major.minor.**build**，映射成 `1.4.0.192`，build 超 255 饱和 |
| 左 4 | `scmVer` | `scmVer` | 子板固件。一台设备可能同时有 IOTM 和 SCM 两颗；设备没报显示 `-` |
| 左 5 | `restVer` | `restVer` | REST 接口版本，原样显示（如 `2.00`） |
| 左 6 | `dateCode` | `dateCode` | 生产日期，原样显示（`yyyy-mm-dd`） |
| 右 1 | `staMac` | `staMac` | 设备 WiFi STA MAC。**和 DHCP 租约里记的链路层 MAC 可能不同**（这台设备以太网口 `…:D3`、STA `…:D0`），界面用 staMac |
| 右 2 | `apMac` | `apMac` | WiFi AP 口 MAC |
| 右 3 | `bleMac` | `bleMac` | BLE MAC |
| 右 4 | `accessoryType` | `accessoryType` | 文档：`0` none、`1` 0-10V ADC、`2` DMX。字段表写在顶层、响应示例却在 `systemSpecificParams` 里，两处都读（顶层优先） |
| 右 5 | `IP` | `nwkState.ipAddr` | 实际取的是链路层已确认的地址（与 DHCP 租约一致），不解析响应里的 `ipAddr`/`staIpAddr` |

`apMac` / `bleMac` 用 6 字节存在 `dev_entry_t` 里，`dateCode`（11 B）和 `restVer`（8 B）存原串，
全 0 / 空串表示设备没报，界面画 `-`。`dev_entry_t` 因此从约 120 B 增到约 152 B，
16 槽快照约 2.4 KB —— 各任务的快照都放在 6 KB+ 的栈上，够用。


设备列表行右侧胶囊显示 `iotm x.x.x.x`（主控版本），两台固件的细分在详情页。
`iotmVer` 与 `scmVer` 都是只读字段，请求里带上会被整条拒绝。

**规范里没有、所以界面不再显示的**：硬件版本、Flash 容量、能力位、16 字节 UID。
这四项只存在于私有协议的 44 字节身份包里（`dev_identity_t`），REST 通道永远拿不到，
以前详情页会把它们画成 `0.0` / `0 KB` / `0x0000`，是假数据，已整行删掉。
`dev_identity_t` 本身仍是 44 字节定长线上格式，**没有加字段**；`accessoryType` 存在
`dev_entry_t.acc_type`（1 字节，`0xFF` = 设备没报）。

> 改中文文案前先确认字库有那个字：`main/fonts/ui_font_zh_*.c` 只有 243 个码点，
> 不在表里的汉字会画成方块。详情页的标签已经全部改成 ASCII 字段名，不受这个限制；
> 其它页面的中文仍要逐个核对码点。

**联调：用 PC 冒充一台 colorscaping（`tools/cs_sim.py`）**

真机不在手边时，用它在 PC 上起一台假设备。走的是文档的 REST（不是 4010/4011 私有协议），
`/device`、`/fixture`、`/ota`、`/updateImage`、`/scmDebug` 全部实现，还会按 mDNS 广告
`_easylink._tcp`（`--mdns`）。

```bat
python tools\cs_sim.py                    :: 80 端口，字段齐全（含 dateCode）
python tools\cs_sim.py --no-date          :: 复现"dateCode 显示 -"（设备没写过产线日期）
python tools\cs_sim.py --no-scm           :: 只有 IOTM，没有 SCM
python tools\cs_sim.py --acc-nested       :: accessoryType 只放 systemSpecificParams
python tools\cs_sim.py --mdns             :: PC 静态 IP 时靠 mDNS 被发现
python tools\cs_sim.py --selftest         :: 不联网，只跑自检
```

PC 网卡设成**自动获取**，从 P4 拿到 `10.77.0.x` 再启动 —— P4 收到 DHCP 租约会立刻
`POST /device`，1 s 内设备页就能看到。模拟器默认**照真机的怪癖**来：
`query` 传数字回 `-100`、`accessoryType` 放顶层；要测容错就用 `--lenient` / `--acc-nested`。

回归：`python tools/cs_sim_smoke.py` —— 自己挑临时端口起一个实例，跑 32 项断言后杀掉，
不依赖外部已经开着的模拟器。

**通道开关（`main/app_config.h`）**

```c
#define APP_DISC_LEGACY   0   /* 私有 UDP 4010 DISCOVER，默认关 */
#define APP_DISC_REST     1   /* mDNS + POST /device，默认开 */
```

两个可以同时为 1，设备表按 MAC/IP 合并。私有通道关掉后仍会注册 DHCP 租约事件，
所以 PC 等不跑 REST 的主机照样会以“仅 DHCP 租约，未响应”列在表里，方便排查链路。

**依赖**：`main/idf_component.yml` 新增了 `espressif/mdns`。第一次编译会由组件管理器
自动下载（约 1~2 MB），之后走缓存。若编译报 `mdns_query_ptr` / `mdns_query_a` 签名不符，
说明拉到了大版本不兼容的 mdns，把 `version: "*"` 钉到具体版本再对齐。

**已知局限**

1. **升级已切到 `/ota`（Basic OTA）**，TCP 4011 + `.fwp` 那条私有通道停用（代码保留，默认关闭）。
   `/ota` 的 Module/Address 报文见「升级会话」一节。
2. mDNS 依赖组播。以太网路径正常；**WiFi（C6 远程）路径未验证**。收不到组播时走兜底：
   对"有 DHCP 租约但未识别"的 IP 直接 `POST /device`，80 和 443 都试，
   能绕开 mDNS 认出设备。触发时机有三个：开机 1 s 后第一轮、**每次 DHCP 新租约**
   （设备刚插上就能探）、以及每 60 s 的周期扫描。
3. 兜底探测会打到同网段的 PC，靠"响应里有没有 WAC 独有字段"（`systemType` / `iotmVer` /
   `scmVer` / `nwkState` / `systemSpecificParams` / `restVer`）区分，不会把 PC 标成设备。
4. `/device` 不含硬件版本、Flash 容量、UID，所以详情页不再显示这三项（以前会一直显示 0）。
   选包依据是 **产品名 + 模块目录**（`firmware/<product>/<module>/`）加文件名里的版本号，
   不用 `hw_ver`。

**排查：串口该看到什么**

`CONFIG_LOG_MAXIMUM_LEVEL=3`（INFO），`ESP_LOGD` 全部在编译期被删掉 —— 所以
"串口什么都没打印"不等于没问题。识别链路上关键节点都打 INFO/WARN：

| 串口输出 | 含义 | 下一步 |
|---|---|---|
| `mDNS 扫描：没有 _easylink._tcp 应答` | 组播被交换机挡 / 设备没开 mDNS | 紧接着会跑直连兜底探测，看它那行 |
| `mDNS 服务 2.0.0.65:443 'com.waclighting.strut' fw '01.04.0192'` | 服务可见，TXT 正常 | 接着看 /device 结果 |
| `未拿到 200（HTTP 404）：…` | 端口/路径/方法不对 | body 里一般带原因 |
| `result 非 0（HTTP 200，N 字节）：{"result":"-100",…}` | 设备认了请求但参数被拒 | 响应体的 `status` 字段就是原因（如 `expect boolean value of [true]`），照它改 body |
| `响应里没有 WAC 字段（HTTP 200，N 字节）：{…}` | 字段名或结构不同 | 把这段 JSON 贴出来对字段 |
| `xxx 的 /device 连不上（ESP_ERR_…）` | TLS 握手 / 连接失败 | 看是不是端口全关 |
| `按 mDNS 认定：instance=… model=… fw=…` | 兜底生效，界面已有型号和版本 | 再查 /device 为什么读不到 |
| `兜底探测失败：:80 http … :443 https …` | 该 IP 两个端口都不通 | 该主机大概率是 PC |

## 私有发现通道（阶段 4，UDP 4010，已默认关闭）

### 为什么不是"纯广播扫描"

工具自己就是 DHCP Server，`IP_EVENT_ASSIGNED_IP_TO_CLIENT` 已经把
**MAC + 分配到的 IP + 主机名** 直接送到手上。所以主路径是：

```
DHCP 租约事件  →  设备表插入一行  →  ≤0.5 s 内单播 QUERY_INFO  →  设备回 DISCOVER_RSP  →  身份补全
```

广播 `DISCOVER` 只作为兜底，覆盖两类情况：设备用**静态 IP**（不在租约表里）、
工具重启后**租约表丢失**（DHCP Server 不持久化租约）。

### 帧格式（`main/ota_frame.h`，UDP 与后续 TCP 共用）

```
 0        1        2        3        4        5        6        7
+--------+--------+--------+--------+--------+--------+--------+--------+
|  MAGIC(2B,BE 0x4F54)   | VER(1B)| CMD(1B)|       LEN(2B,BE)        |
+--------+--------+--------+--------+--------+--------+--------+--------+
|                     SEQ(4B,BE)        |        FLAGS(2B,BE)        |
+--------+--------+--------+--------+--------+--------+--------+--------+
|              PAYLOAD (LEN 字节)          |      CRC32(4B, BE)       |
+----------------------------------------------------------------------+
```

头固定 12 字节，CRC32 覆盖「头 + 载荷」，**与 `binascii.crc32()` 完全等价**，
所以 PC 模拟器不需要自己实现 CRC。

身份载荷固定 **44 字节**：

| 偏移 | 长度 | 字段 |
|---|---|---|
| 0 | 16 | UID（芯片 ID / 序列号） |
| 16 | 16 | MODEL（ASCII，补 0） |
| 32 | 2 | HW_VER（高字节主、低字节次，0x0102 = 1.2） |
| 34 | 4 | FW_VER（major.minor.patch.build） |
| 38 | 4 | FLASH_SIZE（字节） |
| 42 | 2 | CAPS（bit0 续传 / bit1 SHA-256 / bit2 双分区） |

### 联调：用 PC 冒充设备

```bash
cd ESP32P4-colorscaping\tools
python ota_sim.py --selftest          # 先跑协议自检（不联网）
python ota_sim.py --model P4-COLOR-4CH --hw 1.2 --fw 1.0.3.12
python ota_sim.py --announce 3        # 每 3 s 主动上报（模拟静态 IP 设备）
```

⚠ **Windows 第一次运行会弹防火墙提示，必须点"允许访问"**。
点"取消"的话 P4 发的 UDP 会被静默丢弃，现象是串口一直打「设备表为空」，
很容易误判成固件问题。事后要补：Windows 安全中心 → 允许应用通过防火墙 → 勾选 Python。

### 期望日志

```
I (xxx) dev_disc: 发现模块就绪：UDP 4010，广播周期 5000 ms，保活 5000 ms
I (xxx) dev_disc: 已广播 DISCOVER 到 10.77.0.255:4010
I (xxx) dev_disc: 租约入表：10.77.0.200  54:ee:75:a3:47:aa  host='DG0431'，立即探测身份
I (xxx) dev_disc: 识别到设备 10.77.0.200  model='P4-COLOR-4CH' hw=1.2 fw=1.0.3.12 flash=4096KB caps=0x0003 uid=...
I (xxx) dev_disc: 设备表：1 台
I (xxx) dev_disc:   [0] 10.77.0.200 54:ee:75:a3:47:aa DG0431     ONLINE  model='P4-COLOR-4CH' hw=1.2 fw=1.0.3.12 4096KB
```

拔掉设备后约 8 s（1 次心跳丢失，`APP_DEV_OFFLINE_MISS=1`）出现 `设备离线：...`，
之后每 8 s 复探一次（`APP_OFFLINE_PROBE_MS`）；判离线满 20 s
（`APP_DEV_OFFLINE_TTL_MS`）直接从设备表移除，设备页上不再显示这台 ——
表只有 16 槽，挂着已关机的设备只会误导人。移除不影响复活：设备再上电时
DHCP 租约 / mDNS / ANNOUNCE 都会让它重新进表（最多再等 30 s 的 mDNS 重扫）。

> 代价：设备**自己**重启超过 20 s（不在本工具发起的升级流程里）会先消失再回来，
> 设备页会闪一下。本工具发起的升级不受影响 —— `ota_busy` 期间跳过心跳，不会判离线。

> **正常现象（很重要，别当成故障）**：PC 自己不跑模拟器时，设备表里会出现一条
> `无应答 / 仅 DHCP 租约，未响应发现协议` 的条目——那是 PC 的 DHCP 租约
> （有 MAC、有 IP、有主机名），但 PC 上没人监听 UDP 4010。
>
> 它每 60 s 被兜底探一次（`APP_REST_PROBE_MS`），失败 1 次即置离线，
> 再过 20 s 移出表；全程只打一条 INFO，不刷 W 级警告。
> 真机（已识别）才打 `设备离线`（W 级）和 `移出设备表`。
>
> 在 PC 上启动 `ota_sim.py` 后，同一个槽会在 ≤5 s（下一次兜底广播 DISCOVER 的应答）内
> 变成 `ONLINE` 并补全型号版本。

### 排除“一直身份未知”的两种可能

设备表里长期只有 `仅 DHCP 租约` 条目时，看这两处就能分清是**对端没回**还是**包没进来**：

1. **P4 侧** —— 日志里的 `累计收包 N`。N 一直为 0 且模拟器在跑，
   说明 PC→P4 方向不通（防火墙 / 路由），问题不在固件。
2. **PC 侧** —— 模拟器窗口里有没有 `<- QUERY_INFO` 或 `<- DISCOVER`。
   如果 10 s 内一行都没有，模拟器会自己打出排查提示（防火墙、`route print 10.77.0.1`）。


## 期望日志（DHCP 部分）

```
I (312) app: ===== ESP32-P4 Ethernet OTA 工具 / DHCP Server POC =====
I (312) app: PHY=IP101 addr=1 MDC=GPIO31 MDIO=GPIO52 nRST=GPIO51
I (312) app: 工具地址 10.77.0.1/24，地址池 10.77.0.200 ~ 10.77.0.230
I (322) net_eth: P4 ETH MAC = xx:xx:xx:xx:xx:xx
I (322) net_eth: netif 就绪：ETH_OTA，静态地址 10.77.0.1/255.255.255.0
I (332) net_dhcps: 地址池 10.77.0.200 ~ 10.77.0.230，租约 3600 s（单位 60 s × 60）
I (342) net_eth: EMAC 已启动
I (352) net_dhcps: DHCP Server 已启动（状态 = STARTED）
I (362) net_eth: PHY ID = 0x02430xxx（IP101，PHYID1=0x0243）

I (5342) net_eth: 链路 UP：100M full
I (5342) net_dhcps: 新租约 #1 -> 10.77.0.200  client xx:xx:xx:xx:xx:xx  host='DESKTOP-XXXX'
I (10342) app: link=UP 100M/full | ip=10.77.0.1 | dhcps=STARTED | lease=1 | heap=xxxxx
```

判定标准（详见 `../docs/dhcp-verify.md`）：

1. 日志出现 `DHCP Server 已启动（状态 = STARTED）`；
2. 插线后出现 `链路 UP` 且有 `新租约`；
3. PC 侧 `ipconfig /all` 的 **DHCP 服务器 = 10.77.0.1**；
4. PC 的 `arp -a` 中 10.77.0.1 的 MAC 与日志打印的 `P4 ETH MAC` 一致。

## 可调参数（`main/app_config.h`）

| 宏 | 默认 | 说明 |
|---|---|---|
| `APP_ETH_MDC_GPIO` / `APP_ETH_MDIO_GPIO` | 31 / 52 | SMI 引脚，板载实测值 |
| `APP_PHY_RST_GPIO` / `APP_PHY_ADDR` | 51 / 1 | PHY 复位脚与地址 |
| `APP_NET_A/B/C` | 192.168.31 | 网段；改这里即同时换掉工具 IP、DHCP 池、广播地址、扫描范围（历史留档见注释） |
| `APP_TOOL_HOST` | 1 | 工具自身 IP = 192.168.31.1 |
| `APP_POOL_START/END` | 200 / 230 | DHCP 地址池（31 个地址），数量 ≤ 100 |
| `APP_LEASE_SECONDS` | 3600 | 租约时长 |
| `APP_MONITOR_PERIOD_MS` | 5000 | 状态自检周期 |
| `APP_HEAP_WARN_BYTES` | 100 KB | 内部 RAM 剩余告警阈值 |
| `APP_DISCOVERY_PORT` | 4010 | 设备发现 UDP 端口（私有通道，PC 模拟器必须一致） |
| `APP_DEV_MAX` | 16 | 设备表槽位数（满了回收最久离线的槽） |
| `APP_DISCOVER_BROADCAST_MS` | 5000 | 兜底广播周期 |
| `APP_IDENTIFY_RETRY_MS` / `APP_IDENTIFY_FAST_TRIES` | 1000 / 3 | 未识别设备快探：1 s 一次，约 3 次 |
| `APP_IDENTIFY_SLOW_MS` | 10000 | 未识别设备慢探间隔（PC/非 OTA 设备走这档） |
| `APP_POLL_INTERVAL_MS` | 5000 | UDP 心跳间隔 |
| `APP_REST_POLL_MS` | 8000 | REST `/device` 轮询间隔（OTA 期间整体挂起） |
| `APP_REST_SCAN_MS` | 30000 | mDNS 扫描周期 |
| `APP_REST_PROBE_MS` | 60000 | 兜底探测周期（有租约但未识别的 IP） |
| `APP_REST_HTTP_TIMEOUT_MS` | 3000 | REST 单次请求超时 |
| `APP_DEV_OFFLINE_MISS` | 2 | 连续几次 REST 失败判离线 |
| `APP_OFFLINE_PROBE_MS` | 30000 | 判离线后的降级复探间隔（复活通道） |
| `APP_SHELL_TASK_STACK` | 24576 | 串口任务栈（`tinfl_decompressor` 占 11 KB，必须给足） |

OTA 相关的超时不在这个文件：发送单次读写超时在 `fw_ota.h` 的 `FW_OTA_HTTP_TIMEOUT_MS`，
发完等响应另用 `FW_OTA_RESP_TIMEOUT_MS`，回读窗口在 `fw_batch.c` 的 `VERIFY_TIMEOUT_MS`
（90 s）与 `VERIFY_NV_GRACE_MS`（30 s）。

## 升级会话（Basic OTA，`POST /ota`）

工具是 **HTTP 客户端**，设备 `:80` 上跑 httpd。一次升级：

```
POST /ota  HTTP/1.1
Content-Type: application/ota-stream
Content-Length: <镜像字节数>
Module: IOTM | SCM | DCM        ← DCM 是 DMX/ELV/PANEL 三颗共用的模块名
Address: <十进制>                ← 仅 DCM 需要：DMX 117741713 / ELV 167772157 / PANEL 134217729

（请求体就是裸的 .bin，不包任何帧）
──► 200 {"result":"0"}           ← 0 成功；-5 与当前镜像相同；-1~-12 各类失败
```

**成功不能只看 result**：

- `result 0` 只说明"镜像收完、校验过、写进备用分区"，设备还没重启跑新镜像；
- 尤其 DCM（ELV/DMX/PANEL）那一路，设备收完会闷头写目标芯片、写完直接重启，
  **根本不回 200**。这种情况（`sent == total` 但等响应超时）不算失败，交给回读；
- 真正的判定是**回读版本**：`/device`（IOTM/SCM）、`/fixture {"action":3,"addr":N}`
  （ELV/PANEL）、`/dmx {"action":6}`（DMX），读到 `expect_ver` 才算 SUCCESS。

回读窗口 90 s，其中前 30 s 允许"设备在线但还没报出版本"（刚重启，controller
尚未跟模组握手完），期满仍为空才判 `not verified`。结论四态：

| 回读结论 | 含义 | 界面 |
|---|---|---|
| 一致 | 读到版本 == 期望 | **success** |
| 未生效 | 读到了，但不是期望值 | not applied |
| 未上线 | 一直没连上 | unconfirmed |
| 跳过 | 在线但读不到版本（如 DCM 无回读路径） | not verified |

### 串口命令

```
help                 命令列表
dev                  设备表（编号与日志里的 [n] 一致）
status               批次/下载状态、进度、错误码
fwcat [links|verify] 列 TF 卡固件库；links 打印每条的下载直链
fwsync               拉清单并解压（gzip），与本地文件对账
fwget <module>       下载该模块最新包（.tmp + MD5 + rename）
dns <host>           DNS 诊断
stop                 取消当前批次/下载
```

一次典型的 ELV 升级（17 KB，DCM 通道不回响应，靠回读确认）：

```
fw_batch: 批次开始：ELV-05-84-0000.bin（17 KB）Module=ELV  共 1 台  期望版本 05.84.0000
fw_ota:   → 192.168.31.200 /sdcard/.../ELV-05-84-0000.bin  ELV（Module=DCM Address=167772157）  17 KB
fw_batch: [1/1] 镜像已发完（18025 B）但设备没回响应，改由回读确认
fw_batch: 回读确认：期望 05.84.0000，等设备重启上线（最多 90 s）
fw_batch: [1/1] 回读一致：设备报 05.84.0000
fw_batch: 批次结束：成功 1，已最新 0，失败 0，取消 0（共 1）；回读一致 1 / 未生效 0 / 未上线 0 / 跳过 0
```

排查口诀：`not verified` = 没问到；`not applied` = 问到了但不是期望值（真失败）；
`unconfirmed` = 一直没上线。

### 私有 TCP 通道（阶段 5，4011，已停用）

`ota_frame.c` / `ota_sim.py` 那套 BEGIN/DATA/ACK 滑窗协议仍在代码里，但默认关闭，
不再是升级的主路径。留它是为了模拟器和私有从机对拼，不参与正式流程。

## 三个容易踩的坑（代码里已规避）

1. **netif 必须带 `ESP_NETIF_DHCP_SERVER` 标志。**
   默认的 `ESP_NETIF_INHERENT_DEFAULT_ETH()` 是 `DHCP_CLIENT`，此时 `dhcps` 句柄为 NULL，
   所有 dhcps API 返回 `ESP_ERR_ESP_NETIF_INVALID_PARAMS`。

2. **静态 IP 用 `base.ip_info` 注入，不要再调 `esp_netif_set_ip_info()`。**
   在 DHCP_SERVER 模式下该函数要求 dhcps 处于 STOPPED，否则返回
   `ESP_ERR_ESP_NETIF_DHCP_NOT_STOPPED`。

3. **`esp_netif_dhcps_start()` 可能"假成功"。**
   netif 未 up 时它返回 `ESP_OK` 但只是把状态置回 INIT。
   所以 `net_dhcps_ensure_started()` 一定会回读 `esp_netif_dhcps_get_status()` 确认 `STARTED`，
   `app_main` 的监控任务每 5 s 兜底重试。

4. **地址池 ≠ 可挂设备数。**
   租约表大小由 `CONFIG_LWIP_DHCPS_MAX_STATION_NUM` 决定，IDF 默认只有 **8**；
   池里写 100~150（51 个地址）也不会让你同时挂 51 台。
   已在 `sdkconfig.defaults` 调到 16，需要更多就继续调大。

## v1.0.2 已知边界

这几个都是**有意的取舍**，不是待修 bug：

1. **DCM 三颗的"当前版本"依赖识别时那次探测**（`/fixture action 3` / `/dmx action 6`）。
   如果那颗模组当时没插、没回版本，界面显示 `-`，结论是"未知"，此时**不做降级拦截**
   —— 拿未知当已知更危险。
2. **回读的 SKIP 不等于失败**，只等于"没问到"。真失败看 `not applied`（读到了但不等于期望值）。
   如果目标版本与设备当前版本相同，"回读一致"证明的只是设备在跑这个版本，**不能证明这次写入成功**。
3. **"线上"那一行依赖已解析的清单**。没跑过 `fwsync` 时它显示 `-`，第一级版本对比不生效，
   第二级（卡上 vs 设备）与按钮逻辑照常工作。
4. **同版本重刷**：设备会回 `result -5`，走"已最新"，不写 flash、不重启、不回读。
   想强制重刷同一版本，需要设备侧策略配合，工具侧不做规避。
5. **字体源不随仓库分发**（`design/PingFangSC-main` / `design/MIsans` 共 170 MB，第三方版权）。
   改界面文案后要重生成字库，需自行放回 ttf，再跑 `../tools/fontgen/gen_fonts.py`
   —— 它从 `i18n.c` 自动提取字符集，不会漏字。

## 下一步

- ESP32-P4 侧的 OTA 工具本身已具备完整闭环；后续主要是设备端配合项
  （DCM 通道回响应、`/batchOTA` 版本字段补齐）
- 界面文案改动必须重跑字库生成，否则新汉字在 16/22/30 三档里是空心方块
- 屏幕文本一律走 `i18n_t()`：诊断/错误串（如 `fw_ota_err_str`）是给串口日志用的中文，
  直接贴到屏幕上会在英文界面渲染成方块
