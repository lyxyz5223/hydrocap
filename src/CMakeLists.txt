# ─────────────────────────────────────────────────────────────────────
#  实现层（src/）。接口在 include/，实现按模块拆成独立静态库。
#  每个模块自己判断依赖是否就绪：没装 SDK 就整块不进来，而不是让配置报错。
# ─────────────────────────────────────────────────────────────────────
add_subdirectory(logging)

if (HYDROCAP_BUILD_SESSION)
    add_subdirectory(session)
endif()

if (WIN32 AND HYDROCAP_BUILD_CAPTURE)
    add_subdirectory(capture)
endif()

if (HYDROCAP_BUILD_MUX AND HYDROCAP_FFMPEG_FOUND)
    add_subdirectory(mux)
endif()

if (HYDROCAP_BUILD_CODEC AND HYDROCAP_FFMPEG_FOUND)
    add_subdirectory(codec)
endif()

if (HYDROCAP_FFMPEG_FOUND)
    add_subdirectory(media)
endif()

# 跨进程契约（session.json / 管道 / 恢复策略 / 进程采样）。GUI 与 CLI 共用。
if (WIN32 AND HYDROCAP_BUILD_IPC)
    add_subdirectory(ipc)
endif()

# 组合根：把采集 / 编码 / 封装装配成默认会话工厂。两个入口都从这里取。
if (HYDROCAP_BUILD_RUNTIME)
    add_subdirectory(runtime)
endif()

# 入口（S7）：CLI 只在四个实现模块都就绪时才进来，条件写在它自己的 CMakeLists 里。
if (HYDROCAP_BUILD_CLI)
    add_subdirectory(cli)
endif()

# GUI 的依赖（Qt6 Widgets）在它自己的 CMakeLists 里查；没装 Qt 时不进这个目录。
if (HYDROCAP_BUILD_GUI)
    add_subdirectory(preview)
    add_subdirectory(gui)
endif()
