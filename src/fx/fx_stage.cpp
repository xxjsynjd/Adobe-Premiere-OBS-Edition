// 效果插件链实现：工作线程 + 双缓冲，渲染线程只 memcpy。
#include "fx_stage.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <cstdio>
#include <thread>

#include "fx_plugin.hpp"
#include "fx_proc.hpp"

namespace apoe {
namespace fx {

const char *stage_name(Stage s) {
    switch (s) {
        case Stage::Off: return "关闭";
        case Stage::Decode: return "解码后";
        case Stage::Render: return "渲染时";
        case Stage::Both: return "两者";
        default: return "?";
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

namespace {

std::string base_name(const std::string &path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

}  // namespace

// ───────────────────────────── 实现 ─────────────────────────────
struct Runtime::Impl {
    mutable std::mutex mu;
    std::condition_variable cv;
    std::thread worker;
    bool stop = false;

    Cfg cfg;
    Stats st;

    // 渲染线程 → 工作线程
    std::vector<uint8_t> in_buf;
    int in_w = 0, in_h = 0;
    uint64_t in_gen = 0;

    // 工作线程 → 渲染线程
    std::vector<uint8_t> out_buf;
    int out_w = 0, out_h = 0;
    uint64_t out_gen = 0;
    uint64_t taken_gen = 0;

    // 工作线程私有
    uint64_t work_gen = 0;
    std::vector<uint8_t> work;   // 输入帧的副本
    std::vector<uint8_t> tmp;    // 链上中间结果（与 work 交替）
    std::vector<Proc *> procs;
    int cur_w = 0, cur_h = 0;

    void kill_chain_locked() {
        for (auto *p : procs) {
            p->stop();
            delete p;
        }
        procs.clear();
        st.chain.clear();
        st.links.clear();
        cur_w = cur_h = 0;
    }

    // 建链（工作线程里调用，不能持 mu —— start 可能阻塞在 exec 上）
    bool ensure_chain(int w, int h, std::string &err) {
        std::vector<ChainEntry> chain;
        int fps = 30;
        {
            std::lock_guard<std::mutex> lk(mu);
            chain = cfg.chain;
            fps = cfg.fps;
        }
        if (!procs.empty() && cur_w == w && cur_h == h && procs.size() == chain.size()) {
            bool all_alive = true;
            for (auto *p : procs)
                if (!p->alive())
                    all_alive = false;
            if (all_alive)
                return true;
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            kill_chain_locked();
        }
        if (chain.empty()) {
            err = "链里没有插件";
            return false;
        }

        std::vector<Proc *> made;
        std::vector<std::string> names;
        std::vector<LinkStat> links;
        for (const auto &ent : chain) {
            const std::string &p = ent.path;
            Launch l;
            l.path = p;
            l.args = {"--w", std::to_string(w), "--h", std::to_string(h), "--fps",
                      std::to_string(fps)};
            l.env.push_back({"APOE_FX_W", std::to_string(w)});
            l.env.push_back({"APOE_FX_H", std::to_string(h)});
            l.env.push_back({"APOE_FX_FPS", std::to_string(fps)});
            l.env.push_back({"APOE_FX_FMT", "rgba8"});
            for (const auto &kv : ent.params)
                l.env.push_back({"APOE_PARAM_" + kv.first, kv.second});
            auto *pr = new Proc;
            std::string e;
            if (!pr->start(l, e)) {
                err = base_name(p) + " 启动失败：" + e;
                delete pr;
                for (auto *q : made) {
                    q->stop();
                    delete q;
                }
                return false;
            }
            made.push_back(pr);
            names.push_back(base_name(p));
            LinkStat ls;
            ls.path = p;
            ls.name = base_name(p);
            links.push_back(ls);
        }

        std::lock_guard<std::mutex> lk(mu);
        procs = made;
        cur_w = w;
        cur_h = h;
        st.chain = names;
        st.links = links;
        return true;
    }

    void loop() {
        for (;;) {
            int w = 0, h = 0;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stop || in_gen != work_gen; });
                if (stop)
                    return;
                work_gen = in_gen;
                w = in_w;
                h = in_h;
                if (w <= 0 || h <= 0)
                    continue;
                size_t n = (size_t)w * h * 4;
                if (work.size() != n)
                    work.resize(n);
                std::memcpy(work.data(), in_buf.data(), n);
                ++st.processed;  // 先记"接到了一帧"，处理失败再单独计 errors
            }
            if (work.empty())
                continue;

            const bool dbg = getenv("APOE_FX_DEBUG") != nullptr;
            if (dbg)
                fprintf(stderr, "[fx] in_w=%d in_h=%d first=%u,%u,%u n=%zu procs=%zu\n", w, h,
                        work[0], work[1], work[2], work.size(), procs.size());
            auto t0 = std::chrono::steady_clock::now();
            std::string err;
            if (!ensure_chain(w, h, err)) {
                std::lock_guard<std::mutex> lk(mu);
                ++st.errors;
                ++st.restarts;
                st.last_error = err;
                // 退避一下，别在"链建不起来"时空转烧 CPU
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                continue;
            }

            const size_t n = (size_t)w * h * 4;
            if (tmp.size() != n)
                tmp.resize(n);

            bool ok = true;
            std::vector<Proc *> cur_procs;
            {
                std::lock_guard<std::mutex> lk(mu);
                cur_procs = procs;
            }
            std::vector<uint8_t> *a = &work, *b = &tmp;
            int idx = 0;
            for (auto *p : cur_procs) {
                auto p0 = std::chrono::steady_clock::now();
                bool one = p->write_all(a->data(), n, err) && p->read_all(b->data(), n, err);
                double pms = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - p0)
                                 .count();
                {
                    std::lock_guard<std::mutex> lk(mu);
                    if (idx < (int)st.links.size()) {
                        LinkStat &ls = st.links[idx];
                        ls.frames++;
                        ls.last_ms = pms;
                        ls.avg_ms = ls.frames > 1 ? (ls.avg_ms * 0.9 + pms * 0.1) : pms;
                        if (!one)
                            ls.last_error = err;
                    }
                }
                if (!one) {
                    ok = false;
                    break;
                }
                ++idx;
                std::swap(a, b);
            }
            if (dbg)
                fprintf(stderr, "[fx] out first=%u,%u,%u (a->%s)\n", (*a)[0], (*a)[1], (*a)[2],
                        (a == &work) ? "work" : "tmp");
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

            std::lock_guard<std::mutex> lk(mu);
            st.last_ms = ms;
            st.avg_ms = st.avg_ms * 0.9 + ms * 0.1;
            if (!ok) {
                ++st.errors;
                st.last_error = err;
                kill_chain_locked();
                ++st.restarts;
                continue;
            }
            // 结果在 *a 里（偶数个插件时换回来了）
            out_buf.swap(*a);
            if (out_buf.size() != n)
                out_buf.resize(n);
            out_w = w;
            out_h = h;
            ++out_gen;
            st.w = w;
            st.h = h;
        }
    }
};

Runtime &Runtime::get() {
    static Runtime r;
    return r;
}

Runtime::Runtime() : impl_(new Impl) {}

Runtime::~Runtime() {
    shutdown();
    delete impl_;
}

bool Runtime::configure(const Cfg &cfg, std::string &err) {
    shutdown();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->cfg = cfg;
        impl_->st = Stats();
        impl_->in_gen = impl_->work_gen = impl_->out_gen = impl_->taken_gen = 0;
        impl_->in_w = impl_->in_h = 0;
        impl_->stop = false;
    }
    if (cfg.stage == Stage::Off)
        return true;
    if (cfg.chain.empty()) {
        err = "没有选中任何效果插件";
        return false;
    }
    impl_->worker = std::thread([this] { impl_->loop(); });
    return true;
}

