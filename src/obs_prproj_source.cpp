// obs_prproj_source.cpp —— APOE 的主体：OBS 源，直接播 .prproj 时间轴
//
// 和 APPE（那个 Python 版导出器）的关系：同一个工程解析规则、同一套 Motion/Opacity 换算，
// 但不再"先渲染成 mp4"——源内部按时间轴实时拉素材、逐层贴到画布上，
// 所以改一下工程里的位置/时长，在 OBS 里刷新就能立刻看到。
//
// 结构：
//   tick   —— 推进播放时钟；进出片段的窗口时启停该层的解码器；抓新帧上传纹理；混音频
//   render —— 黑底 + 按轨道从 V1 往上逐层 obs_source_draw
//   audio  —— 独立音频泵线程：每个音频片段一个 ffmpeg 子进程（预读 1 秒入环），
//             按 48k 样本数每 20ms 匀速出音；时间轴由音频时钟驱动，画面卡成 PPT 也不断音
#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/platform.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <memory>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#include "compose.hpp"
#include "decoder.hpp"
#include "onnx/onnx_stage.hpp"
#include "fx/fx_stage.hpp"
#include "onnx/onnx_cfg_file.hpp"
#include "prproj.hpp"

#define SRC_ID "prproj_timeline"
#define SRC_NAME "Premiere 时间轴（APOE）"

// 最近一次成功载入的工程，供「工具 → APOE 剪辑编辑器…」打开时回填
static std::mutex g_last_mu;
static std::string g_last_project, g_last_media_root, g_last_proxy_dir;

void apoe_note_project(const std::string &proj, const std::string &media_root, const std::string &proxy_dir)
{
    std::lock_guard<std::mutex> lk(g_last_mu);
    g_last_project = proj;
    g_last_media_root = media_root;
    g_last_proxy_dir = proxy_dir;
}

bool apoe_last_project(std::string &proj, std::string &media_root, std::string &proxy_dir)
{
    std::lock_guard<std::mutex> lk(g_last_mu);
    proj = g_last_project;
    media_root = g_last_media_root;
    proxy_dir = g_last_proxy_dir;
    return !g_last_project.empty();
}


namespace {

constexpr int AUDIO_RATE = 48000;
constexpr int AUDIO_CH = 2;

// ───────────────────────── 视频层 ─────────────────────────
// 两种工作方式：
//   * 静态层 —— 一次起一个 -re 流式解码器，按墙钟吐帧（开销小）
//   * 动画层 —— 每帧按当前时刻的关键帧求值后抓一张（位置/缩放/旋转/透明度/时间重映射
//                都会逐帧变，流式解码器跟不了），纹理尺寸变了就重建纹理
struct VideoLayer {
    int clip_idx = -1;
    pr::LayerDecoder dec;
    gs_texture_t *tex = nullptr;
    int tex_w = 0, tex_h = 0;
    uint64_t last_seq = 0;
    pr::Placement pl;
    double start = 0, end = 0;
    bool dynamic = false;
    bool still = false, still_got = false;
    int64_t last_upd = 0;      // 上次真正换纹理的时刻（上传预算轮转用）
    double last_grab = -1e9;

    // 待上传的帧：tick 只写这里，纹理创建/更新一律放在 render 里做
    // （gs_texture_create 必须在 graphics 上下文内，tick 里建出来的纹理是空壳）
    pr::Frame pend;
    pr::Placement pend_pl;
    bool has_pend = false;

    // ── 异步抓帧（动画层）──
    // tick 只投「要哪一刻」，解码交给 worker；出帧时若播放位置已跑远就丢弃。
    // 这样音频永远不停，画面该卡就卡 —— Kdenlive/MLT 的做法：音频是主时钟，视频尽力而为。
    std::thread worker;
    std::mutex slot_mu;
    std::condition_variable slot_cv;
    bool has_req = false;
    pr::LayerOpts req;
    double req_t = 0;
    pr::Placement req_pl;
    bool has_out = false;
    pr::Frame out_frame;
    double out_t = 0;
    pr::Placement out_pl;
    std::atomic<bool> quit{false};
    std::atomic<double> pos_hint{0.0};
    std::atomic<double> last_ms{0.0};
};

static void vlayer_worker(VideoLayer *l);  // 前向声明：动态层创建时就要起线程

// 全局解码闸门：4K 工程 16 层同时解会把 CPU 吃干净，音频子进程抢不到时间片就断续。
// 限住并发，宁可画面更卡，也要让音频线程有饭吃。
constexpr int MAX_CONCURRENT_DECODE = 2;

// 每帧最多换几层纹理。软件渲染下真正的瓶颈是上传带宽：
// 15 层 720p RGBA = 55MB/帧，30fps 就是 1.6GB/s，llvmpipe 根本吃不下。
// 这里按"最久没更新"排队，只放前 N 层过去，其余层沿用旧纹理 ——
// 注意：降的是"空间"（每层只解 320 宽），不是"时间"。时间精度保持 24fps，
// 否则动画层会一跳一跳，那才是观感上"卡"的主因。
// 就是 MLT/sdl2 consumer 的丢帧思路：宁可某层画面停两帧，也不让整体卡住。
constexpr int MAX_UPLOAD_PER_FRAME = 12;
std::mutex g_dec_mu;
std::condition_variable g_dec_cv;
int g_dec_running = 0;

struct DecodeSlot {
    DecodeSlot() {
        std::unique_lock<std::mutex> lk(g_dec_mu);
        g_dec_cv.wait(lk, [] { return g_dec_running < MAX_CONCURRENT_DECODE; });
        ++g_dec_running;
    }
    ~DecodeSlot() {
        {
            std::lock_guard<std::mutex> lk(g_dec_mu);
            --g_dec_running;
        }
        g_dec_cv.notify_one();
    }
};

// ───────────────────────── 音频层 ─────────────────────────
struct AudioLayer {
    int clip_idx = -1;
    pid_t pid = -1;
    int fd = -1;
    double start = 0, end = 0;
    std::vector<float> ring;  // 交错 stereo float
    size_t rd = 0;

