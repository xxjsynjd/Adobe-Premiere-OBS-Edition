// prproj.cpp —— APPE（Python）时间轴解析的 C++ 移植
#include "prproj.hpp"
#include "xml_lite.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <unistd.h>

namespace pr {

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

// ───────────────────────── 组件参数 ─────────────────────────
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

// 读组件参数：优先 StartKeyframe（0 秒的值），退化到 CurrentValue
static void parse_params(const Idx &idx, xl::Node *comp, const NameMap &names,
                         std::map<std::string, std::string> &out) {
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
        xl::Node *target = idx.resolve(p->attr_any({"ObjectRef", "ObjectURef"}), {"VideoComponentParam",
                                                                                  "PointComponentParam",
                                                                                  "ArbVideoComponentParam",
                                                                                  "AudioComponentParam"});
        if (!target)
            continue;
        std::string key = names.get(i, ("p" + std::to_string(i)).c_str());
        xl::Node *sk = target->child("StartKeyframe").get();
        if (sk) {
            std::string txt = xl::trim(sk->text);
            size_t comma = txt.find(',');
            if (comma != std::string::npos) {
                std::string second = xl::trim(txt.substr(comma + 1));
                if (!second.empty()) {
                    out[key] = second;
                    continue;
                }
            }
        }
        xl::Node *cv = target->child("CurrentValue").get();
        if (cv) {
            std::string txt = xl::trim(cv->text);
            if (!txt.empty())
                out[key] = txt;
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
        if (ip >= 0)
            clip.in_point = ip;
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
            std::map<std::string, std::string> p;
            parse_params(idx, comp, motion_names(), p);
            auto get = [&](const char *k, const char *d) {
                auto it = p.find(k);
                return it == p.end() ? std::string(d) : it->second;
            };
            auto pair_of = [](const std::string &s, double &a, double &b) {
                std::string v = s;
                for (auto &ch : v)
                    if (ch == ':')
                        ch = ',';
                double x = 0.5, y = 0.5;
                if (sscanf(v.c_str(), "%lf,%lf", &x, &y) != 2)
                    x = y = 0.5;
                a = x;
                b = y;
            };
            pair_of(get("position", "0.5:0.5"), clip.pos_x, clip.pos_y);
            pair_of(get("anchor", "0.5:0.5"), clip.anchor_x, clip.anchor_y);
            clip.scale = num_or(get("scale", "100"), 100.0);
            clip.scale_w = num_or(get("scale_width", get("scale", "100").c_str()), 100.0);
            std::string uni = get("uniform", "true");
            clip.uniform = !(lower_s(uni) == "false" || uni == "0");
            clip.rotation = num_or(get("rotation", "0"), 0.0);
        } else if (match == "AE.ADBE Opacity") {
            std::map<std::string, std::string> p;
            parse_params(idx, comp, opacity_names(), p);
            auto it = p.find("opacity");
            clip.opacity = it == p.end() ? 100.0 : num_or(it->second, 100.0);
        } else if (match == "AE.ADBE Text") {
            clip.is_text = true;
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
        double start = ticks_of(item, ".//TrackItem/Start");
        double end = ticks_of(item, ".//TrackItem/End");
        if (start < 0 || end < 0 || end <= start)
            continue;

        Clip c;
        c.track = track_no;
        c.start = start;
        c.end = end;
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

}  // namespace pr
