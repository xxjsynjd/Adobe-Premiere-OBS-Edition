# APOE —— Adobe Premiere OBS Edition

直接在 OBS 里播 Premiere 工程。

把 `.prproj` 拖进 OBS 当来源用，不用先渲染成 mp4。

这是 APPE（`Adobe-Premiere-Pro-Python-Edition`）那个 Python 导出器的 **C++ 重写版**：
工程解析规则、Motion/Opacity 换算、音频对齐逻辑全部沿用，只是从「跑 ffmpeg 出一条
mp4」变成「源内部按时间轴实时拉素材、逐层贴到画布上」。

所以改一下工程里的位置/时长，存盘后在 OBS 里点一下「重新载入工程」就能立刻看到，
不必再等一次渲染。

## 与 Python 版的对应关系

| APPE（Python 版） | APOE（本仓库） | 干什么 |
|---|---|---|
| `pr_timeline.py` | `src/prproj.cpp` | 解析 prproj → 轨道模型（两代 schema、tick 换算、路径映射） |
| `pr_render.py` 的几何 | `src/compose.cpp` | Motion 位置/缩放/旋转/锚点 → overlay 坐标与尺寸 |
| `pr_render.py` 的取帧 | `src/decoder.cpp` | 每层一个 ffmpeg 子进程，输出 RGBA rawvideo |
| `pr_render.py` 的混音 | `src/audio_mix.cpp` | atrim → adelay → amix（`normalize=0`） |
| `progress_dialog.py` | — | 不需要了，实时播 |

## 实测（都用 fixture 工程跑过）

fixture：640×360 @30fps，5 秒，V1 红底(入点 1s) / V2 蓝(50% 缩放在 0.75:0.25) / V3 绿图，
A1 440Hz / A2 880Hz。

画面按时间点采样（`prproj_render -t` 导出 PNG 后读像素）：

| 时刻 | V1 区(200,120) | V2 区(500,50) | V3 区(300,120) |
|---|---|---|---|
| 0.5s | 红 | 黑 | 红（绿未开始，红垫在下面） |
| 2.0s | 红 | 蓝 | 绿 |
| 3.2s | 黑（红已结束） | 蓝 | 绿 |
| 4.8s | 黑 | 黑（蓝已结束） | 绿 |

音频 RMS（分段测电平）：

| 区间 | 结果 |
|---|---|
| 0.2–1.2s | 只有 A1 → 0.0625 |
| 2.0–2.8s | A1+A2 叠加 → 0.0884（≈√2 倍） |
| 3.4–4.2s | 只剩 A2 → 0.0625 |
| 4.7–4.9s | 尾部静音 → 0 |

`amix` 的输入数 = 工程里真实参与的视频/音频片段数，不是把所有素材糊在一条音轨上。

## 构建

```bash
# Linux（自动找 obs 头：系统包 → ~/obs-studio/libobs）
./scripts/build-linux.sh
# 或显式指定
./scripts/build-linux.sh /usr/include/obs /usr/include

# 装进 OBS
tar xzf APOE-1.2.0-linux-x86_64.tar.gz
cd APOE-1.2.0-linux-x86_64 && ./install.sh
```

构建只需要 `g++ + zlib`：`.so` 里对 `libobs`/`gs_*` 的引用保持未定义，
运行时由 OBS 自己的 `libobs.so` 解析（和希沃播放器插件同一套做法）。

**运行期需要 `ffmpeg` 在 PATH 里**（解码走子进程，不链接 libav）。

## 效果支持（1.1.0 起）

| 效果 | 支持内容 |
|---|---|
| **运动 Motion** | 位置、缩放、等比/非等比宽高、旋转、锚点，**全部支持关键帧**，逐帧按时间插值 |
| **不透明度 Opacity** | 静态值 + 关键帧淡入淡出；透明层走 straight-alpha 混合，不会发灰 |
| **时间重映射 Time Remapping** | 关键帧式源时间映射（变速、定格、倒放都行），值写 tick 或秒都能认 |
| **变速 Speed** | 没有重映射曲线时按 `Speed` 百分比线性缩放源时间 |

关键帧插值支持**线性**与**定格（hold）**两种。每个参数的关键帧时间既接受时间轴绝对
时间（新版 PR 的写法），也接受片段内相对时间（旧版/fixture 的写法），解析时自动判别。

工程里只要有片段带关键帧或时间重映射，这一层就切到「逐帧求值 + 抓帧」通路；
没有动画的层仍然走 `-re` 流式解码器，不额外吃性能。

## 用法

来源 → `+` → **Premiere 时间轴（APOE）** → 选 `.prproj`

