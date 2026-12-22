// xml_lite.hpp —— 够用的 DOM XML 解析器（单头实现，无外部依赖）
//
// 为什么自己写：prproj 里只有元素/属性/文本/注释/CDATA 这几种东西，
// 拉 pugixml 进来要额外依赖，而构建脚本一直走的是"g++ 一把梭 + zlib"的路子。
//
// 支持：<?xml?>、<!-- -->、<![CDATA[]]>、<!DOCTYPE>、自闭合、实体
//       (&amp; &lt; &gt; &quot; &apos; &#NN; &#xNN;)。
// 不支持：DTD 内部子集、命名空间前缀特判（当普通标签名处理）。
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <zlib.h>

namespace xl {

struct Node;
using NodeP = std::shared_ptr<Node>;

struct Node {
    std::string tag;
    std::string text;  // 直接子文本（已解码实体，未 trim）
    // 该文本在**原始 XML 字符串**里的字节区间（解码前）。
    // 回写工程时就靠它做定位替换：只动这几个字节，其余原样保留，
    // 这样 Premiere 的 ObjectID 交叉引用、属性顺序、未知节点全都不受影响。
    size_t text_off = 0;
    size_t text_len = 0;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<NodeP> kids;
    Node *parent = nullptr;

    const std::string *attr(const std::string &k) const {
        for (const auto &a : attrs)
            if (a.first == k)
                return &a.second;
        return nullptr;
    }

    // 多种候选属性名里取第一个非空的（prproj 里 ObjectRef/ObjectURef/ObjectUID 混用）
    std::string attr_any(std::initializer_list<const char *> keys) const {
        for (const char *k : keys) {
            const std::string *v = attr(k);
            if (v && !v->empty())
                return *v;
        }
        return std::string();
    }

    NodeP child(const std::string &t) const {
        for (const auto &c : kids)
            if (c->tag == t)
                return c;
        return nullptr;
    }

    void kids_named(const std::string &t, std::vector<Node *> &out) const {
        for (const auto &c : kids)
            if (c->tag == t)
                out.push_back(c.get());
    }

    // 深度优先（含自身以下所有层）
    void descend(const std::string &t, std::vector<Node *> &out) const {
        for (const auto &c : kids) {
            if (c->tag == t)
                out.push_back(c.get());
            c->descend(t, out);
        }
    }

    std::string childtext(const std::string &t) const {
        for (const auto &c : kids)
            if (c->tag == t)
                return trim(c->text);
        return std::string();
    }

    static std::string trim(std::string s) {
        const char *ws = " \t\r\n";
        size_t b = s.find_first_not_of(ws);
        if (b == std::string::npos)
            return std::string();
        size_t e = s.find_last_not_of(ws);
        return s.substr(b, e - b + 1);
    }
};

inline std::string trim(const std::string &s) { return Node::trim(s); }

// ───────────────────────── 实体解码 ─────────────────────────
inline void append_utf8(std::string &out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

inline std::string decode_entities(const std::string &s) {
    if (s.find('&') == std::string::npos)
        return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back('&');
            continue;
        }
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp")
            out.push_back('&');
        else if (ent == "lt")
            out.push_back('<');
        else if (ent == "gt")
            out.push_back('>');
        else if (ent == "quot")
            out.push_back('"');
        else if (ent == "apos")
            out.push_back('\'');
        else if (!ent.empty() && ent[0] == '#') {
            uint32_t cp = 0;
            bool ok = false;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                cp = (uint32_t)strtoul(ent.c_str() + 2, nullptr, 16), ok = ent.size() > 2;
            else
                cp = (uint32_t)strtoul(ent.c_str() + 1, nullptr, 10), ok = ent.size() > 1;
            if (ok && cp)
                append_utf8(out, cp);
            else
                out.push_back('&');
        } else {
            out.push_back('&');
            continue;
        }
        i = semi;
    }
    return out;
}

// ───────────────────────── 解析 ─────────────────────────
class Parser {
public:
    explicit Parser(const std::string &src) : s_(src) {}