    void kill_proc() {
        if (fd >= 0) {
            close(fd);
            fd = -1;
        }
        if (pid > 0) {
            kill(-pid, SIGKILL);
            kill(pid, SIGKILL);
            int st = 0;
            for (int i = 0; i < 60; ++i) {   // 真回收，别留 <defunct>
                pid_t r = waitpid(pid, &st, WNOHANG);
                if (r == pid || r < 0)
                    break;
                usleep(3000);
            }
            pid = -1;
        }
        ring.clear();
        rd = 0;
    }
};

// ───────────────────────── 源 ─────────────────────────
struct PrSource {
    obs_source_t *source = nullptr;
    std::mutex mu;

    pr::Timeline tl;
    bool loaded = false;
    std::string load_error;
    std::string warnings_joined;

    std::string project_path, media_root, canvas_str;
    // 工程文件指纹（mtime 秒 + 字节数）：编辑器保存后源能自己发现并重载
    long long proj_stamp = 0;
    int64_t next_stat_ns = 0;
    std::string proxy_dir;      // 代理剪辑目录
    bool use_proxy = false;     // 代理剪辑开关
    std::atomic<bool> loop{true};

    int canvas_w = 1920, canvas_h = 1080;
    double fps = 30.0;

    std::atomic<bool> playing{true};
    std::atomic<bool> active{false};
    double pos = 0.0;
    uint64_t last_tick_ns = 0;

    // ── 音频独立泵（关键：永不和视频渲染抢锁）──
    std::mutex amu;                  // 只保护 alayers + 音频侧的 ring 读写
    std::atomic<double> apos{0.0};    // 音频主时钟：按 48k 样本数匀速推进
    std::atomic<uint64_t> agen{0};    // seek 代数（变了就让音频泵重建层）
    std::atomic<bool> aquit{false};
    std::thread ath;
    std::vector<pr::AudioClip> aclips;   // 音频片段快照（amu 保护，音频线程只读它）
    std::atomic<double> aduration{0.0};

    double rscale = 1.0;   // 内部合成缩放（对外尺寸不变）
    gs_texrender_t *tr = nullptr;   // 降采样合成的中间 FBO

    // 出图健康度
    int64_t rstat_t0 = 0;
    int rstat_n = 0;
    int64_t rstat_us = 0;

    std::vector<std::unique_ptr<VideoLayer>> vlayers;
    std::vector<std::unique_ptr<AudioLayer>> alayers;

};

// ───────────────────────── 工具 ─────────────────────────
static void destroy_video_layers(PrSource *s) {
    for (auto &l : s->vlayers) {
        if (l->worker.joinable()) {
            l->quit.store(true);
            l->slot_cv.notify_all();
            l->worker.join();
        }
        l->dec.stop();
        if (l->tex) {
            gs_texture_destroy(l->tex);
            l->tex = nullptr;
        }
    }
    s->vlayers.clear();
}

static void destroy_audio_layers(PrSource *s) {
    std::lock_guard<std::mutex> lk(s->amu);
    for (auto &a : s->alayers)
        a->kill_proc();
    s->alayers.clear();
}

// 调用方必须已持有 s->amu
static void kill_audio_layers_locked(PrSource *s) {
    for (auto &a : s->alayers)
        a->kill_proc();
    s->alayers.clear();
}

static void seek_to(PrSource *s, double t) {
    destroy_video_layers(s);
    destroy_audio_layers(s);
    s->pos = t;
    s->apos.store(t > 0 ? t : 0.0);
    s->agen.fetch_add(1);
    s->last_tick_ns = os_gettime_ns();
}

static bool start_audio_layer(PrSource *s, int idx, double t) {
    const pr::AudioClip &a = s->tl.audio_clips[idx];
    if (a.local_path.empty() || a.muted)
        return false;
    double in = a.in_point + (t - a.start);
    if (in < 0)
        in = 0;
    double dur = a.end - std::max(a.start, t);
    if (dur <= 0.02)
        return false;

    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "ffmpeg -nostdin -v error -hide_banner -ss %.4f -i '%s' -t %.4f -vn -sn -dn "
             "-f f32le -ar %d -ac %d -",
             in, a.local_path.c_str(), dur, AUDIO_RATE, AUDIO_CH);

    int fds[2];
    if (pipe(fds) != 0)
        return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        setpriority(PRIO_PROCESS, 0, -5);  // 没权限就忽略：音频永远优先于画面
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)nullptr);
        _exit(127);
    }
    close(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);

    auto al = std::make_unique<AudioLayer>();
    al->clip_idx = idx;
    al->pid = pid;
    al->fd = fds[0];
    al->start = a.start;
    al->end = a.end;
    s->alayers.push_back(std::move(al));
    return true;
}

// 把子进程已产出的样本读进 ring（有背压：最多预读 keep_samples 个采样）
static void pump_audio(AudioLayer *a, size_t keep_samples) {
    if (a->fd < 0)
        return;
    float buf[8192];
    const size_t cap = keep_samples * AUDIO_CH;
    for (;;) {
        if (a->ring.size() - a->rd >= cap)
            break;
        ssize_t n = read(a->fd, buf, sizeof(buf));
        if (n > 0) {
            a->ring.insert(a->ring.end(), buf, buf + n / (ssize_t)sizeof(float));
            continue;
        }
        break;
    }
    // 消费过的部分定期压缩
    if (a->rd > 0 && a->rd >= a->ring.size()) {
        a->ring.clear();
        a->rd = 0;
    } else if (a->rd > (size_t)AUDIO_RATE * AUDIO_CH * 4) {
        a->ring.erase(a->ring.begin(), a->ring.begin() + a->rd);
        a->rd = 0;
    }
}

