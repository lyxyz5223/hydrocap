# ─────────────────────────────────────────────────────────────────────
#  图形入口（S7）：需求 B4 要求的那一层壳。
#
#  它与 CLI 平级，不是 CLI 的前端：两者都从 `wpsrec_runtime` 取同一个会话工厂，
#  都通过 `wpsrec_ipc` 读写同一条 session.json。GUI 里没有一行录制逻辑。
#
#  为什么拆成"静态库 + 薄 exe"：控制器（`WpsRecSessionController`）要能脱离窗口被
#  单元测试直接链接。留在 exe 里，测试就只能靠 UI 自动化去验证状态机，而"start 失败
#  后弹两个窗、状态倒序"这种缺陷正是状态机测试该抓的。
#
#  为什么要显式开关（WPSREC_BUILD_GUI 默认 OFF）：Qt 是这里唯一多出来的依赖，
#  一个只想编内核与测试的人不该被它拦住。交付 wpsrecorder.exe 时打开它。
#
#  文件名必须带 wpsrec 前缀（tests/unit/testnamingconvention.cpp 对 src/ 不留例外）；
#  exe 名字由 OUTPUT_NAME 决定，与源文件名无关。
# ─────────────────────────────────────────────────────────────────────
if (NOT (TARGET wpsrec_runtime AND TARGET wpsrec_ipc))
    return()
endif()

# 允许用 -DWPSREC_QT_ROOT=<Qt6 根目录> 指定，省得每次配 CMAKE_PREFIX_PATH。
if (DEFINED WPSREC_QT_ROOT AND NOT "${WPSREC_QT_ROOT}" STREQUAL "")
    list(PREPEND CMAKE_PREFIX_PATH "${WPSREC_QT_ROOT}")
endif()

# REQUIRED：开关是用户显式打开的，这时候找不到 Qt 应该当场报错，
# 而不是安静地不生成那个"必须叫 wpsrecorder.exe"的产物。
# Multimedia 只给播放器页用（QMediaPlayer + QVideoWidget）；它跟 Widgets 一样是 Qt 官方
# 安装器里可勾选的模块，缺了就在这里报错，而不是等到点"播放"才失败。
find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets Multimedia MultimediaWidgets Svg Concurrent)

add_library(wpsrec_gui STATIC
    wpsrecannotation.cpp
    wpsrecannotation.h
    wpsrecclickoverlay.cpp
    wpsrecclickoverlay.h
    wpsreccamera.cpp
    wpsreccamera.h
    wpsreceditorwindow.cpp
    wpsreceditorwindow.h
    wpsrecffmpeg.cpp
    wpsrecffmpeg.h
    wpsrecprocessorchain.cpp
    wpsrecprocessorchain.h
    wpsreccolorswatch.cpp
    wpsreccolorswatch.h
    wpsreccountdownoverlay.cpp
    wpsreccountdownoverlay.h
    wpsrecfloatingbar.cpp
    wpsrecfloatingbar.h
    wpsrecframegrabber.cpp
    wpsrecscreenshoteditor.cpp
    wpsrecframegrabber.h
    wpsrecicons.cpp
    wpsrecerrornotice.cpp
    wpsrecicons.h
    wpsreclogging.cpp
    wpsreclogging.h
    wpsrecmainwindow.cpp
    wpsrecmainwindow.h
    wpsrecplayerpage.cpp
    wpsrecpipwindow.cpp
    wpsrecpipwindow.h
    wpsrecplayerpage.h
    wpsrecregionselector.cpp
    wpsrecregionselector.h
    wpsrecregionframeoverlay.cpp
    wpsrecregionframeoverlay.h
    wpsrectargetframe.cpp
    wpsrectargetframe.h
    wpsrecresolutionrow.cpp
    wpsrecresolutionrow.h
    wpsrecscreengeometry.cpp
    wpsrecscreengeometry.h
    wpsrecsessioncontroller.cpp
    wpsrecsessioncontroller.h
    wpsrecsettings.cpp
    wpsrecsettings.h
    wpsrecsettingsdialog.cpp
    wpsrecsettingsdialog.h
    wpsrecsettingsstore.cpp
    wpsrecsettingsstore.h
    wpsrecsubtitle.cpp
    wpsrecsubtitle.h
    wpsrecsubtitledialog.cpp
    wpsrecsubtitledialog.h
    wpsrectaskbar.cpp
    wpsrectaskbar.h
    wpsrecwindowband.cpp
    wpsrecwindowband.h
    wpsrecwindowcandidates.cpp
    wpsrecwindowcandidates.h
    wpsrecwindowpickerdialog.cpp
    wpsrecwindowpickerdialog.h
    wpsrecwindowpickeroverlay.cpp
    wpsrecwindowpickeroverlay.h
)

