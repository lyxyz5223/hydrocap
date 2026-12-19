# 全局构建选项。所有开关默认关闭"额外依赖"，保证仅用标准库即可编译接口与测试。

option(HYDROCAP_BUILD_TESTS         "构建单元测试与契约测试"                 ON)
option(HYDROCAP_BUILD_SESSION       "构建会话编排实现（src/session，只依赖接口层）" ON)
option(HYDROCAP_BUILD_CAPTURE       "构建 Windows 屏幕采集实现（src/capture）" ON)
option(HYDROCAP_BUILD_MUX           "构建 FFmpeg 封装实现（src/mux，需要 HYDROCAP_WITH_FFMPEG）" ON)
option(HYDROCAP_BUILD_CODEC         "构建 FFmpeg 编码实现（src/codec，需要 HYDROCAP_WITH_FFMPEG）" ON)
option(HYDROCAP_BUILD_TOOLS         "构建验证用的小工具（tools/）"            ON)
option(HYDROCAP_BUILD_CLI           "构建命令行入口（src/cli，需要 FFmpeg 与采集层）" ON)
option(HYDROCAP_BUILD_IPC           "构建跨进程契约层（src/ipc，session.json / 管道 / 恢复）" ON)
option(HYDROCAP_BUILD_RUNTIME       "构建组合根（src/runtime，装配采集/编码/封装）" ON)

# GUI 默认关闭：它比别处多一个 Qt 依赖，一个只想编内核与测试的人不该被它拦住。
# 构建交付用的 hydrocap.exe 时显式 -DHYDROCAP_BUILD_GUI=ON。
option(HYDROCAP_BUILD_GUI           "构建图形入口（src/gui，需要 Qt6 Widgets）"  OFF)
option(HYDROCAP_FETCH_GTEST         "本机找不到 GoogleTest 时用 FetchContent 下载" OFF)
option(HYDROCAP_WITH_QT             "启用 Qt 采集适配层（需要 Qt6）"          OFF)
option(HYDROCAP_WITH_FFMPEG         "启用 libav* 适配层（需要 FFmpeg 开发包）" OFF)
option(HYDROCAP_WARNINGS_AS_ERRORS  "把编译警告视为错误"                     OFF)

# FFmpeg 开发包根目录（其下应有 include/ 与 lib/，共享版还有 bin/）。
# 也可以用环境变量 HYDROCAP_FFMPEG_ROOT，或把路径加进 CMAKE_PREFIX_PATH。
set(HYDROCAP_FFMPEG_ROOT "" CACHE PATH "FFmpeg 开发包根目录（含 include/ 与 lib/）")

# Qt6 安装根（含 lib/cmake/Qt6 的那一层）。默认空：不设则交给 find_package 自己找，
# 设了就先把它塞进 CMAKE_PREFIX_PATH。脚本从 --qt 参数或 HYDROCAP_QT_ROOT 取，
# 项目内则认 third_party/Qt6，任何机器上的绝对路径都不写死在这里。
set(HYDROCAP_QT_ROOT "" CACHE PATH "Qt6 安装根目录（含 lib/cmake/Qt6）")

function(hydrocap_set_warnings target)
    if (MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        if (HYDROCAP_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
        if (HYDROCAP_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# 测试代码需要拿到公共头文件目录，用于"头文件自包含/无第三方头/命名规范"的静态检查
set(HYDROCAP_PUBLIC_INCLUDE "${CMAKE_SOURCE_DIR}/include" CACHE INTERNAL "接口头文件根目录")
