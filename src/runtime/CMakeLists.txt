# ─────────────────────────────────────────────────────────────────────
#  组合根（src/runtime）。
#
#  整个工程里只有这里认识"真实实现是哪几个"：采集走 Win32 GDI、编码/封装走 libav、
#  三者装配成默认会话工厂。GUI 与 CLI 都只从这里取一个 `IWpsRecSessionFactory&`。
#
#  它不能塞进 `wpsrec_session`：会话层刻意只依赖接口层，不许 include 采集/编码/封装
#  的任何头。组合根天生依赖全部三块，所以只能单独一层，谁都不是它的主人。
# ─────────────────────────────────────────────────────────────────────
if (NOT (TARGET wpsrec_session AND TARGET wpsrec_capture AND TARGET wpsrec_codec AND TARGET wpsrec_mux))
    return()
endif()

add_library(wpsrec_runtime STATIC
    wpsrecruntime.cpp
    wpsrecruntime.h
)
add_library(wpsrec::runtime ALIAS wpsrec_runtime)

target_link_libraries(wpsrec_runtime
    PUBLIC wpsrec::api
    PRIVATE wpsrec::session
            wpsrec::capture
            wpsrec::codec
            wpsrec::mux)

target_include_directories(wpsrec_runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_runtime)
