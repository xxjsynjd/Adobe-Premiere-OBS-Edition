// decoder.cpp
#include "decoder.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <unistd.h>
#include <zlib.h>

namespace pr {

// ───────────────────────── 命令构造 ─────────────────────────
static std::string fmt_d(double v) {
    char b[64];
    snprintf(b, sizeof(b), "%.4f", v);
    return b;
}

// 与 APPE 的 pr_render.py 保持一致：scale → rotate → format=rgba → alpha
static std::string build_filter(const LayerOpts &o) {
    std::vector<std::string> chain;
    int bw = o.box_w > 1 ? o.box_w - o.box_w % 2 : 0;
    int bh = o.box_h > 1 ? o.box_h - o.box_h % 2 : 0;
    int sw = o.out_w > 1 ? o.out_w - o.out_w % 2 : bw;
    int sh = o.out_h > 1 ? o.out_h - o.out_h % 2 : bh;

    // 帧率上限放在最前：先丢帧，再缩放/旋转，CPU 最省
    if (o.fps_cap > 0.5)
        chain.push_back("fps=" + fmt_d(o.fps_cap));
    if (sw > 1 && sh > 1)
        chain.push_back("scale=" + std::to_string(sw) + ":" + std::to_string(sh) + ":flags=bilinear");
    chain.push_back("setsar=1");
    if (std::fabs(o.rotation) > 1e-6) {
        double rad = o.rotation * M_PI / 180.0;
        char b[128];
        snprintf(b, sizeof(b), "rotate=%.6f:ow=rotw(%.6f):oh=roth(%.6f):c=none", rad, rad, rad);
        chain.push_back(b);
        // 旋转后的包围盒可能差 1px，强制成我们算好的尺寸，保证 rawvideo 帧长可预测
        if (bw > 1 && bh > 1)
            chain.push_back("scale=" + std::to_string(bw) + ":" + std::to_string(bh) + ":flags=bilinear");
    }
    chain.push_back("format=rgba");
    if (o.opacity < 99.9) {
        char b[64];
        snprintf(b, sizeof(b), "colorchannelmixer=aa=%.4f", std::max(0.0, o.opacity / 100.0));
        chain.push_back(b);
    }
    std::string s;
    for (size_t i = 0; i < chain.size(); ++i) {
        if (i)
            s += ",";
        s += chain[i];
    }
    return s;
}

std::string build_layer_argv_shell(const LayerOpts &o, bool realtime) {
    std::string cmd = "ffmpeg -nostdin -v error -hide_banner";
    double dur = o.dur_sec > 0 ? o.dur_sec : 0.0;
    if (o.still) {
        cmd += " -loop 1 -framerate " + fmt_d(o.fps > 0 ? o.fps : 30);
        cmd += " -t " + fmt_d(dur + 1.0);
        cmd += " -i '" + o.file + "'";
    } else {
        // 解码端省算力：预览只要 320 宽的像素，
        // 1) 限 2 线程，避免 15 个 ffmpeg 抢 8 核互相打断
        // 2) 跳过环路滤波（deblocking），h264 解码里最贵的环节，缩小后肉眼看不出
        cmd += " -threads 2 -skip_loop_filter all";
        if (realtime)
            cmd += " -re";
        if (o.in_sec > 0.001)
            cmd += " -ss " + fmt_d(o.in_sec);
        cmd += " -i '" + o.file + "'";
        if (dur > 0)
            cmd += " -t " + fmt_d(dur);
    }
    cmd += " -an -sn -dn -vf '" + build_filter(o) + "'";
    cmd += " -f rawvideo -pix_fmt rgba -";
    return cmd;
}

// ───────────────────────── 子进程 ─────────────────────────
static bool spawn(const std::string &shell_cmd, pid_t &pid, int &rfd) {
    int fds[2];
    if (pipe(fds) != 0)
        return false;
    pid_t p = fork();
    if (p < 0) {
        close(fds[0]);
        close(fds[1]);
        return false;
    }
    if (p == 0) {
        // 子进程
        setpgid(0, 0);
        dup2(fds[1], STDOUT_FILENO);
        close(fds[0]);
        close(fds[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        setpriority(PRIO_PROCESS, 0, 10);  // 画面解码让路给音频泵
        execl("/bin/sh", "sh", "-c", shell_cmd.c_str(), (char *)nullptr);
        _exit(127);
    }
    // 父进程
    close(fds[1]);
    pid = p;
    rfd = fds[0];
    return true;
}

static void kill_proc(pid_t pid) {
    if (pid <= 0)
        return;
    kill(-pid, SIGKILL);
    kill(pid, SIGKILL);
    // 必须真回收：之前用 WNOHANG 一次性尝试，SIGKILL 还没落地就返回，
    // 十几分钟下来 op 进程下堆了两百多个 <defunct>，内存和进程表全被占住
    int st = 0;
    for (int i = 0; i < 60; ++i) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || r < 0)
            return;
        usleep(3000);
    }
}

static bool read_full(int fd, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, buf + got, n - got);
        if (r <= 0) {
            if (r < 0 && errno == EINTR)
                continue;
            return false;
        }
        got += (size_t)r;
    }
    return true;
}

