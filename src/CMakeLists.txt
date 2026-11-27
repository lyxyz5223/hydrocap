# ─────────────────────────────────────────────────────────────────────
#  实现层（src/）。接口在 include/，实现按模块拆成独立静态库。
#  每个模块自己判断依赖是否就绪：没装 SDK 就整块不进来，而不是让配置报错。
# ─────────────────────────────────────────────────────────────────────
if (WPSREC_BUILD_SESSION)
    add_subdirectory(session)
endif()

if (WIN32 AND WPSREC_BUILD_CAPTURE)
    add_subdirectory(capture)
endif()

if (WPSREC_BUILD_MUX AND WPSREC_FFMPEG_FOUND)
    add_subdirectory(mux)
endif()

if (WPSREC_BUILD_CODEC AND WPSREC_FFMPEG_FOUND)
    add_subdirectory(codec)
endif()

# 入口（S7）：CLI 只在四个实现模块都就绪时才进来，条件写在它自己的 CMakeLists 里。
if (WPSREC_BUILD_CLI)
    add_subdirectory(cli)
endif()
