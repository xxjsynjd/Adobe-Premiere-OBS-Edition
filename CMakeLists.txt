cmake_minimum_required(VERSION 3.20)
project(obs-prproj-source VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)

set(CORE src/prproj.cpp src/decoder.cpp src/compose.cpp src/audio_mix.cpp)

# 离线校验 CLI（不需要 libobs）
add_executable(prproj_render src/pr_cli.cpp ${CORE})
target_include_directories(prproj_render PRIVATE src)
target_link_libraries(prproj_render PRIVATE ZLIB::ZLIB Threads::Threads)

option(PR_BUILD_PLUGIN "构建 OBS 插件（需要 libobs 开发包）" ON)
if(PR_BUILD_PLUGIN)
    find_package(libobs REQUIRED)
    add_library(obs-prproj-source MODULE src/plugin-main.cpp src/obs_prproj_source.cpp ${CORE})
    target_include_directories(obs-prproj-source PRIVATE src)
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
