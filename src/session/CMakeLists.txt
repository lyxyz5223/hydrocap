# 会话编排（S4）。
#
# 媒体处理只依赖 hydrocap::api，诊断经统一日志接口提交：
#   * 不认识 Win32、不认识 FFmpeg，三个后端全部通过工厂接口注入；
#   * 因此可以用三个假工厂在没有屏幕、没有编码器的机器上跑完整的会话行为测试，
#     也能在真机上用同一份代码产出可播文件。
add_library(hydrocap_session STATIC
    hydrocaprecordingsession.cpp
    hydrocapflighthistory.cpp
    hydrocappacketwriter.cpp
    hydrocapdefaultsessionfactory.cpp
    hydrocapoutputpath.cpp
)
add_library(hydrocap::session ALIAS hydrocap_session)

target_link_libraries(hydrocap_session PUBLIC hydrocap::api PRIVATE hydrocap::logging)

# 内部头按 src/ 为根，写成 "session/xxx.h"，与公共头的 "hydrocap/xxx.h" 区分开
target_include_directories(hydrocap_session PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

hydrocap_set_warnings(hydrocap_session)
