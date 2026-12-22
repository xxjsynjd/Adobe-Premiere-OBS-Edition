#include "onnx_stage.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace apoe {
namespace onnx {

const char *stage_name(Stage s) {
    switch (s) {
        case Stage::Decode: return "解码后";
        case Stage::Render: return "渲染时";
        case Stage::Both: return "解码后 + 渲染时";
        default: return "关闭";
    }
}

Stage stage_from_int(int v) {
    switch (v) {
        case 1: return Stage::Decode;
        case 2: return Stage::Render;
        case 3: return Stage::Both;
        default: return Stage::Off;
    }
}

struct Runtime::Impl {
    mutable std::mutex mu;      // 保护 cfg_/sess_/计数
    std::mutex run_mu;          // 串行化 ORT Run（GPU 上并发没好处）
    Cfg cfg_;
    Session sess_;
    bool ready = false;
    std::string last_err;
    int consec_err = 0;
    uint64_t tick = 0;
    Stats st;

    // 复用缓冲，避免每帧 malloc
    std::vector<float> rgb_planar;
    std::vector<float> out_buf;
    std::vector<uint8_t> small;   // 缩放后的 RGBA
};

Runtime::Runtime() : impl_(new Impl) {}

Runtime &Runtime::get() {
    static Runtime inst;   // C++11 起静态局部构造是线程安全的
    return inst;
}

bool Runtime::configure(const Cfg &cfg, std::string &err) {
    auto *im = impl_;
    if (!im)
        return false;
    {
        std::lock_guard<std::mutex> lk(im->mu);
        im->cfg_ = cfg;
        im->consec_err = 0;
        im->tick = 0;
        im->st = Stats();
    }
    if (cfg.stage == Stage::Off || cfg.model_path.empty()) {
        std::lock_guard<std::mutex> lk(im->run_mu);
        im->sess_.unload();
        std::lock_guard<std::mutex> lk2(im->mu);
        im->ready = false;
        return true;
    }

    Options o;
    o.model_path = cfg.model_path;
    o.provider = cfg.provider;
    o.device_id = cfg.device_id;
    o.threads = cfg.threads;
    o.verbose = true;

    {
        std::lock_guard<std::mutex> lk(im->run_mu);
        std::string e;
        if (!im->sess_.load(o, e)) {
            std::lock_guard<std::mutex> lk2(im->mu);
            im->ready = false;
            im->last_err = e;
            err = e;
            return false;
        }
    }
    std::lock_guard<std::mutex> lk(im->mu);
    im->ready = true;
    im->last_err.clear();
    im->st.provider = im->sess_.info().provider_used;
    return true;
}

void Runtime::shutdown() {
    auto *im = impl_;
    if (!im)
        return;
    std::lock_guard<std::mutex> lk(im->run_mu);
    im->sess_.unload();
    std::lock_guard<std::mutex> lk2(im->mu);
    im->ready = false;
}

bool Runtime::active() const {
    auto *im = impl_;
    if (!im)
        return false;
    std::lock_guard<std::mutex> lk(im->mu);
    return im->ready && im->cfg_.stage != Stage::Off;
}

bool Runtime::ready() const {
    auto *im = impl_;
    if (!im)
        return false;
    std::lock_guard<std::mutex> lk(im->mu);
    return im->ready;
}

bool Runtime::active_for(Stage s) const {
    auto *im = impl_;
    if (!im)
        return false;
    std::lock_guard<std::mutex> lk(im->mu);
    if (!im->ready)
        return false;
    switch (im->cfg_.stage) {
        case Stage::Decode: return s == Stage::Decode;
        case Stage::Render: return s == Stage::Render;
        case Stage::Both: return s == Stage::Decode || s == Stage::Render;
        default: return false;
    }
}

Cfg Runtime::cfg() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->cfg_;
}

Stats Runtime::stats() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stats s = impl_->st;
    if (impl_->sess_.runs())
        s.avg_ms = impl_->sess_.avg_ms();
    return s;
}

