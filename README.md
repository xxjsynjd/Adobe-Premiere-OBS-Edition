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


### 播放侧丢帧（学 MLT / Kdenlive 的做法）

Kdenlive 在弱机上不卡，靠的不是"每帧都算完"，而是**降分辨率 + 丢帧 + 音频锁时钟**。
APOE 1.2.1 把前两条落到插件里：

| 手段 | Kdenlive/MLT 对应 | APOE 实现 |
|---|---|---|
| 预览降分辨率 | `consumer scale` / preview scaling 1/2、1/4 | `canvas` 属性设 `960x540`，OBS 里源 scale 放大 1.333 铺满 |
| 丢帧保时序 | sdl2 consumer `real_time` 跳迟到帧 | 每帧最多换 5 层纹理（`MAX_UPLOAD_PER_FRAME`），按最久未更新轮转，其余层沿用旧纹理 |
| 解码不追帧 | `avformat` 生产者限速 | 每层 `fps=8` 过滤 + `-re`，落后直接不补 |
| 音频为主时钟 | MLT `consumer` 音频驱动 | 音频独立线程按 48k 样本数推进，视频跟着 `apos` 走 |

实测（4K 工程、16 视频轨、Termux + llvmpipe 软件 GL、2160x1215 屏）：

| 版本 | 出图帧率 |
|---|---|
| 1.2.0（本机 2160x1215 画布） | 0.86 fps |
| 1.2.0 + 720p 画布 | 13~15 fps |
| 1.2.1 + 上传预算 + 8fps 解码 | 20 fps |
| 1.2.1 + 960x540 内部合成 | **29~30 fps（跑满 30 上限）** |

音频侧始终 250~251 块/5s、欠载 0。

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

## 剪辑编辑器（Qt，Termux/aarch64 构建默认启用）

OBS **不开放「源图标右键菜单」的插件扩展点**（`OBSBasic::CreateSourcePopupMenu` 是写死的），
所以入口放在 OBS 主菜单：**工具 → APOE 剪辑编辑器…**（点开自动带出最近一次载入的工程）。

窗口布局照 Premiere 的工作区：

| 面板 | 内容 |
|---|---|
| 效果面板（左） | 运动 / 不透明度 / 时间重映射（可用，亮色）；裁剪、变换、基本 3D、Lumetri、音频增益、文字（灰＝未实现） |
| 节目面板（中） | `compose_frame` 实时合成的画面，带时间码、播放/暂停、拖动定位 |
| 效果控件（右） | 选中片段的 Motion/Opacity/TimeRemap 当前值与关键帧数（◆ n） |
| 时间轴（下） | V16…V1 + A1 轨道、片段块、时间刻度、播放头；点片段即选中并跳转，Ctrl+滚轮缩放 |

菜单：**工程（=PR「文件」）、编辑、图层、剪辑、序列项目、工具、窗口**
（序列项目里可切预览质量 1/4、1/2、全分辨率；工具里有「渲染当前帧到 PNG…」）

实现要点：

- 取帧一律在**后台线程**跑 `compose_frame`，UI 只投"最新请求"，4K 工程渲染十几秒也不会冻界面
- 面板都是 `QDockWidget`，「窗口」菜单自动生成显隐勾选项
- 不写 `Q_OBJECT`，用 lambda `connect`，省掉 moc 这一步
- 桌面版（x86_64）默认不编编辑器（构建机没有 Qt + obs-frontend-api），只保留插件本体

## 弱机策略：音频是主时钟，画面尽力而为

代理是"能不能跑"的解，这一层是"算力不够时怎么活下去"。照 Kdenlive/MLT 的思路：
**音频连续，视频丢帧**。

具体三条：

1. **tick 里绝不做解码。** 动画层每帧的参数在 tick 算好投给 worker 线程，
   tick 只负责收产出、传纹理。4K 一帧 6.6 秒也不会再把整个 OBS 视频线程（连带音频输出）卡住
   —— 1.2.0 之前正是这个原因导致「没画面也没声音」。