// ───────────────────────── 加载工程 ─────────────────────────
static void do_load(PrSource *s) {
    destroy_video_layers(s);
    destroy_audio_layers(s);
    s->loaded = false;
    s->load_error.clear();
    s->warnings_joined.clear();
    s->tl = pr::Timeline();
    struct stat st0;
    if (!s->project_path.empty() && stat(s->project_path.c_str(), &st0) == 0)
        s->proj_stamp = (long long)st0.st_mtime * 1000000LL + (long long)(st0.st_size & 0xFFFFFF);

    if (s->project_path.empty()) {
        s->load_error = "没选工程文件";
        return;
    }

    pr::Options opt;
    opt.media_root = s->media_root;
    opt.verbose = true;
    std::string err;
    if (!pr::parse_project(s->project_path, opt, s->tl, err)) {
        s->load_error = err;
        blog(LOG_WARNING, "[prproj] 解析失败: %s", err.c_str());
        return;
    }

    if (s->use_proxy) {
        int hit = 0, total = 0;
        for (const pr::Clip &c : s->tl.clips) {
            if (c.is_text || c.local_path.empty())
                continue;
            ++total;
            if (pr::media_for(c, s->proxy_dir) != c.local_path)
                ++hit;
        }
        blog(LOG_INFO, "[prproj] 代理剪辑：命中 %d/%d（目录: %s）", hit, total, s->proxy_dir.c_str());
    }

    // 画布属性直接决定源的输出尺寸（留空 = 工程尺寸）。
    // 4K 工程建议填 1280x720：解码/合成/上传全按 720p 走，场景里把源放大到铺满即可，
    // 比让插件自己输出 3840 再缩便宜一倍多。
    s->canvas_w = s->tl.width;
    s->canvas_h = s->tl.height;
    int cw = 0, ch = 0;
    if (sscanf(s->canvas_str.c_str(), "%dx%d", &cw, &ch) == 2 && cw > 1 && ch > 1) {
        s->canvas_w = cw - cw % 2;
        s->canvas_h = ch - ch % 2;
    }
    s->rscale = 1.0;
    s->fps = s->tl.fps > 0 ? s->tl.fps : 30.0;

    for (const auto &w : s->tl.warnings) {
        if (!s->warnings_joined.empty())
            s->warnings_joined += "；";
        s->warnings_joined += w;
        blog(LOG_INFO, "[prproj] %s", w.c_str());
    }

    // 每层素材尺寸诊断：竖版素材如果被当横版，画面会被"压扁"
    for (const auto &c : s->tl.clips) {
        if (c.is_text || c.local_path.empty())
            continue;
        pr::ClipState st = pr::state_at(c, 0.0);
        blog(LOG_INFO, "[prproj] 层 V%d %s src=%dx%d scale=%.2f(%.2f) pos=(%.3f,%.3f) uni=%d",
             c.track + 1, c.name().c_str(), c.source_w, c.source_h, st.scale, st.scale_w,
             st.pos_x, st.pos_y, (int)c.uniform);
    }
    apoe_note_project(s->project_path, s->media_root, s->use_proxy ? s->proxy_dir : std::string());
    s->loaded = true;
    s->pos = 0;
    s->playing = true;
    s->last_tick_ns = os_gettime_ns();
    {
        // 音频侧快照：音频线程只读它，绝不碰 s->tl（那是 s->mu 的地盘）
        std::lock_guard<std::mutex> lk(s->amu);
        kill_audio_layers_locked(s);
        s->aclips = s->tl.audio_clips;
        s->aduration.store(s->tl.duration);
        s->apos.store(0.0);
    }
    s->agen.fetch_add(1);
    blog(LOG_INFO, "[prproj] 载入 %s：%dx%d @ %.3ffps，%.2fs，%zu 片段",
         s->project_path.c_str(), s->tl.width, s->tl.height, s->fps, s->tl.duration,
         s->tl.clips.size());
}

// ───────────────────────── 层同步 ─────────────────────────
static void sync_layers(PrSource *s) {
    double t = s->pos;

    // 视频：踢掉已经出窗口的
    for (auto it = s->vlayers.begin(); it != s->vlayers.end();) {
        if (t < (*it)->start - 0.001 || t >= (*it)->end) {
            (*it)->dec.stop();
            if ((*it)->tex) {
                gs_texture_destroy((*it)->tex);
                (*it)->tex = nullptr;
            }
            it = s->vlayers.erase(it);
        } else {
            ++it;
        }
    }

    auto has_v = [&](int idx) {
        for (auto &l : s->vlayers)
            if (l->clip_idx == idx)
                return true;
        return false;
    };

    // 视频：新进入窗口的起解码
    for (size_t i = 0; i < s->tl.clips.size(); ++i) {
        const pr::Clip &c = s->tl.clips[i];
        if (t < c.start || t >= c.end || !c.usable())
            continue;
        if (has_v((int)i))
            continue;
        if (c.is_text || c.local_path.empty())
            continue;

        int iw = (int)lround((double)s->canvas_w * s->rscale);
        int ih = (int)lround((double)s->canvas_h * s->rscale);
        pr::Placement pl = pr::placement_of(c, iw, ih, s->tl.width, s->tl.height);
        pr::LayerOpts lo;
        lo.file = pr::media_for(c, s->use_proxy ? s->proxy_dir : "");
        lo.in_sec = pr::source_time_at(c, t);
        lo.dur_sec = c.end - t;
        lo.out_w = pl.scale_w;
        lo.out_h = pl.scale_h;
        lo.box_w = pl.box_w;
        lo.box_h = pl.box_h;
        lo.rotation = c.rotation;
        lo.opacity = c.opacity;
        lo.still = c.is_still;
        lo.fps = s->fps;
        // 弱机降负载：视频层最多吐 12fps（OBS 现在连 1fps 都出不满，多解的全是浪费）
        lo.fps_cap = c.is_still ? 0.0 : 24.0;

        auto layer = std::make_unique<VideoLayer>();
        layer->clip_idx = (int)i;
        layer->still = c.is_still;
        layer->pl = pl;
        layer->start = c.start;
        layer->end = c.end;
        // 只有"素材时间在变"（变速/时间重映射）才需要逐帧抓帧；
        // 位置/缩放/透明度这类几何动画完全可以走流式解码 + 每帧重算矩阵，
        // 否则每帧都要 fork 15 个 ffmpeg —— 这才是之前卡成 PPT 的真凶
        layer->dynamic = c.has_time_remap() || c.has_speed();
        if (layer->dynamic) {
            // 动画层：起一个解码 worker，tick 只投请求（4K 一帧要好几秒，绝不能占着 tick）
            VideoLayer *raw = layer.get();
            s->vlayers.push_back(std::move(layer));
            raw->worker = std::thread(vlayer_worker, raw);
            continue;
        }
        if (!layer->dec.start(lo, true)) {
            blog(LOG_WARNING, "[prproj] 层启动失败 V%d %s: %s", c.track + 1, c.name().c_str(),
                 layer->dec.error().c_str());
            continue;
        }
        s->vlayers.push_back(std::move(layer));
    }

    // 按轨道排序，保证 V1 在底下
    std::stable_sort(s->vlayers.begin(), s->vlayers.end(), [&](const std::unique_ptr<VideoLayer> &a,
                                                               const std::unique_ptr<VideoLayer> &b) {
        return s->tl.clips[a->clip_idx].track < s->tl.clips[b->clip_idx].track;
    });
}

