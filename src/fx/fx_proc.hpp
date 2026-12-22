#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// 外部效果插件的进程通道（POSIX: pipe+fork+execve / Windows: CreatePipe+CreateProcessW）
//
// 为什么用"可执行文件"当插件：
//   写一个效果就是写一个能读 stdin、写 stdout 的程序 —— bash、python、C、Rust 都行，
//   不用碰 C++ ABI、不用和 OBS 的 libobs 版本绑定，崩溃也只死在自己进程里。
//   代价是每帧多一次管道拷贝 + 跨进程调度，所以调用方必须异步（见 fx_stage）。
//
// 协议（写死在 README「效果插件协议」一节，改这里必须同步改文档）：
//   启动        ：prog [--w W --h H --fps F]        环境里另有 APOE_FX_W/H/FPS/FMT/PARAM_*
//   自描述      ：prog --apoe-probe                  stdout 打一行 JSON，退出码 0
//   逐帧          ：stdin 读 W*H*4 字节 RGBA8（自上而下），stdout 写同样长度的一帧
//   日志          ：只能走 stderr，stdout 是纯帧数据通道
// ─────────────────────────────────────────────────────────────────────────────

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace apoe {
namespace fx {

struct Launch {
    std::string path;                                     // 可执行文件绝对路径
    std::vector<std::string> args;                        // 追加参数
    std::vector<std::pair<std::string, std::string>> env; // 追加环境变量
};

// 常驻子进程：双向管道
class Proc {
public:
    Proc();
    ~Proc();
    Proc(const Proc &) = delete;
    Proc &operator=(const Proc &) = delete;

    bool start(const Launch &l, std::string &err);
    bool write_all(const void *p, size_t n, std::string &err);
    bool read_all(void *p, size_t n, std::string &err);
    // 带超时读一块（给 --apoe-probe 这种"读一行就走"的场合用）。
    // 返回 >0 读到的字节数；0 = 超时；-1 = 出错或 EOF（err 里有原因）。
    int read_chunk(void *p, size_t cap, int timeout_ms, std::string &err);
    bool alive() const;
    void stop();

    int pid() const;
    // 最近一次非 0 退出码（没退出过是 0）
    int exit_code() const;

private:
    struct Impl;
    Impl *impl_ = nullptr;
};

// 一次性执行并收集输出（用于 --apoe-probe）。
// input 非空时写完立刻关 stdin；读到 EOF 或超时就返回。
bool capture(const Launch &l, const std::string &input, std::string &out, std::string &err,
             int timeout_ms = 2000, int *exit_code = nullptr);

}  // namespace fx
}  // namespace apoe