2. **落后就丢。** worker 解出帧时若播放位置已经比它晚 0.35 秒以上，这帧直接作废，
   画面停在上一次成功的那格。结果就是卡成 PPT，但声音一直往前走。
3. **解码限并发（3 路）。** 16 层 4K 同时解会把 CPU 吃干净，音频子进程抢不到时间片就断续。
   限住并发，宁可画面更卡，也让音频线程有饭吃。

音频侧还做了欠载保护：ring 空了就输出静音帧而不是直接 return（return 会被 OBS 当断流，
听起来就是"一会儿有一会儿没"）。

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

## 弱机优化（平板实测 0.86 fps → 13~14 fps）

真实 4K 工程（3840×2160、16 视频轨）在平板上原来只有 0.86 fps，根因和修法：

| 问题 | 原因 | 修法 |
|---|---|---|
| 每帧 fork 15 个 ffmpeg | 几何关键帧（位置/缩放/透明度）也走"逐帧抓帧"路径 | 只有变速/时间重映射才抓帧；几何动画改走流式解码 + 每帧重算矩阵 |
| 208 个 `<defunct>` 僵尸 | `waitpid(WNID)***` 只尝试一次，SIGKILL 还没落地就返回 | 改成循环回收（最多 180ms），子进程不再堆积 |
| 纹理上传 15×33MB/帧 | 按工程 4K 尺寸给每层建纹理 | 画布属性填 `1280x720`，解码/合成/上传全按 720p |
| 每层解码 60fps | `-re` 按原始帧率吐帧，OBS 连 1fps 都出不满 | `-vf fps=12` 帧率上限 + 解码子进程 `nice +10` 让路给音频 |
| PNG 静帧每帧重传 | `-loop 1` 持续吐同一张 | 拿到第一帧就 `set_paused(true)` |

配套的 OBS 全局设置：基础（画布）分辨率设成 1280×720，场景里把源放大到铺满即可；
软件渲染（OpenGL）+ 2160×1215 画布时，光最终全屏填充就要 ~150ms/帧，那是物理上限。

另有一条隐藏路径：`rscale < 1` 时会把 15 层先合成到小 FBO，再一次性放大贴到画布
（`gs_texrender`）。画布已按 720p 时用不到，留着给"对外要 4K、内部想 720p"的场景。

## 1.3.0 · 从只读变可编辑（保真写回 prproj）

编辑器不再只是看：能在时间轴上动东西，并且**真的存回 .prproj**。

### 能做的事
| 操作 | 手势 / 快捷键 |
|---|---|
| 整体平移片段 | 拖动片段中间 |
| 裁尾（改出点） | 拖动片段右边缘 |
| 裁头（改入点） | 拖动片段左边缘，源入点同步前跳 |
| 删除片段 | `Del`（片段留灰影，可撤销） |
| 波纹删除 | `Shift+Del`（同轨后续片段整体前移） |
| 撤销 / 重做 | `Ctrl+Z` / `Ctrl+Y` |
| 另存工程 | `Ctrl+Shift+S`，或「工程 → 另存工程为…」 |

### 写回为什么不会把工程弄坏
不是"解析成 DOM 再重新生成 XML"——那样 Premiere 的 ObjectID 交叉引用、属性顺序、未识别节点全会被重写，打不开的概率很高。

APOE 的做法是**字节级补丁**：

1. 解析时就记下 `<Start>` / `<End>` / `<InPoint>` 这几个文本在原始 XML 里的字节区间；
2. 改动只替换这几个字节，其余 1.4MB 原样不动；
3. 删除是在序列的 `<TrackItems>` 引用表里摘掉 `<TrackItem Index="n" ObjectRef="id"/>` 并把 Index 重排，片段节点本身留成孤儿（Premiere 对没被引用的片段节点是容忍的）；
4. 多个删除分阶段做——同一轨道删多个时偏移会互相打架，所以先套时间补丁，再逐个摘引用；
5. 工程原来是 gzip 就压回 gzip，是明文就写明文。

