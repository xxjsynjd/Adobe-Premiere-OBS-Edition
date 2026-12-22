#!/usr/bin/env python3
# APOE 效果插件示例：灰度，强度由 APOE_PARAM_gain 控制（0=不改，1=全灰）
import sys, os, json

if "--apoe-probe" in sys.argv:
    print(json.dumps({"api": 1, "name": "灰度", "version": "1.1", "vendor": "apoe",
                      "desc": "RGB 转亮度，强度可调",
                      "params": [{"key": "gain", "label": "强度", "type": "float",
                                  "default": "1.0", "min": 0, "max": 1, "step": 0.05,
                                  "desc": "0=原样，1=全灰"}]},
                     ensure_ascii=False))
    sys.exit(0)

try:
    gain = max(0.0, min(1.0, float(os.environ.get("APOE_PARAM_gain", "1.0"))))
except ValueError:
    gain = 1.0
w = int(os.environ.get("APOE_FX_W", "0"))
h = int(os.environ.get("APOE_FX_H", "0"))
a = sys.argv
for i, x in enumerate(a):
    if x == "--w" and i + 1 < len(a): w = int(a[i + 1])
    if x == "--h" and i + 1 < len(a): h = int(a[i + 1])
n = w * h * 4
if n <= 0:
    sys.stderr.write("gray: 缺尺寸\n")
    sys.exit(2)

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
        y = int(0.299 * mv[i] + 0.587 * mv[i + 1] + 0.114 * mv[i + 2] + 0.5)
        mv[i] = int(mv[i] + (y - mv[i]) * gain)
        mv[i + 1] = int(mv[i + 1] + (y - mv[i + 1]) * gain)
        mv[i + 2] = int(mv[i + 2] + (y - mv[i + 2]) * gain)
    oob.write(mv); oob.flush()
