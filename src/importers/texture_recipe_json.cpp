// MATED P2: the recipe's one JSON form (sidecar, .ecmat and the agent op): canonical on write, strict on read.
#include <echo/importers/texture_recipe.hpp>

#include <echo/persistence/blob_ref.hpp>

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

namespace echo::importers {
namespace {

constexpr std::size_t kMaxJsonBytes = std::size_t{1} << 20;
constexpr int         kMaxDepth = 32;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), "texture_recipe", {}}});
}

constexpr std::array<std::string_view, 6> kTargets{"colour", "glow", "normal", "surface", "opacity", "mask"};
constexpr std::array<std::string_view, 7> kKinds{"image", "solid", "linear_gradient", "radial_gradient", "noise", "checker", "stock_map"};
constexpr std::array<std::string_view, 8> kBlends{"normal", "multiply", "screen", "overlay", "add", "subtract", "darken", "lighten"};

// ── Writer: fixed key order, no whitespace, floats in their shortest round-trip form.

class Writer {
public:
    std::string text;

    Writer& key(std::string_view k) {
        if (!first_) text += ',';
        first_ = false;
        string(k);
        text += ':';
        return *this;
    }
    void open(char c) {
        text += c;
        first_ = true;
    }
    void close(char c) {
        text += c;
        first_ = false;
    }
    void comma() {
        if (!first_) text += ',';
        first_ = false;
    }
    void string(std::string_view s) {
        text += '"';
        for (const char ch : s) {
            const auto c = static_cast<unsigned char>(ch);
            if (c == '"') text += "\\\"";
            else if (c == '\\') text += "\\\\";
            else if (c < 0x20) {
                char esc[8];
                std::snprintf(esc, sizeof esc, "\\u%04x", c);
                text += esc;
            } else text += ch;
        }
        text += '"';
    }
    void number(f32 v) {
        if (v == 0.f) v = 0.f;   // -0 writes as 0, so equal recipes hash equal
        char buf[32];
        const auto end = std::to_chars(buf, buf + sizeof buf, v).ptr;
        text.append(buf, end);
    }
    void integer(u64 v) { text += std::to_string(v); }
    void boolean(bool v) { text += v ? "true" : "false"; }
    void hex(u64 v) {
        char buf[24];
        std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
        string(buf);
    }
    template <std::size_t N>
    void numbers(const std::array<f32, N>& v) {
        open('[');
        for (const f32 x : v) {
            comma();
            number(x);
        }
        close(']');
    }

private:
    bool first_{true};
};

void write_source(Writer& w, const RecipeSource& s) {
    w.open('{');
    w.key("kind").string(kKinds[u8(s.kind)]);
    w.key("image").string(s.image);
    w.key("stock_texture").hex(s.stock_texture);
    w.key("a").numbers(s.a);
    w.key("b").numbers(s.b);
    w.key("angle_deg").number(s.angle_deg);
    w.key("scale").number(s.scale);
    w.key("seed").integer(s.seed);
    w.key("octaves").integer(s.octaves);
    w.key("roughness").number(s.roughness);
    w.key("repeat_u").integer(s.repeat_u);
    w.key("repeat_v").integer(s.repeat_v);
    w.key("flip_u").boolean(s.flip_u);
    w.key("flip_v").boolean(s.flip_v);
    w.key("rotate90").integer(s.rotate90);
    w.key("brightness").number(s.brightness);
    w.key("contrast").number(s.contrast);
    w.key("saturation").number(s.saturation);
    w.key("hue_deg").number(s.hue_deg);
    w.key("gamma").number(s.gamma);
    if (s.tint) w.key("tint").numbers(*s.tint);
    w.key("invert").boolean(s.invert);
    w.close('}');
}

// ── Reader: a small strict JSON parser (RFC 8259: no NaN, no comments, no trailing commas), then a typed walk.

struct Json {
    enum class Type : u8 { Null, Bool, Number, String, Array, Object } type{Type::Null};
    bool                     boolean{};
    double                   number{};
    std::string_view         token;    // Number: its text, so a float is read as a float (no double rounding)
    std::string              text;
    std::vector<Json>        items;    // Array items, or Object values
    std::vector<std::string> keys;     // Object keys, in file order
};

class Parser {
public:
    explicit Parser(std::string_view in) : in_(in) {}

    bool document(Json& out) {
        skip();
        if (!value(out, "recipe", 0)) return false;
        skip();
        if (at_ < in_.size()) return fail("recipe", "unexpected text after the recipe object");
        return true;
    }
    const std::string& error() const { return error_; }

private:
    std::string_view in_;
    std::size_t      at_{};
    std::string      error_;

