# 依赖查找。库里由使用者自行准备；本文件只负责"找得到就用、找不到给清晰指引"。

# ── GoogleTest ───────────────────────────────────────────────────────
# 优先用 FetchContent（可选），否则 find_package（vcpkg / 本地安装 / IDE 自带）。
# 注意：MinGW 无法链接 MSVC 编译的 gtest.lib（Miniconda 里就有一份），
#       这里会提前拦下来，而不是等到链接期报几十行 undefined reference。
function(hydrocap_require_gtest)
    if (HYDROCAP_FETCH_GTEST)
        message(STATUS "hydrocap: 使用 FetchContent 获取 googletest v1.15.2")
        include(FetchContent)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(googletest
            GIT_REPOSITORY https://github.com/google/googletest.git
            GIT_TAG        v1.15.2
            GIT_SHALLOW    TRUE)
        FetchContent_MakeAvailable(googletest)
    else()
        find_package(GTest CONFIG QUIET)

        if (NOT GTest_FOUND)
            message(FATAL_ERROR
                "未找到 GoogleTest。三选一：\n"
                "  1) 安装后重试（vcpkg install gtest，或把 GTestConfig.cmake 加入 CMAKE_PREFIX_PATH）\n"
                "  2) 配置时加 -DHYDROCAP_FETCH_GTEST=ON 让 CMake 自动下载\n"
                "  3) 只编译接口层：-DHYDROCAP_BUILD_TESTS=OFF")
        endif()

        hydrocap_check_gtest_compatible()
    endif()

    if (NOT TARGET GTest::gtest_main)
        message(FATAL_ERROR "找到的 GoogleTest 缺少 GTest::gtest_main 目标，请检查安装完整性")
    endif()

    message(STATUS "hydrocap: GoogleTest 就绪 (${GTest_DIR})")
endfunction()

# 编译器与 GoogleTest 二进制必须同 ABI：MinGW 不能链接 MSVC 产的 .lib
function(hydrocap_check_gtest_compatible)
    if (MSVC)
        return()
    endif()

    set(_gtest_imported "")
    foreach(_config IN ITEMS "" "_RELEASE" "_DEBUG" "_MINSIZEREL" "_RELWITHDEBINFO" "_NOCONFIG")
        get_target_property(_location GTest::gtest IMPORTED_LOCATION${_config})
        if (_location)
            set(_gtest_imported "${_location}")
            break()
        endif()
    endforeach()

    if (_gtest_imported MATCHES "\\.lib$")
        message(FATAL_ERROR
            "找到的 GoogleTest 是 MSVC 构建的（${_gtest_imported}），\n"
            "当前编译器是 ${CMAKE_CXX_COMPILER_ID}，两者 ABI 不兼容，链接必然失败。\n"
            "请改用：-DHYDROCAP_FETCH_GTEST=ON（推荐），或提供一个与当前编译器匹配的 GoogleTest。")
    endif()
endfunction()

