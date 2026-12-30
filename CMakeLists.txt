cmake_minimum_required(VERSION 3.20)
project(hydrocap VERSION 0.1.0 LANGUAGES CXX)

# Ninja + MSVC 的头文件依赖靠 cl.exe 的 /showIncludes 输出，CMake 需要知道
# 该输出的本地化前缀。这里不写死任何语言：配置时用当前编译器编译一个只包含
# <stdio.h> 的小文件，从真实输出里取前缀。否则中文版 MSVC 的前缀对不上，
# 改了头文件、.obj 却因为“没变化”不重编，最后链接出布局不一致的可执行文件
# （典型症状是 Run-Time Check Failure #2 - Stack around the variable ... corrupted）。
# 注意：CMake 自带的探测在某些控制台代码页下会把 cl 输出解成乱码（本机实测缓存里
# 出现过“娉ㄦ剰: 鍖呭惈鏂囦欢:”），不能相信内置或缓存里的值。每次配置都用当前
# 编译器重新探测：输出可能是 UTF-8 也可能是 ANSI 字节，先正确转成 UTF-8 再写回
# 缓存和普通变量。
# 探测失败时用 VSLANG=1033 再试一次（强制英文），并把实际编译也切到英文，
# 否则英文前缀和本地化输出仍然对不上；只有确认得到英文前缀才算兜底成功，
# 两次都失败才警告。
if(MSVC AND CMAKE_GENERATOR MATCHES "^Ninja")
    set(_hydrocap_showincludes_probe "${CMAKE_BINARY_DIR}/CMakeFiles/hydrocap_showincludes_probe.cpp")
    file(WRITE "${_hydrocap_showincludes_probe}" "#include <stdio.h>\nint main() { return 0; }\n")

    # cl 的 /showIncludes 文本跟着控制台代码页走：UTF-8 控制台下是 UTF-8 字节，
    # 936 等 ANSI 控制台下是本地代码页字节。file(READ) 不转码，所以先判断原始
    # 字节是否为合法 UTF-8；不是就按系统 ANSI 代码页解码成 UTF-8。不能把 GBK
    # 字节直接存进 CMAKE_CL_SHOWINCLUDES_PREFIX：生成器写 rules.ninja 时编码
    # 转换会失败，文件根本不会生成。
    set(_hydrocap_utf8_byte "( [0-7][0-9a-f] | (c[2-9a-f]|d[0-9a-f])[89ab][0-9a-f] | e0[a-b][0-9a-f][89ab][0-9a-f] | e[1-9a-c][89ab][0-9a-f][89ab][0-9a-f] | ed[89][0-9a-f][89ab][0-9a-f] | e[ef][89ab][0-9a-f][89ab][0-9a-f] | f0[9ab][0-9a-f][89ab][0-9a-f][89ab][0-9a-f][89ab][0-9a-f] | f[1-3][89ab][0-9a-f][89ab][0-9a-f][89ab][0-9a-f][89ab][0-9a-f] | f4[89][0-9a-f][89ab][0-9a-f][89ab][0-9a-f][89ab][0-9a-f])")
    string(REPLACE " " "" _hydrocap_utf8_byte "${_hydrocap_utf8_byte}")

    # 返回前缀到指定变量；空字符串表示这次没有识别出来。
    function(_hydrocap_try_showincludes_prefix out_var)
        set(_hydrocap_probe_out "${CMAKE_BINARY_DIR}/CMakeFiles/hydrocap_showincludes_probe.out")
        file(REMOVE "${_hydrocap_probe_out}")
        execute_process(
            COMMAND ${ARGN}
                    "${CMAKE_CXX_COMPILER}" /nologo /showIncludes /c
                    "${_hydrocap_showincludes_probe}"
                    "/Fo${CMAKE_BINARY_DIR}/CMakeFiles/hydrocap_showincludes_probe.obj"
            RESULT_VARIABLE _hydrocap_result
            OUTPUT_FILE "${_hydrocap_probe_out}")
        set(_hydrocap_prefix "")
        if(_hydrocap_result EQUAL 0 AND EXISTS "${_hydrocap_probe_out}")
            file(READ "${_hydrocap_probe_out}" _hydrocap_text)
            string(HEX "${_hydrocap_text}" _hydrocap_probe_hex)
            if(NOT _hydrocap_probe_hex MATCHES "^${_hydrocap_utf8_byte}*$")
                execute_process(
                    COMMAND "${CMAKE_COMMAND}" -E cat "${_hydrocap_probe_out}"
                    OUTPUT_VARIABLE _hydrocap_text
                    ENCODING ANSI
                    ERROR_QUIET)
            endif()
            string(REPLACE "\r" "" _hydrocap_text "${_hydrocap_text}")
            # 连同冒号后的空白一起取。cl 实际输出是 `注意: 包含文件:  E:\...`（两个
            # 空格），只补一个空格会让 Ninja 的 msvc_deps_prefix 对不上，依赖表整片
            # 变空——改头文件不重编，最终就是栈对象 ABI 不一致。
            string(REGEX MATCH "(^|\n)([^\n]*:)([ \t]+)[A-Za-z]:[\\/][^\n]*stdio\\.h"
                   _hydrocap_match "${_hydrocap_text}")
            if(CMAKE_MATCH_2)
                set(_hydrocap_prefix "${CMAKE_MATCH_2}${CMAKE_MATCH_3}")
            endif()
        endif()
        set(${out_var} "${_hydrocap_prefix}" PARENT_SCOPE)
    endfunction()

    _hydrocap_try_showincludes_prefix(_hydrocap_prefix)
    set(_hydrocap_used_english_fallback FALSE)
    if(NOT _hydrocap_prefix)
        _hydrocap_try_showincludes_prefix(_hydrocap_prefix
            "${CMAKE_COMMAND}" -E env "VSLANG=1033")
        # 只认英文前缀。VSLANG 可能被忽略（没有装英文语言资源时输出仍是本地化
        # 文本），这时不能把本地化前缀当兜底结果，否则实际编译输出和 Ninja 的
        # 期望永远对不上，还会掩盖问题。
        if(_hydrocap_prefix MATCHES "^Note: including file:")
            set(_hydrocap_used_english_fallback TRUE)
        else()
            set(_hydrocap_prefix "")
        endif()
    endif()

    if(_hydrocap_prefix)
        if(NOT "${CMAKE_CL_SHOWINCLUDES_PREFIX}" STREQUAL "${_hydrocap_prefix}")
            set(CMAKE_CL_SHOWINCLUDES_PREFIX "${_hydrocap_prefix}" CACHE STRING
                "Prefix of cl.exe /showIncludes output (detected from the compiler)" FORCE)
        endif()
        # CMP0126 OLD 下 FORCE 只改缓存、不改已有的普通变量（CMake 自动探测留下
        # 的那个乱码值），这里把普通变量也覆盖掉，保证生成器用的是新前缀。
        set(CMAKE_CL_SHOWINCLUDES_PREFIX "${_hydrocap_prefix}")
        if(_hydrocap_used_english_fallback)
            # 前缀是从英文探测输出里取的，实际编译也必须输出英文，否则 Ninja
            # 仍然对不上；用 launcher 给每个 cl.exe 进程带上 VSLANG=1033。
            if(NOT CMAKE_CXX_COMPILER_LAUNCHER)
                set(CMAKE_CXX_COMPILER_LAUNCHER
                    "${CMAKE_COMMAND};-E;env;VSLANG=1033" CACHE STRING
                    "Force English cl.exe diagnostics for /showIncludes" FORCE)
            else()
                message(WARNING "已用 VSLANG=1033 探测到英文前缀，但已有 CXX 编译器启动器；"
                                "如果它没有强制英文，头文件依赖仍可能失效。")
            endif()
        endif()
    else()
        message(WARNING "MSVC /showIncludes 前缀探测失败，VSLANG=1033 英文兜底也失败"
                        "（没有得到英文 /showIncludes 输出）；头文件依赖可能不会触发重编。"
                        "请从 vcvars 环境配置，或设置 -DCMAKE_CL_SHOWINCLUDES_PREFIX=...")
    endif()

    # Ninja 写出的 @*.rsp 响应文件是不带 BOM 的 UTF-8；中文 Windows（936 代码页）下
    # link.exe 把无 BOM 响应文件按 ANSI/GBK 读，一旦仓库或依赖路径含中文就会 LNK1104。
    # 仅在路径确含非 ASCII 字节（按字节边界匹配，避免跨字节误判纯 ASCII 路径）且未配置自定义
    # linker launcher 时启用 UTF-8 BOM 包装。
    string(HEX "${CMAKE_CURRENT_SOURCE_DIR}${CMAKE_BINARY_DIR}" _hydrocap_path_hex)
    if(NOT _hydrocap_path_hex MATCHES "^([0-7][0-9a-f])*$" AND NOT CMAKE_CXX_LINKER_LAUNCHER)
        set(CMAKE_CXX_LINKER_LAUNCHER
            "${CMAKE_COMMAND};-P;${CMAKE_CURRENT_SOURCE_DIR}/cmake/hydrocaplinkutf8rsp.cmake;--"
            CACHE STRING "Ensure UTF-8 BOM on Ninja linker response files for non-ASCII paths" FORCE)
    endif()
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# Windows 上要给 exe 编图标资源（assets/hydrocapappicon.rc）。RC 是一种语言，
# 必须在顶层启用：在子目录里 enable_language 只在"该目录先被处理"时才生效，
# 而 gui/、cli/ 的进入顺序由开关决定，把语言启用绑在那个顺序上迟早会漏。
# 非 Windows 平台没有 rc 编译器，这里不启用，那两个 .rc 也就不会被加进目标。
if (WIN32)
    enable_language(RC)
