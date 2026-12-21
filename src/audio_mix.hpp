// audio_mix.hpp —— 把时间轴的音频轨翻译成一条 ffmpeg 混音命令
//
// 和 APPE 的 pr_render.py 音频段一一对应：每条音频片段各自 atrim（入点/时长）
// → adelay（对齐时间轴起点）→ amix（输入数 = 真实参与片段数，normalize=0 保持原响度）。
#pragma once

#include "prproj.hpp"

#include <string>

namespace pr {

struct AudioMixOpts {
    double trim_in = 0.0;
    double trim_out = -1.0;  // <0 表示到结尾
    int sample_rate = 48000;
};

// 生成 ffmpeg 命令行（不执行）
std::string build_audio_command(const Timeline &tl, const AudioMixOpts &opt, const std::string &out_path,
                                int *out_clip_count = nullptr);

}  // namespace pr
