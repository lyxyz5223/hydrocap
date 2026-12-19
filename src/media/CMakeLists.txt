# 介质处理（libavformat/libavcodec/libavfilter/libswscale/libswresample）。
# 接口里没有 AV* 类型，FFmpeg 以 PRIVATE 方式链接。
add_library(hydrocap_media STATIC
    hydrocapmediaengine.cpp
)
add_library(hydrocap::media ALIAS hydrocap_media)

target_link_libraries(hydrocap_media PRIVATE hydrocap::ffmpeg)
target_compile_features(hydrocap_media PUBLIC cxx_std_17)
target_include_directories(hydrocap_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
hydrocap_set_warnings(hydrocap_media)
