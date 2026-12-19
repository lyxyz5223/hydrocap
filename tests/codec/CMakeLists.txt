# 编码层的测试：既要跑生命周期契约，也要把真码流经封装器落盘再解码回读，
# 因此直接链接 FFmpeg（生产代码是 PRIVATE 链接，这里需要自己再链一次）。
if (NOT TARGET hydrocap_codec)
    return()
endif()

add_executable(hydrocap_codec_tests
    testlibavvideoencoder.cpp
    testlibavaudioencoder.cpp
    testlibavscaler.cpp
    testlibavaudiomixer.cpp
    testbandscaler.cpp
    ${CMAKE_SOURCE_DIR}/tests/contract/videoencodercontract.cpp
    ${CMAKE_SOURCE_DIR}/tests/contract/audioencodercontract.cpp)

target_link_libraries(hydrocap_codec_tests PRIVATE
    hydrocap::codec
    hydrocap::mux
    hydrocap::ffmpeg
    GTest::gtest_main)

target_include_directories(hydrocap_codec_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
hydrocap_set_warnings(hydrocap_codec_tests)

# 必须在 gtest_discover_tests 之前：发现阶段要运行一次测试程序，
# 那时 DLL 就得在 exe 旁边，否则列不出用例。
hydrocap_copy_ffmpeg_runtime(hydrocap_codec_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_codec_tests DISCOVERY_TIMEOUT 60)
