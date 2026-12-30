# MSVC link.exe / lib.exe treat response files (.rsp) without a BOM as the
# active ANSI code page (GBK/936 on Chinese Windows), whereas Ninja always
# writes response files in UTF-8 without BOM. When the workspace or dependency
# path contains non-ASCII characters, link.exe fails with LNK1104.
#
# This launcher prepends a UTF-8 BOM to any @*.rsp argument before invoking
# the real linker, leaving ASCII-only files and already-BOM'd files untouched.

set(_hydrocap_cmd)
set(_hydrocap_after_sep FALSE)
math(EXPR _hydrocap_last "${CMAKE_ARGC} - 1")
foreach(_idx RANGE 0 ${_hydrocap_last})
    set(_arg "${CMAKE_ARGV${_idx}}")
    if(_hydrocap_after_sep)
        list(APPEND _hydrocap_cmd "${_arg}")
    elseif(_arg STREQUAL "--")
        set(_hydrocap_after_sep TRUE)
    endif()
endforeach()

if(NOT _hydrocap_cmd)
    message(FATAL_ERROR "hydrocaplinkutf8rsp: missing linker command after '--'")
endif()

string(JSON _hydrocap_utf8_bom GET "{\"b\":\"\\uFEFF\"}" b)

foreach(_arg IN LISTS _hydrocap_cmd)
    if(_arg MATCHES "^@(.+)$")
        set(_rsp "${CMAKE_MATCH_1}")
        if(EXISTS "${_rsp}")
            file(READ "${_rsp}" _bytes)
            string(HEX "${_bytes}" _hex)
            if(NOT _hex MATCHES "^(efbbbf|fffe|feff)" AND NOT _hex MATCHES "^([0-7][0-9a-f])*$")
                file(WRITE "${_rsp}" "${_hydrocap_utf8_bom}${_bytes}")
            endif()
        endif()
    endif()
endforeach()

execute_process(COMMAND ${_hydrocap_cmd} RESULT_VARIABLE _hydrocap_rc)
if(NOT _hydrocap_rc EQUAL 0)
    message(FATAL_ERROR "Linker exited with code ${_hydrocap_rc}")
endif()