    NodeP run() {
        // 跳过 BOM
        if (s_.size() >= 3 && (unsigned char)s_[0] == 0xEF && (unsigned char)s_[1] == 0xBB &&
            (unsigned char)s_[2] == 0xBF)
            p_ = 3;
        auto root = std::make_shared<Node>();
        root->tag = "#document";
        parse_children(root.get(), nullptr);
        return root;
    }

private:
    const std::string &s_;
    size_t p_ = 0;

    bool starts(const char *lit) const { return s_.compare(p_, strlen(lit), lit) == 0; }

    void skip_ws() {
        while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\t' || s_[p_] == '\r' || s_[p_] == '\n'))
            ++p_;
    }

    void skip_misc() {
        for (;;) {
            skip_ws();
            if (p_ >= s_.size())
                return;
            if (starts("<?")) {
                size_t e = s_.find("?>", p_);
                p_ = (e == std::string::npos) ? s_.size() : e + 2;
            } else if (starts("<!--")) {
                size_t e = s_.find("-->", p_);
                p_ = (e == std::string::npos) ? s_.size() : e + 3;
            } else if (starts("<!")) {
                // <!DOCTYPE ...> 可能带内部子集 [...]，括号配平跳过
                int depth = 0;
                size_t i = p_ + 2;
                for (; i < s_.size(); ++i) {
                    if (s_[i] == '[')
                        ++depth;
                    else if (s_[i] == ']')
                        --depth;
                    else if (s_[i] == '>' && depth <= 0)
                        break;
                }
                p_ = (i < s_.size()) ? i + 1 : s_.size();
            } else {
                return;
            }
        }
    }

    static bool is_name_char(char c) {
        return !(c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '>' || c == '/' || c == '=');
    }

    void parse_children(Node *parent, Node *self) {
        for (;;) {
            skip_misc();
            if (p_ >= s_.size())
                return;
            if (starts("</")) {
                size_t e = s_.find('>', p_);
                p_ = (e == std::string::npos) ? s_.size() : e + 1;
                return;
            }
            if (s_[p_] == '<') {
                auto n = parse_element(parent);
                if (!n)
                    return;
            } else {
                // 文本
                size_t e = s_.find('<', p_);
                if (e == std::string::npos)
                    e = s_.size();
                size_t tb = p_;
                std::string raw = s_.substr(p_, e - p_);
                p_ = e;
                if (self) {
                    if (self->text_len == 0 && !raw.empty()) {
                        self->text_off = tb;
                        self->text_len = raw.size();
                    }
                    self->text += decode_entities(raw);
                }
            }
        }
    }

    NodeP parse_element(Node *parent) {
        // 断言 s_[p_] == '<'
        ++p_;
        size_t b = p_;
        while (p_ < s_.size() && is_name_char(s_[p_]))
            ++p_;
        if (p_ == b)
            return nullptr;
        auto n = std::make_shared<Node>();
        n->tag = s_.substr(b, p_ - b);
        n->parent = parent;

        // 属性
        for (;;) {
            skip_ws();
            if (p_ >= s_.size())
                break;
            if (starts("/>")) {
                p_ += 2;
                if (parent)
                    parent->kids.push_back(n);
                return n;
            }
            if (s_[p_] == '>') {
                ++p_;
                break;
            }
            size_t ab = p_;
            while (p_ < s_.size() && is_name_char(s_[p_]))
                ++p_;
            std::string key = s_.substr(ab, p_ - ab);
            skip_ws();
            std::string val;
            if (p_ < s_.size() && s_[p_] == '=') {
                ++p_;
                skip_ws();
                if (p_ < s_.size() && (s_[p_] == '"' || s_[p_] == '\'')) {
                    char q = s_[p_++];
                    size_t vb = p_;
                    size_t ve = s_.find(q, p_);
                    if (ve == std::string::npos)
                        ve = s_.size();
                    val = decode_entities(s_.substr(vb, ve - vb));
                    p_ = (ve < s_.size()) ? ve + 1 : s_.size();
                } else {
                    size_t vb = p_;
                    while (p_ < s_.size() && !isspace((unsigned char)s_[p_]) && s_[p_] != '>' &&
                           s_[p_] != '/')
                        ++p_;
                    val = s_.substr(vb, p_ - vb);
                }
            }
            if (!key.empty())
                n->attrs.emplace_back(std::move(key), std::move(val));
        }

        if (parent)
            parent->kids.push_back(n);

        // 子节点 / 文本
        parse_children(n.get(), n.get());
        return n;
    }
};