// 纹理上传（尺寸变了就重建）
// ── ONNX 逐帧处理 ──
// 两处调用点：pump_video（解码后，tick 线程）和 pr_render（上传纹理前，render 线程）。
// 关闭时这里只是一次原子判断，别加任何会分配内存的代码。
static inline void onnx_touch(pr::Frame &f, apoe::onnx::Stage at) {
    auto &rt = apoe::onnx::Runtime::get();
    if (!rt.active_for(at))
        return;
    if (f.rgba.empty() || f.w <= 0 || f.h <= 0)
        return;
    rt.process(f.rgba.data(), f.w, f.h, at, nullptr);
}

// ── 外部效果插件链 ──
// 跟 onnx_touch 一样：只判一次原子位，开销可忽略；真正的进程往返在工作线程里。
static inline void fx_touch(pr::Frame &f, apoe::fx::Stage at) {
    auto &rt = apoe::fx::Runtime::get();
    if (!rt.active_for(at))
        return;
    if (f.rgba.empty() || f.w <= 0 || f.h <= 0)
        return;
    rt.process(f.rgba.data(), f.w, f.h, at, nullptr);
}

// 两个像素级后处理按固定顺序跑：先外挂效果链（用户自己写的），再 ONNX。
static inline void pix_touch(pr::Frame &f, apoe::onnx::Stage o, apoe::fx::Stage x) {
    fx_touch(f, x);
    onnx_touch(f, o);
}

static void upload_layer_texture(VideoLayer *l, pr::Frame &f) {
    // 只在 pr_render 里调用：那里本来就在 graphics 上下文中
    if (!l->tex || l->tex_w != f.w || l->tex_h != f.h) {
        if (l->tex) {
            gs_texture_destroy(l->tex);
            l->tex = nullptr;
        }
        const uint8_t *ptr = f.rgba.data();
        l->tex = gs_texture_create(f.w, f.h, GS_RGBA, 1, &ptr, 0);
        l->tex_w = f.w;
        l->tex_h = f.h;
        if (!l->tex)
            blog(LOG_WARNING, "[prproj] 纹理创建失败 %dx%d（层 idx=%d）", f.w, f.h, l->clip_idx);
    } else {
        gs_texture_set_image(l->tex, f.rgba.data(), f.w * 4, false);
    }
}

// 动画层：按当前时刻求值 → 抓一帧 → 传纹理
// （同步 fork 抓帧会占用 tick 时间，所以按工程帧率节流，且失败就保持上一帧）
// worker：动画层的解码线程。只在拿到请求时干活，出帧落后就丢
static void vlayer_worker(VideoLayer *l) {
    for (;;) {
        pr::LayerOpts lo;
        double rt;
        pr::Placement pl;
        {
            std::unique_lock<std::mutex> lk(l->slot_mu);
            l->slot_cv.wait_for(lk, std::chrono::milliseconds(50),
                                [l] { return l->has_req || l->quit.load(); });
            if (l->quit.load())
                return;
            if (!l->has_req)
                continue;
            lo = l->req;
            rt = l->req_t;
            pl = l->req_pl;
            l->has_req = false;
        }

        double t0 = (double)os_gettime_ns() / 1e9;
        pr::Frame f;
        std::string err;
        bool ok;
        {
            DecodeSlot slot;  // 限并发，把 CPU 留给音频
            ok = pr::grab_frame(lo, f, err);
        }
        l->last_ms.store(((double)os_gettime_ns() / 1e9 - t0) * 1000.0);
        if (!ok || f.rgba.empty())
            continue;

        // 音频是主时钟：解出来时播放位置早就跑远了，这帧直接作废（画面就卡在那，
        // 而不是把 6 秒前的旧帧补上去追）
        if (l->pos_hint.load() - rt > 0.35)
            continue;

        std::lock_guard<std::mutex> lk(l->slot_mu);
        l->out_frame = std::move(f);
        l->out_t = rt;
        l->out_pl = pl;
        l->has_out = true;
    }
}

// tick 侧：只算参数、投请求，不碰解码
static void request_dynamic_layer(PrSource *s, VideoLayer *l) {
    l->pos_hint.store(s->pos);

    double now = (double)os_gettime_ns() / 1e9;
    double interval = 1.0 / (s->fps > 0 ? s->fps : 30.0);
    if (now - l->last_grab < interval * 0.85)
        return;
    {
        std::lock_guard<std::mutex> lk(l->slot_mu);
        if (l->has_req)
            return;  // 上一张还没解完，不堆请求
    }

    const pr::Clip &c = s->tl.clips[l->clip_idx];
    pr::ClipState st = pr::state_at(c, s->pos);
    int iw = (int)lround((double)s->canvas_w * s->rscale);
    int ih = (int)lround((double)s->canvas_h * s->rscale);
    pr::Placement pl = pr::placement_of(c, st, iw, ih, s->tl.width, s->tl.height);
    pr::LayerOpts lo;
    lo.file = pr::media_for(c, s->use_proxy ? s->proxy_dir : "");
    lo.in_sec = pr::source_time_at(c, s->pos);
    lo.dur_sec = 0.03;
    lo.out_w = pl.scale_w;
    lo.out_h = pl.scale_h;
    lo.box_w = pl.box_w;
    lo.box_h = pl.box_h;
    lo.rotation = st.rotation;
    lo.opacity = st.opacity;
    lo.still = c.is_still;
    lo.fps = s->fps;

    {
        std::lock_guard<std::mutex> lk(l->slot_mu);
        l->req = lo;
        l->req_t = s->pos;
        l->req_pl = pl;
        l->has_req = true;
    }
    l->last_grab = now;
    l->slot_cv.notify_one();
}

