cmake_minimum_required(VERSION 3.20)
project(wpsrec VERSION 0.1.0 LANGUAGES CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(wpsrecoptions)
include(wpsrecdependencies)

# ─────────────────────────────────────────────────────────────────────
#  接口层：header-only 的契约库。
#  这里只放"抽象"与"值类型"，不链接 Qt / FFmpeg，不依赖任何平台头文件。
#  上层（采集适配、编解码适配、会话编排）都必须只依赖 wpsrec::api。
# ─────────────────────────────────────────────────────────────────────
add_library(wpsrec_api INTERFACE)
add_library(wpsrec::api ALIAS wpsrec_api)

target_include_directories(wpsrec_api INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

target_compile_features(wpsrec_api INTERFACE cxx_std_20)

if (MSVC)
    # 公共头文件里有中文注释：MSVC 默认按系统代码页(GBK)解析源文件，
    # 某些 UTF-8 字节会被当成续行符，把下一行代码吃掉（表现为 C4430/C2059 一堆怪错）。
    # 编码是接口的属性，所以挂在 INTERFACE 上，任何使用这些头的目标都自动生效。
    target_compile_options(wpsrec_api INTERFACE /utf-8)
endif()

if (WIN32)
    # 防止 windows.h 的 min/max 宏污染接口签名
    target_compile_definitions(wpsrec_api INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# ─────────────────────────────────────────────────────────────────────
#  实现层：按解耦边界拆成独立静态库，逐个待实现。
#  未实现前不加入构建，避免"半个模块"混进产物。
#
#    wpsrec_session  会话编排（状态机 / 预热 / 收尾），只依赖 wpsrec::api
#    wpsrec_capture  采集适配（GDI 抓屏 / WASAPI 回环）      —— 已完成视频侧
#    wpsrec_mux      封装适配（libavformat）                  —— 已完成
#    wpsrec_codec    编码适配（libavcodec + libswscale）      —— 已完成视频侧
#    wpsrec_cli / wpsrec_gui  两个薄壳入口
# ─────────────────────────────────────────────────────────────────────
wpsrec_require_ffmpeg()

if ((WPSREC_BUILD_SESSION)
    OR (WPSREC_BUILD_CAPTURE AND WIN32)
    OR (WPSREC_BUILD_MUX AND WPSREC_FFMPEG_FOUND)
    OR (WPSREC_BUILD_CODEC AND WPSREC_FFMPEG_FOUND))
    add_subdirectory(src)
endif()

# tools 里的 `wpsrec_file_lock` 是 CLI 恢复测试用的"外部文件占用者"，测试构建也需要它；
# 其余工具在子目录里各自判断依赖是否就绪（snapshot 要 capture、record_probe 还要 codec/mux）。
if (WPSREC_BUILD_TESTS OR (WPSREC_BUILD_TOOLS AND TARGET wpsrec_capture))
    add_subdirectory(tools)
endif()

if (WPSREC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
