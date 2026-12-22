#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// 效果插件链：把指定目录下的可执行文件当效果插件串起来，挂在解码/渲染两处。
//
// 关键是**不阻塞渲染线程**：
//   process() 只做"取上次结果 + 拷一份当前帧进去"，全程 memcpy，不碰管道；
//   真正跟插件进程来回的是内部一个工作线程。
// 代价是画面比音视频晚一帧；插件慢到 5fps 也无所谓，OBS 自己不会跟着卡，
// 只是这段画面变成 5fps（中间帧被覆盖丢弃，stats.dropped 里有计数）。
// ─────────────────────────────────────────────────────────────────────────────

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace apoe {
namespace fx {

enum class Stage {
    Off = 0,
    Decode = 1,
    Render = 2,
    Both = 3,
};

const char *stage_name(Stage s);
Stage stage_from_int(int v);

// 链上的一节：一个插件 + 它自己的参数（以 APOE_PARAM_<key> 注入，互相不串）
struct ChainEntry {
    std::string path;
    std::vector<std::pair<std::string, std::string>> params;
};

struct Cfg {
    Stage stage = Stage::Off;
    std::string dir;                 // 扫描目录（空 = default_fx_dir()）
    std::vector<ChainEntry> chain;   // 按顺序串联
    int fps = 30;
    bool verbose = false;
};

// 单个插件的运行数据（面板逐行显示，跟 PR 的效果控件一个意思）
struct LinkStat {
    std::string path;
    std::string name;
    uint64_t frames = 0;    // 过手帧数
    double last_ms = 0;     // 最近一次 write+read 往返
    double avg_ms = 0;
    std::string last_error;
};

struct Stats {
    uint64_t submitted = 0;  // 渲染线程递交的帧数
    uint64_t processed = 0;  // 完整过完链的帧数
    uint64_t taken = 0;      // 被渲染线程取走的帧数
    uint64_t dropped = 0;    // 递交时上一帧还没处理完，直接覆盖掉的
    uint64_t restarts = 0;   // 链重启次数（尺寸变化 / 插件崩了）
    uint64_t errors = 0;
    double last_ms = 0;
    double avg_ms = 0;
    int w = 0, h = 0;
    std::vector<std::string> chain;  // 当前链里各插件的名字
    std::vector<LinkStat> links;     // 逐级统计
    std::string last_error;
};

class Runtime {
public:
    static Runtime &get();

    bool configure(const Cfg &cfg, std::string &err);  // 重建工作线程与链
    void shutdown();

    bool active() const;
    bool active_for(Stage s) const;
    Cfg cfg() const;
    Stats stats() const;

    // 就地处理一帧 RGBA。返回 true 表示像素被换成了"上一帧的处理结果"。
    bool process(uint8_t *rgba, int w, int h, Stage at, std::string *err = nullptr);

private:
    Runtime();
    Runtime(const Runtime &) = delete;
    Runtime &operator=(const Runtime &) = delete;
    ~Runtime();

    struct Impl;
    Impl *impl_ = nullptr;
};

// 配置落盘（与 onnx.ini 同目录的 fx.ini）
std::string default_cfg_path();
bool save_cfg(const std::string &path, const Cfg &cfg, std::string &err);
bool load_cfg(const std::string &path, Cfg &cfg, std::string &err);

}  // namespace fx
}  // namespace apoe
