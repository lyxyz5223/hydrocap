if (NOT (TARGET hydrocap_logging AND TARGET hydrocap::ffmpeg))
    return()
endif()

add_executable(hydrocap_logging_tests
    testlogging.cpp
    ${CMAKE_SOURCE_DIR}/src/runtime/hydrocapffmpegbridge.cpp
)
target_link_libraries(hydrocap_logging_tests PRIVATE
    hydrocap::logging
    hydrocap::ffmpeg
    GTest::gtest_main)
target_include_directories(hydrocap_logging_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
hydrocap_set_warnings(hydrocap_logging_tests)
hydrocap_copy_ffmpeg_runtime(hydrocap_logging_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_logging_tests DISCOVERY_TIMEOUT 60)
