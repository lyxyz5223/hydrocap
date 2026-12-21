# ─────────────────────────────────────────────────────────────────────
#  组合根（src/runtime）。
#
#  整个工程里只有这里认识"真实实现是哪几个"：采集走 Win32 GDI、编码/封装走 libav、
#  三者装配成默认会话工厂。GUI 与 CLI 都只从这里取一个 `IHydrocapSessionFactory&`。
#
#  它不能塞进 `hydrocap_session`：会话层刻意只依赖接口层，不许 include 采集/编码/封装
#  的任何头。组合根天生依赖全部三块，所以只能单独一层，谁都不是它的主人。
# ─────────────────────────────────────────────────────────────────────
if (NOT (TARGET hydrocap_session AND TARGET hydrocap_capture AND TARGET hydrocap_codec AND TARGET hydrocap_mux))
    return()
endif()

add_library(hydrocap_runtime STATIC
    hydrocapffmpegbridge.cpp
    hydrocapffmpegbridge.h
    hydrocapruntime.cpp
    hydrocapruntime.h
)
add_library(hydrocap::runtime ALIAS hydrocap_runtime)

target_link_libraries(hydrocap_runtime
    PUBLIC hydrocap::api
    PRIVATE hydrocap::session
            hydrocap::capture
            hydrocap::codec
            hydrocap::mux
            hydrocap::ffmpeg
            hydrocap::logging)

target_include_directories(hydrocap_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
hydrocap_set_warnings(hydrocap_runtime)
