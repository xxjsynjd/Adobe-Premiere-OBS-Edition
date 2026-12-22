#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// ONNX 逐帧处理（面向电脑：Windows / Linux x86_64）
//
// 把 onnx_session 从"面板里点一下跑一帧"升级成管线里真跑：
//   解码后（Decode）：解码线程拿到帧、上传纹理之前处理。
//                    适合降噪 / 超分这类"改像素"的模型（infer_rgb）。
//   渲染时（Render）：render 线程上传纹理之前处理。
//                    适适合抠像（infer_mask → 写进 A 通道）。
//
// 两条路都不走 UI 线程，ONNX 会话加锁串行——GPU EP 上并发跑同一个 session
// 收益是负的（显存抖动比并行收益大）。
//
// 一个硬约束：这里绝不阻塞渲染。宁可这一帧跳过，也不能让 OBS 掉到 5fps。
// 所以每 N 帧跑一次、推理分辨率有上限、失败连续若干次就自动停用。
// ─────────────────────────────────────────────────────────────────────────────

#include "onnx_session.hpp"

#include <cstdint>
#include <string>

namespace apoe {
namespace onnx {

enum class Stage {
    Off = 0,
    Decode = 1,  // 解码后
    Render = 2,  // 渲染时
    Both = 3,    // 两处都跑
};

const char *stage_name(Stage s);
Stage stage_from_int(int v);

struct Cfg {
    Stage stage = Stage::Off;
    std::string model_path;
    Provider provider = Provider::Auto;
    int device_id = 0;
    int threads = 0;
    int every_n = 2;         // 每 N 帧推理一次（1 = 每帧）
    int max_side = 640;      // 推理前把长边压到这个尺寸（0 = 不压）
    float strength = 1.0f;   // 结果混回原图的强度 0..1
    bool alpha_mask = true;  // 模型出单通道 mask 时：写进 A 通道（抠像）
    bool rgb_filter = false; // 模型出 3 通道时：替换 RGB（降噪/超分）
};

struct Stats {
    uint64_t frames_seen = 0;
    uint64_t frames_done = 0;
    uint64_t frames_skipped = 0;
    uint64_t errors = 0;
    double last_ms = 0;
    double avg_ms = 0;
    std::string last_error;
    std::string provider;
};

// 全局单例（解码线程 / 渲染线程共用一份会话）
class Runtime {
public:
    static Runtime &get();

    // 按配置加载（或关闭）。返回 true 表示已就绪。
    bool configure(const Cfg &cfg, std::string &err);

    // 关掉并释放会话
    void shutdown();

    bool active() const;
    bool active_for(Stage s) const;
    Cfg cfg() const;
    Stats stats() const;

    // 就地处理一帧 RGBA（w×h，stride = w*4）。
    // 返回 true 表示像素被改过。绝不抛异常、绝不长时间阻塞。
    bool process(uint8_t *rgba, int w, int h, Stage at, std::string *err = nullptr);

    // 只查能不能用（不加载）
    bool ready() const;

private:
    Runtime();
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;

    struct Impl;
    Impl *impl_ = nullptr;
};

}  // namespace onnx
}  // namespace apoe
