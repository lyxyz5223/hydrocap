# 屏幕采集实现（Windows）。
#
# 这一层依赖 hydrocap::api、统一日志与 Win32，不链接 Qt / FFmpeg：
#   * 不需要 QApplication，CLI 在无 GUI 会话里也能录；
#   * 拿到的就是显示器原生像素，跨 DPI 缩放时不会被 Qt 偷偷缩放一次。
add_library(hydrocap_capture STATIC
    hydrocapclickhighlight.cpp
    hydrocapdesktopvideosource.cpp
    hydrocapdxgigrabber.cpp
    hydrocapframepacer.cpp
    hydrocapgdiscreengrabber.cpp
    hydrocapmousehook.cpp
    hydrocapsteadyclock.cpp
    hydrocapwasapiaudiosource.cpp
    hydrocapwindowgrabber.cpp
    hydrocapwindowsdeviceenumerator.cpp
    hydrocapwindowssourcefactory.cpp
    hydrocapwgcgrabber.cpp
)
add_library(hydrocap::capture ALIAS hydrocap_capture)

target_link_libraries(hydrocap_capture PUBLIC hydrocap::api PRIVATE hydrocap::logging)

# 内部头按 src/ 为根，写成 "capture/xxx.h"，与公共头的 "hydrocap/xxx.h" 区分开
target_include_directories(hydrocap_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(hydrocap_capture PRIVATE user32 gdi32 dwmapi shcore ole32 uuid mmdevapi)
# DDA 后端要 D3D11 与 DXGI（都是 Windows 自带系统库，无需分发）。
target_link_libraries(hydrocap_capture PRIVATE d3d11 dxgi)
# WGC 后端要 C++/WinRT：头文件随 Windows SDK 分发（Include/<ver>/cppwinrt），
# 导入库是系统自带的 WindowsApp.lib。**不需要 nuget 或 vcpkg**，也不需要 cppwinrt.exe
# 代码生成——用到的都是 SDK 预生成的 winrt/Windows.*.h。
# 必须定义 _WIN32_WINNT 才能拿到 IGraphicsCaptureSession2/3：SDK 的 winrt 头按这个宏
# 决定投影里包含哪些接口，不定义时默认 0x0601，那些接口不会出现。
target_compile_definitions(hydrocap_capture PRIVATE _WIN32_WINNT=0x0A00 WINVER=0x0A00)
target_link_libraries(hydrocap_capture PRIVATE windowsapp)
# timeBeginPeriod：采集线程要把系统定时器精度提到 1 ms，否则 sleep_for(5ms) 实际睡
# 15.4 ms，帧率硬顶在 15 fps（见 hydrocapdesktopvideosource.cpp 的守卫类）。
target_link_libraries(hydrocap_capture PRIVATE winmm)

hydrocap_set_warnings(hydrocap_capture)
