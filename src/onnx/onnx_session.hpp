#pragma once
// ─────────────────────────────────────────────────────────────────────────────
// ONNX 推理封装（面向电脑：Windows / Linux x86_64）
//
// 设计取向：
//   1. 不硬链接 onnxruntime。运行时用 LoadLibrary/dlopen 现找现用，
//      找不到就是"ONNX 不可用"，插件照常跑，不会因为缺 dll 起不来。
//   2. 编译期只要 onnxruntime 的 C API 头（onnxruntime_c_api.h）。
//      没有头就编成 stub，GUI 里照样能看到面板，只是按钮灰掉。
//   3. Provider 走 v1 接口（CPU / CUDA / TensorRT / DirectML），
//      这几个函数在老版本 ORT 里一直存在，比 V2 的 KeyValuePairs 稳。
// ─────────────────────────────────────────────────────────────────────────────

#include <cstdint>
#include <string>
#include <vector>

#if defined(__has_include)
#if __has_include(<onnxruntime_c_api.h>)
#define APOE_HAVE_ORT 1
#endif
#endif

namespace apoe {
namespace onnx {

// 推理后端。Auto 会按 TensorRT > CUDA > DML > CPU 的顺序试着挂。
enum class Provider { Auto, CPU, CUDA, TensorRT, DirectML };

struct Options {
    std::string model_path;
    Provider provider = Provider::Auto;
    int device_id = 0;   // CUDA / DML 的设备号
    int threads = 0;     // 0 = 交给 ORT 自己决定
    bool verbose = false;
};

struct ModelInfo {
    std::string input_name;
    std::string output_name;
    std::vector<int64_t> input_shape;   // 期望 NCHW，动态维是 -1
    std::vector<int64_t> output_shape;
    std::string provider_used;          // 实际挂上的 provider
    std::string ort_version;
    int input_elems = 1;                // 输入的通道数（3 = RGB，1 = 灰度）
    std::string input_dtype = "float32"; // float32 / uint8
    bool dynamic = false;               // 尺寸是不是动态的
    int out_channels = 1;               // 输出通道（1 = mask，3 = 滤波图）
};

// 运行时是否可用（dll/so 能不能加载、api 能不能拿到）
bool runtime_available(std::string &version, std::string &err);

// 当前机器上能尝试的 provider 列表（会不会真正成功要 load 了才知道）
std::vector<std::string> known_providers();

// 把 provider 转成给人看的名字
const char *provider_name(Provider p);
Provider provider_from_string(const std::string &s);

// ── 会话 ──
class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;

    // 加载模型。失败返回 false，err 里是能看懂的原因。
    bool load(const Options &opt, std::string &err);
    void unload();

    bool ready() const { return sess_ != nullptr; }
    const ModelInfo &info() const { return info_; }

    // 推理一张前景 mask。
    //   rgb: HxW 的 RGB，按"平面"排（先 R 平面 w*h，再 G，再 B），值域 0..1
    //   mask: 输出 W*H 的 0..1 单通道
    // 模型输入尺寸和给的尺寸不一致时内部做最近邻缩放——抠像这种任务够用，
    // 而且省掉一条 lanczos 的开销。
    bool infer_mask(const float *rgb_planar, int w, int h, std::vector<float> &mask, std::string &err);

    // 推理一张 RGB 图（超分/降噪/去噪这类"进 3 通道出 3 通道"的模型）。
    //   in_rgb / out_rgb 都是 HxW 平面排布，值域 0..1，输出已缩回 w×h
    bool infer_rgb(const float *rgb_planar, int w, int h, std::vector<float> &out_rgb, std::string &err);

    // 输出是不是 3 通道（决定该走 infer_mask 还是 infer_rgb）
    bool output_is_rgb() const { return info_.out_channels >= 3; }

    // 跑过多少次 / 平均耗时（ms），GUI 上直接显示
    uint64_t runs() const { return runs_; }
    double avg_ms() const { return runs_ ? total_ms_ / (double)runs_ : 0.0; }

private:
    // 跑一次网络：输入 w×h 的 RGB 平面 float，输出 ch×h×w（已缩回原尺寸）
    bool run_net(const float *rgb_planar, int w, int h, std::vector<float> &out, int &out_ch,
                 std::string &err);

    struct Impl;
    Impl *impl_ = nullptr;
    void *sess_ = nullptr;   // OrtSession*
    ModelInfo info_;
    uint64_t runs_ = 0;
    double total_ms_ = 0.0;
};

}  // namespace onnx
}  // namespace apoe