# SVG 图标在运行时按颜色渲染。资源编进静态库后必须显式
# Q_INIT_RESOURCE（见 wpsrecicons.cpp），否则某些链接组合会把 qrc 对象丢掉。
qt_add_resources(wpsrec_gui "wpsrecicons"
    PREFIX "/"
    FILES
        icons/LICENSE.lucide
        icons/arrow.svg
        icons/camera.svg
        icons/monitor.svg
        icons/app-window.svg
        icons/copy.svg
        icons/close.svg
        icons/crop.svg
        icons/eraser.svg
        icons/expand.svg
        icons/chevron-down.svg
        icons/chevron-up.svg
        icons/eye.svg
        icons/eye-open.svg
        icons/eye-off.svg
        icons/folder.svg
        icons/grip.svg
        icons/highlighter.svg
        icons/list.svg
        icons/lock.svg
        icons/lock-slash.svg
        icons/minimize.svg
        icons/pen.svg
        icons/scissors.svg
        icons/download.svg
        icons/folder-open.svg
        icons/rewind.svg
        icons/fast-forward.svg
        icons/mouse-pointer-2.svg
        icons/list-video.svg
        icons/video-track-plus.svg
        icons/list-plus.svg
        icons/scissors-line-dashed.svg
        icons/merge.svg
        icons/arrow-left-to-line.svg
        icons/arrow-right-to-line.svg
        icons/triangle-alert.svg
        icons/rectangle.svg
        icons/undo.svg
        icons/pause.svg
        icons/play.svg
        icons/record.svg
        icons/refresh.svg
        icons/resolution.svg
        icons/settings.svg
        icons/stop.svg
        icons/record-stop.svg
        icons/timer.svg
        icons/trash.svg
        icons/video.svg
        icons/volume.svg
        icons/volume_mute.svg
)

# 程序图标（窗口图标 / 任务栏 / Alt-Tab）单独一个 qrc：它不吃颜色、也不按需渲染，
# 跟上面那批 SVG 一点不搭。源文件在 <仓库>/assets/，与编进 exe 的 wpsrecappicon.ico
# 出自同一个脚本（scripts/make_assets.py），两边永远是同一张图。
# 前缀单独取 "/appicon"，不与 "/icons" 混（那里全是 `<名字>.svg`）。
qt_add_resources(wpsrec_gui "wpsrecappicon"
    PREFIX "/appicon"
    BASE "${PROJECT_SOURCE_DIR}/assets"
    FILES
        "${PROJECT_SOURCE_DIR}/assets/wpsrecappicon.png"
)
add_library(wpsrec::gui ALIAS wpsrec_gui)

set_target_properties(wpsrec_gui PROPERTIES AUTOMOC ON)

target_link_libraries(wpsrec_gui
    PUBLIC wpsrec::runtime wpsrec::ipc wpsrec::codec Qt6::Widgets Qt6::Multimedia
           Qt6::MultimediaWidgets Qt6::Svg Qt6::Concurrent wpsrec::media)

if (WIN32)
    # SHAppBarMessage 在 shell32 里；崩溃日志解析调用栈符号需要 dbghelp。
    target_link_libraries(wpsrec_gui PRIVATE shell32 dbghelp)
    # window band 是 Windows 8 才有的未公开接口；目标系统版本不够时整段代码不编译。
    if (CMAKE_SYSTEM_VERSION VERSION_GREATER_EQUAL 6.2)
        target_compile_definitions(wpsrec_gui PRIVATE WPSREC_HAS_WINDOW_BAND=1)
    endif()
endif()

# 内部头的写法是 "gui/xxx.h"，所以 src/ 要在自己和消费者（测试）的搜索路径上。
# 用 CURRENT_SOURCE_DIR 而不是 CMAKE_SOURCE_DIR：本项目被 add_subdirectory 引进
# 别人工程时，CMAKE_SOURCE_DIR 指的是别人的根。
target_include_directories(wpsrec_gui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_gui)

