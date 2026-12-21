#!/usr/bin/env bash
# make-proxy.sh —— 给 APOE 生成代理剪辑素材
#
# 用法：
#   scripts/make-proxy.sh <素材目录> [代理目录] [高度] [并发数]
#     <素材目录>  放原始素材的目录（工程里素材能按文件名找到的那个目录）
#     代理目录    默认 <素材目录>/proxy
#     高度        默认 720（宽度按比例，自动取偶）
#     并发数      默认 1（平板内存紧，别贪）
#
# 生成的文件名与源素材同名（仅扩展名可能换成 .mp4），
# 正好对上 APOE 代理剪辑模式的匹配规则：<代理目录>/<源文件名>。
set -euo pipefail

SRC=${1:?用法: make-proxy.sh <素材目录> [代理目录] [高度] [并发数]}
OUT=${2:-"$SRC/proxy"}
HEIGHT=${3:-720}
JOBS=${4:-1}

[ -d "$SRC" ] || { echo "素材目录不存在: $SRC" >&2; exit 1; }
mkdir -p "$OUT"

# ffmpeg 必须在
command -v ffmpeg >/dev/null || { echo "找不到 ffmpeg" >&2; exit 1; }

# 老版本 ffmpeg 没有 -fps_mode，只有 -vsync；探测一下，保证时间戳不被重排
FPS_ARR=()
if ffmpeg -hide_banner -h full 2>/dev/null | grep -q 'fps_mode'; then
    FPS_ARR=(-fps_mode passthrough)
fi

# 已经是代理目录里的文件不要重复转
find "$SRC" -maxdepth 1 -type f \
  \( -iname '*.mp4' -o -iname '*.mov' -o -iname '*.mkv' -o -iname '*.m4v' -o -iname '*.webm' \) \
  -print0 | while IFS= read -r -d '' f; do
    base=$(basename "$f")
    stem=${base%.*}
    dst="$OUT/$stem.mp4"
    if [ -s "$dst" ]; then
        echo "[跳过] $base（代理已存在）"
        continue
    fi
    # 并发控制：简单的后台槽位
    while [ "$(jobs -rp | wc -l)" -ge "$JOBS" ]; do sleep 0.3; done
    (
        echo "[转码] $base → $(basename "$dst")  ${HEIGHT}p"
        ffmpeg -nostdin -v error -y -i "$f" \
            -vf "scale=-2:${HEIGHT}:flags=bicubic" \
            -c:v libx264 -preset veryfast -crf 26 \
            -c:a copy "${FPS_ARR[@]}" \
            "$dst" || { echo "[失败] $base" >&2; rm -f "$dst"; }
    ) &
done
wait

echo "---- 代理生成完毕 ----"
du -sh "$OUT" 2>/dev/null || true
ls -1 "$OUT" | head -20
