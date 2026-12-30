# GUI 控制器与主窗口的测试。
#
# 为什么另起一个可执行文件而不是塞进 hydrocap_tests：这一组需要 QApplication
# （QueuedConnection / QTimer 靠事件循环，主窗口还要构造 QWidget 与 QMessageBox），
# 而 hydrocap_tests 用的是没有 Qt 的 gtest_main。入口就在 testguicontroller.cpp 里。
if (NOT TARGET hydrocap_gui)
    return()
endif()

add_executable(hydrocap_gui_tests
    testguicontroller.cpp
    testguiannotation.cpp
    testguicamera.cpp
    testguicrash.cpp
    testguieditormodel.cpp
    testguilogging.cpp
    testguimainwindow.cpp
    testguiplayerpage.cpp
    testguiresolutionrow.cpp
    testguiregionframeoverlay.cpp
    testguiscreengeometry.cpp
    testguiscreenshoteditor.cpp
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

target_link_libraries(hydrocap_gui_tests PRIVATE
    hydrocap::gui
    hydrocap::ipc
    hydrocap::mux
    GTest::gtest)

target_include_directories(hydrocap_gui_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
hydrocap_set_warnings(hydrocap_gui_tests)

# 测试进程要起得来：录制后端会带到 av*.dll，控制器本身要 Qt 的 DLL 与
# platforms/qwindows.dll。和 GUI 用同一套部署步骤，省得测试自己拼 PATH。
hydrocap_copy_ffmpeg_runtime(hydrocap_gui_tests)

find_program(HYDROCAP_WINDEPLOYQT windeployqt HINTS "${Qt6_DIR}/../../../bin")
if (HYDROCAP_WINDEPLOYQT)
    add_custom_command(TARGET hydrocap_gui_tests POST_BUILD
        COMMAND "${HYDROCAP_WINDEPLOYQT}" --no-translations --no-opengl-sw
                --no-system-d3d-compiler "$<TARGET_FILE:hydrocap_gui_tests>"
        COMMENT "部署 Qt 运行库到 hydrocap_gui_tests 所在目录")
endif()

# windeployqt 默认只带 windows 平台插件；界面测试走离屏，需要把 qoffscreen（Release/Debug）一并带上。
set(HYDROCAP_QT_PLATFORM_DIR "${Qt6_DIR}/../../../plugins/platforms")
foreach(_hydrocap_offscreen IN ITEMS qoffscreen.dll qoffscreend.dll)
    if (EXISTS "${HYDROCAP_QT_PLATFORM_DIR}/${_hydrocap_offscreen}")
        add_custom_command(TARGET hydrocap_gui_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:hydrocap_gui_tests>/platforms"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${HYDROCAP_QT_PLATFORM_DIR}/${_hydrocap_offscreen}"
                    "$<TARGET_FILE_DIR:hydrocap_gui_tests>/platforms/${_hydrocap_offscreen}"
            COMMENT "部署 Qt 离屏平台插件 ${_hydrocap_offscreen} 到 hydrocap_gui_tests 所在目录")
    endif()
endforeach()

include(GoogleTest)
gtest_discover_tests(hydrocap_gui_tests DISCOVERY_TIMEOUT 60
    PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