    bool fail(const std::string& path, const std::string& what) {
        if (error_.empty()) error_ = path + ": " + what + " (at byte " + std::to_string(at_) + ")";
        return false;
    }
    void skip() {
        while (at_ < in_.size() && (in_[at_] == ' ' || in_[at_] == '\t' || in_[at_] == '\n' || in_[at_] == '\r')) ++at_;
    }
    bool literal(std::string_view word) {
        if (in_.substr(at_, word.size()) != word) return false;
        at_ += word.size();
        return true;
    }

    bool value(Json& out, const std::string& path, int depth) {
        if (depth > kMaxDepth) return fail(path, "nested too deeply");
        if (at_ >= in_.size()) return fail(path, "the text ends where a value should be");
        const char c = in_[at_];
        if (c == '{') return object(out, path, depth);
        if (c == '[') return array(out, path, depth);
        if (c == '"') {
            out.type = Json::Type::String;
            return string(out.text, path);
        }
        if (literal("true") || literal("false")) {
            out.type = Json::Type::Bool;
            out.boolean = c == 't';
            return true;
        }
        if (literal("null")) {
            out.type = Json::Type::Null;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) return number(out, path);
        return fail(path, "is not a JSON value (NaN and Infinity are not numbers in a recipe)");
    }

    bool number(Json& out, const std::string& path) {
        const std::size_t start = at_;
        const auto digits = [&] {
            const std::size_t from = at_;
            while (at_ < in_.size() && in_[at_] >= '0' && in_[at_] <= '9') ++at_;
            return at_ > from;
        };
        if (in_[at_] == '-') ++at_;
        if (at_ < in_.size() && in_[at_] == '0') ++at_;
        else if (!digits()) return fail(path, "is not a number");
        if (at_ < in_.size() && in_[at_] == '.') {
            ++at_;
            if (!digits()) return fail(path, "has no digits after its decimal point");
        }
        if (at_ < in_.size() && (in_[at_] == 'e' || in_[at_] == 'E')) {
            ++at_;
            if (at_ < in_.size() && (in_[at_] == '+' || in_[at_] == '-')) ++at_;
            if (!digits()) return fail(path, "has no digits in its exponent");
        }
        const auto [end, ec] = std::from_chars(in_.data() + start, in_.data() + at_, out.number);
        if (ec != std::errc{} || end != in_.data() + at_ || !std::isfinite(out.number)) return fail(path, "is not a finite number");
        out.type = Json::Type::Number;
        out.token = in_.substr(start, at_ - start);
        return true;
    }