### 命令行验证（不用开 OBS）
```bash
# 把第 2 个片段整体右移 1.5s 并另存
prproj_render proj.prproj --shift 2 1.5 --save out.prproj
# 把第 4 个片段改成 3s→8s（源入点跟着走）
prproj_render proj.prproj --trim 4 3.0 8.0 --save out.prproj
# 删第 6 个片段，波纹前移
prproj_render proj.prproj --delete 6 --ripple --save out.prproj
```
实测《那些年》工程：改时间后 371.200s→372.700s，裁切后 V5 变 3.00→8.00s 入点 3.00，删除后 16 个片段变 15 个，写回的 XML 全部可重新解析。

### 还没做
- 图层的增删、转场、效果参数的关键帧编辑（只读展示）；
- 剪辑点吸附、多选、复制粘贴；
- 保存默认另存副本，暂不覆盖原工程。

## 1.4.0 · ONNX 推理进管线（抠像 / 滤镜，可用 GPU）

面板上点一下跑一帧只是验证；这一版把它接到**真的解码和渲染路径**上，并且能吃 GPU。

### 两个挂载点
| 阶段 | 在哪一步跑 | 适合 |
|---|---|---|
| 解码后 `Decode` | 每层解出来的 RGBA 帧，进合成之前 | 逐层处理（某几层要抠像/风格化） |
| 渲染时 `Render` | 该层帧在上传纹理之前（真正进合成那一刻） | 每层一份、渲染线程里跑，代价最低 |
| 两者 `Both` | 上面两处都跑 | 调试 / 双层模型叠加 |

### 两种输出玩法
- **mask（alpha）**：单通道输出当透明度，按「混回强度」写进 alpha 通道 → 抠像/去背景类模型（RVM、MODNet、BackgroundMatting 等）；
- **RGB 滤镜**：模型输出 3 通道时勾「RGB 输出」→ 超分、降噪、风格化直接换掉画面颜色。

### GPU
- Provider 可选 `自动 / CPU / CUDA / TensorRT / DirectML`；**自动**按 TensorRT → CUDA →（Windows）DirectML 顺序试，谁挂上算谁，全挂不上就老实回 CPU，不会崩也不会卡住渲染。
- 插件**不链接** onnxruntime：启动时按 `APOE_ORT_DLL` → `onnxruntime.dll` / `libonnxruntime.so` 的顺序现找库。没装 ORT 的机器照常启动，只是面板按钮变灰。
- 用 GPU 要换 onnxruntime 的 **GPU 版**：除了主库，还得有 `onnxruntime_providers_cuda.dll`（Windows）/ `libonnxruntime_providers_cuda.so`（Linux）跟对应 CUDA、cuDNN。缺了会自动跳过，日志里不会再刷一片红。

### 不拖慢预览的三道闸
1. **每 N 帧**跑一次，中间帧复用上次结果（默认 2）；
2. **长边上限**：先把帧缩到 512 再喂模型，输出再缩回原尺寸（默认 512）；
3. **连续 8 次推理失败自动停用**，不让一个坏模型把 OBS 拖死。

### 面板
`视图 → 停靠窗口 → ONNX 推理`：环境探测（版本 / 可用 provider）→ 选模型 → 选设备和线程 → 加载（显示输入输出名、形状、dtype、是否动态，以及实际挂上的 provider）→「管线里使用」组（阶段 / 每 N 帧 / 长边 / 混回强度 / alpha / RGB）→「应用并启用」→ 状态行（后端、已处理、跳过、最近耗时、均值、失败数，700ms 刷新）。

配置同时落盘，插件本体（不是 Qt 面板那侧）直接读同一份：`$APOE_ONNX_CFG` > `obs-studio/plugin_config/obs-prproj-source/onnx.ini`（Windows `%APPDATA%`）> `~/.config/...`。

