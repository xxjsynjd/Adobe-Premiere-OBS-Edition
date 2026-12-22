// 效果插件发现 / 自描述实现。协议见 fx_plugin.hpp 与 README。
#include "fx_plugin.hpp"

#include <algorithm>
#include <cctype>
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

// 极简 JSON：够解析 probe 那一行自述。不做完整语法校验，遇到坏数据就当没有。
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
                    // \uXXXX：Python 的 json.dumps 默认把中文转成这个，
                    // 不处理的话面板上就显示成 u5148u597d 这种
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
        size_t e = v;
        while (e < s.size() && s[e] != ',' && s[e] != '}' && s[e] != ']' && s[e] != '\n')
            ++e;
        std::string raw = s.substr(v, e - v);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r'))
            raw.pop_back();
        out = raw;
        return true;
    }
    return false;
}

bool json_number(const std::string &s, const std::string &key, double &v) {
    std::string raw;
    if (!json_value(s, key, raw) || raw.empty())
        return false;
    char *end = nullptr;
    double d = strtod(raw.c_str(), &end);
    if (end == raw.c_str())
        return false;
    v = d;
    return true;
}

// 从 s[open]（'{' 或 '['）找匹配的闭合位置；字符串里的括号不算
size_t match_bracket(const std::string &s, size_t open) {
    if (open >= s.size())
        return std::string::npos;
    char o = s[open], c = (o == '{') ? '}' : ']';
    int depth = 0;
    bool in_str = false, esc = false;
    for (size_t i = open; i < s.size(); ++i) {
        char ch = s[i];
        if (in_str) {
            if (esc)
                esc = false;
            else if (ch == '\\')
                esc = true;
            else if (ch == '"')
                in_str = false;
            continue;
        }
        if (ch == '"') {
            in_str = true;
            continue;
        }
        if (ch == o)
            ++depth;
        else if (ch == c) {
            if (--depth == 0)
                return i;
        }
    }
    return std::string::npos;
}

void json_string_array(const std::string &s, const std::string &key, std::vector<std::string> &out) {
    std::string pat = "\"" + key + "\"";
    size_t p = s.find(pat);
    if (p == std::string::npos)
        return;
    size_t br = s.find('[', p);
    if (br == std::string::npos)
        return;
    size_t end = match_bracket(s, br);
    if (end == std::string::npos)
        end = s.size() - 1;
    size_t i = br + 1;
    while (i <= end) {
        size_t q = s.find('"', i);
        if (q == std::string::npos || q >= end)
            break;
        std::string item;
        size_t j = q + 1;
        for (; j < end; ++j) {
            if (s[j] == '\\' && j + 1 < end) {
                item += s[j + 1];
                ++j;
                continue;
            }
            if (s[j] == '"')
                break;
            item += s[j];
        }
        out.push_back(item);
        i = j + 1;
    }
}

std::string norm_type(const std::string &t) {
    std::string s;
    for (char c : t)
        s += (char)tolower((unsigned char)c);
    if (s == "float" || s == "double" || s == "number" || s == "slider" || s == "range")
        return "float";
    if (s == "int" || s == "integer" || s == "spin")
        return "int";
    if (s == "bool" || s == "boolean" || s == "check" || s == "checkbox")
        return "bool";
    if (s == "enum" || s == "select" || s == "choice" || s == "combo")
        return "enum";
    return "text";
}

std::string base_name(const std::string &path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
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

// `10-invert.py` → "invert"（去掉序号前缀与扩展名）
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

PluginInfo probe_one(const std::string &path, int probe_timeout_ms) {
    PluginInfo p;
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
    p.raw_json = out;  // 原样留着，面板全文显示

    std::string v;
    if (json_value(out, "name", v) && !v.empty())
        p.name = v;
    if (json_value(out, "version", v))
        p.version = v;
    if (json_value(out, "desc", v))
        p.desc = v;
    if (json_value(out, "vendor", v))
        p.vendor = v;
    if (json_value(out, "api", v) && !v.empty())
        p.api = atoi(v.c_str());
    if (p.api == 0)
        p.api = 1;

    // params：按括号配对切对象（options 里可能还有嵌套数组）
    size_t kp = out.find("\"params\"");
    if (kp != std::string::npos) {
        size_t br = out.find('[', kp);
        size_t ob0 = out.find('{', kp);
        if (br != std::string::npos && (ob0 == std::string::npos || br < ob0)) {
            size_t arr_end = match_bracket(out, br);
            if (arr_end == std::string::npos)
                arr_end = out.size();
            size_t i = br + 1;
            while (i < arr_end) {
                size_t ob = out.find('{', i);
                if (ob == std::string::npos || ob >= arr_end)
                    break;
                size_t oe = match_bracket(out, ob);
                if (oe == std::string::npos)
                    break;
                std::string obj = out.substr(ob, oe - ob + 1);
                ParamSpec sp;
                std::string t;
                if (json_value(obj, "key", t))
                    sp.key = t;
                if (json_value(obj, "label", t))
                    sp.label = t;
                if (json_value(obj, "type", t))
                    sp.type = norm_type(t);
                if (json_value(obj, "default", t))
                    sp.def = t;
                if (json_value(obj, "desc", t) || json_value(obj, "tip", t))
                    sp.desc = t;
                json_number(obj, "min", sp.min);
                json_number(obj, "max", sp.max);
                json_number(obj, "step", sp.step);
                json_string_array(obj, "options", sp.options);
                if (!sp.key.empty()) {
                    if (sp.label.empty())
                        sp.label = sp.key;
                    if (sp.type == "enum" && sp.options.empty())
                        sp.type = "text";
                    p.params.push_back(sp);
                }
                i = oe + 1;
            }
        }
    }
    return p;
}

std::vector<PluginInfo> scan_dir(const std::string &dir_in, int probe_timeout_ms) {
    std::vector<PluginInfo> out;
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
