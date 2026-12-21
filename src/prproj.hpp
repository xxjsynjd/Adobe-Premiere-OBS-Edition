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

// ───────────────────────── 关键帧 ─────────────────────────
// 一个关键帧：t 是**片段内相对时间**（秒），v/v2 是值（标量只用 v，点参数用 v+v2）。
// hold=true 表示该关键帧到下一个关键帧之间保持不动（PR 的"定格"插值）。
struct Key {
    double t = 0;
    double v = 0, v2 = 0;
    bool hold = false;
};

// 一条参数曲线：key 按 t 升序；空 = 没有关键帧，用静态值
struct Anim {
    std::vector<Key> keys;

    bool empty() const { return keys.empty(); }
    size_t size() const { return keys.size(); }
    // 标量插值；空曲线返回 dflt
    double scalar(double rel_t, double dflt) const;
    // 点 / 成对分量插值
    void pair(double rel_t, double &a, double &b, double da, double db) const;
};

// 某个时刻的合成状态（Motion + Opacity 求值结果）
struct ClipState {
    double pos_x = 0.5, pos_y = 0.5;
    double scale = 100.0, scale_w = 100.0;
    double rotation = 0.0;
    double anchor_x = 0.5, anchor_y = 0.5;
    double opacity = 100.0;
};

struct Clip {
    int track = 0;          // 0 = V1 = 最底层
    double start = 0;       // 时间轴上的出现区间（秒）
    double end = 0;
    double in_point = 0;    // 从素材第几秒开始取

    std::string raw_path;   // 工程里记的原始路径（通常是 Windows 路径）
    std::string local_path; // 映射到本机后能打开的文件

    int source_w = 0, source_h = 0;

    // Motion（静态值 = 没有关键帧时的兜底）
    double pos_x = 0.5, pos_y = 0.5;
    double scale = 100.0, scale_w = 100.0;
    bool uniform = true;
    double rotation = 0.0;
    double anchor_x = 0.5, anchor_y = 0.5;
    double opacity = 100.0;

    // 关键帧曲线（非空即接管对应静态值）
    Anim anim_pos, anim_scale, anim_scale_w, anim_rotation, anim_anchor, anim_opacity;

    // 时间重映射：key.t = 片段内相对时间，key.v = 该时刻要取的**素材内时间**（秒）
    Anim time_map;
    double speed = 100.0;   // PR 的 Speed（百分比），无 time_map 时生效

    bool is_text = false;
    bool is_still = false;
    bool has_audio = false;

    double duration() const { return end > start ? end - start : 0.0; }
    std::string name() const { return base_name(local_path.empty() ? raw_path : local_path); }
    bool usable() const { return is_text || !local_path.empty(); }

    bool has_time_remap() const { return time_map.size() >= 1; }
    bool has_speed() const { return speed > 100.01 || speed < 99.99; }
    // 有任何逐帧变化的参数？（决定用流式解码还是逐帧抓取）
    // 注意：只有 1 个关键帧等于静态值，不算动画
    bool animated() const {
        auto multi = [](const Anim &a) { return a.size() >= 2; };
        return multi(anim_pos) || multi(anim_scale) || multi(anim_scale_w) || multi(anim_rotation) ||
               multi(anim_anchor) || multi(anim_opacity) || time_map.size() >= 2 || has_speed();
    }
    int keyframe_count() const {
        auto multi = [](const Anim &a) { return a.size() >= 2 ? (int)a.size() : 0; };
        return multi(anim_pos) + multi(anim_scale) + multi(anim_scale_w) + multi(anim_rotation) +
               multi(anim_anchor) + multi(anim_opacity) + multi(time_map);
    }

    static std::string base_name(const std::string &p);
};

// 求 t（时间轴绝对秒）时刻的 Motion/Opacity
ClipState state_at(const Clip &c, double t);

// 求 t（时间轴绝对秒）时刻应该取素材的哪一秒（含时间重映射 / 变速）
double source_time_at(const Clip &c, double t);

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
    // 代理剪辑目录：解码时优先用这里的同名文件（空 = 关闭）
    std::string proxy_dir;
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
