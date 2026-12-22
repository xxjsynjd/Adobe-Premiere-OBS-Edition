#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// 效果插件的发现与自描述
//
// 一个"效果插件"就是目录里的一个可执行文件。启动时加 --apoe-probe，
// 它往 stdout 打一行 JSON 自报家门；不打也能用（名字取文件名）。
//
// 认得的 JSON 字段（都是可选的，api 建议写）：
//   {"api":1,"name":"invert","version":"1.0","desc":"反色",
//    "params":[{"key":"gain","label":"增益","default":"1.0"}]}
// ─────────────────────────────────────────────────────────────────────────────

#include <string>
#include <vector>

namespace apoe {
namespace fx {

struct Param {
    std::string key, label, def;
};

struct Plugin {
    std::string path;      // 绝对路径
    std::string name;      // 显示名（probe 给的，或文件名）
    std::string version;
    std::string desc;
    int api = 0;           // 0 = 没声明（按 1 处理）
    bool probed = false;   // --apoe-probe 成功
    std::string error;     // probe 失败原因（不影响手动强制启用）
    std::vector<Param> params;
};

// 是不是"能直接 exec"的普通文件。
// POSIX 看权限位 + shebang（脚本没 x 位时给个明确失败，不猜解释器）；
// Windows 看扩展名 .exe/.bat/.cmd。
bool is_executable_file(const std::string &path);

// 默认目录：$APOE_FX_DIR > <配置目录>/obs-prproj-source/fx
std::string default_fx_dir();

// 单独探一个文件
Plugin probe_one(const std::string &path, int probe_timeout_ms = 1200);

// 扫目录（不递归），按文件名排序，逐个 probe
std::vector<Plugin> scan_dir(const std::string &dir, int probe_timeout_ms = 1200);

}  // namespace fx
}  // namespace apoe