# 发布构建也要带调试信息（单独的 PDB）：崩溃日志里的调用栈只有地址没有符号时，
# 无法定位到是哪个函数、哪一行。PDB 不放进 exe，只用于同目录下的崩溃解析。
if (MSVC)
    target_compile_options(wpsrec_gui PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/Zi>)
endif()

# if (DEBUG)
#     qt_add_executable(wpsrecorder wpsrecguimain.cpp)
# else()
#     qt_add_executable(wpsrecorder WIN32 wpsrecguimain.cpp)

qt_add_executable(wpsrecorder wpsrecguimain.cpp)

set_target_properties(wpsrecorder PROPERTIES
WIN32_EXECUTABLE $<IF:$<CONFIG:Debug>,FALSE,TRUE>)

set_target_properties(wpsrecorder PROPERTIES
    OUTPUT_NAME wpsrecorder
    AUTOMOC ON)

target_link_libraries(wpsrecorder PRIVATE wpsrec::gui)
wpsrec_set_warnings(wpsrecorder)

if (MSVC)
    target_compile_options(wpsrecorder PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/Zi>)
    target_link_options(wpsrecorder PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/DEBUG>)
endif()

if (WIN32)
    # exe 自己的图标（标题栏、任务栏、Alt-Tab、资源管理器里的文件图标）。
    # 只有 Qt 的 setWindowIcon 是不够的：那管的是窗口图标，与"这个 exe 的文件图标"
    # 是两套东西——双击前的资源管理器视图、任务栏固定的那枚，取的都是 PE 里的图标资源。
    # assets/ 加进搜索路径，.rc 里就能写不带路径的 wpsrecappicon.ico（rc.exe 按 /I 找）。
    target_sources(wpsrecorder PRIVATE "${PROJECT_SOURCE_DIR}/assets/wpsrecappicon.rc")
    target_include_directories(wpsrecorder PRIVATE "${PROJECT_SOURCE_DIR}/assets")
endif()

# 录制要 FFmpeg 的 av*.dll，跟 CLI 一样拷到 exe 旁边。
wpsrec_copy_ffmpeg_runtime(wpsrecorder)

# Qt 自己的 DLL 与平台插件（qwindows.dll）同理：不部署的话双击只会弹一句
# "找不到 Qt6Widgets.dll"。Qt6_DIR 指向 <qt>/lib/cmake/Qt6，bin 在 ../../../bin。
# 先规整成绝对路径：`lib/cmake/Qt6/../../../bin` 这种写法直接打进警告里没法看。
get_filename_component(WPSREC_WINDEPLOYQT_HINT "${Qt6_DIR}/../../../bin" ABSOLUTE)
find_program(WPSREC_WINDEPLOYQT windeployqt HINTS "${WPSREC_WINDEPLOYQT_HINT}")
if (WPSREC_WINDEPLOYQT)
    add_custom_command(TARGET wpsrecorder POST_BUILD
        COMMAND "${WPSREC_WINDEPLOYQT}" --no-translations --no-opengl-sw
                --no-system-d3d-compiler "$<TARGET_FILE:wpsrecorder>"
        COMMENT "部署 Qt 运行库到 wpsrecorder.exe 所在目录")
else()
    # 这里刻意不用 FATAL_ERROR：Qt 的 find_package 已经过了，能编出 exe，
    # 只是没法自动部署。但"能编出来"和"能双击跑"是两件事，必须吵一声，
    # 否则构建日志一片绿、交付后双击报缺 Qt6Widgets.dll，回头很难联想到这一步。
    message(WARNING
        "找不到 windeployqt，wpsrecorder.exe 将缺 Qt 运行库（双击会报缺 Qt6Widgets.dll）。\n"
        "  已查找：${WPSREC_WINDEPLOYQT_HINT}\n"
        "  打开 WPSREC_BUILD_GUI 时请一并指定 -DWPSREC_QT_ROOT=<Qt 安装目录>\n"
        "  （即含 lib/cmake/Qt6 的那一层），或把 windeployqt 所在目录加进 PATH。\n"
        "  临时绕过：手动执行 windeployqt --no-translations --no-opengl-sw <exe>")
endif()
