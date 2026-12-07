# 编码实现（libavcodec + libswscale + libswresample）。
#
# 这一层只依赖 wpsrec::api 与 FFmpeg：
#   * 公共头（include/）里没有 AV* 类型，会话层因此不需要 FFmpeg 的编译选项；
#   * FFmpeg 以 PRIVATE 方式链接，谁用 wpsrec::codec 都不会被迫包含 avcodec.h。
add_library(wpsrec_codec STATIC
    wpsreclibavvideoencoder.cpp
    wpsreclibavaudioencoder.cpp
    wpsreclibavencoderfactory.cpp
    wpsreclibavscaler.cpp
    wpsreclibavaudiomixer.cpp
    wpsrecbandscaler.cpp
)
add_library(wpsrec::codec ALIAS wpsrec_codec)

target_link_libraries(wpsrec_codec PUBLIC wpsrec::api PRIVATE wpsrec::ffmpeg)

# 内部头按 src/ 为根，写成 "codec/xxx.h"，与公共头的 "wpsrec/xxx.h" 区分开
target_include_directories(wpsrec_codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

wpsrec_set_warnings(wpsrec_codec)
