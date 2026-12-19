# 会话层的测试。
#
# 两个可执行文件，故意分开：
#   hydrocap_session_tests    —— 行为、状态机、停止序列、输出路径；全部用替身，不碰后端；
#   hydrocap_session_e2e_tests —— 假采集源 + 真编码器 + 真封装器，验证产物真的能播。
# 分开是为了让"会话逻辑"的反馈不被 FFmpeg 的加载与真实编码耗时拖慢，
# 也让没有 FFmpeg 的机器仍然能跑状态机那一半。
if (NOT TARGET hydrocap_session)
    return()
endif()

add_executable(hydrocap_session_tests
    testrecordingsession.cpp
    testpacketwriter.cpp
    testoutputpath.cpp)

target_link_libraries(hydrocap_session_tests PRIVATE
    hydrocap::session
    GTest::gtest_main)

target_include_directories(hydrocap_session_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
hydrocap_set_warnings(hydrocap_session_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_session_tests DISCOVERY_TIMEOUT 60)

if (TARGET hydrocap_codec AND TARGET hydrocap_mux)
    add_executable(hydrocap_session_e2e_tests
        testlibavsession.cpp
        testrecoverpart.cpp)

    target_link_libraries(hydrocap_session_e2e_tests PRIVATE
        hydrocap::session
        hydrocap::codec
        hydrocap::mux
        hydrocap::ffmpeg
        GTest::gtest_main)

    target_include_directories(hydrocap_session_e2e_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/tests)
    hydrocap_set_warnings(hydrocap_session_e2e_tests)

    # AC-22 的强杀用例要启动一个真实进程。把它的路径编进来，而不是在运行时猜相对目录：
    # 测试 exe 与工具 exe 的布局会随构建类型变，猜错的表现是"跳过"——那等于没测。
    if (TARGET hydrocap_record_probe)
        target_compile_definitions(hydrocap_session_e2e_tests PRIVATE
            HYDROCAP_RECORD_PROBE_EXE="$<TARGET_FILE:hydrocap_record_probe>")
        add_dependencies(hydrocap_session_e2e_tests hydrocap_record_probe)
    endif()

    # 必须在 gtest_discover_tests 之前：发现阶段要运行一次测试程序，
    # 那时 DLL 就得在 exe 旁边，否则列不出用例。
    hydrocap_copy_ffmpeg_runtime(hydrocap_session_e2e_tests)

    gtest_discover_tests(hydrocap_session_e2e_tests DISCOVERY_TIMEOUT 60)
endif()