// 取新帧 → 纹理
static void pump_video(PrSource *s) {
    // 动画层：只投请求
    std::vector<VideoLayer *> plain;
    for (auto &l : s->vlayers) {
        if (l->dynamic) {
            pr::Frame f;
            pr::Placement pl;
            bool got = false;
            {
                std::lock_guard<std::mutex> lk(l->slot_mu);
                if (l->has_out) {
                    f = std::move(l->out_frame);
                    pl = l->out_pl;
                    l->has_out = false;
                    got = true;
                }
            }
            if (got) {
                l->pend = std::move(f);
                l->pend_pl = pl;
                l->has_pend = true;
                pix_touch(l->pend, apoe::onnx::Stage::Decode, apoe::fx::Stage::Decode);
            }
            request_dynamic_layer(s, l.get());
            continue;
        }
        if (l->still && l->still_got)
            continue;   // 静帧（PNG）拿到一帧就够了
        plain.push_back(l.get());
    }

    // 流式层：按"最久没换纹理"排队，只取前 N 层（上传预算）
    std::stable_sort(plain.begin(), plain.end(),
                     [](const VideoLayer *a, const VideoLayer *b) { return a->last_upd < b->last_upd; });
    int budget = MAX_UPLOAD_PER_FRAME;
    for (VideoLayer *l : plain) {
        if (budget <= 0 && l->tex)
            continue;   // 还没纹理的必须放行，否则永远是黑的
        pr::Frame f;
        if (!l->dec.poll(l->last_seq, f))
            continue;
        if (l->still) {
            l->still_got = true;
            l->dec.set_paused(true);   // 挂起子进程，后面只画纹理
        }
        l->pend = std::move(f);
        l->pend_pl = l->pl;
        l->has_pend = true;
        pix_touch(l->pend, apoe::onnx::Stage::Decode, apoe::fx::Stage::Decode);
        l->last_upd = (int64_t)os_gettime_ns();
        --budget;
    }
}

// ── 音频泵 ───────────────────────────────────────────
// 独立线程按 48k 采样数匀速出音，20ms 一块，只拿 amu 这把细锁。
// 视频那边再怎么卡（4K 一帧好几秒），声音也不会断——这是 Kdenlive 那套做法的核心。
//
// 调用方必须已持有 s->amu
static void sync_audio_layers_locked(PrSource *s, double t) {
    for (auto it = s->alayers.begin(); it != s->alayers.end();) {
        if (t < (*it)->start - 0.001 || t >= (*it)->end) {
            (*it)->kill_proc();
            it = s->alayers.erase(it);
        } else {
            ++it;
        }
    }
    for (size_t i = 0; i < s->aclips.size(); ++i) {
        const pr::AudioClip &a = s->aclips[i];
        if (t < a.start || t >= a.end || a.local_path.empty() || a.muted)
            continue;
        bool have = false;
        for (auto &l : s->alayers)
            if (l->clip_idx == (int)i)
                have = true;
        if (have)
            continue;
        start_audio_layer(s, (int)i, t);
    }
}

static void audio_thread_main(PrSource *s) {
    const int FR = AUDIO_RATE / 50;  // 20ms
    std::vector<float> L(FR), R(FR);
    uint64_t seen_gen = 0;
    int64_t next_ns = 0;
    double apos = 0.0;

    // 出音健康度统计（每 5 秒写一行日志，用来证明"音频没断"）
    int64_t stat_t0 = os_gettime_ns();
    int stat_blocks = 0, stat_empty = 0;
    int64_t last_emit = 0, max_gap = 0;

    while (!s->aquit.load(std::memory_order_relaxed)) {
        if (!s->active.load() || !s->playing.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            next_ns = 0;
            seen_gen = s->agen.load();
            apos = s->apos.load();
            continue;
        }
        uint64_t g = s->agen.load();
        if (g != seen_gen) {  // seek：丢掉旧层，从新位置重来
            seen_gen = g;
            apos = s->apos.load();
            next_ns = 0;
            std::lock_guard<std::mutex> lk(s->amu);
            kill_audio_layers_locked(s);
        }
        int64_t now = (int64_t)os_gettime_ns();
        if (!next_ns)
            next_ns = now;
        if (next_ns > now) {
            int64_t d = (next_ns - now) / 1000;  // us
            if (d > 5000)
                d = 5000;
            if (d < 200)
                d = 200;
            std::this_thread::sleep_for(std::chrono::microseconds(d));
            continue;
        }
        if (now - next_ns > 300000000LL)  // 落后 0.3s 以上：重新对齐，不追补
            next_ns = now;

        bool has_audio;
        size_t got = 0;
        {
            std::lock_guard<std::mutex> lk(s->amu);
            sync_audio_layers_locked(s, apos);
            has_audio = !s->aclips.empty();
            for (int i = 0; i < FR; ++i) {
                L[i] = 0.0f;
                R[i] = 0.0f;
            }
            for (auto &a : s->alayers) {
                pump_audio(a.get(), AUDIO_RATE);  // 预读最多 1 秒
                size_t avail = (a->ring.size() - a->rd) / AUDIO_CH;
                size_t n = std::min((size_t)FR, avail);
                for (size_t i = 0; i < n; ++i) {
                    L[i] += a->ring[a->rd + i * 2 + 0];
                    R[i] += a->ring[a->rd + i * 2 + 1];
                }
                a->rd += n * AUDIO_CH;
                got += n;
            }
        }

        apos += (double)FR / (double)AUDIO_RATE;
        double dur = s->aduration.load();
        if (dur > 0 && apos >= dur) {
            if (s->loop.load()) {
                apos = 0.0;
                std::lock_guard<std::mutex> lk(s->amu);
                kill_audio_layers_locked(s);
            } else {
                apos = dur - 0.001;
                s->playing.store(false);
            }
        }
        s->apos.store(apos);

        if (has_audio) {
            for (int i = 0; i < FR; ++i) {
                L[i] = std::max(-1.0f, std::min(1.0f, L[i]));
                R[i] = std::max(-1.0f, std::min(1.0f, R[i]));
            }
            obs_source_audio out = {};
            out.data[0] = (const uint8_t *)L.data();
            out.data[1] = (const uint8_t *)R.data();
            out.frames = FR;
            out.speakers = SPEAKERS_STEREO;
            out.format = AUDIO_FORMAT_FLOAT_PLANAR;
            out.samples_per_sec = AUDIO_RATE;
            int64_t ts = os_gettime_ns();
            out.timestamp = ts;
            obs_source_output_audio(s->source, &out);
            ++stat_blocks;
            if (!got)
                ++stat_empty;
            if (last_emit) {
                int64_t gap = ts - last_emit;
                if (gap > max_gap)
                    max_gap = gap;
            }
            last_emit = ts;
            if (ts - stat_t0 >= 5000000000LL) {
                blog(LOG_INFO, "[prproj] 音频泵 %.1fs：%d 块 / 欠载 %d / 最大块间隔 %.1fms",
                     (double)(ts - stat_t0) / 1e9, stat_blocks, stat_empty,
                     (double)max_gap / 1e6);
                stat_t0 = ts;
                stat_blocks = stat_empty = 0;
                max_gap = 0;
            }
        }
        next_ns += (int64_t)((int64_t)FR * 1000000000LL / (int64_t)AUDIO_RATE);
    }
}