### 部署与编译
```bash
# 只想要 CPU：把 onnxruntime 解压出的 lib 丢到系统库路径或设环境变量
export APOE_ORT_DLL=/opt/onnxruntime/lib/libonnxruntime.so
# 编译时只要头文件在，就启用 ONNX；没有头就编成 stub（GUI 仍在，按钮不可用）
third_party/onnxruntime/include/onnxruntime_cxx_api.h
```
Windows 把 `onnxruntime.dll` 放到 `obs64.exe` 同级即可；用 GPU 版时把 `onnxruntime_providers_*.dll` 一起放过去。

### 实测
云主机 Ubuntu 22.04 + ORT 1.22：`fake_matting.onnx`（1×3×64×96 → 1×1×64×96）单帧 0.17–0.30ms，mask 均值 0.6000 与 Python onnxruntime 完全一致；`id.onnx` 在 Auto/CUDA/TensorRT/DirectML 四种选择下都正确回退到 CPU 并出结果（本机无 GPU）。

## 1.5.0 · 效果插件：目录里的可执行文件就是效果

不再把效果写死在插件里：**指定一个目录，里面每个可执行文件都是一个效果插件**，链起来挂在解码/渲染两处。

### 协议只有三条
| 约定 | 说明 |
|---|---|
| `--apoe-probe` | 往 stdout 打一行 JSON 自报家门（`name` / `version` / `desc` / `params`），退出 0；不打也能用，名字取文件名 |
| 逐帧 | 从 stdin 读 `W*H*4` 字节 RGBA8，往 stdout 写同样长度的一帧，然后 flush |
| 尺寸 | 命令行 `--w --h --fps`，同时也在 `APOE_FX_W/H/FPS/FMT` 环境变量里；参数是 `APOE_PARAM_<key>` |

规矩：stdout 只放帧数据、日志一律走 stderr；管道要循环读满；一个进程一直跑，别每帧重启。

所以写效果不用碰 C++ ABI，bash / Python / C / Rust 都行，崩了也只死自己那个进程（链会自动重启，`stats.restarts` 里有计数）。仓库里 `examples/fx/` 有两个可直接用的例子（反色、灰度）。

### 目录
`$APOE_FX_DIR` > `<配置目录>/obs-studio/plugin_config/obs-prproj-source/fx`（Windows 在 `%APPDATA%` 下）。
面板里也能选目录、点扫描、勾选、上下移（顺序 = 链的顺序），阶段选 `关闭 / 解码后 / 渲染时 / 两者`。

### 为什么挂上去之后预览不跟着卡
`process()` 在渲染线程里只做两件事：把**当前帧原图**拷进 `in_buf`、把**上一次的结果**拷回 `rgba`，全程 memcpy，一根管道都不碰。真正跟插件进程来回的是内部工作线程：

- 画面滞后一帧（33ms）；
- 插件慢到 5fps 也无所谓，中间帧直接被覆盖（`stats.dropped` 计数），OBS 自己的出帧率不受影响；
- 插件崩了 → 读管道 EOF → 链停掉、`restarts++`，下一帧重建；连不上会 50ms 退避，不空转烧 CPU。

### 实测
云主机 Ubuntu 22.04，96×64 RGBA：`10-invert.py → 20-gray.py` 两级链，单帧 3.9–7.2ms（Python，纯逐像素）。输入 (10,20,30) 稳定输出 (237,237,237)：invert 得 (245,235,225)，灰度加权 `0.299R+0.587G+0.114B` 得 236.8 → 237。

## 1.6.0 · 效果数据全量透传给面板

沿 PR 那套：选中一个效果，右边就是它自己的全部参数和实时数据，不再是一个全局 `k=v` 输入框。

