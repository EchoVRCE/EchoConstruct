#include <echo/mcp/json.hpp>

#include <yyjson.h>

#include <charconv>
#include <cmath>
#include <cstdio>

namespace echo::mcp {
namespace {

const Json        kNull;
const std::string kEmpty;

constexpr int kMaxDepth = 64;

void append_hex4(std::string& out, unsigned v) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('\\');
    out.push_back('u');
    for (int shift = 12; shift >= 0; shift -= 4) out.push_back(kHex[(v >> shift) & 0xF]);
}

const char* type_name(Json::Type t) {
    switch (t) {
    case Json::Type::Null: return "null";
    case Json::Type::Bool: return "boolean";
    case Json::Type::Number: return "number";
    case Json::Type::String: return "string";
    case Json::Type::Array: return "array";
    case Json::Type::Object: return "object";
    }
    return "?";
}

bool type_matches(std::string_view want, const Json& v) {
    if (want == "integer") return v.is_number() && std::floor(v.as_number()) == v.as_number();
    if (want == "number") return v.is_number();
    return want == type_name(v.type());
}

bool equal(const Json& a, const Json& b) {
    return a.type() == b.type() && a.dump() == b.dump();
}

std::optional<std::string> check(const Json& schema, const Json& v, const std::string& path) {
    if (!schema.is_object()) return std::nullopt;
    if (const Json* type = schema.find("type")) {
        bool ok = false;
        if (type->is_string()) ok = type_matches(type->as_string(), v);
        for (const Json& t : type->items()) ok = ok || type_matches(t.as_string(), v);
        if (!ok) return path + ": expected " + (type->is_string() ? type->as_string() : type->dump()) + ", got " + type_name(v.type());
    }
    if (const Json* allowed = schema.find("enum")) {
        bool found = false;
        for (const Json& a : allowed->items()) found = found || equal(a, v);
        if (!found) return path + ": must be one of " + allowed->dump();
    }
    if (const Json* c = schema.find("const"); c && !equal(*c, v)) return path + ": must be " + c->dump();
    if (v.is_number()) {
        if (const Json* m = schema.find("minimum"); m && v.as_number() < m->as_number()) return path + ": below minimum " + m->dump();
        if (const Json* m = schema.find("maximum"); m && v.as_number() > m->as_number()) return path + ": above maximum " + m->dump();
    }
    if (v.is_string()) {
        if (const Json* m = schema.find("minLength"); m && v.as_string().size() < m->as_number()) return path + ": shorter than " + m->dump();
        if (const Json* m = schema.find("maxLength"); m && v.as_string().size() > m->as_number()) return path + ": longer than " + m->dump();
    }
    if (v.is_array()) {
        if (const Json* m = schema.find("minItems"); m && v.size() < m->as_number()) return path + ": fewer than " + m->dump() + " items";
        if (const Json* m = schema.find("maxItems"); m && v.size() > m->as_number()) return path + ": more than " + m->dump() + " items";
        if (const Json* items = schema.find("items")) {
            for (std::size_t i = 0; i < v.size(); ++i)
                if (auto e = check(*items, v[i], path + "[" + std::to_string(i) + "]")) return e;
        }
    }
    if (v.is_object()) {
        if (const Json* required = schema.find("required")) {
            for (const Json& r : required->items())
                if (!v.find(r.as_string())) return path + ": missing required property '" + r.as_string() + "'";
        }
        const Json* props = schema.find("properties");
        const Json* extra = schema.find("additionalProperties");
        for (std::size_t i = 0; i < v.size(); ++i) {
            const std::string& key = v.keys()[i];
            const std::string  child = path + "." + key;
            if (const Json* sub = props ? props->find(key) : nullptr) {
                if (auto e = check(*sub, v[i], child)) return e;
            } else if (extra && extra->is_bool() && !extra->as_bool()) {
                return child + ": unknown property";
            } else if (extra && extra->is_object()) {
                if (auto e = check(*extra, v[i], child)) return e;
            }
        }
    }
    return std::nullopt;
}

}  // namespace

const std::string& Json::as_string() const noexcept {
    return is_string() ? string_ : kEmpty;
}

const Json& Json::operator[](std::size_t i) const noexcept {
    return i < items_.size() ? items_[i] : kNull;
}

Json& Json::push(Json value) {
    if (type_ == Type::Null) type_ = Type::Array;
    items_.push_back(std::move(value));
    return items_.back();
}

const Json* Json::find(std::string_view key) const noexcept {
    if (type_ != Type::Object) return nullptr;
    for (std::size_t i = 0; i < keys_.size(); ++i)
        if (keys_[i] == key) return &items_[i];
    return nullptr;
}

const Json& Json::operator[](std::string_view key) const noexcept {
    const Json* found = find(key);
    return found ? *found : kNull;
}

