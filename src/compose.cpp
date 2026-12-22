// compose.cpp
#include "compose.hpp"
#include "decoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

namespace pr {

static int even_floor(double v) {
    int n = (int)lround(v);
    n -= n % 2;
    return std::max(2, n);
}

Placement placement_of(const Clip &c, const ClipState &st, int canvas_w, int canvas_h, int proj_w,
                       int proj_h) {
    Placement p;
    double ratio_x = proj_w > 0 ? (double)canvas_w / proj_w : 1.0;
    double ratio_y = proj_h > 0 ? (double)canvas_h / proj_h : 1.0;

    double src_w = c.source_w > 0 ? c.source_w : canvas_w;
    double src_h = c.source_h > 0 ? c.source_h : canvas_h;

    double scale_x = c.uniform ? st.scale : st.scale_w;
    double w = src_w * (scale_x / 100.0) * ratio_x;
    double h = src_h * (st.scale / 100.0) * ratio_y;

    double cx = st.pos_x * canvas_w;
    double cy = st.pos_y * canvas_h;

    double rw = w, rh = h, ox = 0, oy = 0;
    if (std::fabs(st.rotation) > 1e-6) {
        double a = st.rotation * M_PI / 180.0;
        rw = std::fabs(w * std::cos(a)) + std::fabs(h * std::sin(a));
        rh = std::fabs(w * std::sin(a)) + std::fabs(h * std::cos(a));
        double dx0 = (st.anchor_x - 0.5) * w;
        double dy0 = (st.anchor_y - 0.5) * h;
        double dx = dx0 * std::cos(a) - dy0 * std::sin(a);
        double dy = dx0 * std::sin(a) + dy0 * std::cos(a);
        ox = cx - (rw / 2.0 + dx);
        oy = cy - (rh / 2.0 + dy);
    } else {
        ox = cx - st.anchor_x * w;
        oy = cy - st.anchor_y * h;
    }

    p.scale_w = even_floor(w);
    p.scale_h = even_floor(h);
    p.box_w = even_floor(rw);
    p.box_h = even_floor(rh);
    p.ox = (int)lround(ox);
    p.oy = (int)lround(oy);
    return p;
}

Placement placement_of(const Clip &c, int canvas_w, int canvas_h, int proj_w, int proj_h) {
    return placement_of(c, state_at(c, c.start), canvas_w, canvas_h, proj_w, proj_h);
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

std::string media_for(const Clip &c, const std::string &proxy_dir) {
    if (proxy_dir.empty() || c.local_path.empty())
        return c.local_path;

    auto join = [](const std::string &d, const std::string &f) -> std::string {
        if (d.empty())
            return f;
        char last = d.back();
        return (last == '/' || last == '\\') ? d + f : d + "/" + f;
    };

    const std::string &p = c.local_path;
    size_t sp = p.find_last_of("/\\");
    std::string name = (sp == std::string::npos) ? p : p.substr(sp + 1);

    auto readable = [](const std::string &f) {
        struct stat st{};
        return stat(f.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    };

    // 0) 极速预览档：代理目录下的 proxy480/（480p30，软解成本只有 720p60 的 1/5）
    //    和 Kdenlive 的"低分辨率代理优先"一致：能读到就用，读不到退回常规代理
    {
        std::string base = proxy_dir;
        while (!base.empty() && (base.back() == '/' || base.back() == '\\'))
            base.pop_back();
        size_t sl = base.find_last_of('/');
        std::string parent = (sl == std::string::npos) ? std::string() : base.substr(0, sl);
        std::string dir480 = join(parent.empty() ? base : parent, "proxy480");
        size_t dot0 = name.find_last_of('.');
        std::string stem0 = (dot0 == std::string::npos) ? name : name.substr(0, dot0);
        for (const char *ext : {".mp4", ".mkv", ".mov"}) {
            std::string f = join(dir480, stem0 + ext);
            if (readable(f))
                return f;
        }
        // proxy_dir 本身可能已经是 proxy480
        std::string miss = join(proxy_dir, "proxy480");
        for (const char *ext : {".mp4", ".mkv", ".mov"}) {
            std::string f = join(miss, stem0 + ext);
            if (readable(f))
                return f;
        }
    }

    // 1) 同名文件
    std::string same = join(proxy_dir, name);
    if (readable(same))
        return same;

    // 2) 同主名、换容器（代理常被转成别的扩展名）
    size_t dot = name.find_last_of('.');
    std::string stem = (dot == std::string::npos) ? name : name.substr(0, dot);
    for (const char *ext : {".mp4", ".mov", ".mkv", ".webm", ".m4v"}) {
        std::string alt = join(proxy_dir, stem + ext);
        if (readable(alt))
            return alt;
    }

    // 3) 回退原素材
    return c.local_path;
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
        ClipState st = state_at(*c, t);
        Placement pl = placement_of(*c, st, cw, ch, tl.width, tl.height);
        LayerOpts lo;
        lo.file = media_for(*c, opt.proxy_dir);
        if (opt.verbose)
            fprintf(stderr, "  [层] V%d %s ← %s\n", c->track + 1, c->name().c_str(),
                    lo.file.c_str());
        lo.in_sec = source_time_at(*c, t);
        lo.dur_sec = 0.03;
        lo.out_w = pl.scale_w;
        lo.out_h = pl.scale_h;
        lo.box_w = pl.box_w;
        lo.box_h = pl.box_h;
        lo.rotation = st.rotation;
        lo.opacity = st.opacity;
        lo.still = c->is_still;
        lo.fps = tl.fps;

        Frame f;
        std::string ferr;
        struct timespec tb {};
        clock_gettime(CLOCK_MONOTONIC, &tb);
        bool ok_frame = grab_frame(lo, f, ferr);
        if (opt.verbose) {
            struct timespec te {};
            clock_gettime(CLOCK_MONOTONIC, &te);
            double ms = (te.tv_sec - tb.tv_sec) * 1000.0 + (te.tv_nsec - tb.tv_nsec) / 1e6;
            fprintf(stderr, "        %.0f ms  →  %dx%d  (box %dx%d @ %d,%d)\n", ms, f.w, f.h, lo.box_w,
                    lo.box_h, pl.ox, pl.oy);
        }
        if (!ok_frame) {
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
