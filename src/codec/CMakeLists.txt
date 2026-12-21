# 编码实现（libavcodec + libswscale + libswresample）。
#
# 这一层依赖 hydrocap::api、统一日志与 FFmpeg：
#   * 公共头（include/）里没有 AV* 类型，会话层因此不需要 FFmpeg 的编译选项；
#   * FFmpeg 以 PRIVATE 方式链接，谁用 hydrocap::codec 都不会被迫包含 avcodec.h。
add_library(hydrocap_codec STATIC
    hydrocaplibavvideoencoder.cpp
    hydrocaplibavaudioencoder.cpp
    hydrocaplibavencoderfactory.cpp
    hydrocaplibavscaler.cpp
    hydrocaplibavaudiomixer.cpp
    hydrocapbandscaler.cpp
)
add_library(hydrocap::codec ALIAS hydrocap_codec)

target_link_libraries(hydrocap_codec PUBLIC hydrocap::api PRIVATE hydrocap::ffmpeg hydrocap::logging)

# 内部头按 src/ 为根，写成 "codec/xxx.h"，与公共头的 "hydrocap/xxx.h" 区分开
target_include_directories(hydrocap_codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

hydrocap_set_warnings(hydrocap_codec)