### 插件能声明的参数类型
```json
{"params":[
  {"key":"gain","label":"强度","type":"float","default":"1.0","min":0,"max":1,"step":0.05,"desc":"0=原样"},
  {"key":"hue","label":"色调","type":"enum","default":"warm","options":["warm","cool","green"]},
  {"key":"flip_v","label":"垂直翻转","type":"bool","default":"0"},
  {"key":"count","label":"次数","type":"int","default":"3","min":1,"max":9},
  {"key":"lut","label":"LUT 路径","type":"text","default":""}
]}
```
`type` 写错按 `text` 处理；`min==max` 表示不约束；`options` 缺了 `enum` 会自动降级成 `text`。另外还认 `vendor`（作者）。

### 面板怎么透
- 表格一行一个插件：勾选、名称、版本、说明、**运行（该级帧数 / 最近往返 ms / 均值，有错误标 ⚠）**、路径；
- 选中一行，下面「参数」页按 `type` 自动生成控件：`float`→双精度框（带 min/max/step）、`int`→整数框、`bool`→勾选框、`enum`→下拉、`text`→单行输入；`desc` 挂成 tooltip；
- 「探测数据」页把 `--apoe-probe` 的**原始 JSON 原文**整段显示 —— 插件想塞什么自定义字段都不用改 APOE，照样看得到；
- 参数改动只进内存并标脏，点「应用并启用」才落到 `fx.ini` 并重启链（参数是启动时注入进程的）。

### 每个插件各存各的参数
`fx.ini` 从 1.5.0 的扁平格式升级为分段：
```ini
stage=2
dir=/home/me/.config/obs-studio/plugin_config/obs-prproj-source/fx
fps=30
[plugin]
path=/.../10-invert.py
[plugin]
path=/.../20-gray.py
param.gain=0.5
```
老格式（`plugin=<路径>` + 全局 `param.*`）仍能读，全局参数会补给链里没有自己参数的插件，不用手改。

### 实测
三个示例插件（反色 0 参数 / 灰度 1 参数 float / 色调 4 参数 enum+float+bool+text）全部解析正确：

| 链路 | 像素推导（输入 10,20,30） |
|---|---|
| invert | 245,235,225 |
| → gray(gain=1) | 236.8 → **237** |
| → tint(warm, 0.35) | **243,217,196**（237+18×0.35 / 237-57×0.35 / 237-117×0.35） |

逐级耗时：invert 0.99ms、gray 2.93ms、tint 2.77ms（Python，96×64）。配置往返与老格式迁移都验证过。

## 1.7.0 · PR 式交互：效果拖拽 / 多选 / 链接音频

这一版不再只靠复选框点选，交互按 Premiere 的手法来。

### 拖效果
- **「效果插件」表可以直接拖**：按住一行拖出去，光标旁边会出现插件名的小标签（`FxTable::startDrag`，MIME `application/x-apoe-fx`）。
- 拖到两个地方都能挂上：
  - **「效果控件」面板** → 落到当前选中的片段（多选就一次挂到全部）；
  - **时间轴的某一格片段上** → 精确落到鼠标下的那一段（`TimelineView::dropEvent`，按 `(x-headW)/pps` 算时间、按行算轨道）。
- 载荷是纯文本 ini，人也能看懂，脚本能直接造：
  ```
  path=/path/to/20-gray.py
  name=灰度
  param.gain=0.5
  ```
- 「效果控件」里新开一个 **效果插件** 根节点，逐个列已挂的插件、它的每个参数和当前值；右键可以 **停用 / 启用**、**从这一段移除**、**从所有选中片段移除**。

### 时间轴多选
- 单击选中；**Ctrl/Cmd 点**加减选；**Shift 点**选中同一轨道上一段范围；**Esc** 清空。
- 选中的片段用亮色描边，一次能看到全部选中的。
- **Delete** 删除所有选中的片段（多选时自动不做波纹，避免逐个波纹互相挤走）；**Shift+Delete** 只有在单选时才做波纹删除。
- 菜单「剪辑」里也加了 **全选片段** 和 **删除片段**（走同一套多选逻辑）。