// 探测输出尺寸：先跑一条 ffmpeg 只打印尺寸
static bool probe_out_size(const LayerOpts &o, int &w, int &h, std::string &err) {
    LayerOpts p = o;
    p.out_w = 0;
    p.out_h = 0;
    // 用 null 输出 + 打印 avframe 尺寸太啰嗦，这里直接用已知信息推断
    if (o.box_w > 1 && o.box_h > 1) {
        w = o.box_w - o.box_w % 2;
        h = o.box_h - o.box_h % 2;
        if (w > 1 && h > 1)
            return true;
    }
    err = "缺少输出尺寸";
    return false;
}

// ───────────────────────── LayerDecoder ─────────────────────────
LayerDecoder::~LayerDecoder() { stop(); }

bool LayerDecoder::start(const LayerOpts &o, bool realtime) {
    stop();
    int w = 0, h = 0;
    std::string perr;
    if (!probe_out_size(o, w, h, perr)) {
        err_ = perr;
        return false;
    }
    w_ = w;
    h_ = h;
    err_.clear();
    cmd_ = build_layer_argv_shell(o, realtime);

    if (!spawn(cmd_, pid_, fd_)) {
        err_ = "fork/pipe 失败";
        return false;
    }
    stop_.store(false);
    open_.store(true);
    th_ = std::thread(&LayerDecoder::loop, this);
    return true;
}

void LayerDecoder::stop() {
    if (th_.joinable()) {
        stop_.store(true);
        // 关掉读端，让阻塞的 read 返回
        if (fd_ >= 0) {
            int f = fd_;
            fd_ = -1;
            kill_proc(pid_);
            close(f);
        } else {
            kill_proc(pid_);
        }
        th_.join();
    } else {
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
        kill_proc(pid_);
    }
    pid_ = -1;
    open_.store(false);
}

