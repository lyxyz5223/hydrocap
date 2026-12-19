# 介质处理（libavformat/libavcodec/libavfilter/libswscale/libswresample）。
# 接口里没有 AV* 类型，FFmpeg 以 PRIVATE 方式链接。
add_library(wpsrec_media STATIC
    wpsrecmediaengine.cpp
)
add_library(wpsrec::media ALIAS wpsrec_media)

target_link_libraries(wpsrec_media PRIVATE wpsrec::ffmpeg)
target_compile_features(wpsrec_media PUBLIC cxx_std_17)
target_include_directories(wpsrec_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_media)