### 链接 / 解绑音频
- 时间轴点视频片段时，**时间区间对齐的音频会跟着选中**（判据：`|a.start-c.start| < 1/fps` 且 `|a.end-c.end| < 1/fps`）。
- 菜单「剪辑 → 链接 / 取消链接音频」是一个开关：关掉之后音频可以单独点、单独 Ctrl 多选，视频也不再连带动音频。

### 效果挂在哪一段：侧车文件
效果插件不是 Premiere 的概念，写进 prproj 会让 PR 打不开，所以放在工程旁边：

`<工程名>.prproj.apoe-fx.ini`

```ini
v=1
[clip]
key=OBJ-1234          # 有 ObjectID 用 ID，没有就 #序号
name=
[fx]
path=/.../20-gray.py
fxname=灰度
enabled=1
param.gain=0.35
```

打开工程时按 ObjectID 认回来（`load_clip_fx`），另存时跟着一起写（`save_clip_fx`）。往返实测：两个片段、一个按 `OBJ-1`、一个按 `#1` 兜底，中文插件名、bool、多参数全部无损。

## 1.7.1 · 首次在设备上编过（Termux aarch64）

1.7.0 的源码是**第一次真正过编译器**，一次补齐了从 1.4.0 起就存在、但因为没编过而没暴露的 GUI 问题：

| 文件 | 问题 | 修法 |
|---|---|---|
| `editor.cpp` | `startWorker` 之后多出一个 `}`，整个类被提前闭合（一堆"未声明标识符"的假错误） | 删掉多余的 `}` |
| `editor.cpp` | 左侧「效果面板」和右侧「效果插件」两个 dock 都叫 `fxDock` | 右侧改名 `fxpDock` |
| `editor.cpp` | 匿名单命名空间里调不到 `apoe::editor::load_clip_fx` | 加 `editor::` 限定 |
| `onnx_panel.cpp` | `QFormLayout` 没有 `addStretch` | 改用 `QSpacerItem` |
| `fx_panel.cpp` / `fx_param_widgets.cpp` | 对 `QString` 调 `setToolTip` | 参数描述改成独立变量，不再贴在字符串上 |
| `plugin-main.cpp` | 直接调 `obs_frontend_add_tools_menu_item`，宿主没导出时**整个插件 dlopen 失败**（平板 Termux 版就是） | 改 `dlsym` 运行时查找，找不到只少一个菜单项 |

最后一条是设备上真正卡住的地方：日志里 `dlopen failed: cannot locate symbol "obs_frontend_add_tools_menu_item"` → `Module ... not loaded` → 连 `prproj_timeline` 源都创建失败。改成运行时查找后，插件正常载入（libobs API 33），源也回来。

另外：不正常退出会在 `~/.config/obs-studio/.sentinel/` 留 `run_*` 目录，下次启动 OBS 会弹"安全模式"对话框并阻塞（日志停在 `Crash or unclean shutdown detected`）。排查时把这目录删掉即可。

## 1.7.2 · 编辑器窗口不再被"锁死"高度

现象：编辑器一开就顶到屏幕外，下面的时间轴、对话框按钮全看不到。改了几处 `setMinimumSize` 也只是好一点。

真因不是某个 widget 写死，而是**几个 dock 的 `minimumSizeHint()` 叠起来**把窗口最小高度顶到 **1438px**（`xprop WM_NORMAL_HINTS` 实测 `program specified minimum size: 1479 by 1438`，屏幕只有 2160×1215），窗口必然溢出：

| 位置 | 原来 | 现在 |
|---|---|---|
| 右侧「ONNX 推理」dock | `min=320x1185`（几个 GroupBox 叠加） | 内容进 `QScrollArea`，`minimumSizeHint()` 返回 `260x160` → **187** |
| 右侧「效果插件」dock | `min=446x523` | `minimumSizeHint()` 返回 `300x170` |
| 初始 `resize` | 高度压 `qMin(1000, …)` | 去掉上限，直接按屏幕 95% |
| 时间轴 dock | `setMinimumHeight(280)` | `240`（先压到 170，实测太矮抓不住片段，回调到 240） |
| 节目面板 | `setMinimumSize(480,270)` | `320x180` |
| `TimelineView::refreshSize` | 每次都 `setMinimumSize(sizeHint())` | 只 `resize`，不锁最小尺寸 |

