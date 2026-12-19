cmake_minimum_required(VERSION 3.20)
project(record_demo LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_AUTOMOC ON)

# 采集用 Qt（屏幕）和 WASAPI（声音），编码/封装用 FFmpeg 库（不是 ffmpeg.exe）
find_package(Qt6 REQUIRED COMPONENTS Gui)

# FFmpeg 开发包：设了 HYDROCAP_FFMPEG_ROOT（指向含 include/ 与 lib/ 的目录）就优先用它，
# 不设则退回系统默认搜索路径。找不到时由 REQUIRED 当场报错——否则变量会停在
# `...-NOTFOUND`，一路走到链接阶段才冒出一句看不懂的错。
set(_ffmpeg_hint_dirs)
if (DEFINED HYDROCAP_FFMPEG_ROOT AND NOT "${HYDROCAP_FFMPEG_ROOT}" STREQUAL "")
    list(APPEND _ffmpeg_hint_dirs "${HYDROCAP_FFMPEG_ROOT}")
endif()

find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h
    HINTS ${_ffmpeg_hint_dirs}
    PATH_SUFFIXES include
    REQUIRED)

foreach(_module avcodec avformat avutil swscale swresample)
    string(TOUPPER "${_module}" _module_upper)
    find_library(${_module_upper}_LIB ${_module}
        HINTS ${_ffmpeg_hint_dirs}
        PATH_SUFFIXES lib
        REQUIRED)
endforeach()

add_executable(record_demo
    main.cpp
    recorder.cpp      # 容器 + 抓屏 + H.264 编码
    audio.cpp         # WASAPI 回环 + AAC 编码
    recorder.h
)

target_include_directories(record_demo PRIVATE ${FFMPEG_INCLUDE_DIR})
target_link_libraries(record_demo PRIVATE
    Qt6::Gui
    ${AVCODEC_LIB} ${AVFORMAT_LIB} ${AVUTIL_LIB} ${SWSCALE_LIB} ${SWRESAMPLE_LIB}
    ole32             # WASAPI 的 COM
)
