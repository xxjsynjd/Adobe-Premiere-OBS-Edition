# Findlibobs.cmake —— 在系统里找 OBS Studio 的开发头与库
#
# 支持的定位方式（按优先级）：
#   1. -Dlibobs_DIR=/path/to/obs-studio/build      （官方构建目录里有 libobsConfig.cmake）
#   2. -DOBS_ROOT=/opt/obs                          （自己指定安装前缀）
#   3. 系统默认路径（/usr/include/obs、/usr/lib/...、Windows 的 Program Files）
#
# 找不到时给 target OBS::libobs（新版 OBS 自带的 config 模式会提供它）。

if(TARGET OBS::libobs)
    set(libobs_FOUND TRUE)
    return()
endif()

set(_obs_hints "")
if(OBS_ROOT)
    list(APPEND _obs_hints "${OBS_ROOT}")
endif()
if(DEFINED ENV{OBS_ROOT})
    list(APPEND _obs_hints "$ENV{OBS_ROOT}")
endif()
if(WIN32)
    list(APPEND _obs_hints
        "C:/Program Files/obs-studio"
        "C:/Program Files (x86)/obs-studio")
endif()

find_path(LIBOBS_INCLUDE_DIR
    NAMES obs-module.h
    HINTS ${_obs_hints}
    PATH_SUFFIXES include/obs include obs
)

find_library(LIBOBS_LIBRARIES
    NAMES obs libobs
    HINTS ${_obs_hints}
    PATH_SUFFIXES lib lib64 bin/64bit bin/32bit
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(libobs
    REQUIRED_VARS LIBOBS_LIBRARIES LIBOBS_INCLUDE_DIR)

if(libobs_FOUND AND NOT TARGET OBS::libobs)
    add_library(OBS::libobs UNKNOWN IMPORTED)
    set_target_properties(OBS::libobs PROPERTIES
        IMPORTED_LOCATION "${LIBOBS_LIBRARIES}"
        INTERFACE_INCLUDE_DIRECTORIES "${LIBOBS_INCLUDE_DIR}")
endif()
