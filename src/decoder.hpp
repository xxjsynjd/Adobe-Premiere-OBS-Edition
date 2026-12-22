// decoder.hpp —— 单个时间轴片段的解码器（ffmpeg 子进程，不链接 libav）
//
// 为什么开子进程而不是链接 libavformat：和 APPE 的 Python 版、以及希沃播放器插件
// 保持同一条路线 —— 构建只需要 g++ + zlib，运行时用系统/自带的 ffmpeg。
//
// 两种工作模式：
//   * realtime  —— -re 按墙钟速率吐帧，配合播放时钟做"最新一帧就是当前画面"
//   * offline   —— -ss + -frames:v 1 抓某一时刻的单帧（CLI 校验 / 缩略图用）
//
// 缩放、旋转、透明度的换算全在 ffmpeg 的 -vf 里做（GPU 那边只负责定位叠层），
// 输出统一是 RGBA 的 rawvideo，插件直接当纹理上传。
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pr {

struct Frame {
    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    uint64_t seq = 0;
};

struct LayerOpts {
    std::string file;
    double in_sec = 0;    // 素材内入点
    double dur_sec = 0;   // 需要多少秒
    int out_w = 0, out_h = 0;   // 缩放后、旋转前的目标尺寸
    int box_w = 0, box_h = 0;   // 旋转后的包围盒 = 最终输出尺寸（读帧靠它对齐）
    double rotation = 0;
    double opacity = 100;
    bool still = false;   // 静帧（-loop 1）
    double fps = 30;
    double fps_cap = 0;   // >0：解码/输出帧率上限（弱机降负载用，0 = 不限制）
};

std::string build_layer_argv_shell(const LayerOpts &o, bool realtime);

class LayerDecoder {
public:
    LayerDecoder() = default;
    ~LayerDecoder();
    LayerDecoder(const LayerDecoder &) = delete;
    LayerDecoder &operator=(const LayerDecoder &) = delete;

    bool start(const LayerOpts &o, bool realtime);
    void stop();

    bool is_open() const { return open_.load(); }
    int width() const { return w_; }
    int height() const { return h_; }
    const std::string &error() const { return err_; }
    const std::string &cmdline() const { return cmd_; }

    // 取比 last_seq 更新的帧（不阻塞）；返回 true 表示有新帧写入 out
    bool poll(uint64_t &last_seq, Frame &out);
    void set_paused(bool p) { paused_.store(p); }

private:
    void loop();

    pid_t pid_ = -1;
    int fd_ = -1;
    std::thread th_;
    std::atomic<bool> open_{false}, stop_{false}, paused_{false};
    std::mutex mx_;
    Frame latest_;
    uint64_t seq_ = 0;
    int w_ = 0, h_ = 0;
    std::string err_, cmd_;
};

// 离线抓单帧（供 CLI 与冒烟测试）
bool grab_frame(const LayerOpts &o, Frame &out, std::string &err);

// PNG 编码（RGB/RGBA 均可，zlib 压缩）
bool write_png(const std::string &path, const uint8_t *rgba, int w, int h, bool bgra = false);

}  // namespace pr
