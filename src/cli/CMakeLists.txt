# 命令行入口（S7）。
#
# 一个静态库 + 一个薄 exe：库里的东西（解析、状态 JSON、管道、worker、恢复）
# 都能被单元测试直接链接；wpsrecmain.cpp 只做分派，避免"要测的逻辑锁在 exe 里"。
#
# 文件名带 wpsrec 前缀是被 tests/unit/testnamingconvention.cpp 强制的：src/ 下不支持
# 例外（例外只有 tests/ 和 tools/），而 exe 的名字由 OUTPUT_NAME 决定，与源文件名无关。
#
# 只有 FFmpeg 与会话模块都就绪时才构建：CLI 的 --record 与 --start 依赖真实编码/封装，
# 缺一个就只剩一个能打印 --version 的壳子，那种目标不如不存在。
if (NOT (TARGET wpsrec_session AND TARGET wpsrec_capture AND TARGET wpsrec_codec AND TARGET wpsrec_mux))
    return()
endif()

add_library(wpsrec_cli STATIC
    wpsreclicommands.cpp
    wpsrecliexitcode.h
    wpsreclijson.cpp
    wpsrecliparser.cpp
    wpsreclipipe.cpp
    wpsrecliprocess.cpp
    wpsreclirecovery.cpp
    wpsrecliruntime.cpp
    wpsreclisessionfile.cpp
    wpsreclistatusjson.cpp
    wpsrecliworker.cpp
)
add_library(wpsrec::cli ALIAS wpsrec_cli)

target_link_libraries(wpsrec_cli
    PUBLIC wpsrec::api
    PRIVATE wpsrec::session
            wpsrec::capture
            wpsrec::codec
            wpsrec::mux
            psapi)
target_include_directories(wpsrec_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_cli)

add_executable(wpsrecorder_cli wpsrecmain.cpp)
target_link_libraries(wpsrecorder_cli PRIVATE wpsrec::cli)
wpsrec_set_warnings(wpsrecorder_cli)
target_compile_definitions(wpsrecorder_cli PRIVATE
    WPSREC_CLI_VERSION="${PROJECT_VERSION}")

# 需求 §5.7.1 把文件名定死了：`wpsrecorder_cli.exe`，不得改名。
set_target_properties(wpsrecorder_cli PROPERTIES OUTPUT_NAME wpsrecorder_cli)

# 产物旁边必须有 FFmpeg 的 DLL，否则双击/脚本直接跑会缺 av*.dll。
wpsrec_copy_ffmpeg_runtime(wpsrecorder_cli)
