# 屏幕采集实现（Windows）。
#
# 这一层只依赖 wpsrec::api 与 Win32，不链接 Qt / FFmpeg：
#   * 不需要 QApplication，CLI 在无 GUI 会话里也能录；
#   * 拿到的就是显示器原生像素，跨 DPI 缩放时不会被 Qt 偷偷缩放一次。
add_library(wpsrec_capture STATIC
    wpsrecclickhighlight.cpp
    wpsrecdesktopvideosource.cpp
    wpsrecframepacer.cpp
    wpsrecgdiscreengrabber.cpp
    wpsrecmousehook.cpp
    wpsrecsteadyclock.cpp
    wpsrecwasapiaudiosource.cpp
    wpsrecwindowgrabber.cpp
    wpsrecwindowsdeviceenumerator.cpp
    wpsrecwindowssourcefactory.cpp
)
add_library(wpsrec::capture ALIAS wpsrec_capture)

target_link_libraries(wpsrec_capture PUBLIC wpsrec::api)

# 内部头按 src/ 为根，写成 "capture/xxx.h"，与公共头的 "wpsrec/xxx.h" 区分开
target_include_directories(wpsrec_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(wpsrec_capture PRIVATE user32 gdi32 dwmapi shcore ole32 uuid)

wpsrec_set_warnings(wpsrec_capture)
