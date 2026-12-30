#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <streambuf>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

// The two writers of a JSON string whose bytes a std::ostream& puts down (FWR-149 R1 (a)). mcp stays a stdlib-only
// leaf: these are names, not includes.
namespace echo::agent { struct JsonKeys; }          // defined only in src/shell-ui/app/agent/json_util.cpp
namespace echo::ui    { struct MaterialJsonKeys; }  // defined only in src/shell-ui/material_file.cpp

namespace echo::mcp {

namespace detail {
class AppendToString : public std::streambuf {
public:
    explicit AppendToString(std::string& out) noexcept : out_(out) {}

protected:
    int_type overflow(int_type ch) override {
        if (!traits_type::eq_int_type(ch, traits_type::eof())) out_.push_back(traits_type::to_char_type(ch));
        return traits_type::not_eof(ch);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        out_.append(s, static_cast<std::size_t>(n));
        return n;
    }

private:
    std::string& out_;
};
}  // namespace detail

// A small JSON DOM for the protocol layer and the tool registry. Objects keep insertion order and look keys up
// linearly: MCP messages and tool arguments hold a handful of keys, where a scan beats hashing.
class Json {
public:
    enum class Type : std::uint8_t { Null, Bool, Number, String, Array, Object };

    Json() = default;
    Json(std::nullptr_t) {}
    Json(bool b) : type_(Type::Bool), bool_(b) {}
    Json(int n) : type_(Type::Number), number_(n) {}
    Json(unsigned n) : type_(Type::Number), number_(n) {}
    Json(std::int64_t n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Json(std::uint64_t n) : type_(Type::Number), number_(static_cast<double>(n)) {}
    Json(double n) : type_(Type::Number), number_(n) {}
    Json(std::string s) : type_(Type::String), string_(std::move(s)) {}
    Json(std::string_view s) : type_(Type::String), string_(s) {}
    Json(const char* s) : type_(Type::String), string_(s) {}

    static Json array() { Json j; j.type_ = Type::Array; return j; }
    static Json object() { Json j; j.type_ = Type::Object; return j; }

    Type type() const noexcept { return type_; }
    bool is_null() const noexcept { return type_ == Type::Null; }
    bool is_bool() const noexcept { return type_ == Type::Bool; }
    bool is_number() const noexcept { return type_ == Type::Number; }
    bool is_string() const noexcept { return type_ == Type::String; }
    bool is_array() const noexcept { return type_ == Type::Array; }
    bool is_object() const noexcept { return type_ == Type::Object; }

    bool               as_bool(bool fallback = false) const noexcept { return is_bool() ? bool_ : fallback; }
    double             as_number(double fallback = 0) const noexcept { return is_number() ? number_ : fallback; }
    const std::string& as_string() const noexcept;   // empty unless a string

    // Arrays and objects share the element list; objects add a parallel key list.
    std::size_t              size() const noexcept { return items_.size(); }
    const std::vector<Json>& items() const noexcept { return items_; }
    const std::vector<std::string>& keys() const noexcept { return keys_; }
    const Json& operator[](std::size_t i) const noexcept;
    Json&       push(Json value);                     // makes a Null into an Array

    const Json* find(std::string_view key) const noexcept;
    const Json& operator[](std::string_view key) const noexcept;   // Null when absent
    const Json& operator[](const char* key) const noexcept { return (*this)[std::string_view(key)]; }
    Json&       set(std::string_view key, Json value);              // makes a Null into an Object; replaces

    std::string dump() const;
    void        dump_to(std::string& out) const;

    // Rejects trailing garbage, nesting deeper than 64 and invalid UTF-16 escapes. `error` gets "offset N: why".
    static std::optional<Json> parse(std::string_view text, std::string* error = nullptr);

private:
    friend struct ::echo::agent::JsonKeys;
    friend struct ::echo::ui::MaterialJsonKeys;
    // A string node whose text write(std::ostream&) puts down, as ui::ClipboardData::written. Private, so a caller
    // other than the two friends does not compile (C2248): the pin of FWR-149 condition (a).
    template <class Write>
    static Json written(Write&& write) {
        Json j{std::string{}};
        detail::AppendToString buffer(j.string_);
        std::ostream           out(&buffer);
        std::forward<Write>(write)(out);
        return j;
    }
    // An object member whose KEY write(std::ostream&) puts down; makes a Null into an Object and replaces, as set().
    template <class Write>
    Json& set_written(Write&& key, Json value) {
        std::string            spelled;
        detail::AppendToString buffer(spelled);
        std::ostream           out(&buffer);
        std::forward<Write>(key)(out);
        return set(spelled, std::move(value));
    }

    Type                     type_{Type::Null};
    bool                     bool_{};
    double                   number_{};
    std::string              string_;
    std::vector<Json>        items_;
    std::vector<std::string> keys_;
};

void append_json_string(std::string& out, std::string_view s);

// The subset of JSON Schema the thin envelopes use: type, enum, const, required, properties,
// additionalProperties (bool or schema), items, minimum/maximum, minLength/maxLength, minItems/maxItems.
// Returns the first violation as "<path>: <why>", path rooted at "$".
std::optional<std::string> validate_schema(const Json& schema, const Json& value);
// Clients that cannot send a nested value send it as JSON text: an argument the schema declares as an object or
// array that arrives as a string holding one is replaced by the parsed value. Anything else is left as sent.
Json decode_string_arguments(const Json& schema, const Json& args);

}  // namespace echo::mcp