// ───────────────────────── OBS 回调 ─────────────────────────
static const char *pr_name(void *) { return SRC_NAME; }

static void pr_update(void *data, obs_data_t *settings) {
    auto *s = (PrSource *)data;
    std::lock_guard<std::mutex> lk(s->mu);

    const char *path = obs_data_get_string(settings, "project");
    const char *root = obs_data_get_string(settings, "media_root");
    const char *canvas = obs_data_get_string(settings, "canvas");
    bool loop = obs_data_get_bool(settings, "loop");
    bool use_proxy = obs_data_get_bool(settings, "use_proxy");
    const char *proxy = obs_data_get_string(settings, "proxy_dir");

    std::string np = path ? path : "";
    std::string nr = root ? root : "";
    std::string nc = canvas ? canvas : "";
    std::string npx = proxy ? proxy : "";

    bool changed = (np != s->project_path) || (nr != s->media_root) || (nc != s->canvas_str) ||
                   (use_proxy != s->use_proxy) || (npx != s->proxy_dir);
    s->project_path = np;
    s->media_root = nr;
    s->canvas_str = nc;
    s->use_proxy = use_proxy;
    s->proxy_dir = npx;
    s->loop = loop;

    if (changed || !s->loaded)
        do_load(s);
}

// 启动时把上次保存的 ONNX 配置装回去。
// 只在第一次 create 时做（多个源共用一份全局会话），失败就静默降级成"关闭"。
static void onnx_boot_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        apoe::onnx::Cfg cfg;
        std::string err;
        std::string path = apoe::onnx::default_cfg_path();
        if (!apoe::onnx::load_cfg(path, cfg, err))
            return;
        if (cfg.stage == apoe::onnx::Stage::Off || cfg.model_path.empty())
            return;
        std::string e2;
        if (!apoe::onnx::Runtime::get().configure(cfg, e2))
            blog(LOG_WARNING, "[apoe-onnx] 配置里的模型加载失败: %s", e2.c_str());
        else
            blog(LOG_INFO, "[apoe-onnx] 已启用（%s，%s）", apoe::onnx::stage_name(cfg.stage),
                 apoe::onnx::Runtime::get().stats().provider.c_str());
    });
}

// 启动时把 fx.ini 里的效果链装回去（同样只在第一次 create 时做一次）。
static void fx_boot_once() {
    static std::once_flag once;
    std::call_once(once, [] {
        apoe::fx::Cfg cfg;
        std::string err;
        std::string path = apoe::fx::default_cfg_path();
        if (!apoe::fx::load_cfg(path, cfg, err))
            return;
        if (cfg.stage == apoe::fx::Stage::Off || cfg.chain.empty())
            return;
        std::string e2;
        if (!apoe::fx::Runtime::get().configure(cfg, e2))
            blog(LOG_WARNING, "[apoe-fx] 效果链启动失败: %s", e2.c_str());
        else
            blog(LOG_INFO, "[apoe-fx] 已启用（%s，%d 个插件）", apoe::fx::stage_name(cfg.stage),
                 (int)cfg.chain.size());
    });
}

static void *pr_create(obs_data_t *settings, obs_source_t *source) {
    auto *s = new PrSource();
    s->source = source;
    s->last_tick_ns = os_gettime_ns();
    onnx_boot_once();
    fx_boot_once();
    pr_update(s, settings);
    s->ath = std::thread(audio_thread_main, s);
    return s;
}

static void pr_destroy(void *data) {
    auto *s = (PrSource *)data;
    s->aquit.store(true);
    if (s->ath.joinable())
        s->ath.join();
    {
        std::lock_guard<std::mutex> lk(s->mu);
        destroy_video_layers(s);
        destroy_audio_layers(s);
        if (s->tr) {
            gs_texrender_destroy(s->tr);
            s->tr = nullptr;
        }
    }
    delete s;
}

static uint32_t pr_width(void *data) {
    auto *s = (PrSource *)data;
    return (uint32_t)s->canvas_w;
}
static uint32_t pr_height(void *data) {
    auto *s = (PrSource *)data;
    return (uint32_t)s->canvas_h;
}

