# 封装层的测试：既要真实落盘，也要用 libavformat 把文件读回来，
# 因此直接链接 FFmpeg（生产代码是 PRIVATE 链接，这里需要自己再链一次）。
if (NOT TARGET hydrocap_mux)
    return()
endif()

# 契约实现也编进来：同一套断言既要跑 Fake，也要跑这里的真实实现。
add_executable(hydrocap_mux_tests
    testlibavmuxer.cpp
    testlibavremuxer.cpp
    testlibavtranscoder.cpp
    ${CMAKE_SOURCE_DIR}/tests/contract/muxercontract.cpp)

# 剪辑用例要用真编码器造素材，所以还要链 codec。
target_link_libraries(hydrocap_mux_tests PRIVATE
    hydrocap::mux
    hydrocap::codec
    hydrocap::ffmpeg
    GTest::gtest_main)

target_include_directories(hydrocap_mux_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
hydrocap_set_warnings(hydrocap_mux_tests)

# 必须在 gtest_discover_tests 之前：发现阶段要运行一次测试程序，
# 那时 DLL 就得在 exe 旁边，否则列不出用例。
hydrocap_copy_ffmpeg_runtime(hydrocap_mux_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_mux_tests DISCOVERY_TIMEOUT 60)
