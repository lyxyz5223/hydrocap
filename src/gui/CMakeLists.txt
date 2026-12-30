# ─────────────────────────────────────────────────────────────────────
#  图形入口（S7）：需求 B4 要求的那一层壳。
#
#  它与 CLI 平级，不是 CLI 的前端：两者都从 `hydrocap_runtime` 取同一个会话工厂，
#  都通过 `hydrocap_ipc` 读写同一条 session.json。GUI 里没有一行录制逻辑。
#
#  为什么拆成"静态库 + 薄 exe"：控制器（`HydrocapSessionController`）要能脱离窗口被
#  单元测试直接链接。留在 exe 里，测试就只能靠 UI 自动化去验证状态机，而"start 失败
#  后弹两个窗、状态倒序"这种缺陷正是状态机测试该抓的。
#
#  为什么要显式开关（HYDROCAP_BUILD_GUI 默认 OFF）：Qt 是这里唯一多出来的依赖，
#  一个只想编内核与测试的人不该被它拦住。交付 hydrocap.exe 时打开它。
#
#  文件名必须带 hydrocap 前缀（tests/unit/testnamingconvention.cpp 对 src/ 不留例外）；
#  exe 名字由 OUTPUT_NAME 决定，与源文件名无关。
# ─────────────────────────────────────────────────────────────────────
if (NOT (TARGET hydrocap_runtime AND TARGET hydrocap_ipc))
    return()
endif()

# 允许用 -DHYDROCAP_QT_ROOT=<Qt6 根目录> 指定，省得每次配 CMAKE_PREFIX_PATH。
if (DEFINED HYDROCAP_QT_ROOT AND NOT "${HYDROCAP_QT_ROOT}" STREQUAL "")
    list(PREPEND CMAKE_PREFIX_PATH "${HYDROCAP_QT_ROOT}")
endif()

# REQUIRED：开关是用户显式打开的，这时候找不到 Qt 应该当场报错，
# 而不是安静地不生成那个"必须叫 hydrocap.exe"的产物。
# Multimedia 只给播放器页用（QMediaPlayer + QVideoWidget）；它跟 Widgets 一样是 Qt 官方
# 安装器里可勾选的模块，缺了就在这里报错，而不是等到点"播放"才失败。
find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets Multimedia MultimediaWidgets Svg Concurrent)

add_library(hydrocap_gui STATIC
    hydrocapannotation.cpp
    hydrocapannotation.h
    hydrocapclickoverlay.cpp
    hydrocapclickoverlay.h
    hydrocapcamera.cpp
    hydrocapcamera.h
    hydrocapcrashhandler.cpp
    hydrocapcrashhandler.h
    hydrocapeditoranimation.h
    hydrocapeditorcamera.h
    hydrocapeditorexport.cpp
    hydrocapeditorexport.h
    hydrocapeditorkeyframelane.h
    hydrocapeditormodel.cpp
    hydrocapeditormodel.h
    hydrocapeditorrenderer.cpp
    hydrocapeditorrenderer.h
    hydrocapeditortimeline.cpp
    hydrocapeditortimeline.h
    hydrocapeditorwindow.cpp
    hydrocapeditorwindow.h
    hydrocapffmpeg.cpp
    hydrocapffmpeg.h
    hydrocapprocessorchain.cpp
    hydrocapprocessorchain.h
    hydrocapcolorswatch.cpp
    hydrocapcolorswatch.h
    hydrocapcountdownoverlay.cpp
    hydrocapcountdownoverlay.h
    hydrocapfloatingbar.cpp
    hydrocapfloatingbar.h
    hydrocapframegrabber.cpp
    hydrocapscreenshoteditor.cpp
    hydrocapscreenshoteditor.h
    hydrocapscreenshotpin.cpp
    hydrocapscreenshotpin.h
    hydrocapframegrabber.h
    hydrocapicons.cpp
    hydrocaperrornotice.cpp
    hydrocapicons.h
    hydrocaplogging.cpp
    hydrocaplogging.h
    hydrocapmainwindow.cpp
    hydrocapmainwindow.h
    hydrocapplayerpage.cpp
    hydrocappipwindow.cpp
    hydrocappipwindow.h
    hydrocapplayerpage.h
    hydrocapregionselector.cpp
    hydrocapregionselector.h
    hydrocapregionframeoverlay.cpp
    hydrocapregionframeoverlay.h
    hydrocaptargetframe.cpp
    hydrocaptargetframe.h
    hydrocapresolutionrow.cpp
    hydrocapresolutionrow.h
    hydrocapscreengeometry.cpp
    hydrocapscreengeometry.h
    hydrocapsessioncontroller.cpp
    hydrocapsessioncontroller.h
    hydrocapsettings.cpp
    hydrocapsettings.h
    hydrocapsettingsdialog.cpp
    hydrocapsettingsdialog.h
    hydrocapsettingsstore.cpp
    hydrocapsettingsstore.h
    hydrocapsubtitle.cpp
    hydrocapsubtitle.h
    hydrocapsubtitledialog.cpp
    hydrocapsubtitledialog.h
    hydrocaptaskbar.cpp
    hydrocaptaskbar.h
    hydrocapwindowband.cpp
    hydrocapwindowband.h
    hydrocapwindowcandidates.cpp
    hydrocapwindowcandidates.h
    hydrocapwindowpickerdialog.cpp
    hydrocapwindowpickerdialog.h
    hydrocapwindowpickeroverlay.cpp
    hydrocapwindowpickeroverlay.h
)

