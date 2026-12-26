hydrocap_require_gtest()

set(HYDROCAP_TEST_SOURCES
    unit/teststatusresult.cpp
    unit/testtimebase.cpp
    unit/testmediatypes.cpp
    unit/testframes.cpp
    unit/testinterfacecontract.cpp
    unit/testpipelineflow.cpp
    unit/testheaderhygiene.cpp
    unit/testnamingconvention.cpp
    unit/testcontainerprofile.cpp
    contract/videoencodercontract.cpp
    contract/testvideoencodercontract.cpp
    contract/audioencodercontract.cpp
    contract/testaudioencodercontract.cpp
    contract/muxercontract.cpp
    contract/testmuxercontract.cpp
)

add_executable(hydrocap_tests ${HYDROCAP_TEST_SOURCES})
target_link_libraries(hydrocap_tests PRIVATE hydrocap::api GTest::gtest_main)
target_include_directories(hydrocap_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(hydrocap_tests PRIVATE
    HYDROCAP_PUBLIC_INCLUDE_DIR="${HYDROCAP_PUBLIC_INCLUDE}"
    HYDROCAP_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
hydrocap_set_warnings(hydrocap_tests)

include(GoogleTest)
gtest_discover_tests(hydrocap_tests DISCOVERY_TIMEOUT 60)

# ─────────────────────────────────────────────────────────────────────
#  头文件自包含检查：为每个公共头生成一个只 #include 它的翻译单元。
#  任何漏 include、循环依赖、意外暴露第三方头，都会在这里编译失败。
# ─────────────────────────────────────────────────────────────────────
set(_selfcontained_dir ${CMAKE_CURRENT_BINARY_DIR}/selfcontained)
file(MAKE_DIRECTORY ${_selfcontained_dir})
file(GLOB_RECURSE _public_headers RELATIVE ${HYDROCAP_PUBLIC_INCLUDE}
     ${HYDROCAP_PUBLIC_INCLUDE}/hydrocap/*.h)

set(_selfcontained_sources)
foreach(_header IN LISTS _public_headers)
    string(REPLACE "/" "_" _flat ${_header})
    string(REPLACE ".h" "" _flat ${_flat})
    set(_tu ${_selfcontained_dir}/${_flat}.cpp)
    file(WRITE ${_tu} "#include <${_header}>\n")
    list(APPEND _selfcontained_sources ${_tu})
endforeach()

add_library(hydrocap_header_check OBJECT ${_selfcontained_sources})
target_link_libraries(hydrocap_header_check PRIVATE hydrocap::api)

# 实现层（src/）的测试：对应模块存在时才加入
add_subdirectory(session)
add_subdirectory(capture)
add_subdirectory(mux)
add_subdirectory(codec)
add_subdirectory(cli)
add_subdirectory(media)
add_subdirectory(logging)

# GUI 的控制器状态机测试。它自带 QCoreApplication 入口，不属于上面那个 gtest_main。
if (TARGET hydrocap_gui)
    add_subdirectory(gui)
endif()
if (TARGET hydrocap_preview)
    add_subdirectory(preview)
endif()

# ─────────────────────────────────────────────────────────────────────
#  内部头自包含检查：与公共头同样的道理，但 target 得等模块建出来之后才存在，
#  所以放在最后。会话头把 observerThrew() 内联在类里、新依赖 <atomic>——
#  "内联实现 + 新依赖"正是这套检查该拦的东西，只 glob 公共头会漏掉它。
#
#  mux / codec 的头要额外挂 FFmpeg 的 include，按模块挂进来是另一件事，暂不纳入。
# ─────────────────────────────────────────────────────────────────────
set(_internal_headers)
if (TARGET hydrocap_logging)
    list(APPEND _internal_headers logging/hydrocaplog.h)
endif()
if (TARGET hydrocap_session)
    file(GLOB _session_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/session/*.h)
    list(APPEND _internal_headers ${_session_headers})
endif()
if (TARGET hydrocap_capture)
    file(GLOB _capture_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/capture/*.h)
    list(APPEND _internal_headers ${_capture_headers})
endif()
if (TARGET hydrocap_cli)
    # CLI 的头同样不许"靠别人先 include"：它内部 include 的是 "cli/xxx.h"，
    # 只有一个 TU 单独编过，才能证明这套写法自洽。
    file(GLOB _cli_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/cli/*.h)
    list(APPEND _internal_headers ${_cli_headers})
endif()
if (TARGET hydrocap_ipc)
    # 跨进程契约层的头要能被 GUI（Qt 工程）直接 include，所以更得先证明它不靠别人。
    file(GLOB _ipc_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/ipc/*.h)
    list(APPEND _internal_headers ${_ipc_headers})
endif()
if (TARGET hydrocap_runtime)
    file(GLOB _runtime_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/runtime/*.h)
    list(APPEND _internal_headers ${_runtime_headers})
endif()
# src/gui 不进来：它的头 include <QWidget> 之类，脱离 Qt 的 include 路径必然编不过，
# 那是"需要 Qt"，不是"头不自包含"。GUI 的编译正确性由它自己的目标保证。

if (_internal_headers)
    set(_internal_sources)
    foreach(_header IN LISTS _internal_headers)
        string(REPLACE "/" "_" _flat ${_header})
        string(REPLACE ".h" "" _flat ${_flat})
        set(_tu ${_selfcontained_dir}/internal_${_flat}.cpp)
        # 用引号形式，与实现文件里的写法一致：这也顺带验证了 "模块/头.h" 的 include 约定。
        file(WRITE ${_tu} "#include \"${_header}\"\n")
        list(APPEND _internal_sources ${_tu})
    endforeach()

    add_library(hydrocap_internal_header_check OBJECT ${_internal_sources})
    target_link_libraries(hydrocap_internal_header_check PRIVATE hydrocap::api)
    if (TARGET hydrocap_logging)
        target_link_libraries(hydrocap_internal_header_check PRIVATE hydrocap::logging)
    endif()
    target_include_directories(hydrocap_internal_header_check PRIVATE ${CMAKE_SOURCE_DIR}/src)
    hydrocap_set_warnings(hydrocap_internal_header_check)
endif()
