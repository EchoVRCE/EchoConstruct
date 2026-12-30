#include "json.hpp"

#include <charconv>
#include <cstdlib>

namespace echo::importers::mesh::json {
namespace {

const Array& empty_array() {
    static const Array a;
    return a;
}
const Object& empty_object() {
    static const Object o;
    return o;
}

class Parser {
public:
    Parser(std::string_view text, ParseError& err) : text_(text), err_(&err) {}

    bool document(Value& out) {
        skip_space();
        if (!value(out, 0)) return false;
        skip_space();
        if (pos_ != text_.size()) return fail("trailing data after the JSON document");
        return true;
    }

private:
    bool fail(const char* reason) {
        if (err_->reason.empty()) {
            err_->offset = pos_;
            err_->reason = reason;
        }
        return false;
    }

    bool eof() const noexcept { return pos_ >= text_.size(); }
    char peek() const noexcept { return text_[pos_]; }

    void skip_space() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool literal(std::string_view word) {
        if (text_.compare(pos_, word.size(), word) != 0) return fail("unknown literal");
        pos_ += word.size();
        return true;
    }

    bool value(Value& out, int depth) {
        if (depth > kMaxDepth) return fail("nesting deeper than the parser's depth ceiling");
        if (eof()) return fail("unexpected end of input where a value was required");
        switch (peek()) {
            case '{': return object(out, depth);
            case '[': return array(out, depth);
            case '"': {
                std::string s;
                if (!string(s)) return false;
                out = Value(std::move(s));
                return true;
            }
            case 't':
                if (!literal("true")) return false;
                out = Value(true);
                return true;
            case 'f':
                if (!literal("false")) return false;
                out = Value(false);
                return true;
            case 'n':
                if (!literal("null")) return false;
                out = Value();
                return true;
            default: return number(out);
        }
    }

    bool object(Value& out, int depth) {
        ++pos_;  // '{'
        Object members;
        skip_space();
        if (!eof() && peek() == '}') {
            ++pos_;
            out = Value(std::move(members));
            return true;
        }
        for (;;) {
            skip_space();
            if (eof() || peek() != '"') return fail("object member name must be a string");
            std::string key;
            if (!string(key)) return false;
            skip_space();
            if (eof() || peek() != ':') return fail("expected ':' after an object member name");
            ++pos_;
            skip_space();
            Value member;
            if (!value(member, depth + 1)) return false;
            // A duplicate key means two different documents agree on nothing; refuse rather than
            // pick whichever the container happens to keep.
            if (!members.emplace(std::move(key), std::move(member)).second) {
                return fail("duplicate object member name");
            }
            skip_space();
            if (eof()) return fail("unterminated object");
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == '}') {
                ++pos_;
                out = Value(std::move(members));
                return true;
            }
            return fail("expected ',' or '}' in an object");
        }
    }

    bool array(Value& out, int depth) {
        ++pos_;  // '['
        Array items;
        skip_space();
        if (!eof() && peek() == ']') {
            ++pos_;
            out = Value(std::move(items));
            return true;
        }
        for (;;) {
            skip_space();
            Value item;
            if (!value(item, depth + 1)) return false;
            items.push_back(std::move(item));
            skip_space();
            if (eof()) return fail("unterminated array");
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                ++pos_;
                out = Value(std::move(items));
                return true;
            }
            return fail("expected ',' or ']' in an array");
        }
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80u) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800u) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp < 0x10000u) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool hex4(std::uint32_t& out) {
        if (pos_ + 4 > text_.size()) return fail("truncated \\u escape");
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text_[pos_ + static_cast<std::size_t>(i)];
            std::uint32_t d;
            if (c >= '0' && c <= '9') {
                d = static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                d = static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return fail("non-hexadecimal digit in a \\u escape");
            }
            v = (v << 4) | d;
        }
        pos_ += 4;
        out = v;
        return true;
    }

    bool string(std::string& out) {
        ++pos_;  // '"'
        out.clear();
        for (;;) {
            if (eof()) return fail("unterminated string");
            const char c = text_[pos_];
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (static_cast<unsigned char>(c) < 0x20u) {
                return fail("raw control character in a string");
            }
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (eof()) return fail("unterminated escape");
            const char e = text_[pos_++];
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!hex4(cp)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\'
                            || text_[pos_ + 1] != 'u') {
                            return fail("high surrogate without a following low surrogate");
                        }
                        pos_ += 2;
                        std::uint32_t low = 0;
                        if (!hex4(low)) return false;
                        if (low < 0xDC00u || low > 0xDFFFu) return fail("invalid low surrogate");
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        return fail("unpaired low surrogate");
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: return fail("unknown string escape");
            }
        }
    }

    bool number(Value& out) {
        const std::size_t start = pos_;
        if (!eof() && peek() == '-') ++pos_;
        if (eof() || peek() < '0' || peek() > '9') return fail("expected a number");
        if (peek() == '0') {
            ++pos_;
        } else {
            while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
        }
        if (!eof() && peek() == '.') {
            ++pos_;
            if (eof() || peek() < '0' || peek() > '9') return fail("digits required after '.'");
            while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
        }
        if (!eof() && (peek() == 'e' || peek() == 'E')) {
            ++pos_;
            if (!eof() && (peek() == '+' || peek() == '-')) ++pos_;
            if (eof() || peek() < '0' || peek() > '9') return fail("digits required in an exponent");
            while (!eof() && peek() >= '0' && peek() <= '9') ++pos_;
        }
        // MSVC's from_chars for `double` is correctly rounded, so the round-trip a glTF accessor
        // index or a float factor needs is exact rather than nearly so.
        double v = 0.0;
        const char* first = text_.data() + start;
        const char* last = text_.data() + pos_;
        const std::from_chars_result r = std::from_chars(first, last, v);
        if (r.ec != std::errc{} || r.ptr != last) return fail("number out of range");
        out = Value(v);
        return true;
    }

    std::string_view text_;
    std::size_t      pos_{0};
    ParseError*      err_;
};

}  // namespace

bool Value::as_bool(bool fallback) const noexcept {
    return kind_ == Kind::Bool ? bool_ : fallback;
}
double Value::as_number(double fallback) const noexcept {
    return kind_ == Kind::Number ? number_ : fallback;
}
std::string_view Value::as_string() const noexcept {
    return kind_ == Kind::String ? std::string_view(string_) : std::string_view();
}
const Array& Value::as_array() const noexcept {
    return kind_ == Kind::Array ? array_ : empty_array();
}
const Object& Value::as_object() const noexcept {
    return kind_ == Kind::Object ? object_ : empty_object();
}

const Value* Value::find(std::string_view key) const noexcept {
    if (kind_ != Kind::Object) return nullptr;
    const auto it = object_.find(key);
    return it == object_.end() ? nullptr : &it->second;
}

bool parse(std::string_view text, Value& out, ParseError& err) {
    err = ParseError{};
    Parser p(text, err);
    if (p.document(out)) return true;
    if (err.reason.empty()) err.reason = "malformed JSON";
    return false;
}

}  // namespace echo::importers::mesh::json
