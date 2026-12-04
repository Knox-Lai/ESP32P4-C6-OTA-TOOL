cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# 阶段 8 起引入 LVGL：它通过 esp_lvgl_port 间接依赖 esp_lcd / esp_timer / freertos，
# 依赖面太大，MINIMAL_BUILD 已经划不清边界（会漏掉 lvgl 的编译单元），
# 因此这里关掉它，回到 IDF 默认的全量组件构建。
#
# 代价（相对阶段 5）：
#   - 首次全量编译 ~5-8 分钟（之后增量正常）
#   - 镜像 389 KB -> 2.5~3.5 MB，分区 factory 已从 3 MB 扩到 6 MB
#
# idf_build_set_property(MINIMAL_BUILD ON)

# ---------------- 版本号：唯一来源是 main/app_info.h 的 APP_VERSION ----------------
#
# 不设 PROJECT_VER 时 IDF 会退回 `git describe --always --dirty`，把结果写进
# esp_app_desc.version —— 串口启动日志里那句 "App version: 99f20c6-dirty"
# 就是这么来的，和界面/网页显示的 v1.0.2 各说各话。
#
# 这里在配置阶段直接从 app_info.h 抠出字符串，改版本仍然只需要动那一处。
# 必须在 project() 之前 set 才生效（project.cmake 在其内部读这个变量）。
#
# ⚠ 必须把 app_info.h 登记成"配置依赖"：file(STRINGS) 只在**配置阶段**执行，
#   CMake 默认不知道这个 .h 是它的输入。改完 APP_VERSION 直接 idf.py build，
#   CMake 判定工程没有任何变化、不重跑配置，PROJECT_VER 仍是上一次读到的值 ——
#   于是只有 C 宏 APP_VERSION 生效（界面和网页顶部变成新版本），而产物文件名
#   和 esp_app_desc.version 都停在旧版本，两边对不上。
#   加上下面这行之后，改 app_info.h 会触发一次重新配置（几秒），
#   PROJECT_VER 随之前进，三处版本号才重新合到同一个值。
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_LIST_DIR}/main/app_info.h")

file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/main/app_info.h" _app_ver_def
     REGEX "^#define[ \t]+APP_VERSION[ \t]+\"")
string(REGEX REPLACE ".*APP_VERSION[ \t]+\"([^\"]*)\".*" "\\1"
       PROJECT_VER "${_app_ver_def}")
if(NOT PROJECT_VER)
    # 静默退化成 git describe 正是这次问题的成因，宁可在这里编不过
    message(FATAL_ERROR "main/app_info.h 里没找到 APP_VERSION 定义（形如 #define APP_VERSION \"v1.0.2\"）")
endif()
message(STATUS "应用版本号（取自 main/app_info.h）：${PROJECT_VER}")

project(esp32p4_otatool)

# ---------------- 带版本号的 OTA 镜像 ----------------
#
# idf.py build 的产物固定叫 <工程名>.bin，名字里没有版本。多版本来回测的时候，
# 网页上传框只显示文件名，"刚传上去的到底是 v1.0.1 还是 v1.0.2" 全靠记忆。
#
# 这里的做法是：app 镜像生成之后，再复制一份 <工程名>_<版本>.bin 到 build/ 根目录。
# 原文件保持不动 —— idf.py flash、flasher_args.json、tools/pack_flash.py 全都还指它，
# 不给现有流程添变量。两份文件逐字节相同，上传哪一份都一样。
#
# 版本号来自上面从 main/app_info.h 抠出的 PROJECT_VER，改版本仍然只改那一处。
if(TARGET gen_project_binary)
    set(OTA_BIN_NAME "${CMAKE_PROJECT_NAME}_${PROJECT_VER}.bin")

    # build/ 只保留当前版本这一份副本。改版本会触发上面的重新配置，
    # 这里 GLOB 到的是上一次留下的那些；不删的话 build/ 会同时躺着
    # _v1.0.1.bin 和 _v1.0.2.bin，网页上传时凭文件名选，正是最容易选错的地方。
    # 放在配置阶段用 file(REMOVE) 删（不是 add_custom_target 里的命令），
    # 万一文件被占用删不掉也只是静默失败，不会让构建中断。
    file(GLOB _stale_ota "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}_*.bin")
    list(REMOVE_ITEM _stale_ota "${CMAKE_BINARY_DIR}/${OTA_BIN_NAME}")
    if(_stale_ota)
        file(REMOVE ${_stale_ota})
        foreach(_f IN LISTS _stale_ota)
            message(STATUS "清理旧版本镜像：${_f}")
        endforeach()
    endif()

    add_custom_target(versioned_ota_bin ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin"
                "${CMAKE_BINARY_DIR}/${OTA_BIN_NAME}"
        DEPENDS gen_project_binary
        COMMENT "OTA 镜像（带版本号）：build/${OTA_BIN_NAME}"
        VERBATIM)
    message(STATUS "OTA 镜像会额外生成一份：build/${OTA_BIN_NAME}")
else()
    message(WARNING "没找到 gen_project_binary 目标，跳过带版本号的 OTA 镜像副本")
endif()