结果：窗口最小高度 1438 → **846**，实际窗口 `1600x1154`，底边 1188 < 1215，完全在屏内。

## 1.7.3 · 修两个编辑逻辑：保存/重开不还原、拖片段画面跟着跳

| 现象 | 真因 | 修法 |
|---|---|---|
| 拖动片段 → Ctrl+S → 重开，位置回到原样 | 「另存」默认写 `<工程> - APOE.prproj`，成功后**不更新 `path_`**；用户再打开原工程当然看不到改动，OBS 源也一直读原文件 | 新增「保存工程」`Ctrl+S` = 写回当前工程（`saveAs(true, true)`），写完 `path_ = f` 并 `reload()`；「另存工程为…」`Ctrl+Shift+S` 保留 |
| 时间轴上把片段往前挪，画面内容"往前跳"，图还在原来的地方 | `commitTimeEdit` 里只要 `delta > 0` 就 `in_point += delta`，**整体平移被当成裁头** | 判 `sameLen`（时长没变）→ 整段平移，`in_point` 一律不动；只有真裁头（时长变了且起点右移）才推 `in_point` |
| 编辑器存了，OBS 源画面还是旧的 | 源 `do_load` 之后不再看工程文件 | `pr_tick` 每秒 `stat` 一次（`st_mtime*1e6 + size`），变了就 `do_load` 自动重载，日志打 `工程文件有变化，自动重载` |

真机验收（Termux aarch64 + OBS 33，工程《胡夏 - 那些年》）：

- 拖 V15 片段 `0.00→371.20s` 到 `45.00→416.20s`，Ctrl+S
- 对比保存前后的 `.prproj`：`#14 obj=292  45.000 → 416.200  in=3554.933`（`in` 一点没动），工程总长 `371.20 → 416.20`
- 关掉编辑器重开：V15 仍在 45s 起，时间轴线延长到 06:40+，标题无 `*`
- 保存瞬间源日志出现 `[prproj] 工程文件有变化，自动重载`，OBS 画面跟着更新

> 顺带：`APOE_AUTO_EDITOR=1` 环境变量可在启动 3 秒后自动弹编辑器，默认关闭，只在无人值守调试时用。

## 1.7.4 · 左「效果面板」能拖了（拖到效果控件 / 时间轴片段都行）

现象：从左侧「效果面板」往下拖，鼠标是禁止符，拖不动。

原因有两条，都是真的：

| 问题 | 说明 |
|---|---|
| 左面板是纯展示列表 | `fxList_` 就是个 `QListWidget`，没实现 `startDrag`，压根没有拖拽能力 |
| 「效果控件」默认看不见 | 它被 `tabifyDockWidget` 和「ONNX 推理」「效果插件」挤成一排 tab，默认露出的是「效果插件」，用户拖过去找不到落点 |
| 右「效果插件」永远是空表 | `doScan()` 不建目录，`~/.config/obs-studio/plugin_config/obs-prproj-source/fx` 不存在时表就是空的（看起来也像"拖不动"） |

改法：

- 新类 `FxLibList : QListWidget`，`startDrag` 拖出 `application/x-apoe-fxlib`，payload 是 `motion` / `opacity` / `timewarp`；灰色「尚未实现」的项不设 payload，拖不出去
- `TimelineView` 与「效果控件」的 eventFilter 都接受这个 mime；落到片段上会顺手选中该片段
- 语义按 PR 来：**运动 / 不透明度**是每段素材自带的组，拖进去 = 在效果控件里展开并定位那一组；**时间重映射**默认没有，拖进去才真的建一条 100% 线性映射曲线（`key(0)=in_point`、`key(dur)=in_point+dur`），随后出现在效果控件里
- 右侧改成 `splitDockWidget(ecDock_, onnxDock, Vertical)` + `tabify(onnx, fxp)`：**效果控件常驻在上**，ONNX/效果插件在下面做 tab
- `doScan()` 先 `QDir().mkpath(dir)`，目录不存在也建出来

