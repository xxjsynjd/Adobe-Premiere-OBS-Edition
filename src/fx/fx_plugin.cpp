// 效果插件发现 / 自描述实现。协议见 fx_plugin.hpp 与 README。
#include "fx_plugin.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "fx_proc.hpp"

namespace apoe {
namespace fx {

namespace {

// 极简 JSON 取值：只认 "key": <value> 这一层，够解析 probe 的自述。
// 返回值的原始切片（字符串已去引号、反转义 \" \\ \n）。
bool json_value(const std::string &s, const std::string &key, std::string &out) {
    std::string pat = "\"" + key + "\"";
    size_t p = 0;
    while ((p = s.find(pat, p)) != std::string::npos) {
        size_t c = s.find(':', p + pat.size());
        if (c == std::string::npos)
            return false;
        size_t v = c + 1;
        while (v < s.size() && (s[v] == ' ' || s[v] == '\t' || s[v] == '\n' || s[v] == '\r'))
            ++v;
        if (v >= s.size())
            return false;
        if (s[v] == '"') {
            std::string o;
            for (size_t i = v + 1; i < s.size(); ++i) {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    char n = s[i + 1];
                    // \uXXXX：Python 的 json.dumps 默认就把中文转成这个，不处理会显示成 u5148u597d
                    if (n == 'u' && i + 5 < s.size()) {
                        char hex[5] = {s[i + 2], s[i + 3], s[i + 4], s[i + 5], 0};
                        unsigned cp = (unsigned)strtoul(hex, nullptr, 16);
                        if (cp < 0x80) {
                            o += (char)cp;
                        } else if (cp < 0x800) {
                            o += (char)(0xC0 | (cp >> 6));
                            o += (char)(0x80 | (cp & 0x3F));
                        } else {
                            o += (char)(0xE0 | (cp >> 12));
                            o += (char)(0x80 | ((cp >> 6) & 0x3F));
                            o += (char)(0x80 | (cp & 0x3F));
                        }
                        i += 5;
                        continue;
                    }
                    o += (n == 'n') ? '\n' : (n == 't') ? '\t' : n;
                    ++i;
                    continue;
                }
                if (s[i] == '"') {
                    out = o;
                    return true;
                }
                o += s[i];
            }
            return false;
        }
        // 数字 / true / false / null
        size_t e = v;
        while (e < s.size() && s[e] != ',' && s[e] != '}' && s[e] != '\n')
            ++e;
        std::string raw = s.substr(v, e - v);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r'))
            raw.pop_back();
        out = raw;
        return true;
    }
    return false;
}

std::string base_name(const std::string &path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string dir_of(const std::string &path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? std::string(".") : path.substr(0, p);
}

bool is_abs(const std::string &p) {
    if (p.empty())
        return false;
#ifdef _WIN32
    return (p.size() > 1 && p[1] == ':') || p[0] == '\\';
#else
    return p[0] == '/';
#endif
}

std::string join_path(const std::string &a, const std::string &b) {
#ifdef _WIN32
    return a + "\\" + b;
#else
    return a + "/" + b;
#endif
}

// 取名字的两段：`10-invert.py` → "invert"（去掉序号前缀与扩展名）
std::string pretty_name(const std::string &file) {
    std::string n = file;
    size_t dot = n.find_last_of('.');
    if (dot != std::string::npos && dot > 0)
        n = n.substr(0, dot);
    size_t i = 0;
    while (i < n.size() && (isdigit((unsigned char)n[i]) || n[i] == '-' || n[i] == '_'))
        ++i;
    if (i > 0 && i < n.size())
        n = n.substr(i);
    return n;
}

}  // namespace

bool is_executable_file(const std::string &path) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY))
        return false;
    std::string low = path;
    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
    auto ends = [&](const char *s) {
        size_t n = strlen(s);
        return low.size() >= n && low.compare(low.size() - n, n, s) == 0;
    };
    return ends(".exe") || ends(".bat") || ends(".cmd");
#else
    struct stat st{};
    if (stat(path.c_str(), &st) != 0)
        return false;
    if (!S_ISREG(st.st_mode))
        return false;
    return access(path.c_str(), X_OK) == 0;
#endif
}

std::string default_fx_dir() {
    if (const char *e = getenv("APOE_FX_DIR"))
        if (*e)
            return e;
#ifdef _WIN32
    if (const char *a = getenv("APPDATA"))
        return std::string(a) + "\\obs-studio\\plugin_config\\obs-prproj-source\\fx";
#else
    if (const char *x = getenv("XDG_CONFIG_HOME"))
        if (*x)
            return std::string(x) + "/obs-studio/plugin_config/obs-prproj-source/fx";
    if (const char *h = getenv("HOME"))
        return std::string(h) + "/.config/obs-studio/plugin_config/obs-prproj-source/fx";
#endif
    return "fx";
}

Plugin probe_one(const std::string &path, int probe_timeout_ms) {
    Plugin p;
    p.path = path;
    p.name = pretty_name(base_name(path));

    if (!is_executable_file(path)) {
        p.error = "不是可执行文件";
        return p;
    }

    Launch l;
    l.path = path;
    l.args.push_back("--apoe-probe");
    std::string out, err;
    int code = 0;
    if (!capture(l, std::string(), out, err, probe_timeout_ms, &code)) {
        p.error = "probe 没输出" + (err.empty() ? std::string() : ("：" + err));
        return p;
    }
    p.probed = true;

    std::string v;
    if (json_value(out, "name", v) && !v.empty())
        p.name = v;
    if (json_value(out, "version", v))
        p.version = v;
    if (json_value(out, "desc", v))
        p.desc = v;
    if (json_value(out, "api", v) && !v.empty())
        p.api = atoi(v.c_str());
    if (p.api == 0)
        p.api = 1;

    // params 数组：扫每个 {"key":...}
    size_t pos = 0;
    while ((pos = out.find("\"key\"", pos)) != std::string::npos) {
        size_t obj_start = out.rfind('{', pos);
        size_t obj_end = out.find('}', pos);
        if (obj_start == std::string::npos || obj_end == std::string::npos)
            break;
        std::string obj = out.substr(obj_start, obj_end - obj_start + 1);
        Param pr;
        if (json_value(obj, "key", v))
            pr.key = v;
        if (json_value(obj, "label", v))
            pr.label = v;
        if (json_value(obj, "default", v))
            pr.def = v;
        if (!pr.key.empty()) {
            if (pr.label.empty())
                pr.label = pr.key;
            p.params.push_back(pr);
        }
        pos = obj_end + 1;
    }
    return p;
}

std::vector<Plugin> scan_dir(const std::string &dir_in, int probe_timeout_ms) {
    std::vector<Plugin> out;
    if (dir_in.empty())
        return out;
    std::string dir = dir_in;
    if (!is_abs(dir))
        dir = join_path(".", dir);

    std::vector<std::string> files;
#ifdef _WIN32
    std::string pat = join_path(dir, "*");
    WIN32_FIND_DATAA fd{};
    HANDLE h = FindFirstFileA(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE)
        return out;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        files.push_back(join_path(dir, fd.cFileName));
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir.c_str());
    if (!d)
        return out;
    while (struct dirent *e = readdir(d)) {
        if (e->d_name[0] == '.')
            continue;
        files.push_back(join_path(dir, e->d_name));
    }
    closedir(d);
#endif

    std::sort(files.begin(), files.end());
    for (const auto &f : files) {
        if (!is_executable_file(f))
            continue;
        out.push_back(probe_one(f, probe_timeout_ms));
    }
    return out;
}

}  // namespace fx
}  // namespace apoe
