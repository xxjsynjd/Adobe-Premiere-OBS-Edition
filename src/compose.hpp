// compose.hpp —— CPU 合成器（CLI 校验 + 缩略图 + 无 GPU 环境兜底）
//
// 几何规则照抄 APPE 的 pr_render.placement：position 是"锚点落在画布上的归一化位置"，
// 旋转时先算包围盒再反推左上角。差别只有一处修正：
//   原 Python 版把"旋转后的包围盒"当成了 scale 的目标尺寸，旋转片段会被放大两次；
//   这里 scale 到旋转前的尺寸，包围盒交给 rotate 滤镜自己长出来。
#pragma once

#include "prproj.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace pr {

struct Placement {
    int scale_w = 0, scale_h = 0;  // 旋转前的目标尺寸
    int box_w = 0, box_h = 0;      // 旋转后的包围盒（无旋转时等于上面两个）
    int ox = 0, oy = 0;            // 包围盒左上角在画布上的坐标
};

// 用"某一时刻的求值结果"算落位（关键帧动画走这个）
Placement placement_of(const Clip &c, const ClipState &st, int canvas_w, int canvas_h, int proj_w,
                       int proj_h);

// 用片段起始时刻的状态算落位（静态片段 / 列表输出）
Placement placement_of(const Clip &c, int canvas_w, int canvas_h, int proj_w, int proj_h);

struct ComposeOpts {
    int canvas_w = 0, canvas_h = 0;  // 0 = 用工程画布
    std::string proxy_dir;           // 代理剪辑目录（空 = 关闭），命中的层改用代理文件解码
    bool verbose = false;
};

// 代理剪辑：proxy_dir 里若有同名（或同主名换扩展名）的文件，就用它解码
// 只影响视频解码，音频仍读原素材，保证音质与时长一致
std::string media_for(const Clip &c, const std::string &proxy_dir);

// 在时间 t 合成一帧（RGBA，canvas 大小）；out 会被 resize
bool compose_frame(const Timeline &tl, double t, const ComposeOpts &opt, std::vector<uint8_t> &out,
                   std::string &err);

// 列出参与 t 时刻的片段（调试用）
std::vector<const Clip *> clips_at(const Timeline &tl, double t);

}  // namespace pr