真机验收（Termux aarch64 · OBS 33）：

| 拖拽 | 结果 |
|---|---|
| 左「运动」→ 时间轴 V13 片段 | 片段被选中，状态栏「「运动」已在片段 13 的效果控件里（内置组）」 |
| 左「运动」→ 右上「效果控件」 | 效果控件展开该片段的运动组（位置/缩放/宽度/旋转/锚点/不透明度） |
| 左「时间重映射」→ V13 片段 | 状态栏「「时间重映射」已启用（100% 线性映射）：片段 13」，效果控件出现该组 |

> 「效果插件」表要有内容，得往 `~/.config/obs-studio/plugin_config/obs-prproj-source/fx/` 里放可执行文件（`fx::scan_dir` 扫的是可执行文件，不是脚本名列表）。

## 1.7.5 · 效果控件变「图表式」：关键帧导航器 + 自动记录器

现象：效果控件只有一堆可编辑数字，没法像 PR 那样打关键帧、跳关键帧。

改法（对齐 PR 的实际交互：PR 的关键帧导航 ◀ ◆ ▶ 就长在效果控件的顶部，不是每行一个）：

| 元件 | 位置 | 作用 |
|---|---|---|
| `● 自动记录` | 效果控件工具行最左 | 打开后红点亮起，**改任何参数值都会在当前时间自动落一个关键帧** |
| `◀` `◇/◆` `▶` | 工具行中间三键 | 上一个关键帧 / 在当前时间添加·删除关键帧 / 下一个关键帧 |
| 第 3 列「关键帧」 | 每行参数右侧 | `◆ N` = 该参数有 N 个关键帧，`—` = 静态值 |

使用顺序：**先点一行参数（位置/缩放/旋转…），再按顶部三键** —— 状态栏会提示这条约束。

内部实现：

- `animPtr(key)` 把 `pos/anchor/scale/scale_w/rotation/opacity/timewarp` 映射到 `Clip::anim_*` / `time_map`
- `currentValue()` 用 `pr::state_at(c, pos_)` 取当前插值，`timewarp` 走 `pr::source_time_at`
- `upsertKey()` 同一时间（1e-3 内）算同一点，插入后按 `t` 排序；`keyStep()` 找相邻 key 后 `seek(c.start + t)`
- `keyToggle()` 有就打掉、没有就用当前值补一个；`onParamEdited()` 正则抽数字，`anim` 非空或自动记录开 → 落关键帧，否则写静态值
- 刷新表格时用 `filling_` + `blockSignals` 防回灌，并在重建后把之前选中的参数行选回去，三键可以连续按
- 快捷键：`Ctrl+Alt+K` 添加/删除、`Ctrl+Alt+,` 上一个、`Ctrl+Alt+.` 下一个（平板输入法层有时会吞合成点击，这三个键是兜底通道）

真机验收（Termux aarch64 · OBS 33 · 胡夏-那些年.prproj）：

| 操作 | 结果 |
|---|---|
| 点「位置」行 → 按 ◆ | 状态栏记录 `keyToggle idx=12 key=pos`，关键帧列 `◆ 1` → `—`（该片段原本自带 1 个 pos 关键帧，被正确打掉） |
| 再按 ◆ | `—` → `◆ 1`，位置回到 0.500, 0.500 并落点 |
| 点 `● 自动记录` | 按钮变红（选中态），开启自动落点 |
| 点 `◀` | 日志 `三键按下 dir=-1 key=pos sel=12`，播放头按最近关键帧跳转 |

> 当前关键帧只在编辑器内存里生效，**不回写 `.prproj` 的 Motion 参数**（保存只写 start/end/in_point + 侧车效果）。