void Runtime::shutdown() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
    }
    impl_->cv.notify_all();
    if (impl_->worker.joinable())
        impl_->worker.join();
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->kill_chain_locked();
        impl_->stop = false;
        impl_->in_gen = impl_->work_gen = 0;
    }
}

bool Runtime::active() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->cfg.stage != Stage::Off;
}

bool Runtime::active_for(Stage s) const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Stage c = impl_->cfg.stage;
    if (c == Stage::Off)
        return false;
    if (s == Stage::Decode)
        return c == Stage::Decode || c == Stage::Both;
    if (s == Stage::Render)
        return c == Stage::Render || c == Stage::Both;
    return false;
}

Cfg Runtime::cfg() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->cfg;
}

Stats Runtime::stats() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->st;
}

bool Runtime::process(uint8_t *rgba, int w, int h, Stage at, std::string *err) {
    if (!rgba || w <= 0 || h <= 0)
        return false;
    bool touched = false;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->cfg.stage == Stage::Off)
            return false;
        Stage c = impl_->cfg.stage;
        bool want = (at == Stage::Decode) ? (c == Stage::Decode || c == Stage::Both)
                                          : (c == Stage::Render || c == Stage::Both);
        if (!want || impl_->stop)
            return false;

        const size_t n = (size_t)w * h * 4;

        // 1) 先把"这一帧的原图"交给工作线程（必须在覆盖 rgba 之前拷！）
        if (impl_->in_gen != impl_->work_gen)
            ++impl_->st.dropped;  // 上一帧还没处理完就被这一帧覆盖
        if (impl_->in_buf.size() != n)
            impl_->in_buf.resize(n);
        std::memcpy(impl_->in_buf.data(), rgba, n);
        impl_->in_w = w;
        impl_->in_h = h;
        ++impl_->in_gen;
        ++impl_->st.submitted;

        // 2) 再把上次的处理结果盖回去（尺寸对得上才用）
        if (impl_->out_gen != impl_->taken_gen && impl_->out_w == w && impl_->out_h == h &&
            impl_->out_buf.size() == n) {
            std::memcpy(rgba, impl_->out_buf.data(), n);
            impl_->taken_gen = impl_->out_gen;
            ++impl_->st.taken;
            touched = true;
        }
        if (err)
            err->clear();
    }
    impl_->cv.notify_one();
    return touched;
}

