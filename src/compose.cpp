// compose.cpp
#include "compose.hpp"
#include "decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace pr {

static int even_floor(double v) {
    int n = (int)lround(v);
    n -= n % 2;
    return std::max(2, n);
}

Placement placement_of(const Clip &c, int canvas_w, int canvas_h, int proj_w, int proj_h) {
    Placement p;
    double ratio_x = proj_w > 0 ? (double)canvas_w / proj_w : 1.0;
    double ratio_y = proj_h > 0 ? (double)canvas_h / proj_h : 1.0;

    double src_w = c.source_w > 0 ? c.source_w : canvas_w;
    double src_h = c.source_h > 0 ? c.source_h : canvas_h;

    double scale_x = c.uniform ? c.scale : c.scale_w;
    double w = src_w * (scale_x / 100.0) * ratio_x;
    double h = src_h * (c.scale / 100.0) * ratio_y;

    double cx = c.pos_x * canvas_w;
    double cy = c.pos_y * canvas_h;

    double rw = w, rh = h, ox = 0, oy = 0;
    if (std::fabs(c.rotation) > 1e-6) {
        double a = c.rotation * M_PI / 180.0;
        rw = std::fabs(w * std::cos(a)) + std::fabs(h * std::sin(a));
        rh = std::fabs(w * std::sin(a)) + std::fabs(h * std::cos(a));
        double dx0 = (c.anchor_x - 0.5) * w;
        double dy0 = (c.anchor_y - 0.5) * h;
        double dx = dx0 * std::cos(a) - dy0 * std::sin(a);
        double dy = dx0 * std::sin(a) + dy0 * std::cos(a);
        ox = cx - (rw / 2.0 + dx);
        oy = cy - (rh / 2.0 + dy);
    } else {
        ox = cx - c.anchor_x * w;
        oy = cy - c.anchor_y * h;
    }

    p.scale_w = even_floor(w);
    p.scale_h = even_floor(h);
    p.box_w = even_floor(rw);
    p.box_h = even_floor(rh);
    p.ox = (int)lround(ox);
    p.oy = (int)lround(oy);
    return p;
}

std::vector<const Clip *> clips_at(const Timeline &tl, double t) {
    std::vector<const Clip *> v;
    for (const auto &c : tl.clips)
        if (t >= c.start && t < c.end && c.usable())
            v.push_back(&c);
    // 轨道号小的在下，大的在上
    std::stable_sort(v.begin(), v.end(), [](const Clip *a, const Clip *b) { return a->track < b->track; });
    return v;
}

static inline void blend_px(uint8_t *dst, const uint8_t *src) {
    unsigned sa = src[3];
    if (sa == 255) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 255;
        return;
    }
    if (sa == 0)
        return;
    unsigned da = dst[3];
    unsigned out_a = sa + da * (255 - sa) / 255;
    if (out_a == 0) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    for (int i = 0; i < 3; ++i) {
        unsigned sc = src[i] * sa / 255;
        unsigned dc = dst[i] * da / 255;
        unsigned v = (sc * 255 + dc * (255 - sa) * 255 / std::max(1u, out_a)) / 255;
        dst[i] = (uint8_t)std::min(255u, v);
    }
    dst[3] = (uint8_t)std::min(255u, out_a);
}

bool compose_frame(const Timeline &tl, double t, const ComposeOpts &opt, std::vector<uint8_t> &out,
                   std::string &err) {
    int cw = opt.canvas_w > 0 ? opt.canvas_w : tl.width;
    int ch = opt.canvas_h > 0 ? opt.canvas_h : tl.height;
    cw -= cw % 2;
    ch -= ch % 2;
    out.assign((size_t)cw * ch * 4, 0);
    // 不透明黑底
    for (size_t i = 0; i < out.size(); i += 4) {
        out[i + 0] = 0;
        out[i + 1] = 0;
        out[i + 2] = 0;
        out[i + 3] = 255;
    }

    std::vector<const Clip *> layers = clips_at(tl, t);
    if (layers.empty()) {
        err = "该时刻没有任何片段";
        return false;
    }

    int drawn = 0;
    for (const Clip *c : layers) {
        Placement pl = placement_of(*c, cw, ch, tl.width, tl.height);
        LayerOpts lo;
        lo.file = c->local_path;
        lo.in_sec = c->in_point + (t - c->start);
        lo.dur_sec = 0.03;
        lo.out_w = pl.scale_w;
        lo.out_h = pl.scale_h;
        lo.box_w = pl.box_w;
        lo.box_h = pl.box_h;
        lo.rotation = c->rotation;
        lo.opacity = c->opacity;
        lo.still = c->is_still;
        lo.fps = tl.fps;

        Frame f;
        std::string ferr;
        if (!grab_frame(lo, f, ferr)) {
            if (opt.verbose)
                fprintf(stderr, "  [跳过] V%d %s: %s\n", c->track + 1, c->name().c_str(), ferr.c_str());
            continue;
        }
        // 贴图（按包围盒左上角，裁剪越界）
        for (int y = 0; y < f.h; ++y) {
            int dy = pl.oy + y;
            if (dy < 0 || dy >= ch)
                continue;
            for (int x = 0; x < f.w; ++x) {
                int dx = pl.ox + x;
                if (dx < 0 || dx >= cw)
                    continue;
                blend_px(&out[((size_t)dy * cw + dx) * 4], &f.rgba[((size_t)y * f.w + x) * 4]);
            }
        }
        ++drawn;
    }
    if (drawn == 0) {
        err = "所有片段都没取到帧";
        return false;
    }
    return true;
}

}  // namespace pr
