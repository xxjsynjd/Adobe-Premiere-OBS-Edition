// ONNX 运行时封装实现。见头文件的接口说明。
//
// 这里走 onnxruntime 的 C++ 封装（onnxruntime_cxx_api.h），但仍然**不链接**库：
// 先 dlopen/LoadLibrary 找到运行库，dlsym 出 OrtGetApiBase，再 Ort::InitApi()。
// 这样插件在没装 onnxruntime 的机器上照常启动，只是 ONNX 不可用。
//
// 为什么不用 C API 手搓：C 的 OrtApi 函数表配合 dlopen + 强转，一旦重载/版本对错位
// 就是段错误，且现场极难定位（实测同一份调用在 1.20/1.22 上都崩在 Run 里，
// 换 C++ 封装同一台机器同一个模型立刻正常）。因此这里只用 C++ 封装。
#include "onnx_session.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#if defined(APOE_HAVE_ORT)
// 手动初始化：让 C++ 封装不再静态引用 OrtGetApiBase 符号，
// 这样插件不需要链接 libonnxruntime（运行时 dlopen 现找，见 ensure_api）。
#ifndef ORT_API_MANUAL_INIT
#define ORT_API_MANUAL_INIT
#endif
#include <onnxruntime_cxx_api.h>
#endif

namespace apoe {
namespace onnx {

namespace {

void *dl_open_first(const std::vector<std::string> &cands, std::string &used) {
    for (const auto &c : cands) {
#ifdef _WIN32
        HMODULE h = LoadLibraryA(c.c_str());
        if (h) {
            used = c;
            return (void *)h;
        }
#else
        void *h = dlopen(c.c_str(), RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            used = c;
            return h;
        }
#endif
    }
    return nullptr;
}

void *dl_sym(void *h, const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)h, name);
#else
    return dlsym(h, name);
#endif
}

void *open_ort_lib(std::string &which) {
    std::vector<std::string> cands;
    if (const char *env = getenv("APOE_ORT_DLL"))
        cands.push_back(env);
#ifdef _WIN32
    cands.push_back("onnxruntime.dll");
#else
    cands.push_back("libonnxruntime.so");
    cands.push_back("libonnxruntime.so.1");
#endif
    return dl_open_first(cands, which);
}

#ifdef APOE_HAVE_ORT
void *g_lib = nullptr;
bool g_api_ready = false;
std::string g_ort_version;

bool ensure_api(std::string &err) {
    if (g_api_ready)
        return true;
    std::string which;
    g_lib = open_ort_lib(which);
    if (!g_lib) {
        err = "找不到 onnxruntime 运行库（Windows 放 onnxruntime.dll，Linux 放 libonnxruntime.so；"
              "也可用环境变量 APOE_ORT_DLL 指定路径）";
        return false;
    }
    auto get_base = (const OrtApiBase *(*)(void))dl_sym(g_lib, "OrtGetApiBase");
    if (!get_base) {
        err = "库能加载但找不到 OrtGetApiBase，可能不是 onnxruntime";
        return false;
    }
    const OrtApiBase *base = get_base();
    const OrtApi *api = base->GetApi(ORT_API_VERSION);
    if (!api) {
        err = "onnxruntime 版本不匹配：需要 API v" + std::to_string(ORT_API_VERSION);
        return false;
    }
    Ort::InitApi(api);
    g_ort_version = base->GetVersionString ? base->GetVersionString() : "?";
    g_api_ready = true;
    return true;
}
#endif

// GPU 后端是独立的 provider 库（libonnxruntime_providers_cuda.so 等）。
// 先探一下文件在不在，不在就不去试 —— 否则 ORT 会往日志里打一堆红色 error。
bool ep_lib_present(Provider p) {
    std::vector<std::string> names;
#ifdef _WIN32
    if (p == Provider::CUDA)
        names = {"onnxruntime_providers_cuda.dll"};
    else if (p == Provider::TensorRT)
        names = {"onnxruntime_providers_tensorrt.dll"};
    else if (p == Provider::DirectML)
        return true;  // DML 打在主库里
#else
    if (p == Provider::CUDA)
        names = {"libonnxruntime_providers_cuda.so"};
    else if (p == Provider::TensorRT)
        names = {"libonnxruntime_providers_tensorrt.so"};
#endif
    for (const auto &n : names) {
#ifdef _WIN32
        HMODULE h = LoadLibraryA(n.c_str());
        if (h) {
            FreeLibrary(h);
            return true;
        }
#else
        void *h = dlopen(n.c_str(), RTLD_NOW);
        if (h) {
            dlclose(h);
            return true;
        }
#endif
    }
    return false;
}

const char *elem_name(int e) {
    switch (e) {
        case 1: return "float32";
        case 2: return "uint8";
        case 3: return "int8";
        case 6: return "int32";
        case 10: return "float16";
        default: return "?";
    }
}

// 平面浮点图最近邻缩放（推理跑在小尺寸上，回缩不需要高质量插值）
void resize_planar(const std::vector<float> &src, int sw, int sh, int ch, std::vector<float> &dst,
                   int dw, int dh) {
    dst.assign((size_t)ch * dw * dh, 0.f);
    for (int c = 0; c < ch; ++c) {
        for (int y = 0; y < dh; ++y) {
            int sy = (int)((double)y * sh / dh);
            if (sy >= sh)
                sy = sh - 1;
            for (int x = 0; x < dw; ++x) {
                int sx = (int)((double)x * sw / dw);
                if (sx >= sw)
                    sx = sw - 1;
                dst[((size_t)c * dh + y) * dw + x] = src[((size_t)c * sh + sy) * sw + sx];
            }
        }
    }
}

}  // namespace

