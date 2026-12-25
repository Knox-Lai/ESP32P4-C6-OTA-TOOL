/**
 * @file  app_info.h
 * @brief 工具名 / 版本号：界面和设备自带网页的唯一出处
 *
 * 这两个值以前只写在 ui_app.c 里，网页（ota_server.c）用的是
 * esp_app_get_description()->version —— IDF 在没显式配置 PROJECT_VER 时
 * 会退回 `git describe`，于是手机网页上显示成了 "v99f20c6-dirty"，
 * 和桌面 / 关于页的 "v1.0.0" 对不上。
 *
 * 现在统一从这里取：改版本只改这一处，界面和网页同时变。
 * （esp_app_desc 里的 version 仍然是 git 描述，那是给镜像追溯用的，不用于显示。）
 */
#ifndef APP_INFO_H
#define APP_INFO_H

/* 产品名，不翻译；英文按 Sentence case 只大写句首 */
#define APP_NAME     "Automatic firmware update tool"

/* 显示用版本号，带 "v" 前缀。界面关于页和网页都直接显示这个串。 */
#define APP_VERSION  "v1.5"

#endif /* APP_INFO_H */
