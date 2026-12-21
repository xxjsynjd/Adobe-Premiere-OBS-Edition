// prproj.hpp —— .prproj（PremiereData 对象图）→ 可播放时间轴模型
//
// 这是 APPE 那个 Python 导出器（pr_timeline.py）的 C++ 移植：
// 同样的两代 schema 兼容、同样的 tick 换算、同样的 Motion/Opacity 取值规则，
// 目的不是"再导一次片"，而是给 OBS 源插件提供**能实时合成**的时间轴。
//
// 单位约定：
//   * 时间一律用秒（double），工程里的 tick 除以 254016000000
//   * position/anchor 是归一化坐标（0..1），默认 0.5:0.5 = 画布/图像中心
//   * scale 是百分数（100 = 原始大小）
#pragma once

#include <string>
#include <vector>

namespace pr {

constexpr double TICKS = 254016000000.0;

struct Clip {
    int track = 0;          // 0 = V1 = 最底层
    double start = 0;       // 时间轴上的出现区间（秒）
    double end = 0;
    double in_point = 0;    // 从素材第几秒开始取

    std::string raw_path;   // 工程里记的原始路径（通常是 Windows 路径）
    std::string local_path; // 映射到本机后能打开的文件

    int source_w = 0, source_h = 0;

    // Motion
    double pos_x = 0.5, pos_y = 0.5;
    double scale = 100.0, scale_w = 100.0;
    bool uniform = true;
    double rotation = 0.0;
    double anchor_x = 0.5, anchor_y = 0.5;
    double opacity = 100.0;

    bool is_text = false;
    bool is_still = false;
    bool has_audio = false;

    double duration() const { return end > start ? end - start : 0.0; }
    std::string name() const { return base_name(local_path.empty() ? raw_path : local_path); }
    bool usable() const { return is_text || !local_path.empty(); }

    static std::string base_name(const std::string &p);
};

struct AudioClip {
    int track = 0;          // 0 = A1
    double start = 0, end = 0, in_point = 0;
    std::string raw_path, local_path;
    bool muted = false;

    double duration() const { return end > start ? end - start : 0.0; }
    std::string name() const { return Clip::base_name(local_path.empty() ? raw_path : local_path); }
};

struct Timeline {
    int width = 1920, height = 1080;
    double fps = 30.0;
    double duration = 0.0;
    std::vector<Clip> clips;
    std::vector<AudioClip> audio_clips;
    std::vector<std::string> warnings;

    int text_count() const {
        int n = 0;
        for (const auto &c : clips)
            if (c.is_text)
                ++n;
        return n;
    }
    int audio_track_count() const;
};

struct Options {
    // 素材根目录：工程里的 Windows 路径会被剥离成 basename 后到这里找
    std::string media_root;
    // 显式映射：basename（小写）→ 本机绝对路径
    std::vector<std::pair<std::string, std::string>> media_map;
    // 遇到找不到的素材是否继续（默认继续，记 warning）
    bool tolerant = true;
    bool verbose = false;
};

// 解析工程；失败返回 false 并填 err。project_dir 自动取 path 所在目录。
bool parse_project(const std::string &path, const Options &opt, Timeline &out, std::string &err);

// 把工程里的原始路径映射到本机可打开文件（找不到返回空）
std::string resolve_media(const std::string &raw_path, const std::string &project_dir, const Options &opt);

// 是否静帧扩展名
bool is_image_ext(const std::string &path);

}  // namespace pr
