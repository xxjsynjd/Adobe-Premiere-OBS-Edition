// prproj.cpp —— APPE（Python）时间轴解析的 C++ 移植
#include "prproj.hpp"
#include "xml_lite.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <unistd.h>

namespace pr {

// ───────────────────────── 关键帧求值 ─────────────────────────
// 线性 + 定格两种插值（PR 的 Motion/Opacity 默认线性；"保持"用 hold 标记）
// comp=0 取第一分量（v），comp=1 取第二分量（v2）
static inline double key_val(const Key &k, int comp) { return comp == 0 ? k.v : k.v2; }

static void eval_comp(const std::vector<Key> &ks, double rel_t, int comp, double dflt, double &out) {
    if (ks.empty()) {
        out = dflt;
        return;
    }
    if (rel_t <= ks.front().t) {
        out = key_val(ks.front(), comp);
        return;
    }
    if (rel_t >= ks.back().t) {
        out = key_val(ks.back(), comp);
        return;
    }
    for (size_t i = 0; i + 1 < ks.size(); ++i) {
        if (rel_t >= ks[i].t && rel_t < ks[i + 1].t) {
            if (ks[i].hold) {
                out = key_val(ks[i], comp);
                return;
            }
            double span = ks[i + 1].t - ks[i].t;
            double a = span > 1e-9 ? (rel_t - ks[i].t) / span : 1.0;
            out = key_val(ks[i], comp) + (key_val(ks[i + 1], comp) - key_val(ks[i], comp)) * a;
            return;
        }
    }
    out = key_val(ks.back(), comp);
}

double Anim::scalar(double rel_t, double dflt) const {
    double v = dflt;
    eval_comp(keys, rel_t, 0, dflt, v);
    return v;
}

void Anim::pair(double rel_t, double &a, double &b, double da, double db) const {
    eval_comp(keys, rel_t, 0, da, a);
    eval_comp(keys, rel_t, 1, db, b);
}

ClipState state_at(const Clip &c, double t) {
    double rel = t - c.start;
    if (rel < 0)
        rel = 0;

    ClipState s;
    // 位置 / 锚点：点参数，两分量一起插值
    c.anim_pos.pair(rel, s.pos_x, s.pos_y, c.pos_x, c.pos_y);
    c.anim_anchor.pair(rel, s.anchor_x, s.anchor_y, c.anchor_x, c.anchor_y);

    s.scale = c.anim_scale.scalar(rel, c.scale);
    // 等比缩放时宽度必须跟随缩放，不能去读「缩放宽度」——
    // Premiere 即使勾了统一缩放，也仍会把缩放宽度写成 100 存盘，
    // 照那个值去画，竖版素材（720x1280）会被横向拉开/压扁。
    if (c.uniform)
        s.scale_w = s.scale;
    else if (!c.anim_scale_w.empty())
        s.scale_w = c.anim_scale_w.scalar(rel, c.scale_w);
    else
        s.scale_w = c.scale_w;

    s.rotation = c.anim_rotation.scalar(rel, c.rotation);
    s.opacity = c.anim_opacity.scalar(rel, c.opacity);
    return s;
}

double source_time_at(const Clip &c, double t) {
    double rel = t - c.start;
    if (rel < 0)
        rel = 0;
    if (!c.time_map.empty())
        return c.time_map.scalar(rel, c.in_point);
    if (c.has_speed())
        return c.in_point + rel * (c.speed / 100.0);
    return c.in_point + rel;
}

// ───────────────────────── 小工具 ─────────────────────────
static std::string lower_s(std::string s) {
    for (auto &c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

std::string Clip::base_name(const std::string &p) {
    std::string n = p;
    for (auto &c : n)
        if (c == '\\')
            c = '/';
    while (!n.empty() && n.back() == '/')
        n.pop_back();
    size_t pos = n.find_last_of('/');
    return pos == std::string::npos ? n : n.substr(pos + 1);
}

bool is_image_ext(const std::string &path) {
    static const std::set<std::string> exts = {".png", ".jpg", ".jpeg", ".bmp", ".gif",
                                               ".webp", ".tif", ".tiff", ".heic"};
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos)
        return false;
    return exts.count(lower_s(path.substr(dot))) > 0;
}

int Timeline::audio_track_count() const {
    std::set<int> t;
    for (const auto &a : audio_clips)
        if (!a.muted)
            t.insert(a.track);
    return (int)t.size();
}

static bool exists_file(const std::string &p) { return !p.empty() && access(p.c_str(), R_OK) == 0; }

static std::string join_path(const std::string &dir, const std::string &name) {
    if (dir.empty())
        return name;
    if (dir.back() == '/')
        return dir + name;
    return dir + "/" + name;
}

static std::string dir_of(const std::string &path) {
    size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? std::string(".") : path.substr(0, pos);
}

static double num_or(const std::string &s, double dflt) {
    if (s.empty())
        return dflt;
    std::string t = xl::trim(s);
    while (!t.empty() && (t.back() == ',' || t.back() == '.'))
        t.pop_back();
    if (t.empty())
        return dflt;
    char *end = nullptr;
    double v = strtod(t.c_str(), &end);
    if (end == t.c_str())
        return dflt;
    return v;
}

// ───────────────────────── XML 路径助手 ─────────────────────────
// 支持 "Tag"、"A/B"、".//Tag"、".//A/B"
static void split_segs(const std::string &p, std::vector<std::string> &out) {
    size_t b = 0;
    while (b <= p.size()) {
        size_t e = p.find('/', b);
        if (e == std::string::npos) {
            out.push_back(p.substr(b));
            break;
        }
        out.push_back(p.substr(b, e - b));
        b = e + 1;
    }
}

static xl::Node *fp(xl::Node *el, const std::string &path) {
    if (!el)
        return nullptr;
    std::string p = path;
    bool desc = false;
    if (p.rfind(".//", 0) == 0) {
        desc = true;
        p = p.substr(3);
    }
    std::vector<std::string> segs;
    split_segs(p, segs);
    if (segs.empty() || segs[0].empty())
        return nullptr;

    xl::Node *cur = nullptr;
    if (desc) {
        std::vector<xl::Node *> hits;
        el->descend(segs[0], hits);
        if (!hits.empty())
            cur = hits.front();
    } else {
        cur = el->child(segs[0]).get();
    }
    for (size_t i = 1; cur && i < segs.size(); ++i)
        cur = cur->child(segs[i]).get();
    return cur;
}

static double ticks_of(xl::Node *el, const std::string &path) {
    xl::Node *n = fp(el, path);
    if (!n)
        return -1.0;
    std::string raw = xl::trim(n->text);
    if (raw.empty())
        return -1.0;
    char *end = nullptr;
    long long v = strtoll(raw.c_str(), &end, 10);
    if (end == raw.c_str())
        return -1.0;
    return (double)v / TICKS;
}

// ───────────────────────── 对象索引 ─────────────────────────
// 同一个 ObjectID 会跨类重复（既是 StringColumn 又是 SubClip），
// 所以解析引用时必须带标签前缀 —— 和 Python 版一致。
struct Idx {
    std::map<std::string, std::vector<std::pair<std::string, xl::Node *>>> by_id;

    void build(xl::Node *root) {
        std::vector<xl::Node *> stack;
        stack.push_back(root);
        // 迭代遍历整棵树（避免大工程递归过深）
        std::vector<xl::Node *> order;
        order.push_back(root);
        for (size_t i = 0; i < order.size(); ++i)
            for (auto &c : order[i]->kids)
                order.push_back(c.get());
        for (xl::Node *n : order) {
            for (const char *k : {"ObjectID", "ObjectUID"}) {
                const std::string *v = n->attr(k);
                if (v && !v->empty())
                    by_id[*v].emplace_back(n->tag, n);
            }
        }
    }

    xl::Node *resolve(const std::string &ref, std::initializer_list<const char *> prefixes) const {
        if (ref.empty())
            return nullptr;
        auto it = by_id.find(ref);
        if (it == by_id.end())
            return nullptr;
        for (const auto &pr : it->second) {
            if (prefixes.size() == 0)
                return pr.second;
            for (const char *p : prefixes) {
                size_t n = strlen(p);
                if (pr.first.size() >= n && pr.first.compare(0, n, p) == 0)
                    return pr.second;
            }
        }
        return nullptr;
    }

    // el 下 <tag ref> → 按前缀解析
    xl::Node *child_resolve(xl::Node *el, const std::string &path,
                            std::initializer_list<const char *> prefixes) const {
        xl::Node *node = fp(el, path);
        if (!node)
            return nullptr;
        return resolve(node->attr_any({"ObjectRef", "ObjectURef", "ObjectUID"}), prefixes);
    }
};

// ───────────────────────── 组件参数（含关键帧） ─────────────────────────
struct NameMap {
    std::map<int, std::string> m;
    std::string get(int i, const char *dflt) const {
        auto it = m.find(i);
        return it == m.end() ? std::string(dflt) : it->second;
    }
};

static const NameMap &motion_names() {
    static const NameMap n = {{{0, "position"},
                               {1, "scale"},
                               {2, "scale_width"},
                               {3, "uniform"},
                               {4, "rotation"},
                               {5, "anchor"},
                               {6, "antiflicker"}}};
    return n;
}
static const NameMap &opacity_names() {
    static const NameMap n = {{{0, "opacity"}}};
    return n;
}

// 把 "0,0.5:0.5" / "0,0.5,0.5" / "100" 里的数字全抓出来（逗号、冒号都算分隔）
static void split_nums(const std::string &s, std::vector<double> &out) {
    std::string cur;
    for (char c : s) {
        if (c == ',' || c == ':' || c == ';' || c == ' ') {
            if (!cur.empty()) {
                out.push_back(atof(cur.c_str()));
                cur.clear();
            }
        } else if ((c >= '0' && c <= '9') || c == '.' || c == '-' || c == '+') {
            cur.push_back(c);
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (!cur.empty()) {
                out.push_back(atof(cur.c_str()));
                cur.clear();
            }
        }
    }
    if (!cur.empty())
        out.push_back(atof(cur.c_str()));
}

// 纯值（无时间前缀）：返回 (v, v2)；is_pair 表示是两个分量
static void interpret_value(const std::vector<double> &ns, double &v, double &v2, bool &is_pair) {
    is_pair = false;
    v = v2 = 0;
    if (ns.empty())
        return;
    if (ns.size() >= 3) {
        // "flag,x,y"
        v = ns[1];
        v2 = ns[2];
        is_pair = true;
    } else if (ns.size() == 2) {
        if (std::fabs(ns[0]) < 1e-9) {
            // "0,value" —— 前导标记位
            v = v2 = ns[1];
        } else {
            v = ns[0];
            v2 = ns[1];
            is_pair = true;
        }
    } else {
        v = v2 = ns[0];
    }
}

// "0,x,y" / "0,x:y" / "0,value" / "value" → (t, v, v2)
static void interpret_timed(const std::vector<double> &ns, double &t, double &v, double &v2) {
    t = 0;
    v = v2 = 0;
    if (ns.empty())
        return;
    if (ns.size() >= 3) {
        t = ns[0];
        v = ns[1];
        v2 = ns[2];
    } else if (ns.size() == 2) {
        if (std::fabs(ns[0]) < 1e-9) {
            v = v2 = ns[1];
        } else {
            t = ns[0];
            v = v2 = ns[1];
        }
    } else {
        v = v2 = ns[0];
    }
}

static std::string first_child_text(xl::Node *n, std::initializer_list<const char *> tags) {
    for (const char *t : tags) {
        std::string v = n->childtext(t);
        if (!v.empty())
            return v;
    }
    return std::string();
}

// 收集一个 param 的关键帧 → 曲线（t 单位为秒，先保持"原样"，稍后统一换算相对时间）
static void collect_curve(xl::Node *param, double clip_start, bool values_are_ticks,
                          std::vector<Key> &out) {
    std::vector<xl::Node *> kfs;
    param->kids_named("Keyframe", kfs);
    if (kfs.empty()) {
        for (auto &c : param->kids) {
            if (c->tag == "Keyframes" || c->tag == "KeyframeList" || c->tag == "KeyframeListGroup") {
                std::vector<xl::Node *> sub;
                c->kids_named("Keyframe", sub);
                kfs.insert(kfs.end(), sub.begin(), sub.end());
                if (kfs.empty())
                    c->descend("Keyframe", kfs);
            }
        }
    }

    std::vector<Key> tmp;
    if (!kfs.empty()) {
        for (xl::Node *kf : kfs) {
            std::string when_s = first_child_text(kf, {"When", "Time", "KeyframeTime", "TimeValue", "Ticks"});
            std::string val_s = first_child_text(kf, {"Value", "KeyframeValue", "Data", "StartKeyframe"});
            if (when_s.empty() || val_s.empty())
                continue;
            double when = strtod(xl::trim(when_s).c_str(), nullptr);
            // 时间单位：新版写 tick，旧版写秒
            double when_sec = when > 100000.0 ? when / TICKS : when;

            std::vector<double> ns;
            split_nums(val_s, ns);
            double v = 0, v2 = 0;
            bool pair = false;
            interpret_value(ns, v, v2, pair);
            if (values_are_ticks) {
                if (v > 10000)
                    v /= TICKS;
                if (v2 > 10000)
                    v2 /= TICKS;
            }
            Key k;
            k.t = when_sec;
            k.v = v;
            k.v2 = pair ? v2 : v;

            std::string interp = first_child_text(kf, {"Interpolation", "KeyframeInterpolation", "KeyframeInterp"});
            std::string il = lower_s(interp);
            k.hold = (il.find("hold") != std::string::npos) || il == "3" || il == "2";
            tmp.push_back(k);
        }
    }

    if (tmp.empty()) {
        // 没有关键帧：用 StartKeyframe（t=0 的单点），再不行用 CurrentValue
        xl::Node *sk = param->child("StartKeyframe").get();
        Key k;
        if (sk) {
            std::vector<double> ns;
            split_nums(xl::trim(sk->text), ns);
            double t = 0, v = 0, v2 = 0;
            interpret_timed(ns, t, v, v2);
            if (values_are_ticks) {
                if (v > 10000)
                    v /= TICKS;
                if (v2 > 10000)
                    v2 /= TICKS;
            }
            k.t = t;
            k.v = v;
            k.v2 = v2;
            tmp.push_back(k);
        } else {
            xl::Node *cv = param->child("CurrentValue").get();
            if (!cv)
                return;
            std::vector<double> ns;
            split_nums(xl::trim(cv->text), ns);
            double v = 0, v2 = 0;
            bool pair = false;
            interpret_value(ns, v, v2, pair);
            if (values_are_ticks) {
                if (v > 10000)
                    v /= TICKS;
                if (v2 > 10000)
                    v2 /= TICKS;
            }
            k.t = 0;
            k.v = v;
            k.v2 = pair ? v2 : v;
            tmp.push_back(k);
        }
    }

    // 时间换算成"片段内相对时间"：
    // 新版工程写的是时间轴绝对时间（>= 片段起点），旧版/fixture 写的是相对片段起点。
    bool looks_relative = true;
    for (const auto &k : tmp) {
        if (k.t > clip_start + 0.5) {
            looks_relative = false;
            break;
        }
    }
    for (auto &k : tmp) {
        if (!looks_relative)
            k.t -= clip_start;
        if (k.t < 0)
            k.t = 0;
        out.push_back(k);
    }
    std::stable_sort(out.begin(), out.end(), [](const Key &a, const Key &b) { return a.t < b.t; });
}

// 读组件所有参数；键名用 NameMap，值为曲线（单点也算曲线）
static void parse_component(const Idx &idx, xl::Node *comp, const NameMap &names, double clip_start,
                            bool values_are_ticks, std::map<std::string, std::vector<Key>> &out) {
    if (!comp)
        return;
    xl::Node *params = fp(comp, ".//Params");
    if (!params)
        return;
    std::vector<xl::Node *> plist;
    params->kids_named("Param", plist);
    for (xl::Node *p : plist) {
        const std::string *idx_s = p->attr("Index");
        if (!idx_s)
            continue;
        int i = atoi(idx_s->c_str());
        xl::Node *target = idx.resolve(p->attr_any({"ObjectRef", "ObjectURef"}),
                                       {"VideoComponentParam", "PointComponentParam",
                                        "ArbVideoComponentParam", "AudioComponentParam"});
        if (!target)
            continue;
        std::string key = names.get(i, ("p" + std::to_string(i)).c_str());
        collect_curve(target, clip_start, values_are_ticks, out[key]);
    }
}

static void clip_effects(const Idx &idx, xl::Node *item, Clip &clip) {
    xl::Node *chain = idx.child_resolve(item, ".//Components", {"VideoComponentChain"});
    if (!chain)
        return;
    std::vector<xl::Node *> comps;
    chain->descend("Component", comps);
    for (xl::Node *cn : comps) {
        xl::Node *comp = idx.resolve(cn->attr_any({"ObjectRef", "ObjectURef"}), {"VideoFilterComponent"});
        if (!comp)
            continue;
        std::string match = comp->childtext("MatchName");
        if (match == "AE.ADBE Motion") {
            std::map<std::string, std::vector<Key>> curves;
            parse_component(idx, comp, motion_names(), clip.start, false, curves);
            auto take = [&](const char *k, Anim &a, bool &pair_mode) {
                auto it = curves.find(k);
                if (it != curves.end() && !it->second.empty()) {
                    a.keys = it->second;
                    pair_mode = true;
                }
            };
            bool dummy = false;
            take("position", clip.anim_pos, dummy);
            take("anchor", clip.anim_anchor, dummy);
            take("scale", clip.anim_scale, dummy);
            take("scale_width", clip.anim_scale_w, dummy);
            take("rotation", clip.anim_rotation, dummy);
            // 「统一缩放」是布尔参数，StartKeyframe 里存的是 true/false。
            // 数值解析会把 true 变成 0，导致每一层都被当成非等比缩放，
            // 于是宽度取「缩放宽度」、高度取「缩放」——竖版素材被压扁。
            // 这里直接读原始文本判断。
            clip.uniform = true;
            {
                std::vector<xl::Node *> ps;
                comp->descend("Param", ps);
                for (xl::Node *pn : ps) {
                    const std::string *ix = pn->attr("Index");
                    if (!ix || *ix != "3")
                        continue;
                    xl::Node *pv = idx.resolve(pn->attr_any({"ObjectRef", "ObjectURef"}),
                                               {"VideoComponentParam"});
                    if (!pv)
                        continue;
                    std::string blob = pv->childtext("StartKeyframe");
                    std::vector<xl::Node *> kfs;
                    pv->descend("Keyframe", kfs);
                    for (xl::Node *k : kfs)
                        blob += " " + k->childtext("Value");
                    bool has_false = blob.find("false") != std::string::npos;
                    bool has_true = blob.find("true") != std::string::npos;
                    if (has_false && !has_true)
                        clip.uniform = false;
                    break;
                }
            }
        } else if (match == "AE.ADBE Opacity") {
            std::map<std::string, std::vector<Key>> curves;
            parse_component(idx, comp, opacity_names(), clip.start, false, curves);
            auto it = curves.find("opacity");
            if (it != curves.end() && !it->second.empty())
                clip.anim_opacity.keys = it->second;
        } else if (match == "AE.ADBE Time Remapping") {
            // 时间重映射：参数值是"源素材时间"，可能写 tick，也可能写秒
            NameMap nm;
            std::map<std::string, std::vector<Key>> curves;
            parse_component(idx, comp, nm, clip.start, true, curves);
            auto it = curves.find("p0");
            if (it == curves.end() && !curves.empty())
                it = curves.begin();
            if (it != curves.end() && !it->second.empty())
                clip.time_map.keys = it->second;
        } else if (match == "AE.ADBE Text") {
            clip.is_text = true;
        }
    }
}

// ───────────────────────── 片段 → 素材 ─────────────────────────
static std::string media_path_of(xl::Node *media) {
    if (!media)
        return std::string();
    for (const char *tag : {"ActualMediaFilePath", "FilePath", "MediaFileHistory0"}) {
        std::string v = media->childtext(tag);
        if (!v.empty())
            return v;
    }
    return std::string();
}

// 返回 (raw_path, src_w, src_h, in_point)
static void clip_media(const Idx &idx, xl::Node *item, Clip &clip) {
    // TrackItem/InPoint 才是"这个片段从素材第几秒开始取"的权威值；
    // Clip/InPoint 是母剪辑自身的入点，作为兜底（fixture 就是只有前者的写法）。
    double item_in = ticks_of(item, ".//TrackItem/InPoint");
    if (item_in >= 0)
        clip.in_point = item_in;
    xl::Node *sub = idx.child_resolve(item, ".//SubClip", {"SubClip"});
    xl::Node *vclip = nullptr;
    if (sub) {
        vclip = idx.child_resolve(sub, "Clip", {"VideoClip"});
        if (!vclip) {
            xl::Node *master = idx.child_resolve(sub, "MasterClip", {"MasterClip"});
            if (master)
                vclip = idx.child_resolve(master, ".//Clips/Clip", {"VideoClip"});
        }
    }
    if (!vclip)
        return;

    xl::Node *inner = vclip->child("Clip").get();
    xl::Node *src = nullptr;
    if (inner) {
        src = idx.child_resolve(inner, "Source", {"VideoMediaSource", "AudioMediaSource"});
        double ip = ticks_of(inner, "InPoint");
        if (ip >= 0) {
            clip.in_point = ip;
            xl::Node *inp = inner->child("InPoint").get();
            if (inp) {
                clip.in_off = inp->text_off;
                clip.in_len = inp->text_len;
                clip.in_tk = (long long)llround(ip * TICKS);
            }
        }
    }
    if (!src)
        src = idx.child_resolve(vclip, ".//Source", {"VideoMediaSource", "AudioMediaSource"});
    if (!src)
        return;

    xl::Node *media_ref = fp(src, ".//Media");
    xl::Node *media = idx.resolve(media_ref ? media_ref->attr_any({"ObjectURef", "ObjectRef"}) : std::string(),
                                  {"Media"});
    if (!media)
        return;

    clip.raw_path = media_path_of(media);

    xl::Node *vs_ref = media->child("VideoStream").get();
    xl::Node *vs = vs_ref;
    if (vs_ref) {
        std::string r = vs_ref->attr_any({"ObjectRef", "ObjectURef"});
        if (!r.empty()) {
            xl::Node *hit = idx.resolve(r, {"VideoStream"});
            if (hit)
                vs = hit;
        }
    }
    if (vs) {
        std::string rect = vs->childtext("FrameRect");
        if (std::count(rect.begin(), rect.end(), ',') == 3) {
            double a = 0, b = 0, c = 0, d = 0;
            if (sscanf(rect.c_str(), "%lf,%lf,%lf,%lf", &a, &b, &c, &d) == 4) {
                clip.source_w = (int)c;
                clip.source_h = (int)d;
            }
        }
    }

    // 变速（Speed %）；有 Time Remapping 曲线时以曲线为准
    {
        std::string sp = vclip->childtext("Speed");
        if (sp.empty()) {
            xl::Node *inner2 = vclip->child("Clip").get();
            if (inner2)
                sp = inner2->childtext("Speed");
        }
        if (!sp.empty()) {
            double v = strtod(xl::trim(sp).c_str(), nullptr);
            if (v > 0.1 && v < 10000.0)
                clip.speed = v;
        }
    }
}


// ───────────────────────── 轨道枚举 ─────────────────────────
static std::vector<xl::Node *> track_items(const Idx &idx, xl::Node *track, const char *item_tag) {
    std::vector<xl::Node *> out;
    if (!track)
        return out;
    std::vector<xl::Node *> holders;
    // .//TrackItems/TrackItem —— 可能一个轨道下多个 TrackItems，逐个展开
    track->descend("TrackItems", holders);
    for (xl::Node *h : holders) {
        std::vector<xl::Node *> refs;
        h->kids_named("TrackItem", refs);
        for (xl::Node *r : refs) {
            xl::Node *item = idx.resolve(r->attr_any({"ObjectRef", "ObjectURef"}), {item_tag});
            if (item)
                out.push_back(item);
        }
    }
    return out;
}

static std::vector<xl::Node *> all_of(xl::Node *root, const char *tag) {
    std::vector<xl::Node *> v;
    root->descend(tag, v);
    return v;
}

static std::vector<std::pair<int, xl::Node *>> video_track_index(xl::Node *root, const Idx &idx) {
    std::vector<std::pair<int, xl::Node *>> ordered;

    // 新版：VideoTrackGroup/TrackGroup/Tracks/Track[@Index] → GUID 引用 VideoClipTrack
    for (xl::Node *tg : all_of(root, "VideoTrackGroup")) {
        xl::Node *tracks = fp(tg, "TrackGroup/Tracks");
        if (!tracks)
            continue;
        std::vector<xl::Node *> trefs;
        tracks->kids_named("Track", trefs);
        for (xl::Node *t : trefs) {
            const std::string *ix = t->attr("Index");
            int num = ix ? atoi(ix->c_str()) : (int)ordered.size();
            xl::Node *track = idx.resolve(t->attr_any({"ObjectURef", "ObjectRef"}),
                                          {"VideoClipTrack", "VideoTrack"});
            for (xl::Node *item : track_items(idx, track, "VideoClipTrackItem"))
                ordered.emplace_back(num, item);
        }
    }
    if (!ordered.empty())
        return ordered;

    // 旧版：VideoTrackGroup/VideoTrack 直接引用
    for (xl::Node *tg : all_of(root, "VideoTrackGroup")) {
        std::vector<xl::Node *> vrefs;
        tg->kids_named("VideoTrack", vrefs);
        for (size_t n = 0; n < vrefs.size(); ++n) {
            xl::Node *vt = idx.resolve(vrefs[n]->attr_any({"ObjectRef", "ObjectURef"}), {"VideoTrack"});
            for (xl::Node *item : track_items(idx, vt, "VideoClipTrackItem"))
                ordered.emplace_back((int)n, item);
        }
    }
    if (!ordered.empty())
        return ordered;

    // 兜底：全部塞 0 号轨
    for (xl::Node *el : all_of(root, "VideoClipTrackItem"))
        ordered.emplace_back(0, el);
    return ordered;
}

static std::vector<std::pair<int, xl::Node *>> audio_track_index(xl::Node *root, const Idx &idx) {
    std::vector<std::pair<int, xl::Node *>> ordered;

    for (xl::Node *tg : all_of(root, "AudioTrackGroup")) {
        xl::Node *tracks = fp(tg, "TrackGroup/Tracks");
        if (!tracks)
            continue;
        std::vector<xl::Node *> trefs;
        tracks->kids_named("Track", trefs);
        for (xl::Node *t : trefs) {
            const std::string *ix = t->attr("Index");
            int num = ix ? atoi(ix->c_str()) : (int)ordered.size();
            xl::Node *track = idx.resolve(t->attr_any({"ObjectURef", "ObjectRef"}),
                                          {"AudioClipTrack", "AudioTrack"});
            for (xl::Node *item : track_items(idx, track, "AudioClipTrackItem"))
                ordered.emplace_back(num, item);
        }
    }
    if (!ordered.empty())
        return ordered;

    for (xl::Node *tg : all_of(root, "AudioTrackGroup")) {
        std::vector<xl::Node *> arefs;
        tg->descend("AudioTrack", arefs);
        for (size_t n = 0; n < arefs.size(); ++n) {
            xl::Node *at = idx.resolve(arefs[n]->attr_any({"ObjectRef", "ObjectURef"}), {"AudioTrack"});
            for (xl::Node *item : track_items(idx, at, "AudioClipTrackItem"))
                ordered.emplace_back((int)n, item);
        }
    }
    if (!ordered.empty())
        return ordered;

    for (xl::Node *el : all_of(root, "AudioClipTrackItem"))
        ordered.emplace_back(0, el);
    return ordered;
}

// 音频链：SubClip → AudioClip → AudioMediaSource
static std::string audio_media(const Idx &idx, xl::Node *item, double &in_point) {
    xl::Node *sub = idx.child_resolve(item, ".//SubClip", {"SubClip"});
    xl::Node *aclip = sub ? idx.child_resolve(sub, "Clip", {"AudioClip"}) : nullptr;
    if (!aclip)
        aclip = idx.child_resolve(item, ".//AudioClip", {"AudioClip"});
    if (!aclip)
        return std::string();

    xl::Node *inner = aclip->child("Clip").get();
    if (inner) {
        double ip = ticks_of(inner, "InPoint");
        if (ip >= 0)
            in_point = ip;
    }
    xl::Node *src = inner ? idx.child_resolve(inner, "Source", {"AudioMediaSource", "VideoMediaSource"}) : nullptr;
    if (!src)
        src = idx.child_resolve(aclip, ".//Source", {"AudioMediaSource", "VideoMediaSource"});
    if (!src)
        return std::string();

    xl::Node *media_ref = fp(src, ".//Media");
    xl::Node *media = idx.resolve(media_ref ? media_ref->attr_any({"ObjectURef", "ObjectRef"}) : std::string(),
                                  {"Media"});
    return media_path_of(media);
}

// ───────────────────────── 画布 / 帧率 ─────────────────────────
static void canvas_and_fps(xl::Node *root, Timeline &tl) {
    int w = 0, h = 0;
    double fps = 0;

    for (xl::Node *tg : all_of(root, "VideoTrackGroup")) {
        xl::Node *rect = fp(tg, "FrameRect");
        if (!rect)
            continue;
        std::string t = xl::trim(rect->text);
        double a = 0, b = 0, c = 0, d = 0;
        if (sscanf(t.c_str(), "%lf,%lf,%lf,%lf", &a, &b, &c, &d) == 4 && c > 0 && d > 0) {
            w = (int)c;
            h = (int)d;
            break;
        }
    }

    for (xl::Node *tg : all_of(root, "VideoTrackGroup")) {
        xl::Node *node = fp(tg, "FrameRate");
        if (!node)
            node = fp(tg, "TrackGroup/FrameRate");
        if (!node)
            node = fp(tg, ".//FrameRate");
        if (!node)
            continue;
        double v = num_or(node->text, 0);
        if (v > 0) {
            // 新版写"每帧多少 tick"（60fps → 4233600000），旧版直接写 30
            fps = v > 1000 ? TICKS / v : v;
            break;
        }
    }

    if (w <= 0 || h <= 0) {
        tl.warnings.push_back("工程里没读到 FrameRect，画布回退 1920x1080");
        w = 1920;
        h = 1080;
    }
    if (!(fps >= 1 && fps <= 240)) {
        tl.warnings.push_back("工程里没读到帧率，回退 30fps");
        fps = 30.0;
    }
    tl.width = w;
    tl.height = h;
    tl.fps = fps;
}

// ───────────────────────── 素材路径映射 ─────────────────────────
std::string resolve_media(const std::string &raw_path, const std::string &project_dir, const Options &opt) {
    if (raw_path.empty())
        return std::string();
    std::string norm = raw_path;
    for (auto &c : norm)
        if (c == '\\')
            c = '/';
    std::string base = lower_s(Clip::base_name(norm));

    for (const auto &kv : opt.media_map) {
        if (lower_s(Clip::base_name(kv.first)) == base && exists_file(kv.second))
            return kv.second;
    }
    if (exists_file(norm))
        return norm;

    std::vector<std::string> cands;
    if (!opt.media_root.empty())
        cands.push_back(join_path(opt.media_root, Clip::base_name(norm)));
    if (!project_dir.empty()) {
        cands.push_back(join_path(project_dir, Clip::base_name(norm)));
        cands.push_back(join_path(join_path(project_dir, "Download"), Clip::base_name(norm)));
        cands.push_back(join_path(join_path(project_dir, "Media"), Clip::base_name(norm)));
    }
    for (const auto &c : cands)
        if (exists_file(c))
            return c;

    // 大小写不敏感兜底：扫目录
    for (const auto &dir : {project_dir, opt.media_root}) {
        if (dir.empty())
            continue;
        // 简单目录扫描（不递归，工程目录下通常就那几个文件）
        std::string cmd = "ls -1 \"" + dir + "\" 2>/dev/null";
        FILE *p = popen(cmd.c_str(), "r");
        if (!p)
            continue;
        char line[1024];
        while (fgets(line, sizeof(line), p)) {
            std::string fn(line);
            while (!fn.empty() && (fn.back() == '\n' || fn.back() == '\r'))
                fn.pop_back();
            if (lower_s(fn) == base) {
                std::string full = join_path(dir, fn);
                pclose(p);
                if (exists_file(full))
                    return full;
                p = nullptr;
                break;
            }
        }
        if (p)
            pclose(p);
    }
    return std::string();
}

// ───────────────────────── 入口 ─────────────────────────
bool parse_project(const std::string &path, const Options &opt, Timeline &out, std::string &err) {
    std::string xml;
    if (!xl::read_maybe_gz(path, xml, err))
        return false;
    if (xml.find("<PremiereData") == std::string::npos && xml.find("PremiereData") == std::string::npos) {
        err = "不像 prproj（找不到 PremiereData 根）";
        return false;
    }

    xl::NodeP doc = xl::parse(xml);
    if (!doc || doc->kids.empty()) {
        err = "XML 解析失败（文档为空）";
        return false;
    }
    xl::Node *root = doc->kids.front().get();

    Idx idx;
    idx.build(root);

    std::string project_dir = dir_of(path);

    out = Timeline();
    canvas_and_fps(root, out);

    for (auto &pair : video_track_index(root, idx)) {
        int track_no = pair.first;
        xl::Node *item = pair.second;
        xl::Node *sn = fp(item, ".//TrackItem/Start");
        xl::Node *en = fp(item, ".//TrackItem/End");
        double start = ticks_of(item, ".//TrackItem/Start");
        double end = ticks_of(item, ".//TrackItem/End");
        if (start < 0 || end < 0 || end <= start)
            continue;

        Clip c;
        c.track = track_no;
        c.start = start;
        c.end = end;
        // <VideoClipTrackItem ObjectID="272"> 的 ID：删除时要靠它去序列引用表里摘
        if (const std::string *idp = item->attr("ObjectID"))
            c.obj_id = *idp;
        if (sn) {
            c.start_off = sn->text_off;
            c.start_len = sn->text_len;
            c.start_tk = (long long)llround(start * TICKS);
        }
        if (en) {
            c.end_off = en->text_off;
            c.end_len = en->text_len;
            c.end_tk = (long long)llround(end * TICKS);
        }
        clip_media(idx, item, c);
        clip_effects(idx, item, c);
        out.clips.push_back(std::move(c));
    }

    std::sort(out.clips.begin(), out.clips.end(), [](const Clip &a, const Clip &b) {
        if (a.track != b.track)
            return a.track < b.track;
        return a.start < b.start;
    });

    for (auto &pair : audio_track_index(root, idx)) {
        double start = ticks_of(pair.second, ".//TrackItem/Start");
        double end = ticks_of(pair.second, ".//TrackItem/End");
        if (start < 0 || end < 0 || end <= start)
            continue;
        AudioClip a;
        a.track = pair.first;
        a.start = start;
        a.end = end;
        a.raw_path = audio_media(idx, pair.second, a.in_point);
        if (a.raw_path.empty())
            continue;
        out.audio_clips.push_back(std::move(a));
    }
    std::sort(out.audio_clips.begin(), out.audio_clips.end(), [](const AudioClip &a, const AudioClip &b) {
        if (a.track != b.track)
            return a.track < b.track;
        return a.start < b.start;
    });

    double dur = 0;
    for (const auto &c : out.clips)
        dur = std::max(dur, c.end);
    for (const auto &a : out.audio_clips)
        dur = std::max(dur, a.end);
    out.duration = dur;

    // 路径映射
    int missing_v = 0, missing_a = 0;
    for (auto &c : out.clips) {
        c.local_path = resolve_media(c.raw_path, project_dir, opt);
        if (!c.local_path.empty() && is_image_ext(c.local_path))
            c.is_still = true;
        if (c.local_path.empty() && !c.is_text) {
            ++missing_v;
            if (opt.verbose)
                out.warnings.push_back("缺素材: " + c.raw_path);
        }
    }
    for (auto &a : out.audio_clips) {
        a.local_path = resolve_media(a.raw_path, project_dir, opt);
        if (a.local_path.empty())
            ++missing_a;
    }

    if (out.clips.empty())
        out.warnings.push_back("没解析出任何 VideoClipTrackItem");
    if (out.text_count())
        out.warnings.push_back("工程含 " + std::to_string(out.text_count()) +
                               " 个文字素材，暂不渲染文字层");
    if (missing_v)
        out.warnings.push_back(std::to_string(missing_v) + " 个素材文件没找到（片段留空）");
    if (missing_a)
        out.warnings.push_back(std::to_string(missing_a) + " 个音频片段没找到文件");

    return true;
}


// ───────────────────────── 写回实现 ─────────────────────────
std::string ticks_text(double sec) {
    long long v = (long long)llround(sec * TICKS);
    return std::to_string(v);
}

bool load_project_text(const std::string &path, std::string &plain, bool &was_gzip, std::string &err) {
    // 先看魔数判断是不是 gzip 包过的
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "打不开工程: " + path;
        return false;
    }
    unsigned char m[2] = {0, 0};
    size_t n = fread(m, 1, 2, f);
    fclose(f);
    was_gzip = (n == 2 && m[0] == 0x1f && m[1] == 0x8b);
    return xl::read_maybe_gz(path, plain, err);
}

bool apply_patches(const std::string &plain, std::vector<Patch> patches, std::string &out,
                   std::string &err) {
    // 从后往前替换：前面的偏移才不会被挪动
    std::sort(patches.begin(), patches.end(),
              [](const Patch &a, const Patch &b) { return a.off > b.off; });
    out = plain;
    for (const Patch &p : patches) {
        if (p.len == 0) {
            err = "补丁长度为 0，无法定位，已跳过";
            continue;
        }
        if (p.off + p.len > out.size()) {
            err = "补丁越界，已跳过";
            continue;
        }
        out.replace(p.off, p.len, p.text);
        // 后面的偏移已按倒序处理，这里不需要再调整
    }
    return true;
}

bool save_project(const std::string &dest, const std::string &plain, bool was_gzip,
                  std::vector<Patch> patches, std::string &err) {
    std::string patched;
    if (!apply_patches(plain, std::move(patches), patched, err))
        return false;
    if (was_gzip) {
        std::string gz;
        if (!xl::gzip_string(patched, gz, err))
            return false;
        return xl::write_file(dest, gz, err);
    }
    return xl::write_file(dest, patched, err);
}

void clip_time_patches(const Clip &c, double new_start, double new_end, double new_in,
                       std::vector<Patch> &out) {
    if (new_start < 0)
        new_start = 0;
    if (new_end <= new_start)
        new_end = new_start + 0.04;
    long long s_tk = (long long)llround(new_start * TICKS);
    long long e_tk = (long long)llround(new_end * TICKS);
    long long i_tk = (long long)llround((new_in < 0 ? 0 : new_in) * TICKS);

    if (c.start_len > 0) {
        long long old = c.start_tk;
        if (s_tk != old) {
            Patch p;
            p.off = c.start_off;
            p.len = c.start_len;
            p.text = std::to_string(s_tk);
            out.push_back(p);
        }
    }
    if (c.end_len > 0) {
        long long old = c.end_tk;
        if (e_tk != old) {
            Patch p;
            p.off = c.end_off;
            p.len = c.end_len;
            p.text = std::to_string(e_tk);
            out.push_back(p);
        }
    }
    if (c.in_len > 0) {
        long long old = c.in_tk;
        if (i_tk != old) {
            Patch p;
            p.off = c.in_off;
            p.len = c.in_len;
            p.text = std::to_string(i_tk);
            out.push_back(p);
        }
    }
}



bool save_project_staged(const std::string &dest, const std::string &plain, bool was_gzip,
                         const std::vector<Patch> &time_patches, const std::vector<std::string> &delete_ids,
                         std::string &err) {
    std::string cur;
    if (!apply_patches(plain, time_patches, cur, err))
        return false;
    for (const std::string &id : delete_ids) {
        std::vector<Patch> ps;
        std::string e2;
        if (!removal_patches(cur, id, ps, e2)) {
            // 单个删不掉不该毁掉整个保存：记一句接着往下走
            err += (err.empty() ? "" : "；") + e2;
            continue;
        }
        std::string next;
        if (!apply_patches(cur, ps, next, e2)) {
            err += (err.empty() ? "" : "；") + e2;
            continue;
        }
        cur.swap(next);
    }
    if (was_gzip) {
        std::string gz;
        if (!xl::gzip_string(cur, gz, err))
            return false;
        return xl::write_file(dest, gz, err);
    }
    return xl::write_file(dest, cur, err);
}

// 从序列 <TrackItems> 引用表里摘掉一条引用。
// 只重写命中 ObjectRef 的那个 <TrackItems>…</TrackItems> 小块，缩进沿用原样。
bool removal_patches(const std::string &plain, const std::string &obj_id, std::vector<Patch> &out,
                     std::string &err) {
    if (obj_id.empty()) {
        err = "片段没有 ObjectID，删不了";
        return false;
    }
    // 注意：同一个 ID 在工程里会出现很多次（列宽 Column、效果参数 Param、甚至被转义进
    // Param 的文本里）。只认 <TrackItem ... ObjectRef="ID"/> 这种自闭合引用行。
    const std::string needle = "ObjectRef=\"" + obj_id + "\"/>";
    size_t hit = std::string::npos;
    size_t from = 0;
    while (true) {
        size_t h = plain.find(needle, from);
        if (h == std::string::npos)
            break;
        size_t lb = plain.rfind('<', h);
        if (lb != std::string::npos && plain.compare(lb, 11, "<TrackItem ") == 0) {
            hit = h;
            break;
        }
        from = h + 1;
    }
    if (hit == std::string::npos) {
        err = "序列里找不到对这个片段的引用: " + obj_id;
        return false;
    }
    size_t blk_b = plain.rfind("<TrackItems", hit);
    if (blk_b == std::string::npos) {
        err = "引用不在 <TrackItems> 块里";
        return false;
    }
    size_t blk_e = plain.find("</TrackItems>", hit);
    if (blk_e == std::string::npos) {
        err = "找不到 </TrackItems>";
        return false;
    }
    blk_e += strlen("</TrackItems>");

    std::string block = plain.substr(blk_b, blk_e - blk_b);
    // 逐行处理：<prefix><TrackItem Index="N" ObjectRef="X"/>
    std::vector<std::string> lines;
    std::string rebuilt;
    size_t p = 0;
    int new_index = 0;
    bool removed = false;
    while (p < block.size()) {
        size_t nl = block.find('\n', p);
        std::string line = block.substr(p, (nl == std::string::npos ? block.size() : nl) - p);
        size_t np = (nl == std::string::npos) ? block.size() : nl + 1;

        if (line.find("<TrackItem ") != std::string::npos && line.find("/>") != std::string::npos) {
            size_t indent = line.find('<');
            std::string pad = line.substr(0, indent);
            if (line.find(needle) != std::string::npos) {
                removed = true;  // 这条直接丢掉
            } else {
                // 抓 ObjectRef 重排 Index
                size_t rf = line.find("ObjectRef=\"");
                std::string ref;
                if (rf != std::string::npos) {
                    size_t q = rf + strlen("ObjectRef=\"");
                    size_t q2 = line.find('"', q);
                    ref = line.substr(q, q2 - q);
                }
                rebuilt += pad + "<TrackItem Index=\"" + std::to_string(new_index++) + "\" ObjectRef=\"" +
                           ref + "\"/>";
                if (nl != std::string::npos)
                    rebuilt += "\n";
            }
        } else {
            rebuilt += line;
            if (nl != std::string::npos)
                rebuilt += "\n";
        }
        p = np;
    }
    (void)lines;
    if (!removed) {
        err = "引用行没匹配上，未改动";
        return false;
    }
    // 空表（全删光）时留一个空块，Premiere 认
    Patch pt;
    pt.off = blk_b;
    pt.len = blk_e - blk_b;
    pt.text = rebuilt;
    out.push_back(pt);
    return true;
}

}  // namespace pr