endif()

include(hydrocapoptions)
include(hydrocapdependencies)

# ─────────────────────────────────────────────────────────────────────
#  接口层：header-only 的契约库。
#  这里只放"抽象"与"值类型"，不链接 Qt / FFmpeg，不依赖任何平台头文件。
#  上层（采集适配、编解码适配、会话编排）都必须只依赖 hydrocap::api。
# ─────────────────────────────────────────────────────────────────────
add_library(hydrocap_api INTERFACE)
add_library(hydrocap::api ALIAS hydrocap_api)

target_include_directories(hydrocap_api INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)

target_compile_features(hydrocap_api INTERFACE cxx_std_20)

if (MSVC)
    # 公共头文件里有中文注释：MSVC 默认按系统代码页(GBK)解析源文件，
    # 某些 UTF-8 字节会被当成续行符，把下一行代码吃掉（表现为 C4430/C2059 一堆怪错）。
    # 编码是接口的属性，所以挂在 INTERFACE 上，任何使用这些头的目标都自动生效。
    target_compile_options(hydrocap_api INTERFACE /utf-8)
endif()

if (WIN32)
    # 防止 windows.h 的 min/max 宏污染接口签名
    target_compile_definitions(hydrocap_api INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# ─────────────────────────────────────────────────────────────────────
#  实现层：按解耦边界拆成独立静态库，逐个待实现。
#  未实现前不加入构建，避免"半个模块"混进产物。
#
#    hydrocap_session  会话编排（状态机 / 预热 / 收尾），只依赖 hydrocap::api
#    hydrocap_capture  采集适配（GDI 抓屏 / WASAPI 回环）      —— 已完成视频侧
#    hydrocap_mux      封装适配（libavformat）                  —— 已完成
#    hydrocap_codec    编码适配（libavcodec + libswscale）      —— 已完成视频侧
#    hydrocap_cli / hydrocap_gui  两个薄壳入口
# ─────────────────────────────────────────────────────────────────────
hydrocap_require_ffmpeg()

if ((HYDROCAP_BUILD_SESSION)
    OR (HYDROCAP_BUILD_CAPTURE AND WIN32)
    OR (HYDROCAP_BUILD_MUX AND HYDROCAP_FFMPEG_FOUND)
    OR (HYDROCAP_BUILD_CODEC AND HYDROCAP_FFMPEG_FOUND))
    add_subdirectory(src)
endif()

# tools 里的 `hydrocap_file_lock` 是 CLI 恢复测试用的"外部文件占用者"，测试构建也需要它；
# 其余工具在子目录里各自判断依赖是否就绪（snapshot 要 capture、record_probe 还要 codec/mux）。
if (HYDROCAP_BUILD_TESTS OR (HYDROCAP_BUILD_TOOLS AND TARGET hydrocap_capture))
    add_subdirectory(tools)
endif()

if (HYDROCAP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# docs/ 进构建树：目标 `hydrocap_docs` 只把 Markdown 复制到 build/docs，不参与编译、不进 ALL。
# 交付物要求 docs/ 是仓库的一部分，评审与打包都从构建树直接取，省得对着源码目录找。
add_subdirectory(docs)
