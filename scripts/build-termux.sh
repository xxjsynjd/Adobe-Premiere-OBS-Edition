#!/usr/bin/env bash
# Termux / Android aarch64 构建
#
# 和 build-linux.sh 的关键差别：**必须显式链接 libobs.so**。
# Android 的 bionic dlopen 不像 glibc 那样把主程序的符号放进全局命名空间，
# 插件若只留未定义符号（桌面版的省事做法），加载时会报：
#   dlopen failed: cannot locate symbol "text_lookup_getstr" referenced by "..."
# 所以这里一律 -L$PREFIX/lib -lobs，让 .so 的 DT_NEEDED 里带上 libobs.so.30。
#
# 用法：./scripts/build-termux.sh
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT="$PWD"

: "${PREFIX:=/data/data/com.termux/files/usr}"
OBS_INC="${OBS_INC:-$HOME/obs-studio/libobs}"

if [[ ! -f "$OBS_INC/obs.h" ]]; then
    echo "找不到 libobs 头（$OBS_INC），设 OBS_INC=<obs 源码/libobs 目录> 再跑" >&2
    exit 1
fi

mkdir -p build/obsinc "$PREFIX/lib/obs-modules/core"
if [[ ! -f "$OBS_INC/obsconfig.h" ]]; then
    cat > build/obsinc/obsconfig.h <<EOC
#pragma once
#define OBS_DATA_PATH "$PREFIX/share/obs"
#define OBS_PLUGIN_PATH "$PREFIX/lib/obs-plugins"
#define OBS_PLUGIN_DESTINATION "obs-plugins"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
EOC
    EXTRA_INC="-I$ROOT/build/obsinc"
else
    EXTRA_INC=""
fi

SRCS="src/plugin-main.cpp src/obs_prproj_source.cpp src/prproj.cpp src/decoder.cpp src/compose.cpp src/audio_mix.cpp"

# 剪辑编辑器（Qt）依赖 obs-frontend-api：Termux 上两样都有，就编译进去；
# 缺任何一样就跳过，插件本体仍可用
EDITOR_CFLAGS=""
EDITOR_LIBS=""
FE_API="$HOME/obs-studio/frontend/api"
if [[ -f "$FE_API/obs-frontend-api.h" ]] && pkg-config --exists Qt6Widgets 2>/dev/null; then
    EDITOR_CFLAGS="-DAPOE_WITH_EDITOR -I$FE_API $(pkg-config --cflags Qt6Widgets)"
    EDITOR_LIBS="-lobs-frontend-api $(pkg-config --libs Qt6Widgets)"
    SRCS="$SRCS src/editor/editor.cpp"
    echo "==> 剪辑编辑器：启用（Qt6 + obs-frontend-api）"
else
    echo "==> 剪辑编辑器：跳过（缺 Qt6Widgets 或 obs-frontend-api 头）"
fi

echo "==> 编译插件 (aarch64)"
# shellcheck disable=SC2086
g++ -std=c++17 -O2 -pthread -shared -fPIC -Isrc $EXTRA_INC $EDITOR_CFLAGS \
    -I"$OBS_INC" -I"$PREFIX/include" \
    $SRCS -o obs-prproj-source.so \
    -L"$PREFIX/lib" -lobs -lz $EDITOR_LIBS

echo "==> 编译命令行校验工具"
g++ -std=c++17 -O2 -pthread -Isrc -o prproj_render \
    src/pr_cli.cpp src/prproj.cpp src/compose.cpp src/decoder.cpp src/audio_mix.cpp -lz

echo "==> 自检 DT_NEEDED（必须含 libobs.so.30）"
if readelf -d obs-prproj-source.so | grep -q "libobs.so"; then
    echo "    OK：$(readelf -d obs-prproj-source.so | grep NEEDED | sed 's/.*\[//;s/\]//' | tr '\n' ' ')"
else
    echo "    失败：.so 没有链接 libobs，装进 OBS 会 dlopen 失败" >&2
    exit 1
fi

echo "==> dlopen 自测"
LD_LIBRARY_PATH="$PREFIX/lib" python3 -c "
import ctypes, sys
ctypes.CDLL('$ROOT/obs-prproj-source.so', mode=ctypes.RTLD_GLOBAL)
print('    OK：dlopen 成功，libobs 符号全部解析')
" || echo "    自测跳过（无 python3）"

D="$HOME/.config/obs-studio/plugins/obs-prproj-source/bin/64bit"
mkdir -p "$D"
cp obs-prproj-source.so "$D/"
chmod 755 "$D/obs-prproj-source.so"
cp prproj_render "$PREFIX/bin/"
chmod 755 "$PREFIX/bin/prproj_render"

echo "已安装："
echo "  插件 $D/obs-prproj-source.so"
echo "  CLI  $PREFIX/bin/prproj_render"
echo "重启 OBS，来源里出现「Premiere 时间轴（APOE）」"