# ── FFmpeg（封装 / 编码适配层需要，接口与纯逻辑测试不依赖） ──────────
# 约定：使用者的 FFmpeg 装在某个根目录下，根目录里同时有 include/ 与 lib/；
#       共享版还会多一个 bin/（运行期 DLL）。找不到就跳过相关模块并给出可操作的提示，
#       而不是在链接期丢一堆 undefined reference。
function(hydrocap_require_ffmpeg)
    if (NOT HYDROCAP_WITH_FFMPEG)
        return()
    endif()

    set(_hints)
    if (HYDROCAP_FFMPEG_ROOT)
        list(APPEND _hints "${HYDROCAP_FFMPEG_ROOT}")
    endif()
    if (DEFINED ENV{HYDROCAP_FFMPEG_ROOT})
        list(APPEND _hints "$ENV{HYDROCAP_FFMPEG_ROOT}")
    endif()
    list(APPEND _hints ${CMAKE_PREFIX_PATH})

    find_path(HYDROCAP_FFMPEG_INCLUDE_DIR libavformat/avformat.h
              HINTS ${_hints} PATH_SUFFIXES include)
    foreach(_name IN ITEMS avformat avcodec avfilter avutil swresample swscale)
        string(TOUPPER "${_name}" _upper)
        find_library(HYDROCAP_${_upper}_LIBRARY NAMES ${_name}
                     HINTS ${_hints} PATH_SUFFIXES lib)
    endforeach()

    if (NOT HYDROCAP_FFMPEG_INCLUDE_DIR
        OR NOT HYDROCAP_AVFORMAT_LIBRARY
        OR NOT HYDROCAP_AVCODEC_LIBRARY
        OR NOT HYDROCAP_AVUTIL_LIBRARY
        OR NOT HYDROCAP_AVFILTER_LIBRARY
        OR NOT HYDROCAP_SWSCALE_LIBRARY)
        message(WARNING
            "HYDROCAP_WITH_FFMPEG=ON，但没有找到 libavformat / libavcodec 的开发文件。\n"
            "  请配置：-DHYDROCAP_FFMPEG_ROOT=<FFmpeg 开发包根目录>（该目录下应有 include/ 与 lib/），\n"
            "  或把 FFmpeg 的 include 与 lib 加入 CMAKE_PREFIX_PATH，\n"
            "  或设环境变量 HYDROCAP_FFMPEG_ROOT。\n"
            "  本轮跳过 src/mux 与 src/codec（封装与编码适配层）。")
        set(HYDROCAP_FFMPEG_FOUND FALSE PARENT_SCOPE)
        return()
    endif()

    # 共享版把 DLL 放在 bin/；测试与产物都要求它在 PATH 上，这里直接拷到输出目录，
    # 免得每台机器都要手工改环境变量。
    if (NOT HYDROCAP_FFMPEG_RUNTIME_DIR)
        foreach(_candidate IN LISTS _hints)
            if (EXISTS "${_candidate}/bin")
                set(HYDROCAP_FFMPEG_RUNTIME_DIR "${_candidate}/bin" CACHE PATH
                    "FFmpeg 运行库目录（含 avformat-*.dll）" FORCE)
                break()
            endif()
        endforeach()
    endif()

    if (NOT TARGET hydrocap::ffmpeg)
        add_library(hydrocap_ffmpeg INTERFACE)
        add_library(hydrocap::ffmpeg ALIAS hydrocap_ffmpeg)
        target_include_directories(hydrocap_ffmpeg INTERFACE ${HYDROCAP_FFMPEG_INCLUDE_DIR})
        target_link_libraries(hydrocap_ffmpeg INTERFACE
            ${HYDROCAP_AVFORMAT_LIBRARY}
            ${HYDROCAP_AVCODEC_LIBRARY}
            ${HYDROCAP_AVUTIL_LIBRARY}
            ${HYDROCAP_AVFILTER_LIBRARY}
            ${HYDROCAP_SWRESAMPLE_LIBRARY}
            ${HYDROCAP_SWSCALE_LIBRARY})
    endif()

    message(STATUS "hydrocap: FFmpeg 就绪 (${HYDROCAP_FFMPEG_INCLUDE_DIR})")
    if (WIN32 AND HYDROCAP_FFMPEG_RUNTIME_DIR)
        message(STATUS "hydrocap: FFmpeg 运行库 ${HYDROCAP_FFMPEG_RUNTIME_DIR}")
    endif()
    set(HYDROCAP_FFMPEG_FOUND TRUE PARENT_SCOPE)
endfunction()

# 把 FFmpeg 的 DLL 拷到目标输出目录（仅 Windows 共享版需要）。
# 字幕烧录与语音识别用的滤镜在 avfilter 里，这里一并部署。
# copy_if_different 保证第二次构建不再复制。
function(hydrocap_copy_ffmpeg_runtime target)
    if (NOT WIN32 OR NOT HYDROCAP_FFMPEG_RUNTIME_DIR)
        return()
    endif()

    set(_dlls)
    foreach(_module IN ITEMS avformat avcodec avfilter avutil swresample swscale)
        file(GLOB _matched "${HYDROCAP_FFMPEG_RUNTIME_DIR}/${_module}*.dll")
        list(APPEND _dlls ${_matched})
    endforeach()
    if (NOT _dlls)
        return()
    endif()

    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_dlls} "$<TARGET_FILE_DIR:${target}>"
        COMMENT "拷贝 FFmpeg 运行库到 ${target} 输出目录")
endfunction()
