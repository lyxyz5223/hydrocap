# 全局构建选项。所有开关默认关闭"额外依赖"，保证仅用标准库即可编译接口与测试。

option(WPSREC_BUILD_TESTS         "构建单元测试与契约测试"                 ON)
option(WPSREC_BUILD_SESSION       "构建会话编排实现（src/session，只依赖接口层）" ON)
option(WPSREC_BUILD_CAPTURE       "构建 Windows 屏幕采集实现（src/capture）" ON)
option(WPSREC_BUILD_MUX           "构建 FFmpeg 封装实现（src/mux，需要 WPSREC_WITH_FFMPEG）" ON)
option(WPSREC_BUILD_CODEC         "构建 FFmpeg 编码实现（src/codec，需要 WPSREC_WITH_FFMPEG）" ON)
option(WPSREC_BUILD_TOOLS         "构建验证用的小工具（tools/）"            ON)
option(WPSREC_BUILD_CLI           "构建命令行入口（src/cli，需要 FFmpeg 与采集层）" ON)
option(WPSREC_FETCH_GTEST         "本机找不到 GoogleTest 时用 FetchContent 下载" OFF)
option(WPSREC_WITH_QT             "启用 Qt 采集适配层（需要 Qt6）"          OFF)
option(WPSREC_WITH_FFMPEG         "启用 libav* 适配层（需要 FFmpeg 开发包）" OFF)
option(WPSREC_WARNINGS_AS_ERRORS  "把编译警告视为错误"                     OFF)

# FFmpeg 开发包根目录（其下应有 include/ 与 lib/，共享版还有 bin/）。
# 也可以用环境变量 WPSREC_FFMPEG_ROOT，或把路径加进 CMAKE_PREFIX_PATH。
set(WPSREC_FFMPEG_ROOT "" CACHE PATH "FFmpeg 开发包根目录（含 include/ 与 lib/）")

function(wpsrec_set_warnings target)
    if (MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        if (WPSREC_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
        if (WPSREC_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

# 测试代码需要拿到公共头文件目录，用于"头文件自包含/无第三方头/命名规范"的静态检查
set(WPSREC_PUBLIC_INCLUDE "${CMAKE_SOURCE_DIR}/include" CACHE INTERNAL "接口头文件根目录")
