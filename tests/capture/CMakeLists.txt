# 采集层的测试：只用假后端 + 假时钟，不需要屏幕，也不会拖慢 CI。
if (NOT TARGET hydrocap_capture)
    return()
endif()

set(HYDROCAP_CAPTURE_TEST_SOURCES
    testclickhighlight.cpp
    testdesktopvideosource.cpp
    testdeviceenumerator.cpp
    testframepacer.cpp
    testmousehook.cpp
    testwasapiaudiosource.cpp
    testwgcgrabber.cpp
    testwindowcapture.cpp
)

add_executable(hydrocap_capture_tests ${HYDROCAP_CAPTURE_TEST_SOURCES})

target_link_libraries(hydrocap_capture_tests PRIVATE hydrocap::capture GTest::gtest_main ole32 uuid)
target_include_directories(hydrocap_capture_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
hydrocap_set_warnings(hydrocap_capture_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_capture_tests DISCOVERY_TIMEOUT 60)