inline NodeP parse(const std::string &xml) { return Parser(xml).run(); }

// ───────────────────────── 文件读取（gzip / 明文自适应） ─────────────────────────
inline bool is_gzip(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    unsigned char m[2] = {0, 0};
    size_t n = fread(m, 1, 2, f);
    fclose(f);
    return n == 2 && m[0] == 0x1f && m[1] == 0x8b;
}

inline bool gunzip_string(const std::string &in, std::string &out, std::string &err) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    // 16 + MAX_WBITS = 只接受 gzip 包装
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        err = "inflateInit2 失败";
        return false;
    }
    zs.next_in = (Bytef *)in.data();
    zs.avail_in = (uInt)in.size();
    out.clear();
    std::vector<char> buf(1 << 20);
    int ret = Z_OK;
    while (ret == Z_OK) {
        zs.next_out = (Bytef *)buf.data();
        zs.avail_out = (uInt)buf.size();
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret != Z_OK && ret != Z_STREAM_END) {
            err = std::string("inflate 失败: ") + (zs.msg ? zs.msg : "?");
            inflateEnd(&zs);
            return false;
        }
        out.append(buf.data(), buf.size() - zs.avail_out);
        if (ret == Z_STREAM_END)
            break;
        if (zs.avail_in == 0 && zs.avail_out != 0)
            break;
    }
    inflateEnd(&zs);
    return true;
}

// 读 prproj：自动识别 gzip（.prproj 基本都是 gzip 包着的 XML）
inline bool read_maybe_gz(const std::string &path, std::string &out, std::string &err) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "打不开文件: " + path;
        return false;
    }
    std::string raw;
    char buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        raw.append(buf, n);
    fclose(f);
    if (raw.size() > 2 && (unsigned char)raw[0] == 0x1f && (unsigned char)raw[1] == 0x8b)
        return gunzip_string(raw, out, err);
    out.swap(raw);
    return true;
}


// ───────────────────────── 写回（gzip / 明文自适应） ─────────────────────────
// 回写原则：不重新序列化整棵 XML。只在原文本上做定位替换，
// 未识别的节点、属性顺序、ObjectID 引用一律原样保留，最大程度兼容 Premiere。
inline bool gzip_string(const std::string &in, std::string &out, std::string &err) {
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        err = "deflateInit2 失败";
        return false;
    }
    zs.next_in = (Bytef *)in.data();
    zs.avail_in = (uInt)in.size();
    out.clear();
    std::vector<char> buf(1 << 20);
    int ret = Z_OK;
    while (ret != Z_STREAM_END) {
        zs.next_out = (Bytef *)buf.data();
        zs.avail_out = (uInt)buf.size();
        ret = deflate(&zs, Z_FINISH);
        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            deflateEnd(&zs);
            err = std::string("deflate 失败: ") + (zs.msg ? zs.msg : "?");
            return false;
        }
        out.append(buf.data(), buf.size() - zs.avail_out);
    }
    deflateEnd(&zs);
    return true;
}

inline bool write_file(const std::string &path, const std::string &data, std::string &err) {
    FILE *f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "写不了文件: " + path;
        return false;
    }
    size_t n = fwrite(data.data(), 1, data.size(), f);
    fflush(f);
    fclose(f);
    if (n != data.size()) {
        err = "写入不完整: " + path;
        return false;
    }
    return true;
}

}  // namespace xl
