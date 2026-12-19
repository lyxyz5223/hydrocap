# 容器封装实现（libavformat）。
#
# 这一层只依赖 hydrocap::api 与 FFmpeg：
#   * 公共头（include/）里没有 AV* 类型，会话层因此不需要 FFmpeg 的编译选项；
#   * FFmpeg 以 PRIVATE 方式链接，谁用 hydrocap::mux 都不会被迫包含 avformat.h。
add_library(hydrocap_mux STATIC
    hydrocaplibavmuxer.cpp
    hydrocaplibavmuxerfactory.cpp
    hydrocaplibavremuxer.cpp
    hydrocaplibavtranscoder.cpp
)
add_library(hydrocap::mux ALIAS hydrocap_mux)

target_link_libraries(hydrocap_mux PUBLIC hydrocap::api PRIVATE hydrocap::ffmpeg)

# 内部头按 src/ 为根，写成 "mux/xxx.h"，与公共头的 "hydrocap/xxx.h" 区分开
target_include_directories(hydrocap_mux PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

# 测试专用注入开关：只在构建测试时打开。
# 它存在的唯一理由是 "finalize 失败 → abort 删文件" 那条分支没有别的办法复现
# （见 docs/05 §2）。开着测试构建以外的编译不会看到这个宏，产品代码里没有这条路径。
if(HYDROCAP_BUILD_TESTS)
    target_compile_definitions(hydrocap_mux PUBLIC HYDROCAP_TEST_HOOKS)
endif()

hydrocap_set_warnings(hydrocap_mux)