void LayerDecoder::loop() {
    const size_t fsz = (size_t)w_ * (size_t)h_ * 4;
    std::vector<uint8_t> buf(fsz);
    while (!stop_.load()) {
        if (paused_.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        if (!read_full(fd_, buf.data(), fsz)) {
            break;
        }
        {
            std::lock_guard<std::mutex> lk(mx_);
            latest_.rgba.assign(buf.begin(), buf.end());
            latest_.w = w_;
            latest_.h = h_;
            latest_.seq = ++seq_;
        }
    }
    open_.store(false);
}

bool LayerDecoder::poll(uint64_t &last_seq, Frame &out) {
    std::lock_guard<std::mutex> lk(mx_);
    if (latest_.rgba.empty() || latest_.seq == last_seq)
        return false;
    out = latest_;
    last_seq = latest_.seq;
    return true;
}

// ───────────────────────── 离线单帧 ─────────────────────────
bool grab_frame(const LayerOpts &o, Frame &out, std::string &err) {
    int w = o.box_w > 0 ? o.box_w - o.box_w % 2 : 0;
    int h = o.box_h > 0 ? o.box_h - o.box_h % 2 : 0;
    if (w <= 1 || h <= 1) {
        err = "缺少输出尺寸";
        return false;
    }
    std::string cmd;
    if (o.still) {
        // 静帧不要 -loop 1，更不要 -ss：PNG 走了 -loop 1 之后，-ss 10 等于让 ffmpeg
        // 空转 250 帧 1080p PNG（实测单层 138 秒），画面一样是那一张。
        cmd = "ffmpeg -nostdin -v error -hide_banner -i '" + o.file + "'";
        cmd += " -frames:v 1 -an -sn -dn -vf '" + build_filter(o) + "' -f rawvideo -pix_fmt rgba -";
    } else {
        double at = o.in_sec;
        cmd = "ffmpeg -nostdin -v error -hide_banner";
        if (at > 0.001)
            cmd += " -ss " + fmt_d(at);
        cmd += " -i '" + o.file + "' -frames:v 1 -an -sn -dn -vf '" + build_filter(o) +
               "' -f rawvideo -pix_fmt rgba -";
    }

    pid_t pid;
    int fd;
    if (!spawn(cmd, pid, fd)) {
        err = "fork 失败";
        return false;
    }
    out.rgba.resize((size_t)w * h * 4);
    out.w = w;
    out.h = h;
    bool ok = read_full(fd, out.rgba.data(), out.rgba.size());
    close(fd);
    kill_proc(pid);
    if (!ok) {
        err = "ffmpeg 没吐出完整一帧";
        out.rgba.clear();
        return false;
    }
    return true;
}

// ───────────────────────── PNG 写出 ─────────────────────────
static void put32(std::vector<uint8_t> &v, uint32_t x) {
    v.push_back((uint8_t)(x >> 24));
    v.push_back((uint8_t)(x >> 16));
    v.push_back((uint8_t)(x >> 8));
    v.push_back((uint8_t)x);
}

static uint32_t crc_table[256];
static bool crc_ready = false;
static void crc_init() {
    if (crc_ready)
        return;
    for (uint32_t n = 0; n < 256; ++n) {
        uint32_t c = n;
        for (int k = 0; k < 8; ++k)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[n] = c;
    }
    crc_ready = true;
}
static uint32_t crc32_buf(const uint8_t *d, size_t n) {
    crc_init();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i)
        c = crc_table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void png_chunk(std::vector<uint8_t> &out, const char *type, const std::vector<uint8_t> &data) {
    put32(out, (uint32_t)data.size());
    std::vector<uint8_t> crcbuf;
    crcbuf.insert(crcbuf.end(), type, type + 4);
    crcbuf.insert(crcbuf.end(), data.begin(), data.end());
    out.insert(out.end(), crcbuf.begin(), crcbuf.end());
    put32(out, crc32_buf(crcbuf.data(), crcbuf.size()));
}

bool write_png(const std::string &path, const uint8_t *px, int w, int h, bool bgra) {
    // 原始行：filter 0 + RGB(A)
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 4 + 1) * h);
    for (int y = 0; y < h; ++y) {
        raw.push_back(0);
        const uint8_t *row = px + (size_t)y * w * 4;
        for (int x = 0; x < w; ++x) {
            uint8_t r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2], a = row[x * 4 + 3];
            if (bgra) {
                uint8_t t = r;
                r = b;
                b = t;
            }
            raw.push_back(r);
            raw.push_back(g);
            raw.push_back(b);
            raw.push_back(a);
        }
    }
    uLongf clen = compressBound((uLong)raw.size());
    std::vector<uint8_t> comp(clen);
    if (compress2(comp.data(), &clen, raw.data(), (uLong)raw.size(), 6) != Z_OK)
        return false;
    comp.resize(clen);

    std::vector<uint8_t> out;
    const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    out.insert(out.end(), sig, sig + 8);

    std::vector<uint8_t> ihdr;
    put32(ihdr, (uint32_t)w);
    put32(ihdr, (uint32_t)h);
    ihdr.push_back(8);  // bit depth
    ihdr.push_back(6);  // color type RGBA
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    png_chunk(out, "IHDR", ihdr);
    png_chunk(out, "IDAT", comp);
    png_chunk(out, "IEND", {});

    FILE *f = fopen(path.c_str(), "wb");
    if (!f)
        return false;
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
    return true;
}

}  // namespace pr