bool runtime_available(std::string &version, std::string &err) {
#ifdef APOE_HAVE_ORT
    if (!ensure_api(err))
        return false;
    version = g_ort_version;
    return true;
#else
    (void)version;
    err = "这个插件编译时没找到 onnxruntime_cxx_api.h（ONNX 后端未编入）";
    return false;
#endif
}

std::vector<std::string> known_providers() {
#ifdef _WIN32
    return {"TensorRT", "CUDA", "DirectML", "CPU"};
#else
    return {"TensorRT", "CUDA", "CPU"};
#endif
}

const char *provider_name(Provider p) {
    switch (p) {
        case Provider::CPU: return "CPU";
        case Provider::CUDA: return "CUDA";
        case Provider::TensorRT: return "TensorRT";
        case Provider::DirectML: return "DirectML";
        default: return "自动";
    }
}

Provider provider_from_string(const std::string &s) {
    if (s == "CPU") return Provider::CPU;
    if (s == "CUDA") return Provider::CUDA;
    if (s == "TensorRT") return Provider::TensorRT;
    if (s == "DirectML" || s == "DML") return Provider::DirectML;
    return Provider::Auto;
}

// ───────────────────────── Session::Impl ─────────────────────────
struct Session::Impl {
#ifdef APOE_HAVE_ORT
    std::unique_ptr<Ort::Env> env;
    std::unique_ptr<Ort::Session> sess;
    std::string in_name, out_name;
    std::vector<int64_t> in_dims, out_dims;
    int in_elem = 1, out_elem = 1, out_ch = 1;
    Ort::MemoryInfo mem{nullptr};
#endif
};

Session::~Session() { unload(); }

void Session::unload() {
#ifdef APOE_HAVE_ORT
    delete impl_;
#endif
    impl_ = nullptr;
    sess_ = nullptr;
    info_ = ModelInfo();
    runs_ = 0;
    total_ms_ = 0.0;
}

