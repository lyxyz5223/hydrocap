add_executable(wpsrec_snapshot snapshot/main.cpp)
target_link_libraries(wpsrec_snapshot PRIVATE wpsrec::capture)
wpsrec_set_warnings(wpsrec_snapshot)