# SVG 图标在运行时按颜色渲染。资源编进静态库后必须显式
# Q_INIT_RESOURCE（见 hydrocapicons.cpp），否则某些链接组合会把 qrc 对象丢掉。
qt_add_resources(hydrocap_gui "hydrocapicons"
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
# 跟上面那批 SVG 一点不搭。源文件在 <仓库>/assets/，与编进 exe 的 hydrocapappicon.ico
# 出自同一个脚本（scripts/make_assets.py），两边永远是同一张图。
# 前缀单独取 "/appicon"，不与 "/icons" 混（那里全是 `<名字>.svg`）。
qt_add_resources(hydrocap_gui "hydrocapappicon"
    PREFIX "/appicon"
    BASE "${PROJECT_SOURCE_DIR}/assets"
    FILES
        "${PROJECT_SOURCE_DIR}/assets/hydrocapappicon.png"
)
add_library(hydrocap::gui ALIAS hydrocap_gui)

set_target_properties(hydrocap_gui PROPERTIES AUTOMOC ON)

target_link_libraries(hydrocap_gui
    PRIVATE hydrocap::logging
    PUBLIC hydrocap::runtime hydrocap::ipc hydrocap::codec Qt6::Widgets Qt6::Multimedia
           Qt6::MultimediaWidgets Qt6::Svg Qt6::Concurrent hydrocap::media hydrocap::preview)

if (WIN32)
# SHAppBarMessage 在 shell32 里。崩溃报告只在独立线程里调用 Win32（VirtualQuery /
# GetMappedFileNameW）写原始地址与模块偏移，不再链接或加载 dbghelp。
target_link_libraries(hydrocap_gui PRIVATE shell32)
    # window band 是 Windows 8 才有的未公开接口；目标系统版本不够时整段代码不编译。
    if (CMAKE_SYSTEM_VERSION VERSION_GREATER_EQUAL 6.2)
        target_compile_definitions(hydrocap_gui PRIVATE HYDROCAP_HAS_WINDOW_BAND=1)
    endif()
endif()

# 内部头的写法是 "gui/xxx.h"，所以 src/ 要在自己和消费者（测试）的搜索路径上。
# 用 CURRENT_SOURCE_DIR 而不是 CMAKE_SOURCE_DIR：本项目被 add_subdirectory 引进
# 别人工程时，CMAKE_SOURCE_DIR 指的是别人的根。
target_include_directories(hydrocap_gui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
hydrocap_set_warnings(hydrocap_gui)

# 发布构建也要带调试信息（单独的 PDB）：崩溃日志里的调用栈只有地址没有符号时，
# 无法定位到是哪个函数、哪一行。PDB 不放进 exe，只用于同目录下的崩溃解析。
if (MSVC)
    target_compile_options(hydrocap_gui PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/Zi>)
endif()

# if (DEBUG)
#     qt_add_executable(hydrocap hydrocapguimain.cpp)
# else()
#     qt_add_executable(hydrocap WIN32 hydrocapguimain.cpp)

qt_add_executable(hydrocap hydrocapguimain.cpp)

set_target_properties(hydrocap PROPERTIES
WIN32_EXECUTABLE $<IF:$<CONFIG:Debug>,FALSE,TRUE>)

set_target_properties(hydrocap PROPERTIES
    OUTPUT_NAME hydrocap
    AUTOMOC ON)

target_link_libraries(hydrocap PRIVATE hydrocap::gui)
hydrocap_set_warnings(hydrocap)

if (MSVC)
    target_compile_options(hydrocap PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/Zi>)
    target_link_options(hydrocap PRIVATE
        $<$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>:/DEBUG>)
endif()

if (WIN32)
    # exe 自己的图标（标题栏、任务栏、Alt-Tab、资源管理器里的文件图标）。
    # 只有 Qt 的 setWindowIcon 是不够的：那管的是窗口图标，与"这个 exe 的文件图标"
    # 是两套东西——双击前的资源管理器视图、任务栏固定的那枚，取的都是 PE 里的图标资源。
    # assets/ 加进搜索路径，.rc 里就能写不带路径的 hydrocapappicon.ico（rc.exe 按 /I 找）。
    target_sources(hydrocap PRIVATE "${PROJECT_SOURCE_DIR}/assets/hydrocapappicon.rc")
    target_include_directories(hydrocap PRIVATE "${PROJECT_SOURCE_DIR}/assets")
endif()

# 录制要 FFmpeg 的 av*.dll，跟 CLI 一样拷到 exe 旁边。
hydrocap_copy_ffmpeg_runtime(hydrocap)

# Qt 自己的 DLL 与平台插件（qwindows.dll）同理：不部署的话双击只会弹一句
# "找不到 Qt6Widgets.dll"。Qt6_DIR 指向 <qt>/lib/cmake/Qt6，bin 在 ../../../bin。
# 先规整成绝对路径：`lib/cmake/Qt6/../../../bin` 这种写法直接打进警告里没法看。
get_filename_component(HYDROCAP_WINDEPLOYQT_HINT "${Qt6_DIR}/../../../bin" ABSOLUTE)
find_program(HYDROCAP_WINDEPLOYQT windeployqt HINTS "${HYDROCAP_WINDEPLOYQT_HINT}")
if (HYDROCAP_WINDEPLOYQT)
    add_custom_command(TARGET hydrocap POST_BUILD
        COMMAND "${HYDROCAP_WINDEPLOYQT}" --no-translations --no-opengl-sw
                --no-system-d3d-compiler "$<TARGET_FILE:hydrocap>"
        COMMENT "部署 Qt 运行库到 hydrocap.exe 所在目录")
else()
    # 这里刻意不用 FATAL_ERROR：Qt 的 find_package 已经过了，能编出 exe，
    # 只是没法自动部署。但"能编出来"和"能双击跑"是两件事，必须吵一声，
    # 否则构建日志一片绿、交付后双击报缺 Qt6Widgets.dll，回头很难联想到这一步。
    message(WARNING
        "找不到 windeployqt，hydrocap.exe 将缺 Qt 运行库（双击会报缺 Qt6Widgets.dll）。\n"
        "  已查找：${HYDROCAP_WINDEPLOYQT_HINT}\n"
        "  打开 HYDROCAP_BUILD_GUI 时请一并指定 -DHYDROCAP_QT_ROOT=<Qt 安装目录>\n"
        "  （即含 lib/cmake/Qt6 的那一层），或把 windeployqt 所在目录加进 PATH。\n"
        "  临时绕过：手动执行 windeployqt --no-translations --no-opengl-sw <exe>")
endif()
