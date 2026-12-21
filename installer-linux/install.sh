#!/usr/bin/env bash
# 把插件装进 OBS：默认找常见的三个位置，找到哪个装哪个
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
TARGETS=(
  "/usr/lib/obs-plugins"
  "/usr/lib/x86_64-linux-gnu/obs-plugins"
  "$HOME/.config/obs-studio/plugins"
)
installed=0
for t in "${TARGETS[@]}"; do
    [[ -d "$t" ]] || continue
    mkdir -p "$t/obs-prproj-source/bin/64bit"
    cp "$HERE/obs-prproj-source/obs-prproj-source.so" "$t/obs-prproj-source/" 2>/dev/null || true
    cp "$HERE/obs-prproj-source/bin/64bit/obs-prproj-source.so" "$t/obs-prproj-source/bin/64bit/"
    echo "已安装到 $t/obs-prproj-source"
    installed=1
done
if [[ $installed -eq 0 ]]; then
    mkdir -p "$HOME/.config/obs-studio/plugins/obs-prproj-source/bin/64bit"
    cp "$HERE/obs-prproj-source/bin/64bit/obs-prproj-source.so" \
       "$HOME/.config/obs-studio/plugins/obs-prproj-source/bin/64bit/"
    echo "已安装到 ~/.config/obs-studio/plugins/obs-prproj-source"
fi
echo "重启 OBS，在「来源 → 添加 → Premiere 时间轴（APOE）」里选 .prproj"