| 属性 | 说明 |
|---|---|
| 工程文件 | `.prproj`（gzip 或明文 XML 都认） |
| 素材根目录 | 工程里存的是 Windows 路径，找不到时按文件名到这个目录找 |
| 输出画布 | 留空 = 用工程 `<FrameRect>`；填 `1920x1080` 可覆盖并等比缩放 |
| 使用代理剪辑模式 | 勾上后解码走代理文件（音频仍读原素材），4K 工程靠这个才能实时 |
| 代理目录 | 代理文件所在目录，按文件名匹配：`<代理目录>/<源文件名>` |
| 循环播放 | 播到结尾自动回头 |
| 重新载入工程 / 从头播放 / 暂停继续 | 三个按钮，改完工程不用重启 OBS |

## 代理剪辑模式（1.2.0 起）

4K/高码率工程在平板上软解一帧要 **6.64 秒**（3840×2160 单帧，aarch64 无可用硬解），
OBS 要 30/60 fps，源永远等不到第一帧 → 黑屏无声。代理模式把解码换成 720p 小文件，
显示尺寸不变，只牺牲清晰度换取实时。

**生代理：**

```bash
scripts/make-proxy.sh "<素材目录>" "<代理目录>" 720 1
#  素材目录  原素材所在目录
#  代理目录  默认 <素材目录>/proxy
#  高度      默认 720
#  并发      默认 1（平板内存紧，别开大）
```

素材 774MB、16 个 4K 文件的工程，720p 代理约 100MB 左右，全流程本地转。

**启用：** OBS 源属性勾「使用代理剪辑模式」→ 代理目录填 `<素材目录>/proxy`（或工程同目录的 `proxy`）。
日志会打一行 `[prproj] 代理剪辑：命中 N/M`，M 是视频层数；命中数少于 M 说明有素材没生成代理，
那几层还是走原文件。找不到代理的层自动回退原素材，不会变黑。

**匹配规则**（按优先级）：`<代理目录>/<源文件名>` → 同主名换 `.mp4/.mov/.mkv/.webm/.m4v` → 原素材。

**注意**：代理必须和源**等时长、等帧率**（`make-proxy.sh` 用 `-fps_mode passthrough` 保证），
否则 seek 时间对不上，画面会错位。音频不走代理，混音仍用原素材，音质不受影响。

CLI 对应参数：`--proxy DIR`。

## 命令行校验（不装 OBS 也能用）

```bash
./prproj_render 工程.prproj --list                    # 打印时间轴 + 关键帧/重映射统计
./prproj_render 工程.prproj --state 3.2              # 打印该时刻每层的动画求值结果
./prproj_render 工程.prproj -t 3.2 -o out.png         # 合成某一刻，肉眼比对
./prproj_render 工程.prproj --audio out.wav           # 只导混音
./prproj_render 工程.prproj -t 0 --all -o frames/     # 逐帧导出序列
./prproj_render 工程.prproj -t 3.2 --proxy ./proxy -o out.png  # 走代理解码
```

`--state` 是最直接的验关键帧手段：它把位置、缩放、旋转、锚点、不透明度、当前源时间
一起打出来，和 PR 里读到的数值对照即可，不用看画面猜。

`--list` 的输出格式和 Python 版日志一致（`V1 名字 start→end 入点 WxH @ (x,y)`），
方便和原导出器对照。

## 与 Python 版的行为差异

1. **入点取值修正**：Python 版只读 `VideoClip/Clip/InPoint`，遇到只在 `TrackItem/InPoint`
   写入点的工程会算成 0（fixture 就是这种写法）。这里优先 `TrackItem/InPoint`，没有才回落。
2. **旋转尺寸修正**：Python 版把「旋转后的包围盒」当作 `scale` 的目标尺寸，旋转片段会被放大
   两次。这里 scale 到旋转前尺寸，包围盒交给 `rotate` 滤镜自己长出来，再强制对齐到算好的
   偶数值（保证 rawvideo 帧长可预测）。

## 不处理的

- 转场：一律硬切（`TransitionKey` 未解析）
- 关键帧的**贝塞尔/缓动手柄**：按线性插值近似（数值单调性一致，加速度曲线不还原）
- 文字层（`AE.ADBE Text`）：跳过，载入时在日志和属性里提示数量
- 音频轨道自带的音量包络
- 时间重映射与音频变速：音频仍按原速播，只改画面取帧（PR 的音频也会被拉伸，这里没做）

## 已知限制

- **Linux 优先**：Windows 版要交叉编译（llvm-mingw 环境已有），还需要把 `ffmpeg.exe`
  放进 PATH 或随包附带 —— 这一版还没出 Windows 二进制
- 每层一个 ffmpeg 子进程，轨道特别多（>16 层同时可见）时 CPU 会吃紧
- 拖拽 scrub 不在工程的帧边界上时，画面按最近的解码帧显示（`-re` 实时出帧，不回溯）
