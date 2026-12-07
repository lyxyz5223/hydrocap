# 采集层的测试：只用假后端 + 假时钟，不需要屏幕，也不会拖慢 CI。
if (NOT TARGET wpsrec_capture)
    return()
endif()

set(WPSREC_CAPTURE_TEST_SOURCES
    testclickhighlight.cpp
    testdesktopvideosource.cpp
    testdeviceenumerator.cpp
    testframepacer.cpp
    testmousehook.cpp
    testwasapiaudiosource.cpp
    testwgcgrabber.cpp
    testwindowcapture.cpp
)

add_executable(wpsrec_capture_tests ${WPSREC_CAPTURE_TEST_SOURCES})

target_link_libraries(wpsrec_capture_tests PRIVATE wpsrec::capture GTest::gtest_main ole32 uuid)
target_include_directories(wpsrec_capture_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/tests)
wpsrec_set_warnings(wpsrec_capture_tests)

include(GoogleTest)
gtest_discover_tests(wpsrec_capture_tests DISCOVERY_TIMEOUT 60)
