#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// 效果插件的发现与自描述（数据全量透传给面板）
//
// 一个"效果插件"就是目录里的一个可执行文件。启动时加 --apoe-probe，
// 它往 stdout 打一行 JSON 自报家门；不打也能用（名字取文件名）。
//
// 认得的字段（都可选，api 建议写）：
//   {"api":1,"name":"invert","version":"1.0","desc":"反色","vendor":"me",
//    "params":[
//      {"key":"gain","label":"强度","type":"float","default":"1.0",
//       "min":0,"max":2,"step":0.05,"desc":"0=原样，1=全灰"},
//      {"key":"mode","label":"模式","type":"enum","default":"avg",
//       "options":["avg","luma","max"]},
//      {"key":"flip","label":"水平翻转","type":"bool","default":"0"},
//      {"key":"lut","label":"LUT 路径","type":"text","default":""}
//    ]}
//
// 除了上面这些，probe 输出的**原始 JSON 全文**也原样存进 PluginInfo::raw_json，
// 面板直接把这坨文本显示出来 —— 插件想加什么自定义字段都能被看到，不用改 APOE。
// ─────────────────────────────────────────────────────────────────────────────

#include <string>
#include <vector>

namespace apoe {
namespace fx {

// 参数类型：float / int / bool / text / enum（写错了按 text 处理）
struct ParamSpec {
    std::string key;
    std::string label;
    std::string type = "text";
    std::string def;
    double min = 0, max = 0;   // min==max 表示没约束
    double step = 0;           // 0 = 用默认步长
    std::vector<std::string> options;  // type=enum
    std::string desc;
};

struct PluginInfo {
    std::string path;      // 绝对路径
    std::string name;      // 显示名（probe 给的，或文件名）
    std::string version;
    std::string desc;
    std::string vendor;
    int api = 0;           // 0 = 没声明（按 1 处理）
    bool probed = false;   // --apoe-probe 成功
    std::string error;     // probe 失败原因（不影响手动强制启用）
    std::string raw_json;  // probe 原样输出（面板"全部透传"直接显示）
    std::vector<ParamSpec> params;
};

// 是不是"能直接 exec"的普通文件。
// POSIX 看权限位（脚本没 x 位就是明确失败，不猜解释器）；
// Windows 看扩展名 .exe/.bat/.cmd。
bool is_executable_file(const std::string &path);

// 默认目录：$APOE_FX_DIR > <配置目录>/obs-prproj-source/fx
std::string default_fx_dir();

// 单独探一个文件
PluginInfo probe_one(const std::string &path, int probe_timeout_ms = 1200);

// 扫目录（不递归），按文件名排序，逐个 probe
std::vector<PluginInfo> scan_dir(const std::string &dir, int probe_timeout_ms = 1200);

}  // namespace fx
}  // namespace apoe
