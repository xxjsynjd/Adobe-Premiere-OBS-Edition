#!/usr/bin/env python3
# APOE 效果插件示例：色调 + 垂直翻转（演示 enum / float / bool / text 四种参数）
import sys, os, json

if "--apoe-probe" in sys.argv:
    print(json.dumps({
        "api": 1, "name": "色调", "version": "1.0", "vendor": "apoe",
        "desc": "给画面染一层色，可顺带垂直翻转",
        "params": [
            {"key": "hue", "label": "色调", "type": "enum", "default": "warm",
             "options": ["warm", "cool", "green", "mono"], "desc": "暖 / 冷 / 绿 / 单色"},
            {"key": "strength", "label": "强度", "type": "float", "default": "0.35",
             "min": 0, "max": 1, "step": 0.05},
            {"key": "flip_v", "label": "垂直翻转", "type": "bool", "default": "0"},
            {"key": "label", "label": "备注", "type": "text", "default": "",
             "desc": "只做透传演示，不影响像素"},
        ]}, ensure_ascii=False))
    sys.exit(0)

hue = os.environ.get("APOE_PARAM_hue", "warm")
try:
    strength = max(0.0, min(1.0, float(os.environ.get("APOE_PARAM_strength", "0.35"))))
except ValueError:
    strength = 0.35
flip = os.environ.get("APOE_PARAM_flip_v", "0") in ("1", "true", "True", "yes")

tint = {"warm": (255, 180, 120), "cool": (120, 180, 255),
        "green": (120, 255, 160), "mono": (200, 200, 200)}.get(hue, (255, 255, 255))

w = int(os.environ.get("APOE_FX_W", "0")); h = int(os.environ.get("APOE_FX_H", "0"))
a = sys.argv
for i, x in enumerate(a):
    if x == "--w" and i + 1 < len(a): w = int(a[i + 1])
    if x == "--h" and i + 1 < len(a): h = int(a[i + 1])
n = w * h * 4
if n <= 0:
    sys.stderr.write("tint: 缺尺寸\n"); sys.exit(2)

row = w * 4
iob, oob = sys.stdin.buffer, sys.stdout.buffer
while True:
    b = iob.read(n)
    while 0 < len(b) < n:
        c = iob.read(n - len(b))
        if not c: sys.exit(0)
        b += c
    if not b: sys.exit(0)
    mv = bytearray(b)
    for i in range(0, n, 4):
        for k in range(3):
            v = mv[i + k]
            mv[i + k] = int(v + (tint[k] - v) * strength)
    if flip:
        mv = bytearray(b"".join(mv[y * row:(y + 1) * row] for y in range(h - 1, -1, -1)))
    oob.write(mv); oob.flush()
