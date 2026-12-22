cmake_minimum_required(VERSION 3.20)
project(obs-prproj-source VERSION 1.7.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

set(CORE src/prproj.cpp src/decoder.cpp src/compose.cpp src/audio_mix.cpp
        src/onnx/onnx_session.cpp src/onnx/onnx_stage.cpp src/onnx/onnx_cfg_file.cpp
        src/fx/fx_proc.cpp src/fx/fx_plugin.cpp src/fx/fx_stage.cpp)

# ── ONNX 推理（可选）──
# 只要 onnxruntime 的 *头文件* 就能编；运行库是 LoadLibrary/dlopen 现找的，不链接。
# 头放 third_party/onnxruntime/include 即可（Windows 把 dll 丢到 obs.exe 同级）。
find_path(APOE_ORT_INCLUDE onnxruntime_c_api.h
          PATHS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime/include/onnxruntime/core/session"
          NO_DEFAULT_PATH)
if(APOE_ORT_INCLUDE)
    message(STATUS "APOE: 找到 onnxruntime 头 ${APOE_ORT_INCLUDE}，ONNX 后端启用")
else()
    message(STATUS "APOE: 没找到 onnxruntime 头，ONNX 后端编成 stub（GUI 仍可见，按钮不可用）")
endif()

option(APOE_WITH_EDITOR "构建剪辑编辑器（需要 Qt6 Widgets）" OFF)

# 离线校验 CLI（不需要 libobs）
add_executable(prproj_render src/pr_cli.cpp ${CORE})
target_include_directories(prproj_render PRIVATE src)
if(APOE_ORT_INCLUDE)
    target_include_directories(prproj_render PRIVATE ${APOE_ORT_INCLUDE})
    target_compile_definitions(prproj_render PRIVATE APOE_HAVE_ORT)
endif()
target_link_libraries(prproj_render PRIVATE ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})

option(PR_BUILD_PLUGIN "构建 OBS 插件（需要 libobs 开发包）" ON)
if(PR_BUILD_PLUGIN)
    find_package(libobs REQUIRED)
    set(PLUGIN_SRC src/plugin-main.cpp src/obs_prproj_source.cpp ${CORE})
    if(APOE_WITH_EDITOR)
        find_package(Qt6 COMPONENTS Widgets REQUIRED)
        list(APPEND PLUGIN_SRC src/editor/editor.cpp src/editor/onnx_panel.cpp src/editor/fx_panel.cpp
                     src/editor/fx_param_widgets.cpp src/editor/clip_fx.cpp)
    endif()
    add_library(obs-prproj-source MODULE ${PLUGIN_SRC})
    target_include_directories(obs-prproj-source PRIVATE src)
    if(APOE_ORT_INCLUDE)
        target_include_directories(obs-prproj-source PRIVATE ${APOE_ORT_INCLUDE})
        target_compile_definitions(obs-prproj-source PRIVATE APOE_HAVE_ORT)
    endif()
    target_link_libraries(obs-prproj-source PRIVATE ${CMAKE_DL_LIBS})
    if(APOE_WITH_EDITOR)
        target_compile_definitions(obs-prproj-source PRIVATE APOE_WITH_EDITOR)
        target_link_libraries(obs-prproj-source PRIVATE Qt6::Widgets)
    endif()
    if(TARGET OBS::libobs)
        target_link_libraries(obs-prproj-source PRIVATE OBS::libobs ZLIB::ZLIB Threads::Threads)
    else()
        target_include_directories(obs-prproj-source PRIVATE ${LIBOBS_INCLUDE_DIR})
        target_link_libraries(obs-prproj-source PRIVATE ${LIBOBS_LIBRARIES} ZLIB::ZLIB Threads::Threads)
    endif()
    include(GNUInstallDirs)
    install(TARGETS obs-prproj-source LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}/obs-plugins"
                                     RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
endif()
