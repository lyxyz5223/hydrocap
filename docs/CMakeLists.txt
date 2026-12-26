# 文档目录的构建脚本。
#
# 为什么文档要进 CMake：课程作业的交付物要求 `docs/` 是仓库的一部分，`cmake --build` 之后
# 要能在构建树里直接找到它们（评审、打包、对照 `docs/02 §9.1` 的用例表都从这里取）。把它做成
# 一个纯拷贝目标而不是 `add_subdirectory` 里的自定义命令链，是为了让 `cmake --build build`
# 只多出一件"把 md 复制到 build/docs"的可选动作——没装任何工具、没有额外依赖时它也能跑。
#
# 注意：本文件**不参与编译**，也没有链接任何东西；它只声明一个 `hydrocap_docs` 目标。默认不
# 编进 `ALL`（文档不是构建产物），需要时 `cmake --build build --target hydrocap_docs`。

set(HYDROCAP_DOCS_SOURCES
    01-需求分析.md
    02-设计思路.md
    03-接口与模块设计.md
    04-采集模块实现.md
    05-封装模块实现.md
    06-编码模块实现.md
    07-会话模块实现.md
    08-代码评审记录.md
    10-统一输出与故障诊断设计.md
    11-主界面预览优化方案.md
)

# 落到 build/docs 而不是 build/docs/docs：CMAKE_CURRENT_BINARY_DIR 本身就是构建树里的
# docs 目录，再拼一层会变成"复制到一个叫 docs 的子目录"，找起来别扭。
set(HYDROCAP_DOCS_DESTINATION "${CMAKE_BINARY_DIR}/docs")

# 每个文档一个 copy_if_different：内容没变就不改时间戳，这样 `docs/` 的改动不会把增量构建
# 搅成"每次都复制一遍"。
set(HYDROCAP_DOCS_OUTPUTS "")
foreach(doc IN LISTS HYDROCAP_DOCS_SOURCES)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${doc}")
        set(output "${HYDROCAP_DOCS_DESTINATION}/${doc}")
        add_custom_command(
            OUTPUT "${output}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${CMAKE_CURRENT_SOURCE_DIR}/${doc}" "${output}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${doc}"
            COMMENT "复制文档 ${doc}"
            VERBATIM
        )
        list(APPEND HYDROCAP_DOCS_OUTPUTS "${output}")
    endif()
endforeach()

if(HYDROCAP_DOCS_OUTPUTS)
    add_custom_target(hydrocap_docs
        DEPENDS ${HYDROCAP_DOCS_OUTPUTS}
        COMMENT "把 docs/ 复制到构建树（可选目标，不进 ALL）"
    )
    set_target_properties(hydrocap_docs PROPERTIES FOLDER "docs")
else()
    # 文档被移走时不要静默生成一个空目标——构建脚本引用它就会失败，得让人看见原因。
    message(WARNING "docs/ 下没有找到任何需求/设计文档，hydrocap_docs 目标未生成")
endif()