// ───────────────────────────── 配置落盘 ─────────────────────────────
std::string default_cfg_path() {
    if (const char *e = getenv("APOE_FX_CFG"))
        if (*e)
            return e;
#ifdef _WIN32
    if (const char *a = getenv("APPDATA"))
        return std::string(a) + "\\obs-studio\\plugin_config\\obs-prproj-source\\fx.ini";
#else
    if (const char *x = getenv("XDG_CONFIG_HOME"))
        if (*x)
            return std::string(x) + "/obs-studio/plugin_config/obs-prproj-source/fx.ini";
    if (const char *h = getenv("HOME"))
        return std::string(h) + "/.config/obs-studio/plugin_config/obs-prproj-source/fx.ini";
#endif
    return "fx.ini";
}

bool save_cfg(const std::string &path, const Cfg &cfg, std::string &err) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        err = "写不了 " + path;
        return false;
    }
    f << "stage=" << (int)cfg.stage << "\n";
    f << "dir=" << cfg.dir << "\n";
    f << "fps=" << cfg.fps << "\n";
    f << "verbose=" << (cfg.verbose ? 1 : 0) << "\n";
    for (const auto &e : cfg.chain) {
        f << "[plugin]\n";
        f << "path=" << e.path << "\n";
        for (const auto &kv : e.params)
            f << "param." << kv.first << "=" << kv.second << "\n";
    }
    return true;
}

bool load_cfg(const std::string &path, Cfg &cfg, std::string &err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "没有配置文件 " + path;
        return false;
    }
    cfg = Cfg();
    std::string line;
    ChainEntry *cur = nullptr;  // 指向当前 [plugin] 段
    std::vector<std::pair<std::string, std::string>> legacy_params;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        if (line == "[plugin]") {
            cfg.chain.push_back(ChainEntry());
            cur = &cfg.chain.back();
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (k == "stage")
            cfg.stage = stage_from_int(atoi(v.c_str()));
        else if (k == "dir")
            cfg.dir = v;
        else if (k == "fps")
            cfg.fps = atoi(v.c_str());
        else if (k == "verbose")
            cfg.verbose = (atoi(v.c_str()) != 0);
        else if (k == "path") {
            if (!cur) {  // 老格式兜底：没有 [plugin] 也能读
                cfg.chain.push_back(ChainEntry());
                cur = &cfg.chain.back();
            }
            cur->path = v;
        } else if (k.rfind("param.", 0) == 0) {
            auto kv = std::make_pair(k.substr(6), v);
            if (cur)
                cur->params.push_back(kv);
            else
                legacy_params.push_back(kv);
        } else if (k == "plugin") {
            // 1.5.0 的老键：plugin=<路径>，没有自己的参数
            cfg.chain.push_back(ChainEntry());
            cfg.chain.back().path = v;
            cur = &cfg.chain.back();
        }
    }
    // 老格式的全局 param.* 一律补给没参数的插件（迁移友好）
    if (!legacy_params.empty()) {
        for (auto &e : cfg.chain)
            if (e.params.empty())
                e.params = legacy_params;
    }
    for (auto it = cfg.chain.begin(); it != cfg.chain.end();) {
        if (it->path.empty())
            it = cfg.chain.erase(it);
        else
            ++it;
    }
    if (cfg.fps <= 0)
        cfg.fps = 30;
    return true;
}

}  // namespace fx
}  // namespace apoe