bool Session::load(const Options &opt, std::string &err) {
    unload();
#ifdef APOE_HAVE_ORT
    if (!ensure_api(err))
        return false;
    try {
        auto *im = new Impl;
        im->env.reset(new Ort::Env(ORT_LOGGING_LEVEL_WARNING, "apoe-onnx"));

        Ort::SessionOptions so;
        if (opt.threads > 0)
            so.SetIntraOpNumThreads(opt.threads);
        so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        // ── provider：Auto 就按 TensorRT → CUDA → DML 试，谁挂上算谁 ──
        std::string prov_err;
        auto try_ep = [&](Provider p) -> bool {
            if (!ep_lib_present(p)) {
                prov_err = std::string(provider_name(p)) +
                           " 的 provider 库没找到（需要 onnxruntime-gpu 版的 libonnxruntime_providers_*.so/.dll）";
                return false;
            }
            try {
                switch (p) {
                    case Provider::TensorRT: {
                        OrtTensorRTProviderOptions trt{};
                        trt.device_id = opt.device_id;
                        so.AppendExecutionProvider_TensorRT(trt);
                        return true;
                    }
                    case Provider::CUDA: {
                        OrtCUDAProviderOptions cu{};
                        cu.device_id = opt.device_id;
                        so.AppendExecutionProvider_CUDA(cu);
                        return true;
                    }
                    case Provider::DirectML:
#ifdef _WIN32
                        so.AppendExecutionProvider_DML(opt.device_id);
                        return true;
#else
                        prov_err = "DirectML 只在 Windows 上可用";
                        return false;
#endif
                    default:
                        return false;
                }
            } catch (const std::exception &e) {
                prov_err = e.what();
                return false;
            }
        };

        std::vector<Provider> order;
        if (opt.provider == Provider::Auto) {
            order = {Provider::TensorRT, Provider::CUDA};
#ifdef _WIN32
            order.push_back(Provider::DirectML);
#endif
        }
        else if (opt.provider != Provider::CPU)
            order = {opt.provider};
        bool got = false;
        for (Provider p : order) {
            if (try_ep(p)) {
                info_.provider_used = provider_name(p);
                got = true;
                break;
            }
        }
        if (!got) {
            info_.provider_used = "CPU";
            if (!prov_err.empty() && opt.verbose)
                info_.provider_used += "（GPU 后端没挂上：" + prov_err + "）";
        }

        // ── 建会话 ──
#ifdef _WIN32
        std::wstring wpath(opt.model_path.begin(), opt.model_path.end());
        im->sess.reset(new Ort::Session(*im->env, wpath.c_str(), so));
#else
        im->sess.reset(new Ort::Session(*im->env, opt.model_path.c_str(), so));
#endif

        Ort::AllocatorWithDefaultOptions alloc;
        auto in_name = im->sess->GetInputNameAllocated(0, alloc);
        auto out_name = im->sess->GetOutputNameAllocated(0, alloc);
        im->in_name = in_name.get() ? in_name.get() : "";
        im->out_name = out_name.get() ? out_name.get() : "";
        info_.input_name = im->in_name;
        info_.output_name = im->out_name;

        {
            auto ti = im->sess->GetInputTypeInfo(0);
            auto ts = ti.GetTensorTypeAndShapeInfo();
            im->in_dims = ts.GetShape();
            im->in_elem = (int)ts.GetElementType();
            info_.input_shape = im->in_dims;
            info_.input_dtype = elem_name(im->in_elem);
            for (int64_t d : im->in_dims)
                if (d <= 0) {
                    info_.dynamic = true;
                    break;
                }
            if (im->in_dims.size() == 4) {
                if (im->in_dims[1] > 0 && im->in_dims[1] <= 4)
                    info_.input_elems = (int)im->in_dims[1];
                else if (im->in_dims[3] > 0 && im->in_dims[3] <= 4)
                    info_.input_elems = (int)im->in_dims[3];
            }
        }
        {
            auto ti = im->sess->GetOutputTypeInfo(0);
            auto ts = ti.GetTensorTypeAndShapeInfo();
            im->out_dims = ts.GetShape();
            im->out_elem = (int)ts.GetElementType();
            info_.output_shape = im->out_dims;
            int ch = 1;
            if (im->out_dims.size() == 4) {
                if (im->out_dims[1] > 0 && im->out_dims[1] <= 4)
                    ch = (int)im->out_dims[1];
                else if (im->out_dims[3] > 0 && im->out_dims[3] <= 4)
                    ch = (int)im->out_dims[3];
            } else if (im->out_dims.size() == 3) {
                if (im->out_dims[0] > 0 && im->out_dims[0] <= 4)
                    ch = (int)im->out_dims[0];
                else if (im->out_dims[2] > 0 && im->out_dims[2] <= 4)
                    ch = (int)im->out_dims[2];
            }
            im->out_ch = ch;
            info_.out_channels = ch;
        }

        im->mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        info_.ort_version = g_ort_version;
        impl_ = im;
        sess_ = (void *)im->sess.get();
        return true;
    } catch (const std::exception &e) {
        err = std::string("模型加载失败：") + e.what();
        unload();
        return false;
    }
#else
    (void)opt;
    err = "这个构建没编入 ONNX 后端（缺 onnxruntime_cxx_api.h）";
    return false;
#endif
}

