add_executable(wpsrec_snapshot snapshot/main.cpp)
target_link_libraries(wpsrec_snapshot PRIVATE wpsrec::capture)
wpsrec_set_warnings(wpsrec_snapshot)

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
