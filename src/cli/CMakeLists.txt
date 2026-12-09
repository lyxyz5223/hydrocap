# 命令行入口（S7）。
#
# 一个静态库 + 一个薄 exe：库里的东西（解析、状态 JSON、worker、命令分派）
# 都能被单元测试直接链接；wpsrecmain.cpp 只做分派，避免"要测的逻辑锁在 exe 里"。
#
# 文件名带 wpsrec 前缀是被 tests/unit/testnamingconvention.cpp 强制的：src/ 下不支持
# 例外（例外只有 tests/ 和 tools/），而 exe 的名字由 OUTPUT_NAME 决定，与源文件名无关。
#
# 与 GUI 共用的部分已经搬走：跨进程契约在 `wpsrec_ipc`，组合根在 `wpsrec_runtime`。
# 这里只剩 argv 语义和 CLI 自己的输出格式，没有一个 GUI 会碰的符号。
#
# 只有 FFmpeg 与会话模块都就绪时才构建：CLI 的 --record 与 --start 依赖真实编码/封装，
# 缺一个就只剩一个能打印 --version 的壳子，那种目标不如不存在。
if (NOT (TARGET wpsrec_session AND TARGET wpsrec_capture AND TARGET wpsrec_codec AND TARGET wpsrec_mux))
    return()
endif()

add_library(wpsrec_cli STATIC
    wpsreclicommands.cpp
    wpsrecliexitcode.h
    wpsrecliparser.cpp
    wpsreclistatusjson.cpp
    wpsrecliworker.cpp
)
add_library(wpsrec::cli ALIAS wpsrec_cli)

target_link_libraries(wpsrec_cli
    PUBLIC wpsrec::api
    PRIVATE wpsrec::ipc
            wpsrec::runtime)
target_include_directories(wpsrec_cli PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_cli)

add_executable(wpsrecorder_cli wpsrecmain.cpp)
target_link_libraries(wpsrecorder_cli PRIVATE wpsrec::cli)
wpsrec_set_warnings(wpsrecorder_cli)
target_compile_definitions(wpsrecorder_cli PRIVATE
    WPSREC_CLI_VERSION="${PROJECT_VERSION}")

# 需求 §5.7.1 把文件名定死了：`wpsrecorder_cli.exe`，不得改名。
set_target_properties(wpsrecorder_cli PROPERTIES OUTPUT_NAME wpsrecorder_cli)

if (WIN32)
    # 控制台程序同样有窗口图标与"文件图标"：前者由 Windows 从 PE 资源里取（控制台窗口
    # 左上角），后者是资源管理器里那一枚。不加的话两者都是系统默认的空白窗口图标。
    # CLI 不链接 Qt，所以只有一个 .rc，没有 setWindowIcon 那一步。
    target_sources(wpsrecorder_cli PRIVATE "${PROJECT_SOURCE_DIR}/assets/wpsrecappicon.rc")
    target_include_directories(wpsrecorder_cli PRIVATE "${PROJECT_SOURCE_DIR}/assets")
endif()

# 产物旁边必须有 FFmpeg 的 DLL，否则双击/脚本直接跑会缺 av*.dll。
wpsrec_copy_ffmpeg_runtime(wpsrecorder_cli)