static void pr_tick(void *data, float seconds) {
    auto *s = (PrSource *)data;
    std::lock_guard<std::mutex> lk(s->mu);
    if (!s->loaded)
        return;

    s->last_tick_ns = os_gettime_ns();

    // 工程文件被改过（编辑器保存 / 用户拿别的工具另存）就自己重载，
    // 否则时间轴上挪了片段、画面还停在旧位置。每秒查一次，代价就是一次 stat。
    if (s->loaded && os_gettime_ns() >= s->next_stat_ns) {
        s->next_stat_ns = os_gettime_ns() + 1000000000LL;
        struct stat st;
        if (stat(s->project_path.c_str(), &st) == 0) {
            long long now_stamp =
                (long long)st.st_mtime * 1000000LL + (long long)(st.st_size & 0xFFFFFF);
            if (s->proj_stamp != 0 && now_stamp != s->proj_stamp) {
                blog(LOG_INFO, "[prproj] 工程文件有变化，自动重载");
                do_load(s);
                if (!s->loaded)
                    return;
            }
        }
    }

    // 时间轴由音频泵驱动（按 48k 样本匀速走），画面卡多久都不影响它
    if (s->playing.load()) {
        double p = s->apos.load();
        double dur = s->aduration.load();
        if (p >= 0 && (dur <= 0 || p <= dur + 0.5))
            s->pos = p;
    }

    sync_layers(s);   // 只管视频层
    pump_video(s);
    UNUSED_PARAMETER(seconds);
}

static void pr_render(void *data, gs_effect_t *effect) {
    auto *s = (PrSource *)data;
    int64_t t_r0 = (int64_t)os_gettime_ns();
    std::lock_guard<std::mutex> lk(s->mu);

    const bool down = s->rscale < 0.999;
    int iw = (int)lround((double)s->canvas_w * s->rscale);
    int ih = (int)lround((double)s->canvas_h * s->rscale);
    if (iw < 2 || ih < 2) {
        iw = s->canvas_w;
        ih = s->canvas_h;
    }

    // 降采样合成：15 层先在小 FBO 里叠（sprite 填充量按面积降 9 倍），
    // 最后一次放大贴到画布。平板是软件渲染，填充率就是命门。
    bool in_fbo = false;
    if (down) {
        if (!s->tr)
            s->tr = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
        if (s->tr) {
            gs_texrender_reset(s->tr);
            if (gs_texrender_begin(s->tr, (uint32_t)iw, (uint32_t)ih)) {
                in_fbo = true;
                vec4 black = {0.0f, 0.0f, 0.0f, 1.0f};
                gs_clear(GS_CLEAR_COLOR, &black, 1.0f, 0);
            }
        }
    }

    if (!in_fbo) {
        // 黑底（全分辨率直接画）
        gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
        if (solid) {
            gs_technique_t *tech = gs_effect_get_technique(solid, "Solid");
            vec4 black = {0.0f, 0.0f, 0.0f, 1.0f};
            gs_effect_set_vec4(gs_effect_get_param_by_name(solid, "color"), &black);
            gs_technique_begin(tech);
            gs_technique_begin_pass(tech, 0);
            gs_draw_sprite(nullptr, 0, s->canvas_w, s->canvas_h);
            gs_technique_end_pass(tech);
            gs_technique_end(tech);
        }
    }

    int lay_tex = 0, lay_drawn = 0;
    if (s->loaded) {
        for (auto &l : s->vlayers) {
            // 纹理上传放在这里：render 有 graphics 上下文，纹理才真正生效
            if (l->has_pend) {
                l->pl = l->pend_pl;
                pix_touch(l->pend, apoe::onnx::Stage::Render, apoe::fx::Stage::Render);
                upload_layer_texture(l.get(), l->pend);
                l->has_pend = false;
            }
            if (!l->tex)
                continue;
            ++lay_tex;
            // 逐帧重算几何：关键帧动画（位置/缩放/透明度）实时生效
            pr::Placement dpl = l->pl;
            bool need_alpha = false;
            double st_cache = 100.0;
            if (l->clip_idx >= 0 && l->clip_idx < (int)s->tl.clips.size()) {
                const pr::Clip &c = s->tl.clips[l->clip_idx];
                pr::ClipState st = pr::state_at(c, s->pos);
                dpl = pr::placement_of(c, st, iw, ih, s->tl.width, s->tl.height);
                need_alpha = st.opacity < 99.9;
                st_cache = st.opacity;
            }
            if (st_cache < 0.5)
                continue;  // 全透明层：不画，省一次全屏混合
            ++lay_drawn;
            if (need_alpha) {
                gs_blend_state_push();
                gs_blend_function(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA);
            }
            // 用 base effect 手动画（obs_source_draw 在这个 build 上不出图）
            gs_effect_t *de = obs_get_base_effect(OBS_EFFECT_DEFAULT);
            gs_eparam_t *imgp = de ? gs_effect_get_param_by_name(de, "image") : nullptr;
            if (de && imgp) {
                gs_effect_set_texture(imgp, l->tex);
                gs_matrix_push();
                gs_matrix_translate3f((float)dpl.ox, (float)dpl.oy, 0.0f);
                uint32_t dw = (uint32_t)(dpl.box_w > 2.0 ? dpl.box_w : 2.0);
                uint32_t dh = (uint32_t)(dpl.box_h > 2.0 ? dpl.box_h : 2.0);
                while (gs_effect_loop(de, "Draw"))
                    gs_draw_sprite(l->tex, 0, dw, dh);
                gs_matrix_pop();
            }
            if (need_alpha)
                gs_blend_state_pop();
        }
    }

    if (in_fbo) {
        gs_texrender_end(s->tr);
        gs_texture_t *t = gs_texrender_get_texture(s->tr);
        gs_effect_t *de = obs_get_base_effect(OBS_EFFECT_DEFAULT);
        gs_eparam_t *imgp = de ? gs_effect_get_param_by_name(de, "image") : nullptr;
        if (t && imgp) {
            // texrender_end 只恢复了投影，视口还是 FBO 的小尺寸 ——
            // 不显式改回来，贴图会被裁在左上角那一小块
            gs_set_viewport(0, 0, s->canvas_w, s->canvas_h);
            gs_ortho(0.0f, (float)s->canvas_w, (float)s->canvas_h, 0.0f, -100.0f, 100.0f);
            gs_effect_set_texture(imgp, t);
            gs_matrix_push();
            gs_matrix_identity();
            gs_blend_state_push();
            gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);   // 直接覆盖，不做混合
            while (gs_effect_loop(de, "Draw"))
                gs_draw_sprite(t, 0, (uint32_t)s->canvas_w, (uint32_t)s->canvas_h);
            gs_blend_state_pop();
            gs_matrix_pop();
        }
    }

    // 出图健康度：真实渲染帧率 + 单帧耗时（弱机优化的唯一可信指标）
    {
        int64_t now = (int64_t)os_gettime_ns();
        ++s->rstat_n;
        s->rstat_us += (now - t_r0) / 1000;
        if (!s->rstat_t0)
            s->rstat_t0 = now;
        if (now - s->rstat_t0 >= 5000000000LL) {
            double sec = (double)(now - s->rstat_t0) / 1e9;
            blog(LOG_INFO,
                 "[prproj] 出图 %.1fs：%d 帧（%.2f fps）/ 平均 %.2f ms/帧（对外 %dx%d，内部 %dx%d，%zu 层 / 纹理 %d / 实画 %d）",
                 sec, s->rstat_n, s->rstat_n / sec,
                 (double)s->rstat_us / (double)s->rstat_n / 1000.0, s->canvas_w, s->canvas_h, iw, ih,
                 s->vlayers.size(), lay_tex, lay_drawn);
            s->rstat_t0 = now;
            s->rstat_n = 0;
            s->rstat_us = 0;
        }
    }
    UNUSED_PARAMETER(effect);
}

