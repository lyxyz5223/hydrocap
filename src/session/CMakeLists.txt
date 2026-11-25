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

# 测试专用注入点：只在构建测试时打开（与 src/mux 同一套约定）。
# 这里只有一个 registerStreamForTest()：会话目前只给视频 addStream，而"音频包必须写到
# 自己那条轨"这条用例需要第二条在册的流。S5 接上音频后由 openPipeline 自己登记，
# 这个宏与那个方法一起删掉。
if(WPSREC_BUILD_TESTS)
    target_compile_definitions(wpsrec_session PUBLIC WPSREC_TEST_HOOKS)
endif()

wpsrec_set_warnings(wpsrec_session)