    bool hex4(u32& v) {
        if (at_ + 4 > in_.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = in_[at_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= u32(c - '0');
            else if (c >= 'a' && c <= 'f') v |= u32(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= u32(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool string(std::string& out, const std::string& path) {
        ++at_;   // the opening quote
        while (at_ < in_.size()) {
            const char c = in_[at_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return fail(path, "holds an unescaped control character");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (at_ >= in_.size()) break;
            const char e = in_[at_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    u32 cp = 0;
                    if (!hex4(cp)) return fail(path, "has a bad \\u escape");
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        u32 low = 0;
                        if (!literal("\\u") || !hex4(low) || low < 0xDC00 || low > 0xDFFF) return fail(path, "has an unpaired surrogate");
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return fail(path, "has an unpaired surrogate");
                    }
                    if (cp < 0x80) out += char(cp);
                    else if (cp < 0x800) out += char(0xC0 | (cp >> 6)), out += char(0x80 | (cp & 0x3F));
                    else if (cp < 0x10000) out += char(0xE0 | (cp >> 12)), out += char(0x80 | ((cp >> 6) & 0x3F)), out += char(0x80 | (cp & 0x3F));
                    else
                        out += char(0xF0 | (cp >> 18)), out += char(0x80 | ((cp >> 12) & 0x3F)), out += char(0x80 | ((cp >> 6) & 0x3F)),
                            out += char(0x80 | (cp & 0x3F));
                    break;
                }
                default: return fail(path, "has an unknown escape");
            }
        }
        return fail(path, "the text ends inside a string");
    }

    bool array(Json& out, const std::string& path, int depth) {
        out.type = Json::Type::Array;
        ++at_;
        skip();
        if (at_ < in_.size() && in_[at_] == ']') {
            ++at_;
            return true;
        }
        for (;;) {
            const std::string item = path + "[" + std::to_string(out.items.size()) + "]";
            skip();
            if (!value(out.items.emplace_back(), item, depth + 1)) return false;
            skip();
            if (at_ < in_.size() && in_[at_] == ',') {
                ++at_;
                continue;
            }
            if (at_ < in_.size() && in_[at_] == ']') {
                ++at_;
                return true;
            }
            return fail(item, "is not followed by ',' or ']'");
        }
    }

    bool object(Json& out, const std::string& path, int depth) {
        out.type = Json::Type::Object;
        ++at_;
        skip();
        if (at_ < in_.size() && in_[at_] == '}') {
            ++at_;
            return true;
        }
        for (;;) {
            skip();
            if (at_ >= in_.size() || in_[at_] != '"') return fail(path, "expects a quoted key");
            std::string key;
            if (!string(key, path)) return false;
            const std::string child = path == "recipe" ? key : path + "." + key;
            for (const std::string& k : out.keys)
                if (k == key) return fail(child, "appears twice");
            skip();
            if (at_ >= in_.size() || in_[at_] != ':') return fail(child, "is not followed by ':'");
            ++at_;
            skip();
            out.keys.push_back(std::move(key));
            if (!value(out.items.emplace_back(), child, depth + 1)) return false;
            skip();
            if (at_ < in_.size() && in_[at_] == ',') {
                ++at_;
                continue;
            }
            if (at_ < in_.size() && in_[at_] == '}') {
                ++at_;
                return true;
            }
            return fail(child, "is not followed by ',' or '}'");
        }
    }
};

class Walk {
public:
    std::string error;

    bool fail(const std::string& path, const std::string& what) {
        if (error.empty()) error = path + ": " + what;
        return false;
    }

    bool type(const Json& v, Json::Type t, const std::string& path, const char* what) {
        return v.type == t || fail(path, std::string("must be ") + what);
    }
    bool f32_of(const Json& v, const std::string& path, f32& out) {
        if (!type(v, Json::Type::Number, path, "a number")) return false;
        const auto [end, ec] = std::from_chars(v.token.data(), v.token.data() + v.token.size(), out);
        if (ec != std::errc{} || end != v.token.data() + v.token.size() || !std::isfinite(out)) return fail(path, "is not a finite number");
        return true;
    }
    bool u32_of(const Json& v, const std::string& path, u32& out, u32 max = std::numeric_limits<u32>::max()) {
        if (!type(v, Json::Type::Number, path, "a whole number")) return false;
        if (v.number < 0 || v.number > double(max) || std::floor(v.number) != v.number)
            return fail(path, "must be a whole number from 0 to " + std::to_string(max));
        out = u32(v.number);
        return true;
    }
    bool u8_of(const Json& v, const std::string& path, u8& out) {
        u32 wide = 0;
        if (!u32_of(v, path, wide, 255)) return false;
        out = u8(wide);
        return true;
    }
    bool bool_of(const Json& v, const std::string& path, bool& out) {
        if (!type(v, Json::Type::Bool, path, "true or false")) return false;
        out = v.boolean;
        return true;
    }
    bool string_of(const Json& v, const std::string& path, std::string& out) {
        if (!type(v, Json::Type::String, path, "a string")) return false;
        out = v.text;
        return true;
    }
    bool hex_of(const Json& v, const std::string& path, u64& out) {
        if (!type(v, Json::Type::String, path, "a \"0x\" + 16 hex digits string")) return false;
        const std::string& t = v.text;
        if (t.size() != 18 || t[0] != '0' || (t[1] != 'x' && t[1] != 'X')) return fail(path, "must be \"0x\" followed by 16 hex digits");
        const auto [end, ec] = std::from_chars(t.data() + 2, t.data() + t.size(), out, 16);
        if (ec != std::errc{} || end != t.data() + t.size()) return fail(path, "must be \"0x\" followed by 16 hex digits");
        return true;
    }
    template <std::size_t N>
    bool numbers_of(const Json& v, const std::string& path, std::array<f32, N>& out) {
        if (!type(v, Json::Type::Array, path, "an array of numbers")) return false;
        if (v.items.size() != N) return fail(path, "must hold exactly " + std::to_string(N) + " numbers");
        for (std::size_t i = 0; i < N; ++i)
            if (!f32_of(v.items[i], path + "[" + std::to_string(i) + "]", out[i])) return false;
        return true;
    }
    template <class E, std::size_t N>
    bool enum_of(const Json& v, const std::string& path, const std::array<std::string_view, N>& names, E& out) {
        if (!type(v, Json::Type::String, path, "a string")) return false;
        for (std::size_t i = 0; i < N; ++i)
            if (v.text == names[i]) {
                out = E(i);
                return true;
            }
        std::string list;
        for (const std::string_view n : names) list += (list.empty() ? "" : ", ") + std::string(n);
        return fail(path, "'" + v.text + "' is not one of " + list);
    }
    // Calls field(key, value, path) for each member; the callback returns false on an unknown key.
    template <class F>
    bool members(const Json& v, const std::string& path, F field) {
        if (!type(v, Json::Type::Object, path, "an object")) return false;
        for (std::size_t i = 0; i < v.keys.size(); ++i) {
            const std::string child = path.empty() ? v.keys[i] : path + "." + v.keys[i];
            const std::optional<bool> read = field(std::string_view(v.keys[i]), v.items[i], child);
            if (!read) return fail(child, "is not a recipe key");
            if (!*read) return false;
        }
        return true;
    }

    bool source(const Json& v, const std::string& path, RecipeSource& s) {
        return members(v, path, [&](std::string_view k, const Json& x, const std::string& p) -> std::optional<bool> {
            if (k == "kind") return enum_of(x, p, kKinds, s.kind);
            if (k == "image") return string_of(x, p, s.image);
            if (k == "stock_texture") return hex_of(x, p, s.stock_texture);
            if (k == "a") return numbers_of(x, p, s.a);
            if (k == "b") return numbers_of(x, p, s.b);
            if (k == "angle_deg") return f32_of(x, p, s.angle_deg);
            if (k == "scale") return f32_of(x, p, s.scale);
            if (k == "seed") return u32_of(x, p, s.seed);
            if (k == "octaves") return u8_of(x, p, s.octaves);
            if (k == "roughness") return f32_of(x, p, s.roughness);
            if (k == "repeat_u") return u32_of(x, p, s.repeat_u);
            if (k == "repeat_v") return u32_of(x, p, s.repeat_v);
            if (k == "flip_u") return bool_of(x, p, s.flip_u);
            if (k == "flip_v") return bool_of(x, p, s.flip_v);
            if (k == "rotate90") return u8_of(x, p, s.rotate90);
            if (k == "brightness") return f32_of(x, p, s.brightness);
            if (k == "contrast") return f32_of(x, p, s.contrast);
            if (k == "saturation") return f32_of(x, p, s.saturation);
            if (k == "hue_deg") return f32_of(x, p, s.hue_deg);
            if (k == "gamma") return f32_of(x, p, s.gamma);
            if (k == "tint") return numbers_of(x, p, s.tint.emplace());
            if (k == "invert") return bool_of(x, p, s.invert);
            return std::nullopt;
        });
    }

    bool layer(const Json& v, const std::string& path, RecipeLayer& l) {
        return members(v, path, [&](std::string_view k, const Json& x, const std::string& p) -> std::optional<bool> {
            if (k == "name") return string_of(x, p, l.name);
            if (k == "colour") return source(x, p, l.colour);
            if (k == "mask") return source(x, p, l.mask.emplace());
            if (k == "blend") return enum_of(x, p, kBlends, l.blend);
            if (k == "opacity") return f32_of(x, p, l.opacity);
            if (k == "visible") return bool_of(x, p, l.visible);
            return std::nullopt;
        });
    }

    bool surface(const Json& v, const std::string& path, SurfaceChannels& s) {
        return members(v, path, [&](std::string_view k, const Json& x, const std::string& p) -> std::optional<bool> {
            if (k == "constant") return numbers_of(x, p, s.constant);
            if (k == "channels") {
                if (!type(x, Json::Type::Array, p, "an array of 4 sources or nulls")) return false;
                if (x.items.size() != 4) return fail(p, "must hold exactly 4 entries (R metal, G roughness, B tint, A diffuse)");
                for (std::size_t c = 0; c < 4; ++c) {
                    if (x.items[c].type == Json::Type::Null) continue;
                    if (!source(x.items[c], p + "[" + std::to_string(c) + "]", s.channel[c].emplace())) return false;
                }
                return true;
            }
            return std::nullopt;
        });
    }

    bool recipe(const Json& v, TextureRecipe& r) {
        return members(v, "", [&](std::string_view k, const Json& x, const std::string& p) -> std::optional<bool> {
            if (k == "version") return u32_of(x, p, r.version);
            if (k == "target") return enum_of(x, p, kTargets, r.target);
            if (k == "width") return u32_of(x, p, r.width);
            if (k == "height") return u32_of(x, p, r.height);
            if (k == "layers") {
                if (!type(x, Json::Type::Array, p, "an array of layers")) return false;
                if (x.items.size() > kRecipeMaxLayers) return fail(p, "a recipe has at most " + std::to_string(kRecipeMaxLayers) + " layers");
                r.layers.resize(x.items.size());
                for (std::size_t i = 0; i < x.items.size(); ++i)
                    if (!layer(x.items[i], p + "[" + std::to_string(i) + "]", r.layers[i])) return false;
                return true;
            }
            if (k == "normal_base") return source(x, p, r.normal_base.emplace());
            if (k == "height_strength") return f32_of(x, p, r.height_strength);
            if (k == "surface") return surface(x, p, r.surface);
            return std::nullopt;
        });
    }
};

}  // namespace

Result<std::string> recipe_to_json(const TextureRecipe& r) {
    if (Status valid = validate_recipe(r); !valid.ok()) return Result<std::string>(std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end()));
    Writer w;
    w.open('{');
    w.key("version").integer(r.version);
    w.key("target").string(kTargets[u8(r.target)]);
    w.key("width").integer(r.width);
    w.key("height").integer(r.height);
    w.key("layers").open('[');
    for (const RecipeLayer& l : r.layers) {
        w.comma();
        w.open('{');
        w.key("name").string(l.name);
        w.key("colour");
        write_source(w, l.colour);
        if (l.mask) {
            w.key("mask");
            write_source(w, *l.mask);
        }
        w.key("blend").string(kBlends[u8(l.blend)]);
        w.key("opacity").number(l.opacity);
        w.key("visible").boolean(l.visible);
        w.close('}');
    }
    w.close(']');
    if (r.normal_base) {
        w.key("normal_base");
        write_source(w, *r.normal_base);
    }
    w.key("height_strength").number(r.height_strength);
    w.key("surface").open('{');
    w.key("channels").open('[');
    for (const std::optional<RecipeSource>& c : r.surface.channel) {
        w.comma();
        if (c) write_source(w, *c);
        else w.text += "null";
    }
    w.close(']');
    w.key("constant").numbers(r.surface.constant);
    w.close('}');
    w.close('}');
    return std::move(w.text);
}

Result<TextureRecipe> recipe_from_json(std::string_view text) {
    if (text.size() > kMaxJsonBytes)
        return refuse<TextureRecipe>("MAT.RECIPE.LIMIT", "recipe: " + std::to_string(text.size()) + " bytes is above the 1 MB a recipe may take");
    Json   root;
    Parser parser(text);
    if (!parser.document(root)) return refuse<TextureRecipe>("MAT.RECIPE.ARGS", parser.error());
    Walk walk;
    if (root.type != Json::Type::Object) return refuse<TextureRecipe>("MAT.RECIPE.ARGS", "recipe: must be a JSON object");
    // The version first: a newer file's unknown keys must not hide that it is newer.
    for (std::size_t i = 0; i < root.keys.size(); ++i) {
        if (root.keys[i] != "version") continue;
        u32 version = 0;
        if (!walk.u32_of(root.items[i], "version", version)) return refuse<TextureRecipe>("MAT.RECIPE.ARGS", walk.error);
        if (version > kRecipeVersion)
            return refuse<TextureRecipe>("MAT.RECIPE.ARGS", "version: this recipe is format " + std::to_string(version)
                                                                + ", made by a newer EchoConstruct; this one reads up to format " + std::to_string(kRecipeVersion));
    }
    TextureRecipe r;
    if (!walk.recipe(root, r)) return refuse<TextureRecipe>("MAT.RECIPE.ARGS", walk.error);
    if (Status valid = validate_recipe(r); !valid.ok()) return Result<TextureRecipe>(std::vector<Diagnostic>(valid.diagnostics().begin(), valid.diagnostics().end()));
    return r;
}

Result<u64> recipe_hash(const TextureRecipe& r) {
    Result<std::string> json = recipe_to_json(r);
    if (!json.ok()) return Result<u64>(std::vector<Diagnostic>(json.diagnostics().begin(), json.diagnostics().end()));
    const std::string& text = json.value();
    Result<model::Sha256> digest = persist::sha256(std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
    if (!digest.ok()) return Result<u64>(std::vector<Diagnostic>(digest.diagnostics().begin(), digest.diagnostics().end()));
    u64 h = 0;
    for (int i = 0; i < 8; ++i) h = (h << 8) | digest.value()[i];   // big-endian: the hex of h is the digest's first 16 digits
    return h;
}

}  // namespace echo::importers
