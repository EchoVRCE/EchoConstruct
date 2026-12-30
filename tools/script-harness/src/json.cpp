#include <scr/json.hpp>

#include <charconv>
#include <cstring>

namespace scr {
namespace {

constexpr int kMaxDepth = 64;

struct Parser {
    std::string_view s;
    std::size_t      p{};
    std::string*     err{};

    bool fail(const char* what) {
        *err = std::string(what) + " at byte " + std::to_string(p);
        return false;
    }
    void skip_ws() {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\n' || s[p] == '\r')) ++p;
    }
};

}  // namespace

u64 Json::as_u64(u32 i, bool& ok) const noexcept {
    const Node& n = nodes_[i];
    ok = n.type == JType::Number && n.is_int && !n.negative;
    return ok ? n.uval : 0;
}

double Json::as_double(u32 i) const noexcept {
    const Node& n = nodes_[i];
    if (!n.is_int) return n.dval;
    const double m = static_cast<double>(n.uval);
    return n.negative ? -m : m;
}

std::string_view Json::as_string(u32 i) const noexcept {
    const Node& n = nodes_[i];
    if (n.type != JType::String) return {};
    return std::string_view(strbuf_).substr(n.str_off, n.str_len);
}

std::string_view Json::key(u32 i, u32 k) const noexcept {
    const Member& m = member_[nodes_[i].first + k];
    return std::string_view(strbuf_).substr(m.key_off, m.key_len);
}

u32 Json::find(u32 i, std::string_view name) const noexcept {
    const Node& n = nodes_[i];
    if (n.type != JType::Object) return kNone;
    for (u32 k = 0; k < n.count; ++k) {
        const Member& m = member_[n.first + k];
        if (std::string_view(strbuf_).substr(m.key_off, m.key_len) == name) return m.value;
    }
    return kNone;
}

bool Json::parse(std::string text, std::string& error) {
    text_ = std::move(text);
    strbuf_.clear();
    nodes_.clear();
    child_.clear();
    member_.clear();
    root_ = kNone;
    error.clear();

    // The arenas grow by amortised push_back, but the string buffer must NOT reallocate while views
    // into it are alive -- and none are during parsing, since every view is taken afterwards. The
    // reserve is for speed only.
    strbuf_.reserve(text_.size() / 4 + 16);
    nodes_.reserve(text_.size() / 32 + 16);

    Parser ps{text_, 0, &error};

    // Recursive descent with an explicit depth cap. The fact files nest four deep; the cap is here
    // because a parser whose only limit is the host stack turns a malformed input into a process
    // death rather than a diagnostic.
    struct Impl {
        Json&   doc;
        Parser& ps;

        bool value(u32& out, int depth) {
            if (depth > kMaxDepth) return ps.fail("nesting too deep");
            ps.skip_ws();
            if (ps.p >= ps.s.size()) return ps.fail("unexpected end of input");
            const char c = ps.s[ps.p];
            switch (c) {
                case '{': return object(out, depth);
                case '[': return array(out, depth);
                case '"': return string_node(out);
                case 't': return literal(out, "true", JType::Bool, 1);
                case 'f': return literal(out, "false", JType::Bool, 0);
                case 'n': return literal(out, "null", JType::Null, 0);
                default:  return number(out);
            }
        }

        bool literal(u32& out, std::string_view word, JType t, u64 v) {
            if (ps.s.compare(ps.p, word.size(), word) != 0) return ps.fail("bad literal");
            ps.p += word.size();
            Node n;
            n.type = t;
            n.uval = v;
            out = static_cast<u32>(doc.nodes_.size());
            doc.nodes_.push_back(n);
            return true;
        }

        bool raw_string(u32& off, u32& len) {
            if (ps.s[ps.p] != '"') return ps.fail("expected a string");
            ++ps.p;
            const std::size_t start = doc.strbuf_.size();
            while (true) {
                if (ps.p >= ps.s.size()) return ps.fail("unterminated string");
                const char c = ps.s[ps.p];
                if (c == '"') { ++ps.p; break; }
                if (c != '\\') { doc.strbuf_.push_back(c); ++ps.p; continue; }
                ++ps.p;
                if (ps.p >= ps.s.size()) return ps.fail("unterminated escape");
                const char e = ps.s[ps.p++];
                switch (e) {
                    case '"':  doc.strbuf_.push_back('"');  break;
                    case '\\': doc.strbuf_.push_back('\\'); break;
                    case '/':  doc.strbuf_.push_back('/');  break;
                    case 'b':  doc.strbuf_.push_back('\b'); break;
                    case 'f':  doc.strbuf_.push_back('\f'); break;
                    case 'n':  doc.strbuf_.push_back('\n'); break;
                    case 'r':  doc.strbuf_.push_back('\r'); break;
                    case 't':  doc.strbuf_.push_back('\t'); break;
                    case 'u': {
                        if (ps.p + 4 > ps.s.size()) return ps.fail("truncated \\u escape");
                        unsigned cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            const char h = ps.s[ps.p + static_cast<std::size_t>(k)];
                            unsigned d;
                            if (h >= '0' && h <= '9') d = static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') d = static_cast<unsigned>(h - 'a') + 10;
                            else if (h >= 'A' && h <= 'F') d = static_cast<unsigned>(h - 'A') + 10;
                            else return ps.fail("bad \\u escape");
                            cp = (cp << 4) | d;
                        }
                        ps.p += 4;
                        // Surrogate halves are refused rather than replaced: no fact file contains
                        // one, and inventing a replacement character is a silent edit of the data.
                        if (cp >= 0xD800 && cp <= 0xDFFF) return ps.fail("surrogate escape");
                        if (cp < 0x80) {
                            doc.strbuf_.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            doc.strbuf_.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            doc.strbuf_.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            doc.strbuf_.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            doc.strbuf_.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            doc.strbuf_.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: return ps.fail("bad escape");
                }
            }
            off = static_cast<u32>(start);
            len = static_cast<u32>(doc.strbuf_.size() - start);
            return true;
        }

        bool string_node(u32& out) {
            Node n;
            n.type = JType::String;
            if (!raw_string(n.str_off, n.str_len)) return false;
            out = static_cast<u32>(doc.nodes_.size());
            doc.nodes_.push_back(n);
            return true;
        }

        bool number(u32& out) {
            const std::size_t start = ps.p;
            if (ps.p < ps.s.size() && (ps.s[ps.p] == '-' || ps.s[ps.p] == '+')) ++ps.p;
            bool floaty = false;
            while (ps.p < ps.s.size()) {
                const char c = ps.s[ps.p];
                if (c >= '0' && c <= '9') { ++ps.p; continue; }
                if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                    floaty = true;
                    ++ps.p;
                    continue;
                }
                break;
            }
            if (ps.p == start) return ps.fail("expected a number");
            const std::string_view tok = ps.s.substr(start, ps.p - start);

            Node n;
            n.type = JType::Number;
            if (floaty) {
                n.is_int = false;
                const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), n.dval);
                if (r.ec != std::errc{} || r.ptr != tok.data() + tok.size()) {
                    return ps.fail("bad floating-point number");
                }
            } else {
                n.is_int = true;
                std::string_view digits = tok;
                if (!digits.empty() && (digits[0] == '-' || digits[0] == '+')) {
                    n.negative = digits[0] == '-';
                    digits.remove_prefix(1);
                }
                // UNSIGNED accumulation with an overflow check. A signed parse here would silently
                // wrap the stock constants that exceed INT64_MAX.
                const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), n.uval);
                if (r.ec == std::errc::result_out_of_range) return ps.fail("integer exceeds 64 bits");
                if (r.ec != std::errc{} || r.ptr != digits.data() + digits.size()) {
                    return ps.fail("bad integer");
                }
            }
            out = static_cast<u32>(doc.nodes_.size());
            doc.nodes_.push_back(n);
            return true;
        }

        bool array(u32& out, int depth) {
            ++ps.p;  // '['
            std::vector<u32> items;
            ps.skip_ws();
            if (ps.p < ps.s.size() && ps.s[ps.p] == ']') ++ps.p;
            else {
                while (true) {
                    u32 v = 0;
                    if (!value(v, depth + 1)) return false;
                    items.push_back(v);
                    ps.skip_ws();
                    if (ps.p >= ps.s.size()) return ps.fail("unterminated array");
                    if (ps.s[ps.p] == ',') { ++ps.p; continue; }
                    if (ps.s[ps.p] == ']') { ++ps.p; break; }
                    return ps.fail("expected , or ] in array");
                }
            }
            Node n;
            n.type = JType::Array;
            n.first = static_cast<u32>(doc.child_.size());
            n.count = static_cast<u32>(items.size());
            doc.child_.insert(doc.child_.end(), items.begin(), items.end());
            out = static_cast<u32>(doc.nodes_.size());
            doc.nodes_.push_back(n);
            return true;
        }

        bool object(u32& out, int depth) {
            ++ps.p;  // '{'
            std::vector<Member> members;
            ps.skip_ws();
            if (ps.p < ps.s.size() && ps.s[ps.p] == '}') ++ps.p;
            else {
                while (true) {
                    ps.skip_ws();
                    if (ps.p >= ps.s.size()) return ps.fail("unterminated object");
                    Member m;
                    if (!raw_string(m.key_off, m.key_len)) return false;
                    ps.skip_ws();
                    if (ps.p >= ps.s.size() || ps.s[ps.p] != ':') return ps.fail("expected :");
                    ++ps.p;
                    if (!value(m.value, depth + 1)) return false;
                    members.push_back(m);
                    ps.skip_ws();
                    if (ps.p >= ps.s.size()) return ps.fail("unterminated object");
                    if (ps.s[ps.p] == ',') { ++ps.p; continue; }
                    if (ps.s[ps.p] == '}') { ++ps.p; break; }
                    return ps.fail("expected , or } in object");
                }
            }
            Node n;
            n.type = JType::Object;
            n.first = static_cast<u32>(doc.member_.size());
            n.count = static_cast<u32>(members.size());
            doc.member_.insert(doc.member_.end(), members.begin(), members.end());
            out = static_cast<u32>(doc.nodes_.size());
            doc.nodes_.push_back(n);
            return true;
        }
    };

    Impl impl{*this, ps};
    u32 r = 0;
    if (!impl.value(r, 0)) return false;
    ps.skip_ws();
    if (ps.p != ps.s.size()) return ps.fail("trailing content after the document");
    root_ = r;
    return true;
}

}  // namespace scr