static void pr_activate(void *data) {
    auto *s = (PrSource *)data;
    std::lock_guard<std::mutex> lk(s->mu);
    s->last_tick_ns = os_gettime_ns();
    s->active.store(true);
    s->agen.fetch_add(1);   // 让音频泵重新对齐
}
static void pr_deactivate(void *data) {
    auto *s = (PrSource *)data;
    s->active.store(false);
    std::lock_guard<std::mutex> lk(s->mu);
    destroy_video_layers(s);
    destroy_audio_layers(s);
}

static void pr_defaults(obs_data_t *settings) {
    obs_data_set_default_string(settings, "canvas", "");
    obs_data_set_default_bool(settings, "loop", true);
}

static obs_properties_t *pr_properties(void *data) {
    obs_properties_t *p = obs_properties_create();
    obs_properties_add_path(p, "project", "工程文件 (.prproj)", OBS_PATH_FILE,
                            "Premiere 工程 (*.prproj)", nullptr);
    obs_properties_add_path(p, "media_root", "素材根目录（找不到素材时来这里按文件名找）",
                            OBS_PATH_DIRECTORY, nullptr, nullptr);
    obs_properties_add_bool(p, "use_proxy",
                            "使用代理剪辑模式（4K/高码率工程：解码走 720p 代理；建议同时把输出画布设成 1280x720）");
    obs_properties_add_path(p, "proxy_dir", "代理目录（放与素材同名的代理文件，按文件名匹配）",
                            OBS_PATH_DIRECTORY, nullptr, nullptr);
    obs_properties_add_text(p, "canvas", "输出画布（留空 = 用工程画布，例如 1920x1080）",
                            OBS_TEXT_DEFAULT);
    obs_properties_add_bool(p, "loop", "循环播放");
    obs_properties_add_button(p, "reload", "重新载入工程", [](obs_properties_t *, obs_property_t *,
                                                              void *d) {
        auto *s = (PrSource *)d;
        std::lock_guard<std::mutex> lk(s->mu);
        do_load(s);
        return true;
    });
    obs_properties_add_button(p, "restart", "从头播放", [](obs_properties_t *, obs_property_t *, void *d) {
        auto *s = (PrSource *)d;
        std::lock_guard<std::mutex> lk(s->mu);
        seek_to(s, 0);
        s->playing = true;
        return true;
    });
    obs_properties_add_button(p, "toggle", "暂停 / 继续", [](obs_properties_t *, obs_property_t *,
                                                           void *d) {
        auto *s = (PrSource *)d;
        std::lock_guard<std::mutex> lk(s->mu);
        s->playing = !s->playing;
        for (auto &l : s->vlayers)
            l->dec.set_paused(!s->playing);
        s->last_tick_ns = os_gettime_ns();
        return true;
    });

    if (data) {
        auto *s = (PrSource *)data;
        std::string msg;
        if (!s->load_error.empty())
            msg = "错误：" + s->load_error;
        else if (!s->loaded)
            msg = "未载入";
        else {
            int anim = 0, kf = 0, remap = 0;
            for (const auto &c : s->tl.clips) {
                if (c.animated())
                    ++anim;
                kf += c.keyframe_count();
                if (c.has_time_remap())
                    ++remap;
            }
            msg = "已载入：" + std::to_string((int)s->tl.clips.size()) + " 个片段，" +
                  std::to_string((int)s->tl.audio_clips.size()) + " 条音频，" +
                  std::to_string((int)s->tl.duration) + " 秒";
            if (kf)
                msg += "｜关键帧 " + std::to_string(kf) + " 个（" + std::to_string(anim) + " 个动画片段" +
                       (remap ? "，含时间重映射 " + std::to_string(remap) : "") + "）";
            if (!s->warnings_joined.empty())
                msg += " ｜ 注意：" + s->warnings_joined;
        }
        obs_properties_add_text(p, "status", msg.c_str(), OBS_TEXT_INFO);
    }
    return p;
}

static void pr_get_defaults(obs_data_t *settings) { pr_defaults(settings); }

}  // namespace

obs_source_info prproj_source_info = {
    .id = SRC_ID,
    .type = OBS_SOURCE_TYPE_INPUT,
    .output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW,
    .get_name = pr_name,
    .create = pr_create,
    .destroy = pr_destroy,
    .get_width = pr_width,
    .get_height = pr_height,
    .get_defaults = pr_get_defaults,
    .get_properties = pr_properties,
    .update = pr_update,
    .activate = pr_activate,
    .deactivate = pr_deactivate,
    .video_tick = pr_tick,
    .video_render = pr_render,
};