// RGBA → RGB planar float（按 max_side 缩小）
static void to_planar(const uint8_t *rgba, int w, int h, int max_side, std::vector<float> &planar,
                      int &sw, int &sh) {
    sw = w;
    sh = h;
    if (max_side > 0 && (w > max_side || h > max_side)) {
        double k = (double)max_side / (double)std::max(w, h);
        sw = std::max(2, (int)std::lround(w * k));
        sh = std::max(2, (int)std::lround(h * k));
    }
    planar.assign((size_t)3 * sw * sh, 0.f);
    for (int y = 0; y < sh; ++y) {
        int sy = (int)((double)y * h / sh);
        if (sy >= h) sy = h - 1;
        const uint8_t *row = rgba + (size_t)sy * w * 4;
        for (int x = 0; x < sw; ++x) {
            int sx = (int)((double)x * w / sw);
            if (sx >= w) sx = w - 1;
            const uint8_t *px = row + (size_t)sx * 4;
            size_t di = (size_t)y * sw + x;
            planar[di] = px[0] / 255.f;
            planar[(size_t)sw * sh + di] = px[1] / 255.f;
            planar[(size_t)2 * sw * sh + di] = px[2] / 255.f;
        }
    }
}

bool Runtime::process(uint8_t *rgba, int w, int h, Stage at, std::string *err) {
    auto *im = impl_;
    if (!im || !rgba || w <= 0 || h <= 0)
        return false;

    Cfg c;
    bool rdy = false;
    {
        std::lock_guard<std::mutex> lk(im->mu);
        if (!im->ready)
            return false;
        c = im->cfg_;
        rdy = true;
        // 阶段不匹配直接走
        bool want = (c.stage == Stage::Both) || (c.stage == (at == Stage::Decode ? Stage::Decode : Stage::Render));
        if (!want)
            return false;
        // 每 N 帧跑一次
        uint64_t t = im->tick++;
        if (c.every_n > 1 && (t % (uint64_t)c.every_n) != 0) {
            ++im->st.frames_skipped;
            return false;
        }
        ++im->st.frames_seen;
    }
    if (!rdy)
        return false;

    int sw = w, sh = h;
    to_planar(rgba, w, h, c.max_side, im->rgb_planar, sw, sh);

    auto t0 = std::chrono::steady_clock::now();
    std::string e;
    bool ok = false;
    int ch_out = 1;
    {
        std::lock_guard<std::mutex> lk(im->run_mu);
        // 模型出 3 通道 → 当滤镜；否则当 mask
        if (im->sess_.output_is_rgb() && c.rgb_filter) {
            ok = im->sess_.infer_rgb(im->rgb_planar.data(), sw, sh, im->out_buf, e);
            ch_out = 3;
        } else {
            ok = im->sess_.infer_mask(im->rgb_planar.data(), sw, sh, im->out_buf, e);
            ch_out = 1;
        }
    }

    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    if (!ok) {
        std::lock_guard<std::mutex> lk(im->mu);
        ++im->st.errors;
        im->st.last_error = e;
        // 连续失败就别再拖累播放（比如模型不匹配、显存炸了）
        if (++im->consec_err >= 8) {
            im->ready = false;
            im->last_err = e;
        }
        if (err)
            *err = e;
        return false;
    }

    // 混回 RGBA（按 strength），out_buf 已经是 w×h
    const float s = c.strength < 0.f ? 0.f : (c.strength > 1.f ? 1.f : c.strength);
    const size_t n = (size_t)w * h;
    if (ch_out >= 3) {
        const float *R = im->out_buf.data();
        const float *G = R + n;
        const float *B = G + n;
        for (size_t i = 0; i < n; ++i) {
            uint8_t *px = rgba + i * 4;
            auto mix = [&](int v, float f) {
                float nv = (1.f - s) * (v / 255.f) + s * f;
                return (uint8_t)std::lround(std::min(1.f, std::max(0.f, nv)) * 255.f);
            };
            px[0] = mix(px[0], R[i]);
            px[1] = mix(px[1], G[i]);
            px[2] = mix(px[2], B[i]);
        }
    } else if (c.alpha_mask) {
        const float *M = im->out_buf.data();
        for (size_t i = 0; i < n; ++i) {
            uint8_t *px = rgba + i * 4;
            float a = M[i] * s + (1.f - s) * (px[3] / 255.f);
            px[3] = (uint8_t)std::lround(std::min(1.f, std::max(0.f, a)) * 255.f);
        }
    }

    {
        std::lock_guard<std::mutex> lk(im->mu);
        ++im->st.frames_done;
        im->st.last_ms = ms;
        im->consec_err = 0;
    }
    return true;
}

}  // namespace onnx
}  // namespace apoe
