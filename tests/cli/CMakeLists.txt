# 命令行入口的测试。
#
# 只测"不需要屏幕、不需要 FFmpeg"的那部分：解析与 JSON。真实录制属于 e2e，
# 放在 tests/session 与 tools/record_probe 那条线上。
if (NOT TARGET hydrocap_cli)
    return()
endif()

add_executable(hydrocap_cli_tests
    testcliparser.cpp
    testclipipe.cpp
    testclirecovery.cpp
    testclisessionfile.cpp
    testclistatusjson.cpp
    testcliworker.cpp)

target_link_libraries(hydrocap_cli_tests PRIVATE
    hydrocap::cli
    hydrocap::ipc      # 管道 / 恢复 / session.json 的用例直接 include 这几块的头
    GTest::gtest_main)

target_include_directories(hydrocap_cli_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src)
hydrocap_set_warnings(hydrocap_cli_tests)

# 链接 hydrocap::cli 时，只要引用到 hydrocapliworker.cpp 里的符号（worker 主循环的分派函数），
# 链接器就会把整个目标文件拉进来，连带 runWorker 对采集/编码/封装的引用。那些库的
# DLL 不在 PATH 上时，测试进程起不来（0xc0000135）。给它拷一份 FFmpeg 运行库。
hydrocap_copy_ffmpeg_runtime(hydrocap_cli_tests)

# 恢复测试要在独立进程里占住文件，才能触发"源删不掉"的降级路径。
# 工具路径在编译期定下来，测试运行时直接 CreateProcess 它。
if (TARGET hydrocap_file_lock)
    add_dependencies(hydrocap_cli_tests hydrocap_file_lock)
    target_compile_definitions(hydrocap_cli_tests PRIVATE
        HYDROCAP_FILE_LOCK_TOOL="$<TARGET_FILE:hydrocap_file_lock>")
endif()

include(GoogleTest)
gtest_discover_tests(hydrocap_cli_tests DISCOVERY_TIMEOUT 60)
