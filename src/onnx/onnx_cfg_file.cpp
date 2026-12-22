#include "onnx_cfg_file.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <direct.h>
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace apoe {
namespace onnx {
namespace {

bool mkdirs(const std::string &path) {
    if (path.empty())
        return false;
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        char c = path[i];
        cur += c;
        if (c == '/' || c == '\\') {
            if (cur.size() <= 1)
                continue;
#ifdef _WIN32
            _mkdir(cur.c_str());
#else
            mkdir(cur.c_str(), 0755);
#endif
        }
    }
#ifdef _WIN32
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
    return true;
}

std::string env(const char *k) {
    const char *v = getenv(k);
    return v ? std::string(v) : std::string();
}

}  // namespace

std::string default_cfg_path() {
    if (std::string e = env("APOE_ONNX_CFG"); !e.empty())
        return e;
#ifdef _WIN32
    std::string base = env("APPDATA");
    if (base.empty())
        base = ".";
    return base + "\\obs-studio\\plugin_config\\obs-prproj-source\\onnx.ini";
#else
    std::string base = env("XDG_CONFIG_HOME");
    if (base.empty()) {
        std::string home = env("HOME");
        if (home.empty())
            home = ".";
        base = home + "/.config";
    }
    return base + "/obs-studio/plugin_config/obs-prproj-source/onnx.ini";
#endif
}

bool save_cfg(const std::string &path, const Cfg &cfg, std::string &err) {
    size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos)
        mkdirs(path.substr(0, slash));

    FILE *f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "写不了配置: " + path;
        return false;
    }
    fprintf(f, "stage=%d\n", (int)cfg.stage);
    fprintf(f, "model=%s\n", cfg.model_path.c_str());
    fprintf(f, "provider=%s\n", provider_name(cfg.provider));
    fprintf(f, "device=%d\n", cfg.device_id);
    fprintf(f, "threads=%d\n", cfg.threads);
    fprintf(f, "every_n=%d\n", cfg.every_n);
    fprintf(f, "max_side=%d\n", cfg.max_side);
    fprintf(f, "strength=%.4f\n", cfg.strength);
    fprintf(f, "alpha_mask=%d\n", cfg.alpha_mask ? 1 : 0);
    fprintf(f, "rgb_filter=%d\n", cfg.rgb_filter ? 1 : 0);
    fclose(f);
    return true;
}

bool load_cfg(const std::string &path, Cfg &cfg, std::string &err) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "没有配置文件（按默认值走）: " + path;
        return false;
    }
    std::map<std::string, std::string> kv;
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        std::string s(line);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
            s.pop_back();
        size_t eq = s.find('=');
        if (eq == std::string::npos)
            continue;
        kv[s.substr(0, eq)] = s.substr(eq + 1);
    }
    fclose(f);

    auto num = [&](const char *k, double dflt) {
        auto it = kv.find(k);
        return it == kv.end() ? dflt : atof(it->second.c_str());
    };
    auto str = [&](const char *k, const std::string &dflt) {
        auto it = kv.find(k);
        return it == kv.end() ? dflt : it->second;
    };

    cfg.stage = stage_from_int((int)num("stage", 0));
    cfg.model_path = str("model", "");
    cfg.provider = provider_from_string(str("provider", "自动"));
    cfg.device_id = (int)num("device", 0);
    cfg.threads = (int)num("threads", 0);
    cfg.every_n = (int)num("every_n", 2);
    cfg.max_side = (int)num("max_side", 640);
    cfg.strength = (float)num("strength", 1.0);
    cfg.alpha_mask = num("alpha_mask", 1) > 0.5;
    cfg.rgb_filter = num("rgb_filter", 0) > 0.5;
    return true;
}

}  // namespace onnx
}  // namespace apoe
