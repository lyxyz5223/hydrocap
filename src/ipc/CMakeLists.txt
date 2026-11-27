# ─────────────────────────────────────────────────────────────────────
#  跨进程契约层（src/ipc）。
#
#  这一层是"两个进程如何看见同一次录制"的全部定义：session.json、命名管道、
#  恢复策略、进程采样，以及它们共用的 JSON 读写。
#
#  为什么单独成库：GUI 与 CLI 各是一个进程，两者都要写/读同一条 session.json、
#  都要在启动时给残留 `.part` 收尾。留在 `wpsrec_cli` 里，GUI 就得连 argv 解析和
#  管道客户端一起链进来；拆出来之后，两边链的是同一份代码而不是同一份拷贝，
#  "两套格式定义慢慢漂开"这件事从结构上就不会发生。
#
#  只有 Win32 + 标准库，不碰 FFmpeg、不碰 Qt、不碰会话实现。
# ─────────────────────────────────────────────────────────────────────
add_library(wpsrec_ipc STATIC
    wpsreclijson.cpp
    wpsreclipipe.cpp
    wpsrecliprocess.cpp
    wpsreclirecovery.cpp
    wpsreclisessionfile.cpp
    wpsreclisessionlock.cpp
    wpsreclijson.h
    wpsreclipipe.h
    wpsrecliprocess.h
    wpsreclirecovery.h
    wpsreclisessionfile.h
    wpsreclisessionlock.h
    wpsrecrecoverypolicy.h
)
add_library(wpsrec::ipc ALIAS wpsrec_ipc)

target_link_libraries(wpsrec_ipc
    PUBLIC wpsrec::api
    PRIVATE psapi)   # sampleProcess(): GetProcessMemoryInfo / GetProcessTimes

# 内部头的写法是 "ipc/xxx.h"，所以 src/ 必须在自己和消费者（tests）的搜索路径上。
target_include_directories(wpsrec_ipc PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
wpsrec_set_warnings(wpsrec_ipc)
