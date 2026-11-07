# 依赖查找。库里由使用者自行准备；本文件只负责"找得到就用、找不到给清晰指引"。

# ── GoogleTest ───────────────────────────────────────────────────────
# 优先用 FetchContent（可选），否则 find_package（vcpkg / 本地安装 / IDE 自带）。
# 注意：MinGW 无法链接 MSVC 编译的 gtest.lib（Miniconda 里就有一份），
#       这里会提前拦下来，而不是等到链接期报几十行 undefined reference。
function(wpsrec_require_gtest)
    if (WPSREC_FETCH_GTEST)
        message(STATUS "wpsrec: 使用 FetchContent 获取 googletest v1.15.2")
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
                "  2) 配置时加 -DWPSREC_FETCH_GTEST=ON 让 CMake 自动下载\n"
                "  3) 只编译接口层：-DWPSREC_BUILD_TESTS=OFF")
        endif()

        wpsrec_check_gtest_compatible()
    endif()

    if (NOT TARGET GTest::gtest_main)
        message(FATAL_ERROR "找到的 GoogleTest 缺少 GTest::gtest_main 目标，请检查安装完整性")
    endif()

    message(STATUS "wpsrec: GoogleTest 就绪 (${GTest_DIR})")
endfunction()

# 编译器与 GoogleTest 二进制必须同 ABI：MinGW 不能链接 MSVC 产的 .lib
function(wpsrec_check_gtest_compatible)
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
            "请改用：-DWPSREC_FETCH_GTEST=ON（推荐），或提供一个与当前编译器匹配的 GoogleTest。")
    endif()
endfunction()

# ── 适配层依赖（实现阶段才需要，接口与测试不依赖） ──────────────────
function(wpsrec_report_optional_deps)
    if (WPSREC_WITH_QT)
        find_package(Qt6 QUIET COMPONENTS Gui)
        if (NOT Qt6_FOUND)
            message(WARNING "WPSREC_WITH_QT=ON 但未找到 Qt6，请设置 CMAKE_PREFIX_PATH 指向 Qt 安装目录")
        endif()
    endif()

    if (WPSREC_WITH_FFMPEG)
        find_path(WPSREC_FFMPEG_INCLUDE_DIR libavcodec/avcodec.h)
        if (NOT WPSREC_FFMPEG_INCLUDE_DIR)
            message(WARNING "WPSREC_WITH_FFMPEG=ON 但未找到 libavcodec/avcodec.h，请设置 CMAKE_PREFIX_PATH 指向 FFmpeg 开发包")
        endif()
    endif()
endfunction()