bool Session::run_net(const float *rgb_planar, int w, int h, std::vector<float> &out, int &out_ch,
                      std::string &err) {
    out.clear();
    out_ch = 1;
#ifdef APOE_HAVE_ORT
    if (!impl_ || !sess_ || w <= 0 || h <= 0) {
        err = "会话没准备好";
        return false;
    }
    auto *im = impl_;
    try {
        int tw = w, th = h;
        if (im->in_dims.size() == 4) {
            if (im->in_dims[2] > 0)
                th = (int)im->in_dims[2];
            if (im->in_dims[3] > 0)
                tw = (int)im->in_dims[3];
        }

        const bool u8 = (im->in_elem == 2 /*uint8*/);
        std::vector<float> in_f;
        std::vector<uint8_t> in_u;
        const void *in_ptr = nullptr;
        size_t in_elems = 0;

        if (u8) {
            in_u.assign((size_t)3 * tw * th, 0);
            for (int c = 0; c < 3; ++c)
                for (int y = 0; y < th; ++y) {
                    int sy = (int)((double)y * h / th);
                    if (sy >= h) sy = h - 1;
                    for (int x = 0; x < tw; ++x) {
                        int sx = (int)((double)x * w / tw);
                        if (sx >= w) sx = w - 1;
                        float v = rgb_planar[((size_t)c * h + sy) * w + sx];
                        in_u[((size_t)c * th + y) * tw + x] =
                            (uint8_t)std::lround(v < 0 ? 0 : (v > 1 ? 255.0 : v * 255.0));
                    }
                }
            in_ptr = in_u.data();
            in_elems = in_u.size();
        } else {
            in_f.assign((size_t)3 * tw * th, 0.f);
            for (int c = 0; c < 3; ++c)
                for (int y = 0; y < th; ++y) {
                    int sy = (int)((double)y * h / th);
                    if (sy >= h) sy = h - 1;
                    for (int x = 0; x < tw; ++x) {
                        int sx = (int)((double)x * w / tw);
                        if (sx >= w) sx = w - 1;
                        in_f[((size_t)c * th + y) * tw + x] = rgb_planar[((size_t)c * h + sy) * w + sx];
                    }
                }
            in_ptr = in_f.data();
            in_elems = in_f.size();
        }

        std::vector<int64_t> dims = {1, 3, th, tw};
        Ort::Value tin{nullptr};
        if (u8)
            tin = Ort::Value::CreateTensor<uint8_t>(im->mem, (uint8_t *)in_ptr, in_elems, dims.data(),
                                                    dims.size());
        else
            tin = Ort::Value::CreateTensor<float>(im->mem, (float *)in_ptr, in_elems, dims.data(),
                                                  dims.size());

        const char *in_names[] = {im->in_name.c_str()};
        const char *out_names[] = {im->out_name.c_str()};

        auto t0 = std::chrono::steady_clock::now();
        auto outs = im->sess->Run(Ort::RunOptions{nullptr}, in_names, &tin, 1, out_names, 1);
        auto t1 = std::chrono::steady_clock::now();

        if (outs.empty()) {
            err = "模型没有输出";
            return false;
        }
        auto &ov = outs[0];
        auto shape = ov.GetTensorTypeAndShapeInfo().GetShape();
        auto et = ov.GetTensorTypeAndShapeInfo().GetElementType();
        bool out_u8 = (et == ONNX_TENSOR_ELEMENT_DATA_TYPE_UINT8);

        // 反推 (oc, oh, ow)
        int oc = 1, oh = th, ow = tw;
        if (shape.size() == 4) {
            if (shape[1] > 0 && shape[1] <= 4) {
                oc = (int)shape[1];
                oh = (int)shape[2];
                ow = (int)shape[3];
            } else {
                oh = (int)shape[1];
                ow = (int)shape[2];
                oc = (int)shape[3];
            }
        } else if (shape.size() == 3) {
            if (shape[0] > 0 && shape[0] <= 4) {
                oc = (int)shape[0];
                oh = (int)shape[1];
                ow = (int)shape[2];
            } else {
                oh = (int)shape[0];
                ow = (int)shape[1];
                oc = (int)shape[2];
            }
        } else if (shape.size() == 2) {
            oh = (int)shape[0];
            ow = (int)shape[1];
        }
        if (oc <= 0) oc = 1;
        if (oh <= 0) oh = th;
        if (ow <= 0) ow = tw;

        std::vector<float> raw((size_t)oc * oh * ow, 0.f);
        if (out_u8) {
            const uint8_t *p = ov.GetTensorData<uint8_t>();
            for (size_t i = 0; i < raw.size(); ++i)
                raw[i] = p[i] / 255.f;
        } else {
            const float *p = ov.GetTensorData<float>();
            for (size_t i = 0; i < raw.size(); ++i)
                raw[i] = p[i];
        }
        for (auto &v : raw)
            v = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);

        if (ow != w || oh != h)
            resize_planar(raw, ow, oh, oc, out, w, h);
        else
            out.swap(raw);
        out_ch = oc;

        total_ms_ += std::chrono::duration<double, std::milli>(t1 - t0).count();
        ++runs_;
        return true;
    } catch (const std::exception &e) {
        err = std::string("推理失败：") + e.what();
        return false;
    }
