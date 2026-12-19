# 进程内媒体引擎的测试：解码器（HydrocapMediaDecoder）与导出会话（HydrocapMediaExportSession）。
#
# 这一组必须真的编码/解码，所以和 mux / codec 的测试一样直接链接 FFmpeg
# （生产库里 FFmpeg 是 PRIVATE 链接，接口里不出现 AV* 类型；这里为了回读产物
# 自己再链一次）。
if (NOT TARGET hydrocap_media)
    return()
endif()

add_executable(hydrocap_media_tests
    testmediaengine.cpp)

target_link_libraries(hydrocap_media_tests PRIVATE
    hydrocap::media
    hydrocap::ffmpeg
    GTest::gtest_main)

target_include_directories(hydrocap_media_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
hydrocap_set_warnings(hydrocap_media_tests)

# 必须在 gtest_discover_tests 之前：发现阶段要运行一次测试程序，那时 DLL 就得在 exe 旁边。
hydrocap_copy_ffmpeg_runtime(hydrocap_media_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_media_tests DISCOVERY_TIMEOUT 60)
