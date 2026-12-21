# 命令行入口（S7）。
#
# 一个静态库 + 一个薄 exe：库里的东西（解析、状态 JSON、worker、命令分派）
# 都能被单元测试直接链接；hydrocapmain.cpp 只做分派，避免"要测的逻辑锁在 exe 里"。
#
# 文件名带 hydrocap 前缀是被 tests/unit/testnamingconvention.cpp 强制的：src/ 下不支持
# 例外（例外只有 tests/ 和 tools/），而 exe 的名字由 OUTPUT_NAME 决定，与源文件名无关。
#
# 与 GUI 共用的部分已经搬走：跨进程契约在 `hydrocap_ipc`，组合根在 `hydrocap_runtime`。
# 这里只剩 argv 语义和 CLI 自己的输出格式，没有一个 GUI 会碰的符号。
#
# 只有 FFmpeg 与会话模块都就绪时才构建：CLI 的 --record 与 --start 依赖真实编码/封装，
# 缺一个就只剩一个能打印 --version 的壳子，那种目标不如不存在。
if (NOT (TARGET hydrocap_session AND TARGET hydrocap_capture AND TARGET hydrocap_codec AND TARGET hydrocap_mux))
    return()
endif()

find_package(CLI11 2.5 CONFIG QUIET)
if (NOT TARGET CLI11::CLI11)
    include(FetchContent)
    if (POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(cli11
        URL https://codeload.github.com/CLIUtils/CLI11/tar.gz/refs/tags/v2.5.0
        URL_HASH SHA256=17e02b4cddc2fa348e5dbdbb582c59a3486fa2b2433e70a0c3bacb871334fd55)
    FetchContent_MakeAvailable(cli11)
endif()

add_library(hydrocap_cli_lib STATIC
    hydrocapconsole.cpp
    hydrocaplicommands.cpp
    hydrocapliexitcode.h
    hydrocapliparser.cpp
    hydrocaplistatusjson.cpp
    hydrocapliworker.cpp
)
add_library(hydrocap::cli ALIAS hydrocap_cli_lib)

target_link_libraries(hydrocap_cli_lib
    PUBLIC hydrocap::api
    PRIVATE CLI11::CLI11
            hydrocap::logging
            hydrocap::ipc
            hydrocap::runtime)
target_include_directories(hydrocap_cli_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
hydrocap_set_warnings(hydrocap_cli_lib)

add_executable(hydrocap_cli hydrocapmain.cpp)
target_link_libraries(hydrocap_cli PRIVATE hydrocap::cli hydrocap::logging)
hydrocap_set_warnings(hydrocap_cli)
target_compile_definitions(hydrocap_cli PRIVATE
    HYDROCAP_CLI_VERSION="${PROJECT_VERSION}")

# 需求 §5.7.1 把文件名定死了：`hydrocap_cli.exe`，不得改名。
set_target_properties(hydrocap_cli PROPERTIES OUTPUT_NAME hydrocap_cli)

if (WIN32)
    # 控制台程序同样有窗口图标与"文件图标"：前者由 Windows 从 PE 资源里取（控制台窗口
    # 左上角），后者是资源管理器里那一枚。不加的话两者都是系统默认的空白窗口图标。
    # CLI 不链接 Qt，所以只有一个 .rc，没有 setWindowIcon 那一步。
    target_sources(hydrocap_cli PRIVATE "${PROJECT_SOURCE_DIR}/assets/hydrocapappicon.rc")
    target_include_directories(hydrocap_cli PRIVATE "${PROJECT_SOURCE_DIR}/assets")
endif()

# 产物旁边必须有 FFmpeg 的 DLL，否则双击/脚本直接跑会缺 av*.dll。
hydrocap_copy_ffmpeg_runtime(hydrocap_cli)