#else
    (void)rgb_planar; (void)w; (void)h;
    (void)out_ch;
    err = "这个构建没编入 ONNX 后端";
    return false;
#endif
}

bool Session::infer_mask(const float *rgb_planar, int w, int h, std::vector<float> &mask,
                         std::string &err) {
    std::vector<float> out;
    int ch = 1;
    if (!run_net(rgb_planar, w, h, out, ch, err))
        return false;
    if (ch <= 1) {
        mask.swap(out);
        return true;
    }
    // 多通道（如 RVM 的 alpha 在最后一通道）取第一个通道当 mask
    mask.assign(out.begin(), out.begin() + (size_t)w * h);
    return true;
}

bool Session::infer_rgb(const float *rgb_planar, int w, int h, std::vector<float> &out_rgb,
                        std::string &err) {
    std::vector<float> out;
    int ch = 1;
    if (!run_net(rgb_planar, w, h, out, ch, err))
        return false;
    out_rgb.resize((size_t)3 * w * h);
    const size_t n = (size_t)w * h;
    for (int c = 0; c < 3; ++c) {
        const int sc = (ch >= 3) ? c : 0;  // 单通道模型退化成亮度
        for (size_t i = 0; i < n; ++i)
            out_rgb[(size_t)c * n + i] = out[(size_t)sc * n + i];
    }
    return true;
}

}  // namespace onnx
}  // namespace apoe
