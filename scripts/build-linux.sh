#!/usr/bin/env bash
# 构建 Linux (x86_64) 版 OBS 插件包
#
# 不需要 libobs 开发包：.so 里对 libobs/gs_* 的引用保持未定义，
# 运行时由 OBS 进程自己的 libobs.so 解析（与希沃播放器插件同一套做法）。
# 需要：obs 头文件目录、simde 头、zlib、ffmpeg（运行期）
#
# 用法：./scripts/build-linux.sh [obs头目录] [simde头目录]
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT="$PWD"
# 头目录：优先命令行，其次系统包，最后本机 obs 源码树
if [[ -n "${1:-}" ]]; then OBS_INC="$1"
elif [[ -d /usr/include/obs ]]; then OBS_INC=/usr/include/obs
elif [[ -d "$HOME/obs-studio/libobs" ]]; then OBS_INC="$HOME/obs-studio/libobs"
else echo "找不到 libobs 头文件，请把 obs 头目录作为第 1 个参数传入"; exit 1; fi
if [[ -n "${2:-}" ]]; then SIMDE_INC="$2"
elif [[ -d /usr/include/simde ]]; then SIMDE_INC=/usr/include
elif [[ -d "$HOME/simde/simde" ]]; then SIMDE_INC="$HOME/simde"
else SIMDE_INC=/usr/include; fi
VER="1.2.0"
OUT="$ROOT/pkglinux/APOE-$VER-linux-x86_64"

if [[ ! -f "$OBS_INC/obsconfig.h" ]]; then
    mkdir -p "$ROOT/build/obsinc"
    cat > "$ROOT/build/obsinc/obsconfig.h" <<'EOC'
#pragma once
#define OBS_DATA_PATH "/usr/share/obs"
#define OBS_PLUGIN_PATH "/usr/lib/obs-plugins"
#define OBS_PLUGIN_DESTINATION "obs-plugins"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
EOC
    EXTRA_INC="-I$ROOT/build/obsinc"
else
    EXTRA_INC=""
fi

SRCS="src/plugin-main.cpp src/obs_prproj_source.cpp src/prproj.cpp src/decoder.cpp src/compose.cpp src/audio_mix.cpp"

rm -rf "$OUT"
mkdir -p "$OUT/obs-prproj-source/bin/64bit" "$OUT/obs-prproj-source/data/obs-plugins/obs-prproj-source"

echo "== 编译插件 =="
g++ -shared -fPIC -std=c++17 -O2 -pthread \
    -I"$OBS_INC" -I"$SIMDE_INC" $EXTRA_INC -Isrc \
    -o "$OUT/obs-prproj-source/obs-prproj-source.so" $SRCS -lz
cp "$OUT/obs-prproj-source/obs-prproj-source.so" "$OUT/obs-prproj-source/bin/64bit/"

echo "== 编译校验 CLI =="
g++ -std=c++17 -O2 -pthread -Isrc \
    -o "$OUT/obs-prproj-source/bin/64bit/prproj_render" \
    src/pr_cli.cpp src/prproj.cpp src/compose.cpp src/decoder.cpp src/audio_mix.cpp -lz

cp installer-linux/install.sh installer-linux/README-Linux.txt "$OUT/" 2>/dev/null || true
chmod +x "$OUT"/*.sh 2>/dev/null || true

mkdir -p "$ROOT/pkglinux"
tar czf "$ROOT/APOE-$VER-linux-x86_64.tar.gz" -C "$ROOT/pkglinux" "$(basename "$OUT")"
echo
ls -lh "$OUT/obs-prproj-source/obs-prproj-source.so" "$ROOT/APOE-$VER-linux-x86_64.tar.gz"
echo "自检："
nm -D --defined-only "$OUT/obs-prproj-source/obs-prproj-source.so" | grep -E "obs_module_load|prproj_source_info" || true
ldd "$OUT/obs-prproj-source/obs-prproj-source.so" | grep -E "not found" && exit 1 || echo "依赖齐全（libobs 符号运行时解析）"
