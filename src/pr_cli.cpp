// pr_cli.cpp —— 命令行校验器：不装 OBS 也能看工程解析对不对、画面合得对不对
//
//   prproj_render <工程.prproj> --list                     # 打印时间轴
//   prproj_render <工程.prproj> -t 3.2 -o out.png          # 合成某一时刻
//   prproj_render <工程.prproj> -t 3.2 --canvas 1280x720   # 指定画布
//
// 这个 CLI 存在的意义：OBS 插件的画面逻辑和它共用 compose/decoder，
// 所以"CLI 合出来的图对"就等于"插件里那一层贴对了"。
#include "audio_mix.hpp"
#include "compose.hpp"
#include "decoder.hpp"
#include "prproj.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

static void usage() {
    printf("用法:\n"
           "  prproj_render <工程.prproj> --list\n"
           "  prproj_render <工程.prproj> -t <秒> -o <输出.png> [-o2 ...]\n"
           "选项:\n"
           "  --canvas WxH      覆盖输出画布（默认用工程画布）\n"
           "  --media-root DIR  素材根目录（工程里的 Windows 路径按 basename 到这里找）\n"
           "  --map 原名=本机路径  强制映射某个素材（可重复）\n"
           "  --proxy DIR       代理剪辑模式：先到 DIR 找同名代理，找不到再用原素材\n"
           "  --all             按工程帧率把整条时间轴逐帧导出为 png 序列（-o 作前缀）\n"
           "  -v                详细输出\n"
           "  --shift N 秒      把第 N 个视频片段整体平移（负数=左移）\n"
           "  --trim N 入 出     把第 N 个视频片段改成 [入,出]（秒）\n"
           "  --save 目标.prproj 连同 --shift/--trim 一起另存（保真补丁写回）\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    std::string proj = argv[1];
    bool list_only = false, verbose = false, all = false;
    std::string out_png, audio_out;
    double t = -1, state_t = -1;
    int shift_idx = -1, trim_idx = -1, del_idx = -1;
    bool ripple = false;
    double shift_sec = 0, trim_in = -1, trim_out = -1;
    std::string save_path;
    int cw = 0, ch = 0;
    pr::Options opt;

    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--delete" && i + 1 < argc) {
            del_idx = atoi(argv[++i]);
        } else if (a == "--ripple")
            ripple = true;
        else if (a == "--shift" && i + 2 < argc) {
            shift_idx = atoi(argv[++i]);
            shift_sec = atof(argv[++i]);
        } else if (a == "--trim" && i + 3 < argc) {
            trim_idx = atoi(argv[++i]);
            trim_in = atof(argv[++i]);
            trim_out = atof(argv[++i]);
        } else if (a == "--save" && i + 1 < argc)
            save_path = argv[++i];
        else if (a == "--list")
            list_only = true;
        else if (a == "-v")
            verbose = true;
        else if (a == "--audio" && i + 1 < argc)
            audio_out = argv[++i];
        else if (a == "--all")
            all = true;
        else if (a == "--state" && i + 1 < argc)
            state_t = atof(argv[++i]);
        else if (a == "-t" && i + 1 < argc)
            t = atof(argv[++i]);
        else if (a == "-o" && i + 1 < argc)
            out_png = argv[++i];
        else if (a == "--canvas" && i + 1 < argc) {
            int w = 0, h = 0;
            if (sscanf(argv[++i], "%dx%d", &w, &h) == 2) {
                cw = w;
                ch = h;
            }
        } else if (a == "--media-root" && i + 1 < argc)
            opt.media_root = argv[++i];
        else if (a == "--proxy" && i + 1 < argc)
            opt.proxy_dir = argv[++i];
        else if (a == "--map" && i + 1 < argc) {
            std::string kv = argv[++i];
            size_t eq = kv.find('=');
            if (eq != std::string::npos)
                opt.media_map.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        } else {
            fprintf(stderr, "未知参数: %s\n", a.c_str());
            usage();
            return 2;
        }
    }
    opt.verbose = verbose;

    pr::Timeline tl;
    std::string err;
    if (!pr::parse_project(proj, opt, tl, err)) {
        fprintf(stderr, "解析失败: %s\n", err.c_str());
        return 1;
    }

    printf("工程: %s\n", proj.c_str());
    printf("画布: %dx%d @ %.3ffps   时长: %.3fs   片段: %zu 视频 / %zu 音频\n", tl.width, tl.height,
           tl.fps, tl.duration, tl.clips.size(), tl.audio_clips.size());
    for (const auto &w : tl.warnings)
        printf("  ⚠ %s\n", w.c_str());

    if (!audio_out.empty()) {
        int used = 0;
        std::string cmd = pr::build_audio_command(tl, pr::AudioMixOpts(), audio_out, &used);
        if (cmd.empty()) {
            fprintf(stderr, "没有可混音的音频片段\n");
            return 1;
        }
        printf("混音：%d 个音频片段\n%s\n", used, cmd.c_str());
        int rc = system(cmd.c_str());
        if (rc != 0) {
            fprintf(stderr, "ffmpeg 混音失败\n");
            return 1;
        }
        printf("已写出 %s\n", audio_out.c_str());
        return 0;
    }

    // --state t：打印该时刻每一层的动画求值结果（验证关键帧/重映射用）
    if (state_t >= 0) {
        printf("=== t = %.3fs 的层级状态 ===\n", state_t);
        int n = 0;
        for (const auto &c : tl.clips) {
            if (state_t < c.start || state_t >= c.end)
                continue;
            pr::ClipState st = pr::state_at(c, state_t);
            double src = pr::source_time_at(c, state_t);
            printf("V%d %-24s 位置 %.4f:%.4f  缩放 %.2f%%  旋转 %.2f°  锚点 %.2f:%.2f  不透明度 %.1f%%  源时间 %.4fs\n",
                   c.track + 1, c.name().c_str(), st.pos_x, st.pos_y, st.scale, st.rotation, st.anchor_x,
                   st.anchor_y, st.opacity, src);
            ++n;
        }
        if (!n)
            printf("（该时刻没有片段）\n");
        return 0;
    }

    // ── 编辑验证：--shift / --trim / --save（保真补丁写回） ──
    if (del_idx >= 0) {
        if (del_idx >= (int)tl.clips.size()) {
            fprintf(stderr, "没有第 %d 个片段\n", del_idx);
            return 1;
        }
        const pr::Clip &c = tl.clips[del_idx];
        std::string plain, werr;
        bool was_gz = false;
        if (!pr::load_project_text(proj, plain, was_gz, werr)) {
            fprintf(stderr, "读工程失败: %s\n", werr.c_str());
            return 1;
        }
        std::vector<pr::Patch> patches;
        if (!pr::removal_patches(plain, c.obj_id, patches, werr)) {
            fprintf(stderr, "删除失败: %s\n", werr.c_str());
            return 1;
        }
        double gap = c.end - c.start;
        printf("删除片段 %d %s（ObjectID=%s, %.3f→%.3fs）\n", del_idx, c.name().c_str(), c.obj_id.c_str(),
               c.start, c.end);
        if (ripple) {
            int moved = 0;
            for (int i = 0; i < (int)tl.clips.size(); ++i) {
                if (i == del_idx)
                    continue;
                const pr::Clip &o = tl.clips[i];
                if (o.track != c.track || o.start < c.end)
                    continue;
                pr::clip_time_patches(o, o.start - gap, o.end - gap, o.in_point, patches);
                ++moved;
            }
            printf("波纹：同轨后续 %d 个片段前移 %.3fs\n", moved, gap);
        }
        if (!save_path.empty()) {
            if (!pr::save_project(save_path, plain, was_gz, patches, werr)) {
                fprintf(stderr, "写回失败: %s\n", werr.c_str());
                return 1;
            }
            printf("已另存: %s\n", save_path.c_str());
        }
        return 0;
    }

    if (shift_idx >= 0 || trim_idx >= 0 || !save_path.empty()) {
        std::vector<pr::Patch> patches;
        if (shift_idx >= 0) {
            if (shift_idx >= (int)tl.clips.size()) {
                fprintf(stderr, "没有第 %d 个片段（共 %zu 个）\n", shift_idx, tl.clips.size());
                return 1;
            }
            const pr::Clip &c = tl.clips[shift_idx];
            double ns = c.start + shift_sec, ne = c.end + shift_sec;
            if (ns < 0) {
                ne -= ns;
                ns = 0;
            }
            pr::clip_time_patches(c, ns, ne, c.in_point, patches);
            printf("片段 %d %s: %.3f→%.3fs  平移 %+.3fs ⇒ %.3f→%.3fs\n", shift_idx, c.name().c_str(),
                   c.start, c.end, shift_sec, ns, ne);
        }
        if (trim_idx >= 0) {
            if (trim_idx >= (int)tl.clips.size()) {
                fprintf(stderr, "没有第 %d 个片段\n", trim_idx);
                return 1;
            }
            const pr::Clip &c = tl.clips[trim_idx];
            if (trim_out <= trim_in) {
                fprintf(stderr, "--trim 出点必须大于入点\n");
                return 1;
            }
            // 时间轴区间 [入,出]，同时按差值推进源入点（裁头）
            double delta = trim_in - c.start;
            double new_in = c.in_point + delta;
            if (new_in < 0)
                new_in = 0;
            pr::clip_time_patches(c, trim_in, trim_out, new_in, patches);
            printf("片段 %d %s: %.3f→%.3fs 改到 %.3f→%.3fs（源入点 %.3f）\n", trim_idx, c.name().c_str(),
                   c.start, c.end, trim_in, trim_out, new_in);
        }
        printf("生成补丁 %zu 条\n", patches.size());
        if (!save_path.empty()) {
            std::string plain, werr;
            bool was_gz = false;
            if (!pr::load_project_text(proj, plain, was_gz, werr)) {
                fprintf(stderr, "读工程失败: %s\n", werr.c_str());
                return 1;
            }
            if (!pr::save_project(save_path, plain, was_gz, patches, werr)) {
                fprintf(stderr, "写回失败: %s\n", werr.c_str());
                return 1;
            }
            printf("已另存: %s（原 %s，gzip=%d）\n", save_path.c_str(), std::to_string(plain.size()).c_str(),
                   (int)was_gz);
            return 0;
        }
    }

    if (list_only || (t < 0 && !all)) {
        for (const auto &c : tl.clips) {
            pr::Placement pl = pr::placement_of(c, cw > 0 ? cw : tl.width, ch > 0 ? ch : tl.height, tl.width,
                                                tl.height);
            printf("V%d %-28s %6.2f→%6.2fs  入点%6.2f  %dx%d→%dx%d @ (%d,%d)%s%s\n", c.track + 1,
                   c.name().c_str(), c.start, c.end, c.in_point, c.source_w, c.source_h, pl.box_w, pl.box_h,
                   pl.ox, pl.oy, c.is_text ? " [文字]" : "", c.local_path.empty() ? " [缺素材]" : "");
            if (c.keyframe_count())
                printf("     ↳ 关键帧动画：%d 个关键帧\n", c.keyframe_count());
            if (c.has_time_remap())
                printf("     ↳ 时间重映射 %d 个关键帧\n", (int)c.time_map.size());
            if (c.has_speed())
                printf("     ↳ 变速 %.2f%%\n", c.speed);
        }
        for (const auto &a : tl.audio_clips)
            printf("A%d %-28s %6.2f→%6.2fs  入点%6.2f%s%s\n", a.track + 1, a.name().c_str(), a.start, a.end,
                   a.in_point, a.muted ? " [静音]" : "", a.local_path.empty() ? " [缺素材]" : "");
        return 0;
    }

    pr::ComposeOpts co;
    co.canvas_w = cw;
    co.canvas_h = ch;
    co.proxy_dir = opt.proxy_dir;
    co.verbose = verbose;

    if (all) {
        if (out_png.empty())
            out_png = "frame";
        double step = 1.0 / (tl.fps > 0 ? tl.fps : 30.0);
        int idx = 0;
        for (double tt = 0; tt < tl.duration; tt += step) {
            std::vector<uint8_t> rgba;
            std::string e2;
            if (!pr::compose_frame(tl, tt, co, rgba, e2))
                continue;
            char name[1024];
            snprintf(name, sizeof(name), "%s_%05d.png", out_png.c_str(), idx++);
            pr::write_png(name, rgba.data(), co.canvas_w > 0 ? co.canvas_w : tl.width,
                          co.canvas_h > 0 ? co.canvas_h : tl.height);
            printf("\r导出 %d 帧 (t=%.2f)", idx, tt);
            fflush(stdout);
        }
        printf("\n完成，共 %d 帧\n", idx);
        return 0;
    }

    if (out_png.empty()) {
        fprintf(stderr, "需要 -o 指定输出 png\n");
        return 2;
    }

    std::vector<uint8_t> rgba;
    if (!pr::compose_frame(tl, t, co, rgba, err)) {
        fprintf(stderr, "合成失败: %s\n", err.c_str());
        return 1;
    }
    int ow = cw > 0 ? cw - cw % 2 : tl.width - tl.width % 2;
    int oh = ch > 0 ? ch - ch % 2 : tl.height - tl.height % 2;
    if (!pr::write_png(out_png, rgba.data(), ow, oh)) {
        fprintf(stderr, "写 PNG 失败\n");
        return 1;
    }
    printf("已写出 %s (%dx%d, t=%.3fs)\n", out_png.c_str(), ow, oh, t);
    return 0;
}
