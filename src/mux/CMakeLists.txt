# 容器封装实现（libavformat）。
#
# 这一层只依赖 wpsrec::api 与 FFmpeg：
#   * 公共头（include/）里没有 AV* 类型，会话层因此不需要 FFmpeg 的编译选项；
#   * FFmpeg 以 PRIVATE 方式链接，谁用 wpsrec::mux 都不会被迫包含 avformat.h。
add_library(wpsrec_mux STATIC
    wpsreclibavmuxer.cpp
    wpsreclibavmuxerfactory.cpp
    wpsreclibavremuxer.cpp
    wpsreclibavtranscoder.cpp
)
add_library(wpsrec::mux ALIAS wpsrec_mux)

target_link_libraries(wpsrec_mux PUBLIC wpsrec::api PRIVATE wpsrec::ffmpeg)

# 内部头按 src/ 为根，写成 "mux/xxx.h"，与公共头的 "wpsrec/xxx.h" 区分开
target_include_directories(wpsrec_mux PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

# 测试专用注入开关：只在构建测试时打开。
# 它存在的唯一理由是 "finalize 失败 → abort 删文件" 那条分支没有别的办法复现
# （见 docs/05 §2）。开着测试构建以外的编译不会看到这个宏，产品代码里没有这条路径。
if(WPSREC_BUILD_TESTS)
    target_compile_definitions(wpsrec_mux PUBLIC WPSREC_TEST_HOOKS)
endif()

wpsrec_set_warnings(wpsrec_mux)
