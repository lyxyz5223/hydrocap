# 测试用的"文件占用器"：让一个独立进程以可控方式占住文件，父进程一关管道就放开。
# 没有任何依赖，所以不与 `wpsrec_capture` 绑在一起——CLI 的恢复测试要用它。
add_executable(wpsrec_file_lock file_lock/main.cpp)
# 它不链接任何 wpsrec 库，所以拿不到 `wpsrec_api` 那条 C++20 的 INTERFACE 要求，
# 必须自己带上——否则 MSVC 按默认的 C++14 编，std::string::data() 返回 const char*。
target_compile_features(wpsrec_file_lock PRIVATE cxx_std_20)
wpsrec_set_warnings(wpsrec_file_lock)

if (TARGET wpsrec_capture)
    add_executable(wpsrec_snapshot snapshot/main.cpp)
    target_link_libraries(wpsrec_snapshot PRIVATE wpsrec::capture)
    wpsrec_set_warnings(wpsrec_snapshot)
endif()

# AC-22 的验证载体：一个只负责"开始录、然后等着被杀"的最小程序。
# 测试启动它、TerminateProcess、再检查留下的 `.part` 能不能播。
# 它不进提交包，只在测试构建里存在。
if (TARGET wpsrec_session AND TARGET wpsrec_codec AND TARGET wpsrec_mux)
    add_executable(wpsrec_record_probe record_probe/main.cpp)
    target_link_libraries(wpsrec_record_probe PRIVATE
        wpsrec::session
        wpsrec::capture
        wpsrec::codec
        wpsrec::mux
        wpsrec::ffmpeg)
    wpsrec_set_warnings(wpsrec_record_probe)
    # 必须在测试发现阶段之前把 DLL 放到 exe 旁边，否则测试启动它时会缺 av*.dll。
    wpsrec_copy_ffmpeg_runtime(wpsrec_record_probe)
endif()

# 同一个进程里连续开停的探针：用户报的「反复操作累积下降」只能这样测。
if (TARGET wpsrec_session AND TARGET wpsrec_codec AND TARGET wpsrec_mux)
    add_executable(wpsrec_cycle_probe cycle_probe/main.cpp)
    target_link_libraries(wpsrec_cycle_probe PRIVATE
        wpsrec::session
        wpsrec::capture
        wpsrec::codec
        wpsrec::mux
        wpsrec::ffmpeg)
    wpsrec_set_warnings(wpsrec_cycle_probe)
    wpsrec_copy_ffmpeg_runtime(wpsrec_cycle_probe)
endif()
