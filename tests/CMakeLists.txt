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
#  mux / codec / media 与 gui / preview 分别有独立的 FFmpeg / Qt 依赖边界，
#  用专用 OBJECT 目标分别做自包含检查，既不把第三方头泄漏进核心头检查，
#  也能在编译期拦截各实现模块头文件的漏 include 问题。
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

# 仅在生成内容变化时落盘，避免每次 CMake reconfigure 改动时间戳触发整批头文件重编。
function(_hydrocap_write_if_changed _path _content)
    if(EXISTS "${_path}")
        file(READ "${_path}" _existing)
        if(_existing STREQUAL "${_content}")
            return()
        endif()
    endif()
    file(WRITE "${_path}" "${_content}")
endfunction()

# FFmpeg 相关内部头自包含检查（src/codec、src/mux、src/media）
set(_ffmpeg_headers)
if (TARGET hydrocap_codec)
    file(GLOB _codec_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/codec/*.h)
    list(APPEND _ffmpeg_headers ${_codec_headers})
endif()
if (TARGET hydrocap_mux)
    file(GLOB _mux_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/mux/*.h)
    list(APPEND _ffmpeg_headers ${_mux_headers})
endif()
if (TARGET hydrocap_media)
    file(GLOB _media_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/media/*.h)
    list(APPEND _ffmpeg_headers ${_media_headers})
endif()

if (_ffmpeg_headers)
    set(_ffmpeg_sources)
    foreach(_header IN LISTS _ffmpeg_headers)
        string(REPLACE "/" "_" _flat ${_header})
        string(REPLACE ".h" "" _flat ${_flat})
        set(_tu ${_selfcontained_dir}/ffmpeg_${_flat}.cpp)
        _hydrocap_write_if_changed("${_tu}" "#include \"${_header}\"\n")
        list(APPEND _ffmpeg_sources ${_tu})
    endforeach()

    add_library(hydrocap_ffmpeg_header_check OBJECT ${_ffmpeg_sources})
    target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::api)
    if (TARGET hydrocap::ffmpeg)
        target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::ffmpeg)
    endif()
    if (TARGET hydrocap_codec)
        target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::codec)
    endif()
    if (TARGET hydrocap_mux)
        target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::mux)
    endif()
    if (TARGET hydrocap_media)
        target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::media)
    endif()
    if (TARGET hydrocap_logging)
        target_link_libraries(hydrocap_ffmpeg_header_check PRIVATE hydrocap::logging)
    endif()
    target_include_directories(hydrocap_ffmpeg_header_check PRIVATE ${CMAKE_SOURCE_DIR}/src)
    hydrocap_set_warnings(hydrocap_ffmpeg_header_check)
endif()

# Preview 内部头自包含检查（src/preview）
if (TARGET hydrocap_preview)
    file(GLOB _preview_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/preview/*.h)
    set(_preview_sources)
    foreach(_header IN LISTS _preview_headers)
        if (NOT WIN32 AND _header MATCHES "d3d11")
            continue()
        endif()
        string(REPLACE "/" "_" _flat ${_header})
        string(REPLACE ".h" "" _flat ${_flat})
        set(_tu ${_selfcontained_dir}/preview_${_flat}.cpp)
        _hydrocap_write_if_changed("${_tu}" "#include \"${_header}\"\n")
        list(APPEND _preview_sources ${_tu})
    endforeach()

    add_library(hydrocap_preview_header_check OBJECT ${_preview_sources})
    target_link_libraries(hydrocap_preview_header_check PRIVATE hydrocap::preview)
    if (WIN32)
        target_compile_definitions(hydrocap_preview_header_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    target_include_directories(hydrocap_preview_header_check PRIVATE ${CMAKE_SOURCE_DIR}/src)
    hydrocap_set_warnings(hydrocap_preview_header_check)
endif()

# GUI 内部头自包含检查（src/gui）
if (TARGET hydrocap_gui)
    file(GLOB _gui_headers RELATIVE ${CMAKE_SOURCE_DIR}/src
         ${CMAKE_SOURCE_DIR}/src/gui/*.h)
    set(_gui_sources)
    foreach(_header IN LISTS _gui_headers)
        string(REPLACE "/" "_" _flat ${_header})
        string(REPLACE ".h" "" _flat ${_flat})
        set(_tu ${_selfcontained_dir}/gui_${_flat}.cpp)
        _hydrocap_write_if_changed("${_tu}" "#include \"${_header}\"\n")
        list(APPEND _gui_sources ${_tu})
    endforeach()

    add_library(hydrocap_gui_header_check OBJECT ${_gui_sources})
    target_link_libraries(hydrocap_gui_header_check PRIVATE hydrocap::gui)
    if (TARGET hydrocap_logging)
        target_link_libraries(hydrocap_gui_header_check PRIVATE hydrocap::logging)
    endif()
    target_include_directories(hydrocap_gui_header_check PRIVATE ${CMAKE_SOURCE_DIR}/src)
    hydrocap_set_warnings(hydrocap_gui_header_check)
endif()