Json& Json::set(std::string_view key, Json value) {
    if (type_ == Type::Null) type_ = Type::Object;
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        if (keys_[i] == key) return items_[i] = std::move(value);
    }
    keys_.emplace_back(key);
    items_.push_back(std::move(value));
    return items_.back();
}

void append_json_string(std::string& out, std::string_view s) {
    out.push_back('"');
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) append_hex4(out, static_cast<unsigned char>(c));
            else out.push_back(c);
        }
    }
    out.push_back('"');
}

void Json::dump_to(std::string& out) const {
    switch (type_) {
    case Type::Null: out += "null"; break;
    case Type::Bool: out += bool_ ? "true" : "false"; break;
    case Type::Number: {
        char buf[32];
        // Integers print without an exponent so JSON-RPC ids and counts round-trip as written.
        const bool integral = std::floor(number_) == number_ && std::fabs(number_) < 9.007199254740992e15;
        const int  n = integral ? std::snprintf(buf, sizeof buf, "%.0f", number_) : std::snprintf(buf, sizeof buf, "%.17g", number_);
        out.append(buf, static_cast<std::size_t>(n));
        break;
    }
    case Type::String: append_json_string(out, string_); break;
    case Type::Array:
        out.push_back('[');
        for (std::size_t i = 0; i < items_.size(); ++i) {
            if (i) out.push_back(',');
            items_[i].dump_to(out);
        }
        out.push_back(']');
        break;
    case Type::Object:
        out.push_back('{');
        for (std::size_t i = 0; i < items_.size(); ++i) {
            if (i) out.push_back(',');
            append_json_string(out, keys_[i]);
            out.push_back(':');
            items_[i].dump_to(out);
        }
        out.push_back('}');
        break;
    }
}

std::string Json::dump() const {
    std::string out;
    dump_to(out);
    return out;
}

std::optional<Json> Json::parse(std::string_view text, std::string* error) {
    // yyjson parses (strict RFC 8259, UTF-8 and escapes checked); the DOM is then built in one linear pass, so a
    // body of many distinct keys costs O(n), not a duplicate scan per key. Duplicate keys keep the first.
    yyjson_read_err err{};
    yyjson_doc*     doc = yyjson_read_opts(const_cast<char*>(text.data()), text.size(), YYJSON_READ_NOFLAG, nullptr, &err);
    if (!doc) {
        if (error) *error = "offset " + std::to_string(err.pos) + ": " + err.msg;
        return std::nullopt;
    }
    bool too_deep = false;
    auto convert  = [&](auto& self, yyjson_val* v, int depth) -> Json {
        if (depth > kMaxDepth) {
            too_deep = true;
            return {};
        }
        switch (yyjson_get_type(v)) {
        case YYJSON_TYPE_BOOL: return Json(yyjson_get_bool(v));
        case YYJSON_TYPE_NUM: return Json(yyjson_get_num(v));
        case YYJSON_TYPE_STR: return Json(std::string(yyjson_get_str(v), yyjson_get_len(v)));
        case YYJSON_TYPE_ARR: {
            Json   out = Json::array();
            out.items_.reserve(yyjson_arr_size(v));
            yyjson_arr_iter it = yyjson_arr_iter_with(v);
            while (yyjson_val* item = yyjson_arr_iter_next(&it)) {
                out.items_.push_back(self(self, item, depth + 1));
                if (too_deep) return {};
            }
            return out;
        }
        case YYJSON_TYPE_OBJ: {
            Json   out = Json::object();
            out.items_.reserve(yyjson_obj_size(v));
            out.keys_.reserve(yyjson_obj_size(v));
            yyjson_obj_iter it = yyjson_obj_iter_with(v);
            while (yyjson_val* key = yyjson_obj_iter_next(&it)) {
                out.keys_.emplace_back(yyjson_get_str(key), yyjson_get_len(key));
                out.items_.push_back(self(self, yyjson_obj_iter_get_val(key), depth + 1));
                if (too_deep) return {};
            }
            return out;
        }
        default: return {};
        }
    };
    Json root = convert(convert, yyjson_doc_get_root(doc), 1);
    yyjson_doc_free(doc);
    if (too_deep) {
        if (error) *error = "nesting deeper than " + std::to_string(kMaxDepth);
        return std::nullopt;
    }
    return root;
}

Json decode_string_arguments(const Json& schema, const Json& args) {
    const Json* props = schema.find("properties");
    if (props == nullptr || !args.is_object()) return args;
    Json out = args;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Json* declared = args[i].is_string() ? props->find(args.keys()[i]) : nullptr;
        if (declared == nullptr) continue;
        const std::string& type = (*declared)["type"].as_string();
        if (type != "object" && type != "array") continue;
        if (std::optional<Json> parsed = Json::parse(args[i].as_string()); parsed && type_matches(type, *parsed)) out.set(args.keys()[i], std::move(*parsed));
    }
    return out;
}

std::optional<std::string> validate_schema(const Json& schema, const Json& value) {
    return check(schema, value, "$");
}

}  // namespace echo::mcp
