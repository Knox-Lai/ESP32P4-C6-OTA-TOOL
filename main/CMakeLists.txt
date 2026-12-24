idf_component_register(
    # 源文件按字母序，避免同一文件重复登记（CMake 会静默去重，但列表会越来越乱）
    SRCS "app_main.c"
         "bsp_display.c"
         "bsp_rtc.c"        # RX8025 RTC（I2C0，与 GT911 共用）
         "bsp_sdcard.c"
         "disc_cfg.c"
         "dev_discovery.c"
         "dev_model.c"
         "dev_rest.c"
         "dev_table.c"
         "err_log.c"        # 升级失败日志：/sdcard/log/YYYY-MM-DD.txt，按天分文件保留 3 个月
         "fw_batch.c"
         "fw_catalog.c"
         "fw_md5.c"
         "fw_manifest.c"
         "fw_ota.c"
         "fw_store.c"
         "fw_store_pick.c"
         "fw_sync.c"
         "fw_dl.c"
         "i18n.c"
         "net_dhcps.c"      # IP Scan 模式：以太网静态地址 + 直连 lwIP dhcpserver
         "net_eth.c"
         "net_iface.c"      # 发现/升级出口选择：ETH 优先、WiFi STA 兜底
         "net_wifi.c"
         "prod_cfg.c"
         "sp_record.c"      # 特殊版本：已刷写包记录（避免重复升级）
         "ota_frame.c"
         "ota_plan.c"
         "ota_sched.c"
         "ota_server.c"
         "ota_shell.c"
         "sys_clock.c"
         "ui_app.c"
         # 生成的字库（tools/fontgen/gen_fonts.py 产出）：
         #   PingFang SC Regular 子集（16/22/30 px，中文）
         #   SF Pro Text Regular 的 ASCII 子集（14/20/28/34 px，英文）
         #     —— 34 px 是 UI_TXT_XLARGE，只给详情页那两个 ASCII 字段用；
         #        中文没有 36 px 档（全字库要多吃约 900 KB），靠 i18n.c 的
         #        fallback 落到 zh_30。
         #   iconfont 子集
         # 改了 i18n.c 里的文案后必须重跑脚本，否则新字会直接显示成方块。
         "fonts/ui_font_zh_16.c"
         "fonts/ui_font_zh_22.c"
         "fonts/ui_font_zh_30.c"
         "fonts/ui_font_en_14.c"
         "fonts/ui_font_en_20.c"
         "fonts/ui_font_en_28.c"
         "fonts/ui_font_en_34.c"
         "fonts/ui_icon_40.c"
         "fonts/ui_icon_24.c"
         "fonts/ui_icon_96.c"
    INCLUDE_DIRS "."
    # 依赖必须写全，否则链接期才报 undefined reference。
    #   esp_eth        : EMAC 驱动、netif glue、ioctl
    #   esp_netif      : netif 与 dhcps API
    #   esp_event      : 事件循环、IP_EVENT 租约事件
    #   lwip           : dhcps_lease_t、BSD socket（sendto/recvfrom/connect/select）
    #   esp_timer      : 毫秒时间戳（心跳、重试、会话计时）
    #   esp_driver_uart: 命令行（ota_shell）读 UART0
    #   esp_driver_usb_serial_jtag: 命令行同时读板载 USB-JTAG 口（二级控制台）
    #   esp_common     : esp_check.h (ESP_RETURN_ON_ERROR / ESP_RETURN_ON_FALSE)
    #   log / freertos : 日志、任务、互斥量
    #
    # 阶段 8 显示链路：
    #   esp_lcd                    : 面板/IO 通用 API
    #   esp_lcd_jd9165             : 7 寸屏驱动 IC
    #   esp_lcd_touch / gt911      : 电容触摸
    #   esp_lvgl_port / lvgl       : LVGL 9 与 FreeRTOS 端口
    #   esp_driver_ledc            : 背光 PWM
    #   esp_driver_i2c             : 触摸 I2C
    #   esp_hw_support             : esp_ldo_regulator.h（DSI PHY 供电）
    #
    # espressif__ip101 由 main/idf_component.yml 自动注入
    #
    # SHA-256 是自己实现的（ota_sha256.c），不引入 mbedtls：
    # IDF 6.x 是 mbedtls 4.x，`mbedtls/sha256.h` 已删除，只剩 PSA 一套，
    # 为一个整包摘要去初始化 PSA 不值得，也会把组件依赖面扩大。
    # 本机 OTA（ota_server.c）：
    #   esp_http_server : 内嵌升级网页与 POST /upload
    #   app_update      : esp_ota_begin/write/end/set_boot_partition（分区表已改双槽）
    # spi_flash：esp_flash_get_size() 读本机 Flash 实际容量（信息页显示）
    # 阶段 9 TF 卡（bsp_sdcard.c）：
    #   esp_driver_sdmmc : SDMMC 主机驱动（SDMMC_HOST_DEFAULT / 槽位配置）
    #   sdmmc            : sd_pwr_ctrl_by_on_chip_ldo.h（片内 LDO 给卡供电）
    #   fatfs            : esp_vfs_fat_sdmmc_mount / esp_vfs_fat_info
    # 阶段 10 固件仓库（fw_store.c）：
    #   wear_levelling   : esp_vfs_fat_spiflash_mount_rw_wl（storage 分区 FAT + WL）
    # REST 设备发现（dev_rest.c）：
    #   mdns             : mdns_init / mdns_query_ptr / mdns_query_a，查 _easylink._tcp
    #   esp_http_client  : POST /device，读设备信息 JSON
    # 注意：IDF 6.1 已移除内置 cJSON 组件，/device 的顶层字段由 dev_rest.c
    #       自己按 key 提取，不引入第三方 JSON 库。
    # WiFi（net_wifi.c）：
    #   esp_wifi         : esp_wifi.h / esp_wifi_default.h。P4 上没有本地射频，
    #                      该组件按 CONFIG_ESP_WIFI_REMOTE_LIBRARY_HOSTED 编译成
    #                      "转发给 C6" 的远程实现，头文件与 API 与本地完全一致。
    REQUIRES esp_eth esp_netif esp_event lwip esp_timer esp_driver_uart
             esp_driver_usb_serial_jtag esp_common log freertos nvs_flash
             esp_lcd esp_lcd_jd9165 esp_lcd_touch esp_lcd_touch_gt911
             esp_lvgl_port lvgl esp_driver_ledc esp_driver_i2c esp_hw_support
             spi_flash esp_driver_sdmmc sdmmc fatfs wear_levelling esp_wifi
             esp_http_server app_update
             mdns esp_http_client
             # fw_sync.c：esp_tls_errors.h 里的 ESP_ERR_ESP_TLS_BASE 系列码，用来把
             # "DNS 失败 / 连不上 / 超时 / 证书握手失败"分开报给现场。
             # 它是 esp_http_client 的私有依赖，不会传播，必须自己写。
             esp-tls
             # fw_sync.c 用 esp_crt_bundle_attach() 走系统根证书拉清单（HTTPS）
             mbedtls
)
