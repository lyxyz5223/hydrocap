# GUI 控制器与主窗口的测试。
#
# 为什么另起一个可执行文件而不是塞进 wpsrec_tests：这一组需要 QApplication
# （QueuedConnection / QTimer 靠事件循环，主窗口还要构造 QWidget 与 QMessageBox），
# 而 wpsrec_tests 用的是没有 Qt 的 gtest_main。入口就在 testguicontroller.cpp 里。
if (NOT TARGET wpsrec_gui)
    return()
endif()

add_executable(wpsrec_gui_tests
    testguicontroller.cpp
    testguiannotation.cpp
    testguicamera.cpp
    testguimainwindow.cpp
    testguiplayerpage.cpp
    testguiresolutionrow.cpp
    testguiregionframeoverlay.cpp
    testguiscreengeometry.cpp
    testguisettings.cpp
    testguisettingsdialog.cpp
    testguisettingsstore.cpp
    testguisubtitle.cpp
    testguitaskbar.cpp
    testguicountdownoverlay.cpp
    testguiframegrab.cpp
    testguiicons.cpp
    testguiwindowpickerdialog.cpp
    guieventpump.h
    guifakesession.h)

target_link_libraries(wpsrec_gui_tests PRIVATE
    wpsrec::gui
    wpsrec::ipc
    wpsrec::mux
    GTest::gtest)

target_include_directories(wpsrec_gui_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
wpsrec_set_warnings(wpsrec_gui_tests)

# 测试进程要起得来：录制后端会带到 av*.dll，控制器本身要 Qt 的 DLL 与
# platforms/qwindows.dll。和 GUI 用同一套部署步骤，省得测试自己拼 PATH。
wpsrec_copy_ffmpeg_runtime(wpsrec_gui_tests)

find_program(WPSREC_WINDEPLOYQT windeployqt HINTS "${Qt6_DIR}/../../../bin")
if (WPSREC_WINDEPLOYQT)
    add_custom_command(TARGET wpsrec_gui_tests POST_BUILD
        COMMAND "${WPSREC_WINDEPLOYQT}" --no-translations --no-opengl-sw
                --no-system-d3d-compiler "$<TARGET_FILE:wpsrec_gui_tests>"
        COMMENT "部署 Qt 运行库到 wpsrec_gui_tests 所在目录")
endif()

# windeployqt 默认只带 windows 平台插件；界面测试走离屏，需要把 qoffscreen 一并带上。
set(WPSREC_QT_PLATFORM_DIR "${Qt6_DIR}/../../../plugins/platforms")
if (EXISTS "${WPSREC_QT_PLATFORM_DIR}/qoffscreen.dll")
    add_custom_command(TARGET wpsrec_gui_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:wpsrec_gui_tests>/platforms"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${WPSREC_QT_PLATFORM_DIR}/qoffscreen.dll"
                "$<TARGET_FILE_DIR:wpsrec_gui_tests>/platforms/qoffscreen.dll"
        COMMENT "部署 Qt 离屏平台插件到 wpsrec_gui_tests 所在目录")
endif()

include(GoogleTest)
gtest_discover_tests(wpsrec_gui_tests DISCOVERY_TIMEOUT 60
    PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
