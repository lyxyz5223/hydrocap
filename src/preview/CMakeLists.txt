# GUI 主预览的内部渲染模块。不是公开 SDK：类型只在 src/ 的包含根下。
add_library(hydrocap_preview STATIC
    hydrocappreview.h
    hydrocappreview.cpp
    hydrocappreviewcpu.h
)
add_library(hydrocap::preview ALIAS hydrocap_preview)
target_include_directories(hydrocap_preview PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_compile_features(hydrocap_preview PUBLIC cxx_std_20)
hydrocap_set_warnings(hydrocap_preview)

if (WIN32)
    target_sources(hydrocap_preview PRIVATE
        hydrocappreviewd3d11.h
        hydrocappreviewd3d11.cpp
    )
    target_link_libraries(hydrocap_preview PRIVATE d3d11 d3dcompiler)
    target_compile_definitions(hydrocap_preview PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()
