#!/usr/bin/env python3
# APOE 效果插件示例：反色（RGB 取补，A 保留）
# 协议：--apoe-probe 打一行 JSON；正常模式从 stdin 读 W*H*4 的 RGBA8，写回同样长度
import sys, os, json

if "--apoe-probe" in sys.argv:
    print(json.dumps({"api": 1, "name": "反色", "version": "1.0",
                      "desc": "逐像素 RGB 取补，alpha 保留"}, ensure_ascii=False))
    sys.exit(0)

w = int(os.environ.get("APOE_FX_W", "0"))
h = int(os.environ.get("APOE_FX_H", "0"))
a = sys.argv
for i, x in enumerate(a):
    if x == "--w" and i + 1 < len(a): w = int(a[i + 1])
    if x == "--h" and i + 1 < len(a): h = int(a[i + 1])
n = w * h * 4
if n <= 0:
    sys.stderr.write("invert: 缺 --w/--h 或 APOE_FX_W/H\n")
    sys.exit(2)

lut = bytes(255 - i for i in range(256))
iob, oob = sys.stdin.buffer, sys.stdout.buffer
while True:
    b = iob.read(n)
    while 0 < len(b) < n:
        c = iob.read(n - len(b))
        if not c:
            sys.exit(0)
        b += c
    if not b:
        sys.exit(0)
    mv = bytearray(b)
    for i in range(0, n, 4):
        mv[i] = lut[mv[i]]; mv[i + 1] = lut[mv[i + 1]]; mv[i + 2] = lut[mv[i + 2]]
    oob.write(mv); oob.flush()
