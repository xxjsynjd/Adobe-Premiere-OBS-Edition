#include "clip_fx.hpp"

#include <fstream>
#include <vector>

namespace apoe {
namespace editor {

namespace {

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n'))
        ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

std::string key_of(const pr::Clip &c, int idx) {
    return c.obj_id.empty() ? ("#" + std::to_string(idx)) : c.obj_id;
}

}  // namespace

std::string clip_fx_path(const std::string &proj_path) {
    return proj_path.empty() ? std::string() : proj_path + ".apoe-fx.ini";
}

bool save_clip_fx(const std::string &proj_path, const pr::Timeline &tl, std::string &err) {
    std::string path = clip_fx_path(proj_path);
    if (path.empty()) {
        err = "工程还没保存过";
        return false;
    }
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        err = "写不了 " + path;
        return false;
    }
    f << "v=1\n";
    for (int i = 0; i < (int)tl.clips.size(); ++i) {
        const pr::Clip &c = tl.clips[i];
        if (c.fx.empty())
            continue;
        f << "[clip]\n";
        f << "key=" << key_of(c, i) << "\n";
        f << "name=" << c.name() << "\n";
        for (const auto &a : c.fx) {
            f << "[fx]\n";
            f << "path=" << a.plugin_path << "\n";
            f << "fxname=" << a.plugin_name << "\n";
            f << "enabled=" << (a.enabled ? 1 : 0) << "\n";
            for (const auto &kv : a.params)
                f << "param." << kv.first << "=" << kv.second << "\n";
        }
    }
    return true;
}

bool load_clip_fx(const std::string &proj_path, pr::Timeline &tl, std::string &err) {
    std::string path = clip_fx_path(proj_path);
    if (path.empty()) {
        err = "没有工程路径";
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "没有侧车文件";
        return false;
    }

    pr::Clip *cur = nullptr;
    pr::AppliedFx *curfx = nullptr;
    std::string line;
    while (std::getline(f, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        if (line == "[clip]") {
            cur = nullptr;
            curfx = nullptr;
            continue;
        }
        if (line == "[fx]") {
            if (cur) {
                cur->fx.push_back(pr::AppliedFx());
                curfx = &cur->fx.back();
            } else {
                curfx = nullptr;
            }
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        std::string k = trim(line.substr(0, eq));
        std::string v = trim(line.substr(eq + 1));
        if (k == "key") {
            // 先按 ObjectID 找，找不到再按 #序号 归一
            cur = nullptr;
            for (int i = 0; i < (int)tl.clips.size(); ++i) {
                if (!tl.clips[i].obj_id.empty() && tl.clips[i].obj_id == v) {
                    cur = &tl.clips[i];
                    break;
                }
            }
            if (!cur && !v.empty() && v[0] == '#') {
                int idx = atoi(v.c_str() + 1);
                if (idx >= 0 && idx < (int)tl.clips.size())
                    cur = &tl.clips[idx];
            }
        } else if (curfx && k == "path") {
            curfx->plugin_path = v;
        } else if (curfx && k == "fxname") {
            curfx->plugin_name = v;
        } else if (curfx && k == "enabled") {
            curfx->enabled = (atoi(v.c_str()) != 0);
        } else if (curfx && k.rfind("param.", 0) == 0) {
            curfx->params.push_back({k.substr(6), v});
        }
    }
    return true;
}

}  // namespace editor
}  // namespace apoe
