wpsrec_require_gtest()

set(WPSREC_TEST_SOURCES
    unit/teststatusresult.cpp
    unit/testtimebase.cpp
    unit/testmediatypes.cpp
    unit/testframes.cpp
    unit/testinterfacecontract.cpp
    unit/testpipelineflow.cpp
    unit/testheaderhygiene.cpp
    unit/testnamingconvention.cpp
    contract/videoencodercontract.cpp
    contract/testvideoencodercontract.cpp
    contract/muxercontract.cpp
    contract/testmuxercontract.cpp
)

add_executable(wpsrec_tests ${WPSREC_TEST_SOURCES})
target_link_libraries(wpsrec_tests PRIVATE wpsrec::api GTest::gtest_main)
target_include_directories(wpsrec_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(wpsrec_tests PRIVATE
    WPSREC_PUBLIC_INCLUDE_DIR="${WPSREC_PUBLIC_INCLUDE}"
    WPSREC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
wpsrec_set_warnings(wpsrec_tests)

include(GoogleTest)
gtest_discover_tests(wpsrec_tests DISCOVERY_TIMEOUT 60)

# ─────────────────────────────────────────────────────────────────────
#  头文件自包含检查：为每个公共头生成一个只 #include 它的翻译单元。
#  任何漏 include、循环依赖、意外暴露第三方头，都会在这里编译失败。
# ─────────────────────────────────────────────────────────────────────
set(_selfcontained_dir ${CMAKE_CURRENT_BINARY_DIR}/selfcontained)
file(MAKE_DIRECTORY ${_selfcontained_dir})
file(GLOB_RECURSE _public_headers RELATIVE ${WPSREC_PUBLIC_INCLUDE}
     ${WPSREC_PUBLIC_INCLUDE}/wpsrec/*.h)

set(_selfcontained_sources)
foreach(_header IN LISTS _public_headers)
    string(REPLACE "/" "_" _flat ${_header})
    string(REPLACE ".h" "" _flat ${_flat})
    set(_tu ${_selfcontained_dir}/${_flat}.cpp)
    file(WRITE ${_tu} "#include <${_header}>\n")
    list(APPEND _selfcontained_sources ${_tu})
endforeach()

add_library(wpsrec_header_check OBJECT ${_selfcontained_sources})
target_link_libraries(wpsrec_header_check PRIVATE wpsrec::api)

# 实现层（src/）的测试：对应模块存在时才加入
add_subdirectory(capture)
add_subdirectory(mux)
add_subdirectory(codec)
