# 会话层的测试。
#
# 两个可执行文件，故意分开：
#   wpsrec_session_tests    —— 行为、状态机、停止序列、输出路径；全部用替身，不碰后端；
#   wpsrec_session_e2e_tests —— 假采集源 + 真编码器 + 真封装器，验证产物真的能播。
# 分开是为了让"会话逻辑"的反馈不被 FFmpeg 的加载与真实编码耗时拖慢，
# 也让没有 FFmpeg 的机器仍然能跑状态机那一半。
if (NOT TARGET wpsrec_session)
    return()
endif()

add_executable(wpsrec_session_tests
    testrecordingsession.cpp
    testpacketwriter.cpp
    testoutputpath.cpp)

target_link_libraries(wpsrec_session_tests PRIVATE
    wpsrec::session
    GTest::gtest_main)

target_include_directories(wpsrec_session_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
wpsrec_set_warnings(wpsrec_session_tests)

include(GoogleTest)
gtest_discover_tests(wpsrec_session_tests DISCOVERY_TIMEOUT 60)

if (TARGET wpsrec_codec AND TARGET wpsrec_mux)
    add_executable(wpsrec_session_e2e_tests
        testlibavsession.cpp
        testrecoverpart.cpp)

    target_link_libraries(wpsrec_session_e2e_tests PRIVATE
        wpsrec::session
        wpsrec::codec
        wpsrec::mux
        wpsrec::ffmpeg
        GTest::gtest_main)

    target_include_directories(wpsrec_session_e2e_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src
        ${CMAKE_SOURCE_DIR}/tests)
    wpsrec_set_warnings(wpsrec_session_e2e_tests)

    # AC-22 的强杀用例要启动一个真实进程。把它的路径编进来，而不是在运行时猜相对目录：
    # 测试 exe 与工具 exe 的布局会随构建类型变，猜错的表现是"跳过"——那等于没测。
    if (TARGET wpsrec_record_probe)
        target_compile_definitions(wpsrec_session_e2e_tests PRIVATE
            WPSREC_RECORD_PROBE_EXE="$<TARGET_FILE:wpsrec_record_probe>")
        add_dependencies(wpsrec_session_e2e_tests wpsrec_record_probe)
    endif()

    # 必须在 gtest_discover_tests 之前：发现阶段要运行一次测试程序，
    # 那时 DLL 就得在 exe 旁边，否则列不出用例。
    wpsrec_copy_ffmpeg_runtime(wpsrec_session_e2e_tests)

    gtest_discover_tests(wpsrec_session_e2e_tests DISCOVERY_TIMEOUT 60)
endif()
