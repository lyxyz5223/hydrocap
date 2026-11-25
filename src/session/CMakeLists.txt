# 会话编排（S4）。
#
# 这一层只依赖 wpsrec::api：
#   * 不认识 Win32、不认识 FFmpeg，三个后端全部通过工厂接口注入；
#   * 因此可以用三个假工厂在没有屏幕、没有编码器的机器上跑完整的会话行为测试，
#     也能在真机上用同一份代码产出可播文件。
add_library(wpsrec_session STATIC
    wpsrecrecordingsession.cpp
    wpsrecpacketwriter.cpp
    wpsrecdefaultsessionfactory.cpp
    wpsrecoutputpath.cpp
)
add_library(wpsrec::session ALIAS wpsrec_session)

target_link_libraries(wpsrec_session PUBLIC wpsrec::api)

# 内部头按 src/ 为根，写成 "session/xxx.h"，与公共头的 "wpsrec/xxx.h" 区分开
target_include_directories(wpsrec_session PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

wpsrec_set_warnings(wpsrec_session)
