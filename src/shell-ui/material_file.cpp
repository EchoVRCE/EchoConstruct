// MATED P4: the .ecmat file and its import (design section 4.4). The library folders and their index are in
// material_library_index.cpp.
#include <ui/app_jobs.hpp>
#include <ui/material_file.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <ui/session.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_recipe.hpp>
#include <ui/project_assets.hpp>
#include "material_file_internal.hpp"

#include <echo/codecs/texture_author.hpp>
#include <echo/mcp/json.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/quest/texture_quest_import.hpp>

#include <miniz.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <thread>
#include <unordered_set>

namespace echo::ui {
namespace fs = std::filesystem;

// material.json's id fields. The second and last friend of mcp::Json::written (FWR-149 (a)): a key's bytes leave
// HexKey only through `out << key`.
struct MaterialJsonKeys {
    static mcp::Json id(const foundation::HexKey& key) {
        return mcp::Json::written([&](std::ostream& out) { out << key; });
    }
    static mcp::Json catalog(const foundation::HexKey& key) {
        return mcp::Json::written([&](std::ostream& out) { out << "catalog:" << key; });
    }
};

namespace ecmat_detail {

Diagnostic diag(Severity severity, std::string code, std::string message, std::string subject) {
    return {severity, std::move(code), std::move(message), std::move(subject), {}};
}


std::optional<u64> parse_hex(std::string_view text) {
    u64 v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return v;
}

namespace {
bool is_lower_hex(std::string_view s, std::size_t n) {
    return s.size() == n && std::ranges::all_of(s, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
}
}  // namespace

constexpr std::string_view kImageExtensions[] = {"png", "jpg", "jpeg", "tga", "bmp", "tif", "tiff", "hdr", "dds", "ectex"};

bool image_extension_allowed(std::string_view ext) { return std::ranges::find(kImageExtensions, ext) != std::end(kImageExtensions); }

EntryKind entry_kind(std::string_view name) {
    if (name == "material.json") return EntryKind::Json;
    if (name == "thumb.png") return EntryKind::Thumb;
    if (name.starts_with("maps/") && name.ends_with(".ectex")) {
        const std::string_view hex = name.substr(5, name.size() - 5 - 6);
        if (is_lower_hex(hex, 16)) return EntryKind::Map;
    }
    if (name.starts_with("textures/")) {
        const std::string_view leaf = name.substr(9);
        const std::size_t dot = leaf.find('.');
        if (dot != std::string_view::npos && is_lower_hex(leaf.substr(0, dot), 64) && image_extension_allowed(leaf.substr(dot + 1)))
            return EntryKind::Texture;
    }
    return g_mutant_ecmat_allow_paths ? EntryKind::Extra : EntryKind::Bad;
}

std::string sha_of_texture_entry(std::string_view name) { return std::string(name.substr(9, 64)); }

// thumb.png is written by tdefl_write_image_to_png_file_in_memory (8-bit RGBA, filter 0 on every row). Anything
// else gives no thumbnail rather than a refusal: the thumbnail is decoration.
std::vector<u8> decode_thumb_png(std::span<const u8> png) {
    constexpr u8 kSignature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    if (png.size() < 8 || std::memcmp(png.data(), kSignature, 8) != 0) return {};
    const auto be32 = [&](std::size_t at) {
        return (u32{png[at]} << 24) | (u32{png[at + 1]} << 16) | (u32{png[at + 2]} << 8) | u32{png[at + 3]};
    };
    u32 width = 0, height = 0;
    std::vector<u8> zdata;
    for (std::size_t at = 8; at + 12 <= png.size();) {
        const u32 length = be32(at);
        if (length > png.size() - at - 12) return {};
        const std::string_view type(reinterpret_cast<const char*>(png.data() + at + 4), 4);
        const u8* data = png.data() + at + 8;
        if (type == "IHDR") {
            if (length < 13 || data[8] != 8 || data[9] != 6 || data[12] != 0) return {};
            width = be32(at + 8);
            height = be32(at + 12);
            if (width == 0 || height == 0 || width > 1024 || height > 1024) return {};
        } else if (type == "IDAT") {
            zdata.insert(zdata.end(), data, data + length);
        } else if (type == "IEND") {
            break;
        }
        at += std::size_t{length} + 12;
    }
    if (width == 0 || zdata.empty()) return {};
    const std::size_t stride = std::size_t{width} * 4 + 1;
    std::vector<u8> raw(stride * height);
    mz_ulong raw_size = static_cast<mz_ulong>(raw.size());
    if (mz_uncompress(raw.data(), &raw_size, zdata.data(), static_cast<mz_ulong>(zdata.size())) != MZ_OK || raw_size != raw.size()) return {};
    std::vector<u8> rgba(std::size_t{width} * height * 4);
    for (u32 y = 0; y < height; ++y) {
        if (raw[y * stride] != 0) return {};
        std::memcpy(rgba.data() + std::size_t{y} * width * 4, raw.data() + y * stride + 1, std::size_t{width} * 4);
    }
    return rgba;
}

}  // namespace ecmat_detail

using namespace ecmat_detail;

namespace {

constexpr u32 kEctexVersion = 1;
constexpr u32 kEctexMaxMips = 16;
constexpr u32 kThumbSide = 128;
constexpr std::size_t kMaxJsonDepth = 32;
// Read refuses an entry past 200:1 (design 6, C4); write stores one past 100:1, so our own files always read back.
constexpr u64 kBombRatio = 200, kStoreRatio = 100, kRatioCheckFloor = u64{1} << 20;

template <class T>
Result<T> fail(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{diag(Severity::Blocking, std::move(code), std::move(message), std::move(subject))});
}
Status refuse(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector<Diagnostic>{diag(Severity::Blocking, std::move(code), std::move(message), std::move(subject))});
}
template <class T, class U>
Result<T> forward(const U& failed) {
    return Result<T>(std::vector<Diagnostic>(failed.diagnostics().begin(), failed.diagnostics().end()));
}
std::string first_message(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags)
        if (d.severity == Severity::Blocking) return d.message;
    return diags.empty() ? std::string("it failed") : diags.front().message;
}
bool cancelled(const std::atomic<bool>* cancel) { return cancel != nullptr && cancel->load(std::memory_order_relaxed); }
Result<PreparedEcmat> cancelled_result() { return fail<PreparedEcmat>("E_CANCELLED", "The material import was cancelled; nothing was changed."); }

// ── .ectex: "ECTX", u32 version, u32 dxgi_format, u32 mip count, per mip {u32 w, u32 h, u32 bytes, blocks}.
void put_u32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

std::vector<u8> encode_ectex(const model::TextureBody& body) {
    std::size_t size = 16;
    for (const model::TextureMip& m : body.mips) size += 12 + m.blocks.size();
    std::vector<u8> out;
    out.reserve(size);
    out.insert(out.end(), {'E', 'C', 'T', 'X'});
    put_u32(out, kEctexVersion);
    put_u32(out, body.dxgi_format);
    put_u32(out, static_cast<u32>(body.mips.size()));
    for (const model::TextureMip& m : body.mips) {
        put_u32(out, m.width);
        put_u32(out, m.height);
        put_u32(out, static_cast<u32>(m.blocks.size()));
        out.insert(out.end(), m.blocks.begin(), m.blocks.end());
    }
    return out;
}

Result<model::TextureBody> decode_ectex(std::span<const u8> bytes, const std::string& name) {
    std::size_t at = 0;
    const auto u32_at = [&](u32& v) {
        if (bytes.size() - at < 4) return false;
        v = u32{bytes[at]} | (u32{bytes[at + 1]} << 8) | (u32{bytes[at + 2]} << 16) | (u32{bytes[at + 3]} << 24);
        at += 4;
        return true;
    };
    const auto broken = [&] { return fail<model::TextureBody>("MAT.FILE.FORMAT", name + " is not a readable map.", name); };
    if (bytes.size() < 16 || std::memcmp(bytes.data(), "ECTX", 4) != 0) return broken();
    at = 4;
    u32 version = 0, mips = 0;
    model::TextureBody body;
    if (!u32_at(version) || !u32_at(body.dxgi_format) || !u32_at(mips)) return broken();
    if (version != kEctexVersion || mips == 0 || mips > kEctexMaxMips) return broken();
    body.mips.resize(mips);
    for (model::TextureMip& m : body.mips) {
        u32 count = 0;
        if (!u32_at(m.width) || !u32_at(m.height) || !u32_at(count) || m.width == 0 || m.height == 0 || count > bytes.size() - at) return broken();
        m.blocks.assign(bytes.begin() + static_cast<std::ptrdiff_t>(at), bytes.begin() + static_cast<std::ptrdiff_t>(at + count));
        at += count;
    }
    if (at != bytes.size() || !codecs::levels_are_whole(body)) return broken();
    return body;
}

}  // namespace

std::vector<u8> ecmat_detail::ectex_bytes(const model::TextureBody& body) { return encode_ectex(body); }
Result<model::TextureBody> ecmat_detail::ectex_body(std::span<const u8> bytes, const std::string& name) { return decode_ectex(bytes, name); }

namespace {

// ── material.json fields.
constexpr std::pair<MaterialOrigin, std::string_view> kOrigins[] = {
    {MaterialOrigin::Custom, "custom"}, {MaterialOrigin::Imported, "imported"}, {MaterialOrigin::Converted, "converted"}};
constexpr std::pair<MaterialPass, std::string_view> kPasses[] = {
    {MaterialPass::Opaque, "opaque"}, {MaterialPass::Cutout, "cutout"},     {MaterialPass::Translucent, "translucent"},
    {MaterialPass::Additive, "additive"}, {MaterialPass::Glass, "glass"}, {MaterialPass::Other, "other"}};

template <class E, std::size_t N>
std::string_view name_of(const std::pair<E, std::string_view> (&table)[N], E value) {
    for (const auto& [v, n] : table)
        if (v == value) return n;
    return table[0].second;
}
template <class E, std::size_t N>
std::optional<E> value_of(const std::pair<E, std::string_view> (&table)[N], std::string_view name) {
    for (const auto& [v, n] : table)
        if (n == name) return v;
    return std::nullopt;
}

mcp::Json uv_json(const UvTransform& t) {
    mcp::Json j = mcp::Json::object();
    j.set("tile_u", static_cast<double>(t.tile_u));
    j.set("tile_v", static_cast<double>(t.tile_v));
    j.set("offset_u", static_cast<double>(t.offset_u));
    j.set("offset_v", static_cast<double>(t.offset_v));
    j.set("rotation_deg", static_cast<double>(t.rotation_deg));
    j.set("scroll", static_cast<double>(t.scroll));
    return j;
}

bool finite(const UvTransform& t) {
    return std::isfinite(t.tile_u) && std::isfinite(t.tile_v) && std::isfinite(t.offset_u) && std::isfinite(t.offset_v) &&
           std::isfinite(t.rotation_deg) && std::isfinite(t.scroll);
}

bool uv_is_identity(const MaterialUv& uv) {
    return uv.linked == UvTransform{} && std::ranges::none_of(uv.groups, &UvGroupValue::overridden);
}

// What the library tile shows, from the package alone (the index never opens the material).
u32 caps_of_package(const EcmatPackage& p) {
    constexpr std::pair<std::string_view, u32> kSocketCaps[] = {
        {"colour", kCapColour}, {"glow_colour", kCapGlow}, {"glow_strength", kCapGlow}, {"roughness", kCapRough},
        {"metal", kCapMetal},   {"bump", kCapBump},        {"see_through", kCapSeeThrough}, {"cutoff", kCapCutoff}};
    u32 caps = 0;
    for (const EcmatSocket& s : p.sockets)
        for (const auto& [id, cap] : kSocketCaps)
            if (s.id == id) caps |= cap;
    for (const EcmatMap& m : p.maps) {
        switch (importers::input_role(m.input)) {
            case codecs::InputRole::Albedo: caps |= kCapBaseMap; break;
            case codecs::InputRole::Normal: caps |= kCapNormalMap; break;
            case codecs::InputRole::Surface: caps |= kCapSurfaceMap; break;
            case codecs::InputRole::Emissive: caps |= kCapGlowMap; break;
            case codecs::InputRole::Opacity: caps |= kCapOpacityMap; break;
            default: break;
        }
    }
    if (!uv_is_identity(p.uv)) caps |= kCapTiling;
    return caps;
}

std::size_t json_depth(const mcp::Json& j) {
    std::size_t deepest = 0;
    for (const mcp::Json& item : j.items()) deepest = std::max(deepest, json_depth(item));
    return (j.is_array() || j.is_object()) ? deepest + 1 : 0;
}

struct JsonReader {
    std::string error;
    bool ok() const { return error.empty(); }
    void bad(std::string_view path, std::string_view why) {
        if (error.empty()) error = std::string(path) + ": " + std::string(why);
    }
    std::string str(const mcp::Json& o, std::string_view key, std::string_view path, bool required = true) {
        const mcp::Json* v = o.find(key);
        if (v == nullptr) {
            if (required) bad(path, "missing " + std::string(key));
            return {};
        }
        if (!v->is_string()) bad(path, std::string(key) + " is not text");
        return v->as_string();
    }
    u64 hex(const mcp::Json& o, std::string_view key, std::string_view path, bool required = true) {
        const std::string text = str(o, key, path, required);
        if (text.empty()) return 0;
        const std::optional<u64> v = parse_hex(text);
        if (!v) bad(path, std::string(key) + " is not a hex key");
        return v.value_or(0);
    }
    f32 num(const mcp::Json& o, std::string_view key, std::string_view path, f32 fallback = 0.f) {
        const mcp::Json* v = o.find(key);
        if (v == nullptr) return fallback;
        if (!v->is_number()) bad(path, std::string(key) + " is not a number");
        return static_cast<f32>(v->as_number(fallback));
    }
    bool flag(const mcp::Json& o, std::string_view key, std::string_view path) {
        const mcp::Json* v = o.find(key);
        if (v == nullptr) return false;
        if (!v->is_bool()) bad(path, std::string(key) + " is not true or false");
        return v->as_bool();
    }
    UvTransform uv(const mcp::Json& o, std::string_view path) {
        if (!o.is_object()) {
            bad(path, "not an object");
            return {};
        }
        UvTransform t;
        t.tile_u = num(o, "tile_u", path, 1.f);
        t.tile_v = num(o, "tile_v", path, 1.f);
        t.offset_u = num(o, "offset_u", path);
        t.offset_v = num(o, "offset_v", path);
        t.rotation_deg = num(o, "rotation_deg", path);
        t.scroll = num(o, "scroll", path);
        return t;
    }
};

struct ParsedJson {
    EcmatPackage package;   // files not filled
    u32 caps{};
};

Result<ParsedJson> parse_material_json(std::string_view text, const std::set<std::string, std::less<>>& entries) {
    std::string error;
    const std::optional<mcp::Json> parsed = mcp::Json::parse(text, &error);
    if (!parsed || !parsed->is_object()) return fail<ParsedJson>("MAT.FILE.FORMAT", "material.json is not valid JSON (" + error + ").", "material.json");
    if (json_depth(*parsed) > kMaxJsonDepth) return fail<ParsedJson>("MAT.FILE.FORMAT", "material.json nests deeper than 32 levels.", "material.json");
    const mcp::Json& root = *parsed;
    const mcp::Json* format = root.find("format");
    if (format == nullptr || !format->is_number()) return fail<ParsedJson>("MAT.FILE.FORMAT", "material.json has no format number.", "material.json");
    const double fmt = format->as_number();
    if (fmt != static_cast<double>(kEcmatFormat)) {
        const std::string n = std::to_string(static_cast<long long>(fmt));
        return fail<ParsedJson>("MAT.FILE.FORMAT",
                                fmt > kEcmatFormat ? "This material was made by a newer EchoConstruct (format " + n + "). Update EchoConstruct to open it."
                                                   : "This material file has an unknown format (" + n + ").",
                                "material.json");
    }

    JsonReader r;
    ParsedJson out;
    EcmatPackage& p = out.package;
    p.format = kEcmatFormat;
    p.name = r.str(root, "name", "$");
    p.base_label = r.str(root, "base_label", "$", false);
    p.corpus = r.str(root, "corpus", "$", false);
    p.base = r.hex(root, "base", "$");
    if (const std::optional<MaterialOrigin> o = value_of(kOrigins, r.str(root, "origin", "$"))) p.origin = *o;
    else r.bad("$.origin", "unknown origin");
    if (const std::optional<MaterialPass> pass = value_of(kPasses, r.str(root, "pass", "$"))) p.pass = *pass;
    else r.bad("$.pass", "unknown pass");
    if (const mcp::Json* row = root.find("row"); row != nullptr && !row->is_null()) {
        p.row = importers::ShadersetRow{r.hex(*row, "shaderset", "$.row"), r.hex(*row, "element", "$.row")};
    }
    out.caps = static_cast<u32>(root["caps"].as_number(0));

    const mcp::Json& sockets = root["sockets"];
    if (!sockets.is_array() && !sockets.is_null()) r.bad("$.sockets", "not a list");
    for (std::size_t i = 0; i < sockets.size(); ++i) {
        const std::string path = "$.sockets[" + std::to_string(i) + "]";
        const mcp::Json& s = sockets[i];
        EcmatSocket socket;
        socket.id = r.str(s, "id", path);
        socket.handle = r.hex(s, "handle", path, false);
        const double count = s["count"].as_number(0);
        if (count < 1 || count > 4) r.bad(path, "count must be 1 to 4");
        socket.count = static_cast<u8>(count);
        const mcp::Json& value = s["value"];
        if (!value.is_array() || value.size() != 4) r.bad(path, "value must hold 4 numbers");
        for (std::size_t k = 0; k < 4 && k < value.size(); ++k) socket.value[k] = static_cast<f32>(value[k].as_number());
        p.sockets.push_back(std::move(socket));
    }

    const mcp::Json& maps = root["maps"];
    if (!maps.is_array() && !maps.is_null()) r.bad("$.maps", "not a list");
    for (std::size_t i = 0; i < maps.size() && r.ok(); ++i) {
        const std::string path = "$.maps[" + std::to_string(i) + "]";
        const mcp::Json& m = maps[i];
        EcmatMap map;
        map.input_name = r.str(m, "input_name", path, false);
        map.input = r.hex(m, "input", path);
        map.body = r.str(m, "body", path, false);
        map.png = r.str(m, "png", path, false);
        map.stock_texture = r.hex(m, "stock", path, false);
        if (const mcp::Json* recipe = m.find("recipe"); recipe != nullptr && !recipe->is_null()) {
            if (!recipe->is_string()) {
                r.bad(path, "recipe is not text");
                break;
            }
            Result<importers::TextureRecipe> decoded = importers::recipe_from_json(recipe->as_string());
            if (!decoded.has_value()) {
                r.bad(path + ".recipe", first_message(decoded.diagnostics()));
                break;
            }
            for (const std::string& sha : importers::recipe_images(decoded.value())) {
                const auto held = entries.lower_bound("textures/" + sha + ".");
                if (held == entries.end() || !held->starts_with("textures/" + sha + ".")) {
                    r.bad(path + ".recipe", "uses image " + sha + ", which the file does not hold");
                }
            }
            map.recipe = std::move(decoded.value());
        }
        const bool has_body = !map.body.empty(), has_stock = map.stock_texture != 0;
        if (has_body == has_stock) r.bad(path, "a map names either a body or a stock texture");
        if (has_body && (entry_kind(map.body) != EntryKind::Map || !entries.contains(map.body))) r.bad(path, "body " + map.body + " is not in the file");
        if (!map.png.empty() && (entry_kind(map.png) != EntryKind::Texture || !entries.contains(map.png))) r.bad(path, "png " + map.png + " is not in the file");
        p.maps.push_back(std::move(map));
    }

    const mcp::Json& uv = root["uv"];
    if (uv.is_object()) {
        p.uv.linked = r.uv(uv["linked"], "$.uv.linked");
        const mcp::Json& groups = uv["groups"];
        for (std::size_t i = 0; i < groups.size(); ++i) {
            const std::string path = "$.uv.groups[" + std::to_string(i) + "]";
            const mcp::Json& g = groups[i];
            UvGroupValue group;
            group.prefix = r.str(g, "prefix", path);
            group.label = r.str(g, "label", path, false);
            group.value = r.uv(g["value"], path + ".value");
            group.stock = r.uv(g["stock"], path + ".stock");
            group.overridden = r.flag(g, "overridden", path);
            group.previewed = r.flag(g, "previewed", path);
            p.uv.groups.push_back(std::move(group));
        }
    } else if (!uv.is_null()) {
        r.bad("$.uv", "not an object");
    }
    if (!r.ok()) return fail<ParsedJson>("MAT.FILE.FORMAT", "material.json " + r.error + ".", "material.json");
    return out;
}

Result<std::string> material_json(const EcmatPackage& p) {
    mcp::Json root = mcp::Json::object();
    root.set("format", static_cast<unsigned>(p.format));
    root.set("name", p.name);
    root.set("base", MaterialJsonKeys::id(foundation::HexKey(p.base)));
    root.set("base_label", p.base_label);
    root.set("origin", name_of(kOrigins, p.origin));
    root.set("pass", name_of(kPasses, p.pass));
    if (p.row) {
        mcp::Json row = mcp::Json::object();
        row.set("shaderset", MaterialJsonKeys::id(foundation::HexKey(p.row->shaderset)));
        row.set("element", MaterialJsonKeys::id(foundation::HexKey(p.row->element)));
        root.set("row", std::move(row));
    }
    root.set("corpus", p.corpus_catalog ? MaterialJsonKeys::catalog(foundation::HexKey(*p.corpus_catalog)) : mcp::Json(p.corpus));
    root.set("caps", static_cast<unsigned>(caps_of_package(p)));

    mcp::Json sockets = mcp::Json::array();
    for (const EcmatSocket& s : p.sockets) {
        if (s.id.empty() || s.count < 1 || s.count > 4 || !std::ranges::all_of(s.value, [](f32 v) { return std::isfinite(v); }))
            return fail<std::string>("MAT.FILE.FORMAT", "The setting '" + s.id + "' has no id, a bad size or a value that is not a number.", s.id);
        mcp::Json j = mcp::Json::object();
        j.set("id", s.id);
        j.set("handle", MaterialJsonKeys::id(foundation::HexKey(s.handle)));
        j.set("count", static_cast<unsigned>(s.count));
        mcp::Json value = mcp::Json::array();
        for (const f32 v : s.value) value.push(static_cast<double>(v));
        j.set("value", std::move(value));
        sockets.push(std::move(j));
    }
    root.set("sockets", std::move(sockets));

    mcp::Json maps = mcp::Json::array();
    for (const EcmatMap& m : p.maps) {
        mcp::Json j = mcp::Json::object();
        j.set("input_name", m.input_name);
        j.set("input", MaterialJsonKeys::id(foundation::HexKey(m.input)));
        if (m.recipe && !g_mutant_ecmat_drop_recipes) {
            Result<std::string> recipe = importers::recipe_to_json(*m.recipe);
            if (!recipe.has_value()) return forward<std::string>(recipe);
            j.set("recipe", std::move(recipe.value()));
        }
        if (!m.body.empty()) j.set("body", m.body);
        if (!m.png.empty()) j.set("png", m.png);
        if (m.stock_texture != 0) j.set("stock", MaterialJsonKeys::id(foundation::HexKey(m.stock_texture)));
        maps.push(std::move(j));
    }
    root.set("maps", std::move(maps));

    if (!finite(p.uv.linked) || std::ranges::any_of(p.uv.groups, [](const UvGroupValue& g) { return !finite(g.value) || !finite(g.stock); }))
        return fail<std::string>("MAT.FILE.FORMAT", "The material's tiling holds a value that is not a number.");
    mcp::Json uv = mcp::Json::object();
    uv.set("linked", uv_json(p.uv.linked));
    mcp::Json groups = mcp::Json::array();
    for (const UvGroupValue& g : p.uv.groups) {
        mcp::Json j = mcp::Json::object();
        j.set("prefix", g.prefix);
        j.set("label", g.label);
        j.set("value", uv_json(g.value));
        j.set("stock", uv_json(g.stock));
        j.set("overridden", g.overridden);
        j.set("previewed", g.previewed);
        groups.push(std::move(j));
    }
    uv.set("groups", std::move(groups));
    root.set("uv", std::move(uv));
    return root.dump();
}

struct ZipReader {
    mz_zip_archive zip{};
    bool open{};
    ~ZipReader() {
        if (open) mz_zip_reader_end(&zip);
    }
};

}  // namespace

namespace ecmat_detail {

namespace {

Result<ReadPackage> read_open(ZipReader& reader, bool meta_only) {
    const mz_uint count = mz_zip_reader_get_num_files(&reader.zip);
    if (count > kEcmatMaxEntries) return fail<ReadPackage>("MAT.FILE.TOO_BIG", "This material file holds " + std::to_string(count) + " files; at most 256 are allowed.");

    // Every name and size is checked before anything is extracted.
    struct Entry {
        mz_uint index{};
        std::string name;
        EntryKind kind{};
        std::size_t size{};
    };
    std::vector<Entry> listed;
    std::set<std::string, std::less<>> names;
    u64 total = 0;
    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&reader.zip, i, &stat)) return fail<ReadPackage>("MAT.FILE.FORMAT", "An entry of this material file cannot be read.");
        const std::string name = stat.m_filename;
        const EntryKind kind = entry_kind(name);
        if (kind == EntryKind::Bad) return fail<ReadPackage>("MAT.FILE.UNSAFE", "This material file holds an entry it may not hold: '" + name + "'.", name);
        if (!names.insert(name).second) return fail<ReadPackage>("MAT.FILE.UNSAFE", "This material file holds '" + name + "' twice.", name);
        if (stat.m_is_directory || stat.m_is_encrypted || !stat.m_is_supported)
            return fail<ReadPackage>("MAT.FILE.FORMAT", "'" + name + "' in this material file is not a plain file.", name);
        if (stat.m_uncomp_size > kEcmatMaxEntryBytes) return fail<ReadPackage>("MAT.FILE.TOO_BIG", "'" + name + "' is larger than 64 MB.", name);
        total += stat.m_uncomp_size;
        if (total > kEcmatMaxTotalBytes) return fail<ReadPackage>("MAT.FILE.TOO_BIG", "This material file unpacks to more than 256 MB.", name);
        if (stat.m_uncomp_size > kRatioCheckFloor && stat.m_uncomp_size > stat.m_comp_size * kBombRatio)
            return fail<ReadPackage>("MAT.FILE.TOO_BIG", "'" + name + "' unpacks to more than 200 times its packed size.", name);
        listed.push_back({i, name, kind, static_cast<std::size_t>(stat.m_uncomp_size)});
    }
    const auto json_entry = std::ranges::find(listed, EntryKind::Json, &Entry::kind);
    if (json_entry == listed.end()) return fail<ReadPackage>("MAT.FILE.FORMAT", "This material file has no material.json.");

    const auto extract = [&](const Entry& e, std::vector<u8>& out) {
        out.resize(e.size);
        return e.size == 0 || mz_zip_reader_extract_to_mem(&reader.zip, e.index, out.data(), out.size(), 0);
    };
    std::vector<u8> json_bytes;
    if (!extract(*json_entry, json_bytes)) return fail<ReadPackage>("MAT.FILE.FORMAT", "material.json cannot be unpacked.", "material.json");
    Result<ParsedJson> parsed = parse_material_json(std::string_view(reinterpret_cast<const char*>(json_bytes.data()), json_bytes.size()), names);
    if (!parsed.has_value()) return forward<ReadPackage>(parsed);

    ReadPackage out;
    out.package = std::move(parsed.value().package);
    out.caps = parsed.value().caps;
    for (const Entry& e : listed) {
        if (e.kind == EntryKind::Json) continue;
        if (meta_only && e.kind != EntryKind::Thumb) continue;
        std::vector<u8> data;
        if (!extract(e, data)) return fail<ReadPackage>("MAT.FILE.FORMAT", "'" + e.name + "' cannot be unpacked.", e.name);
        if (e.kind == EntryKind::Texture) {
            const Result<model::Sha256> sha = persist::sha256(data);
            if (!sha.has_value() || persist::sha256_hex(sha.value()) != sha_of_texture_entry(e.name))
                return fail<ReadPackage>("MAT.FILE.UNSAFE", "'" + e.name + "' does not match its name's checksum.", e.name);
        }
        if (e.kind == EntryKind::Map) {
            if (Result<model::TextureBody> body = decode_ectex(data, e.name); !body.has_value()) return forward<ReadPackage>(body);
        }
        out.package.files.emplace_back(e.name, std::move(data));
    }
    return out;
}

struct FileSource {
    std::ifstream in;
};
size_t read_file_at(void* opaque, mz_uint64 offset, void* buffer, size_t n) {
    std::ifstream& in = static_cast<FileSource*>(opaque)->in;
    in.clear();
    in.seekg(static_cast<std::streamoff>(offset));
    in.read(static_cast<char*>(buffer), static_cast<std::streamsize>(n));
    return static_cast<size_t>(in.gcount());
}

}  // namespace

Result<ReadPackage> read_package(std::span<const u8> bytes, bool meta_only) {
    if (bytes.size() > kEcmatMaxTotalBytes) return fail<ReadPackage>("MAT.FILE.TOO_BIG", "This material file is larger than 256 MB.");
    ZipReader reader;
    if (bytes.empty() || !mz_zip_reader_init_mem(&reader.zip, bytes.data(), bytes.size(), 0))
        return fail<ReadPackage>("MAT.FILE.FORMAT", "This is not a readable material file (.ecmat is a zip).");
    reader.open = true;
    return read_open(reader, meta_only);
}

// Reads only the zip directory and the entries it extracts, never the whole file.
Result<ReadPackage> read_package_file(const fs::path& file, bool meta_only) {
    std::error_code ec;
    const auto size = fs::file_size(file, ec);
    if (ec) return fail<ReadPackage>("MAT.FILE.FORMAT", "This file can't be read.", path_utf8(file));
    if (size > kEcmatMaxTotalBytes) return fail<ReadPackage>("MAT.FILE.TOO_BIG", "This material file is larger than 256 MB.", path_utf8(file));
    FileSource source{std::ifstream(file, std::ios::binary)};
    if (!source.in) return fail<ReadPackage>("MAT.FILE.FORMAT", "This file can't be read.", path_utf8(file));
    ZipReader reader;
    reader.zip.m_pRead = read_file_at;
    reader.zip.m_pIO_opaque = &source;
    if (size == 0 || !mz_zip_reader_init(&reader.zip, size, 0))
        return fail<ReadPackage>("MAT.FILE.FORMAT", "This is not a readable material file (.ecmat is a zip).", path_utf8(file));
    reader.open = true;
    return read_open(reader, meta_only);
}

}  // namespace ecmat_detail

fs::path ecmat_map_entry(u64 input) { return (fs::path("maps") / foundation::HexKey(input)).replace_extension(".ectex"); }

Result<std::vector<u8>> write_ecmat(const EcmatPackage& p) {
    if (p.format != kEcmatFormat) return fail<std::vector<u8>>("MAT.FILE.FORMAT", "Only format " + std::to_string(kEcmatFormat) + " can be written.");
    Result<std::string> json = material_json(p);
    if (!json.has_value()) return forward<std::vector<u8>>(json);

    std::set<std::string, std::less<>> names{"material.json"};
    u64 total = json.value().size();
    for (const auto& [name, data] : p.files) {
        const EntryKind kind = entry_kind(name);
        if (kind == EntryKind::Bad || kind == EntryKind::Json || !names.insert(name).second)
            return fail<std::vector<u8>>("MAT.FILE.UNSAFE", "'" + name + "' can't be written into a material file.", name);
        if (data.size() > kEcmatMaxEntryBytes) return fail<std::vector<u8>>("MAT.FILE.TOO_BIG", "'" + name + "' is larger than 64 MB.", name);
        total += data.size();
    }
    if (names.size() > kEcmatMaxEntries || total > kEcmatMaxTotalBytes)
        return fail<std::vector<u8>>("MAT.FILE.TOO_BIG", "This material's maps add up to more than a material file can hold (256 files, 256 MB).");
    for (const EcmatMap& m : p.maps) {
        if ((!m.body.empty() && !names.contains(m.body)) || (!m.png.empty() && !names.contains(m.png)))
            return fail<std::vector<u8>>("MAT.FILE.FORMAT", "The map '" + m.input_name + "' names a file the package does not hold.", m.input_name);
    }

    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, static_cast<size_t>(total / 2 + 4096))) return fail<std::vector<u8>>("MAT.FILE.FORMAT", "The zip writer could not start.");
    constexpr mz_uint kStoredFlags = static_cast<mz_uint>(MZ_NO_COMPRESSION) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    constexpr mz_uint kCompressedFlags = static_cast<mz_uint>(MZ_ZIP_FLAG_COMPRESSED_DATA) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    const mz_uint deflate_flags = tdefl_create_comp_flags_from_zip_params(MZ_DEFAULT_LEVEL, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY);
    const auto add = [&](const std::string& name, std::span<const u8> data) {
        std::size_t packed = 0;
        void* compressed = data.empty() ? nullptr : tdefl_compress_mem_to_heap(data.data(), data.size(), &packed, static_cast<int>(deflate_flags));
        bool added = false;
        if (compressed != nullptr && packed < data.size() && data.size() <= packed * kStoreRatio) {
            const auto crc = static_cast<mz_uint32>(mz_crc32(MZ_CRC32_INIT, data.data(), data.size()));
            added = mz_zip_writer_add_mem_ex_v2(&zip, name.c_str(), compressed, packed, nullptr, 0, kCompressedFlags, data.size(), crc, nullptr,
                                                nullptr, 0, nullptr, 0);
        } else {
            added = mz_zip_writer_add_mem_ex_v2(&zip, name.c_str(), data.data(), data.size(), nullptr, 0, kStoredFlags, 0, 0, nullptr, nullptr, 0,
                                                nullptr, 0);
        }
        mz_free(compressed);
        return added;
    };
    const std::string& text = json.value();
    bool ok = add("material.json", std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
    for (const auto& [name, data] : p.files) ok = ok && add(name, data);
    void* archive = nullptr;
    size_t archive_size = 0;
    if (!ok || !mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size)) {
        mz_zip_writer_end(&zip);
        return fail<std::vector<u8>>("MAT.FILE.FORMAT", "The zip writer could not finish the material file.");
    }
    const auto* first = static_cast<const u8*>(archive);
    std::vector<u8> out(first, first + archive_size);
    mz_zip_writer_end(&zip);
    return out;
}

Result<EcmatPackage> read_ecmat(std::span<const u8> bytes) {
    Result<ReadPackage> read = read_package(bytes, false);
    if (!read.has_value()) return forward<EcmatPackage>(read);
    return std::move(read.value().package);
}

namespace {

std::optional<u64> handle_of(const Socket& s) {
    if (const std::optional<u64> handle = key_value(s.id, SocketKeyKind::Param)) return handle;
    constexpr std::string_view kHandle = "handle ";
    if (!s.backing.starts_with(kHandle)) return std::nullopt;
    const std::string_view name = std::string_view(s.backing).substr(kHandle.size());
    if (name.size() == 16)
        if (const std::optional<u64> hex = parse_hex(name)) return hex;
    return static_cast<u64>(rad_hash(name));
}

const model::Resource* texture_named(const model::Document& doc, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

std::optional<std::vector<u8>> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    std::vector<u8> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) return std::nullopt;
    return data;
}

std::string lower_extension(const fs::path& path) {
    std::string ext = path_utf8(path.extension());
    if (!ext.empty() && ext.front() == '.') ext.erase(0, 1);
    std::ranges::transform(ext, ext.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    return ext;
}

// The textures/ entry for a file's bytes; the same bytes always land under the same name.
std::string add_texture_file(EcmatPackage& p, std::vector<u8> data, std::string_view ext) {
    const Result<model::Sha256> sha = persist::sha256(data);
    std::string name = "textures/" + persist::sha256_hex(sha.value()) + "." + std::string(ext);
    if (std::ranges::none_of(p.files, [&](const auto& f) { return f.first == name; })) p.files.emplace_back(name, std::move(data));
    return name;
}

std::vector<u8> thumb_png(std::span<const u8> rgba) {
    const auto side = static_cast<u32>(std::lround(std::sqrt(static_cast<double>(rgba.size() / 4))));
    if (side == 0 || std::size_t{side} * side * 4 != rgba.size()) return {};
    const u32 factor = side > kThumbSide && side % kThumbSide == 0 ? side / kThumbSide : 1;
    const u32 out_side = side / factor;
    std::vector<u8> small(std::size_t{out_side} * out_side * 4);
    for (u32 y = 0; y < out_side; ++y) {
        for (u32 x = 0; x < out_side; ++x) {
            for (u32 ch = 0; ch < 4; ++ch) {
                u32 sum = 0;
                for (u32 dy = 0; dy < factor; ++dy)
                    for (u32 dx = 0; dx < factor; ++dx) sum += rgba[((std::size_t{y} * factor + dy) * side + x * factor + dx) * 4 + ch];
                small[(std::size_t{y} * out_side + x) * 4 + ch] = static_cast<u8>((sum + factor * factor / 2) / (factor * factor));
            }
        }
    }
    std::size_t size = 0;
    void* png = tdefl_write_image_to_png_file_in_memory_ex(small.data(), static_cast<int>(out_side), static_cast<int>(out_side), 4, &size,
                                                           MZ_DEFAULT_LEVEL, MZ_FALSE);
    if (png == nullptr) return {};
    std::vector<u8> out(static_cast<const u8*>(png), static_cast<const u8*>(png) + size);
    mz_free(png);
    return out;
}

// The identity of the stock key set this corpus offers: an FNV-1a over the catalog's material keys.
std::optional<u64> catalog_hash(const EditorController& c) {
    const auto catalog = c.resource_catalog();
    if (catalog == nullptr) return std::nullopt;
    u64 h = 0xcbf29ce484222325ull;
    for (const importers::CatalogMaterial& m : catalog->materials()) {
        for (int i = 0; i < 8; ++i) {
            h ^= (m.material >> (8 * i)) & 0xFFu;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}

}  // namespace

Result<EcmatPackage> package_material(const EditorController& c, ResourceId id, std::span<const u8> thumb_rgba) {
    Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) return forward<EcmatPackage>(graph);
    const MaterialGraph& g = graph.value();
    const codecs::MaterialRef ref{g.summary.key, g.summary.id};
    std::vector<Diagnostic> notes;

    EcmatPackage p;
    p.name = g.summary.label;
    p.base = g.summary.base;
    const std::string_view base_name = c.session().names().lookup(g.summary.base);
    p.base_label = base_name.empty() ? std::string("an unnamed game material") : "game material " + std::string(base_name);
    p.origin = g.summary.origin;
    p.pass = g.summary.pass;
    if (p.origin != MaterialOrigin::Custom) p.row = g.summary.display_row;
    p.corpus_catalog = catalog_hash(c);

    for (const Socket& s : g.sockets) {
        if (!s.edited || !s.enabled || (s.kind != SocketKind::Colour && s.kind != SocketKind::Scalar)) continue;
        p.sockets.push_back({saved_text(s.id), handle_of(s).value_or(0), s.count == 0 ? u8{1} : s.count, s.value});
    }

    for (const Socket& s : g.sockets) {
        const std::optional<u64> input = key_value(s.id, SocketKeyKind::Tex);
        if (s.kind != SocketKind::Texture || !s.bound || !input) continue;
        EcmatMap map;
        map.input_name = s.label;
        map.input = *input;
        if (s.bound->kind == SocketKeyKind::Map) {
            map.stock_texture = s.bound->value;
            if (map.stock_texture != 0) p.maps.push_back(std::move(map));
            continue;
        }
        const model::Resource* resource = texture_named(c.document(), s.bound->value);
        const auto* body = resource != nullptr ? std::get_if<model::TextureBody>(&resource->body) : nullptr;
        if (body == nullptr) return fail<EcmatPackage>("MAT.FILE.FORMAT", "The map '" + s.label + "' is not in the project, so the material can't be saved.", s.label);
        map.body = generic_path_utf8(ecmat_map_entry(*input));
        p.files.emplace_back(map.body, encode_ectex(*body));
        map.recipe = slot_recipe(c, ref, Symbol64{*input});
        if (map.recipe) {
            for (const std::string& sha : importers::recipe_images(*map.recipe)) {
                const fs::path source = recipe_source_path(c, sha);
                std::optional<std::vector<u8>> data = source.empty() ? std::nullopt : read_file(source);
                const std::string ext = lower_extension(source);
                if (!data || !image_extension_allowed(ext))
                    return fail<EcmatPackage>("MAT.RECIPE.SOURCE_MISSING", "The map '" + s.label + "' uses an image that is missing from the project's sources.", sha);
                add_texture_file(p, std::move(*data), ext);
            }
        } else {
            const Result<EditorController::MaterialSlot> slot = c.material_slot(ref, Symbol64{*input});
            const bool current_source = slot.has_value() && slot.value().source && slot.value().source_state == SourceState::Current;
            std::optional<std::vector<u8>> data = current_source ? read_file(slot.value().source->file) : std::nullopt;
            const std::string ext = current_source ? lower_extension(slot.value().source->file) : std::string();
            if (data && image_extension_allowed(ext)) {
                map.png = add_texture_file(p, std::move(*data), ext);
            } else {
                Result<std::vector<u8>> png = importers::export_texture_png(*body, s.role);
                if (!png.has_value()) return forward<EcmatPackage>(png);
                map.png = add_texture_file(p, std::move(png.value()), "png");
                notes.push_back(diag(Severity::Info, "MAT.FILE.REENCODED",
                                     "The map '" + s.label + "' has no source image, so its picture was saved from the encoded map (slightly lossy).", s.label));
            }
        }
        p.maps.push_back(std::move(map));
    }

    p.uv = material_uv(c, id);
    if (std::vector<u8> thumb = thumb_png(thumb_rgba); !thumb.empty()) p.files.emplace_back("thumb.png", std::move(thumb));
    Result<EcmatPackage> out(std::move(p));
    for (Diagnostic& d : notes) out.add(std::move(d));
    return out;
}

namespace {

std::optional<importers::ShadersetRow> base_row_here(const EditorController& c, const EcmatPackage& p) {
    for (const EditorController::LevelMaterial& m : c.level_materials())
        if (m.material == p.base && !m.movable_only) return m.shader;
    if (const auto catalog = c.resource_catalog())
        if (const importers::CatalogMaterial* m = catalog->material(p.base); m != nullptr && !m->rows.empty()) return m->rows.front().row;
    return p.row;
}

bool row_present(const EditorController& c, u64 base, const importers::ShadersetRow& row) {
    for (const EditorController::LevelMaterial& m : c.level_materials())
        if (m.material == base && m.shader == row) return true;
    if (const auto catalog = c.resource_catalog())
        if (const importers::CatalogMaterial* m = catalog->material(base))
            return std::ranges::any_of(m->rows, [&](const importers::CatalogShaderRow& r) { return r.row == row; });
    return false;
}

std::string unique_label(const EditorController& c, std::string base) {
    if (base.empty()) base = "Imported material";
    std::unordered_set<std::string> taken;
    for (const MaterialSummary& s : project_materials(c)) taken.insert(s.label);
    if (!taken.contains(base)) return base;
    for (int n = 2;; ++n) {
        std::string candidate = base + " (" + std::to_string(n) + ")";
        if (!taken.contains(candidate)) return candidate;
    }
}

const std::vector<u8>* file_of(const EcmatPackage& p, std::string_view name) {
    for (const auto& [n, data] : p.files)
        if (n == name) return &data;
    return nullptr;
}

fs::path staging_dir() {
    std::error_code ec;
    return fs::temp_directory_path(ec) / "EchoConstruct" / "ecmat_staging";
}

// textures/ entries are content-addressed, so a staged copy with the same name and size is the same file.
Result<fs::path> stage_texture(const std::string& name, std::span<const u8> data) {
    const fs::path dir = staging_dir();
    const fs::path target = dir / name.substr(9);
    std::error_code ec;
    if (fs::is_regular_file(target, ec) && fs::file_size(target, ec) == data.size()) return target;
    fs::create_directories(dir, ec);
    fs::path temp = target;
    temp += ".part-" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) {
            fs::remove(temp, ec);
            return fail<fs::path>("MAT.LIB.IO", "Cannot write " + path_utf8(temp) + ".", path_utf8(temp));
        }
    }
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ec);
        if (!fs::is_regular_file(target, ec)) return fail<fs::path>("MAT.LIB.IO", "Cannot write " + path_utf8(target) + ".", path_utf8(target));
    }
    return target;
}

importers::TextureImportResult as_import(model::TextureBody body) {
    importers::TextureImportResult r;
    if (!body.mips.empty()) {
        r.source_width = body.mips.back().width;
        r.source_height = body.mips.back().height;
    }
    for (const model::TextureMip& m : body.mips) r.resident_bytes += m.blocks.size();
    r.body = std::move(body);
    return r;
}

}  // namespace

EcmatFit ecmat_fit(const EditorController& c, const EcmatPackage& p) {
    EcmatFit fit;
    const auto refuse_fit = [&](std::string code, std::string why) {
        fit.fits = false;
        fit.code = std::move(code);
        fit.why = std::move(why);
        return fit;
    };
    if (!c.session().is_open()) return refuse_fit("UI.EDIT.NO_LEVEL", "Open a level or project before importing a material.");
    const std::string label = p.base_label.empty() ? std::string("an unnamed game material") : p.base_label;
    const std::vector<MaterialSummary> found = stock_material_catalog(c, {}, 1, std::nullopt, p.base);
    if (std::ranges::none_of(found, [&](const MaterialSummary& s) { return s.key == p.base; }))
        return refuse_fit("MAT.FILE.BASE_MISSING", "This material is built on '" + label + "', which this game version doesn't have.");
    if (p.origin != MaterialOrigin::Custom && p.row && !row_present(c, p.base, *p.row))
        return refuse_fit("MAT.FILE.BASE_MISSING", "This material draws '" + label + "' with a shader (" + foundation::id_name(p.row->shaderset, foundation::IdKind::Shaderset) +
                                                       ") this game version doesn't use for it.");
    if (const auto corpus = c.corpus_resources()) {
        std::vector<u64> stock;
        for (const EcmatMap& m : p.maps) {
            if (m.stock_texture != 0) stock.push_back(m.stock_texture);
            if (m.recipe)
                for (const u64 t : importers::recipe_stock_textures(*m.recipe)) stock.push_back(t);
        }
        for (const u64 t : stock) {
            if (corpus->find(quest::kPcTextureType, t) == nullptr)
                return refuse_fit("MAT.FILE.MAP_MISSING", "This material uses the game map " + foundation::id_name(t, foundation::IdKind::Texture) + ", which this game version doesn't have.");
        }
    }
    fit.fits = true;
    return fit;
}

EcmatImportContext ecmat_import_context(const EditorController& c, const EcmatPackage& p) {
    EcmatImportContext ctx;
    ctx.fit = ecmat_fit(c, p);
    if (!ctx.fit.fits) return ctx;
    if (const std::optional<importers::ShadersetRow> row = base_row_here(c, p)) {
        for (const EcmatMap& m : p.maps) {
            if (m.body.empty()) continue;
            const Result<u32> format = importers::stock_input_format(row->shaderset, static_cast<u32>(row->element & 0xFFFFFFFFu), m.input);
            if (format.has_value()) ctx.slot_formats.emplace_back(m.input, format.value());
        }
    }
    ctx.inputs = recipe_inputs(c);
    return ctx;
}

Result<PreparedEcmat> prepare_ecmat_import(EcmatPackage package, const EcmatImportContext& ctx, const std::atomic<bool>* cancel) {
    if (cancelled(cancel)) return cancelled_result();
    if (!ctx.fit.fits) return fail<PreparedEcmat>(ctx.fit.code.empty() ? "MAT.FILE.FORMAT" : ctx.fit.code, ctx.fit.why);
    PreparedEcmat prepared;
    importers::RecipeScratch scratch;
    for (const EcmatMap& m : package.maps) {
        if (m.body.empty()) continue;
        if (cancelled(cancel)) return cancelled_result();
        const std::vector<u8>* bytes = file_of(package, m.body);
        if (bytes == nullptr) return fail<PreparedEcmat>("MAT.FILE.FORMAT", "The map '" + m.input_name + "' is missing from the file.", m.input_name);
        Result<model::TextureBody> body = decode_ectex(*bytes, m.body);
        if (!body.has_value()) return forward<PreparedEcmat>(body);
        const auto here = std::ranges::find(ctx.slot_formats, m.input, &std::pair<u64, u32>::first);
        const u32 format = here != ctx.slot_formats.end() ? here->second : 0;
        if (format == 0 || format == body.value().dxgi_format) {
            prepared.maps.emplace_back(m.input, as_import(std::move(body.value())));
            continue;
        }
        const codecs::InputRole role = importers::input_role(m.input);
        const u32 side = body.value().mips.back().width;
        Result<importers::TextureImportResult> remade;
        if (m.recipe) {
            importers::RecipeImage image;
            const Status evaluated = importers::evaluate_recipe(*m.recipe, ctx.inputs, side, importers::kRecipeMaxSide, scratch, image, cancel);
            if (cancelled(cancel)) return cancelled_result();
            if (evaluated.ok()) {
                importers::PixelImportRequest request;
                request.width = image.width;
                request.height = image.height;
                request.rgba = image.rgba;
                request.linear = m.recipe->target == importers::RecipeTarget::Colour || m.recipe->target == importers::RecipeTarget::Glow;
                request.dxgi_format = format;
                request.role = role;
                remade = importers::import_texture_pixels(request);
            } else {
                remade = forward<importers::TextureImportResult>(evaluated);
            }
        }
        if (!remade.has_value() && !m.png.empty()) {
            const std::vector<u8>* png = file_of(package, m.png);
            if (png != nullptr) {
                importers::TextureImportRequest request;
                request.file = *png;
                request.file_name = m.png;
                request.dxgi_format = format;
                request.role = role;
                remade = importers::import_texture(request);
            }
        }
        if (!remade.has_value()) {
            const std::string why = remade.diagnostics().empty() ? std::string("it has no recipe or picture to make it from") : first_message(remade.diagnostics());
            return fail<PreparedEcmat>("MAT.FILE.FORMAT", "The map '" + m.input_name + "' can't be made in this game version's format: " + why, m.input_name);
        }
        prepared.notes.push_back("The map '" + m.input_name + "' was re-made for this game version's format.");
        prepared.maps.emplace_back(m.input, std::move(remade.value()));
    }
    // Staged last, so a cancelled or failed prepare writes nothing.
    for (const auto& [name, data] : package.files) {
        if (entry_kind(name) != EntryKind::Texture) continue;
        if (cancelled(cancel)) return cancelled_result();
        if (Result<fs::path> staged = stage_texture(name, data); !staged.has_value()) return forward<PreparedEcmat>(staged);
    }
    prepared.package = std::move(package);
    return prepared;
}

Result<ResourceId> apply_ecmat_import(EditorController& c, PreparedEcmat prepared, std::string_view name) {
    const EcmatPackage& p = prepared.package;
    const EcmatFit fit = ecmat_fit(c, p);
    if (!fit.fits) return fail<ResourceId>(fit.code, fit.why);
    std::vector<Diagnostic> notes;
    for (const std::string& n : prepared.notes) notes.push_back(diag(Severity::Info, "MAT.FILE.REMADE", n));

    std::optional<MaterialAction> action(std::in_place, c, "Import material");
    CreateMaterial request;
    request.from.stock = p.base;
    request.label = unique_label(c, name.empty() ? p.name : std::string(name));
    Result<ResourceId> created = create_material(c, request);
    if (!created.has_value()) return created;
    const ResourceId id = created.value();
    Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) return forward<ResourceId>(graph);
    const codecs::MaterialRef ref{graph.value().summary.key, id};

    std::vector<SocketWrite> writes;
    for (const EcmatSocket& s : p.sockets) {
        const auto& sockets = graph.value().sockets;
        auto here = std::ranges::find_if(sockets, [&](const Socket& g) { return g.id == edited_socket(s.id); });
        if (here == sockets.end() && s.handle != 0) here = std::ranges::find_if(sockets, [&](const Socket& g) { return handle_of(g) == s.handle; });
        if (here == sockets.end() || !here->enabled) {
            notes.push_back(diag(Severity::Info, "MAT.FILE.SOCKET_SKIPPED", "The setting '" + shown_socket(edited_socket(s.id)) + "' was skipped: this game material has no such setting.", s.id));
            continue;
        }
        writes.push_back({here->id, s.value, std::nullopt});
    }
    if (!writes.empty())
        if (Status s = set_material(c, id, writes); !s.ok()) return forward<ResourceId>(s);

    if (!uv_is_identity(p.uv)) {
        const UvPlan plan = material_uv_plan(c, id);
        if (plan.channel == UvChannel::None) {
            notes.push_back(diag(Severity::Info, "MAT.UV.NONE", "The material's tiling was not applied: " + plan.why));
        } else {
            if (Status s = set_material_uv(c, id, p.uv.linked); !s.ok()) return forward<ResourceId>(s);
            if (plan.channel == UvChannel::Shader) {
                for (const UvGroupValue& g : p.uv.groups) {
                    if (!g.overridden) continue;
                    if (Status s = set_material_uv_group(c, id, g.prefix, g.value); !s.ok()) return forward<ResourceId>(s);
                }
            }
        }
    }

    std::map<std::string, fs::path, std::less<>> stored;   // textures/ entry -> the project's copy
    for (const auto& [entry, data] : p.files) {
        if (entry_kind(entry) != EntryKind::Texture) continue;
        Result<fs::path> staged = stage_texture(entry, data);
        if (!staged.has_value()) return forward<ResourceId>(staged);
        Result<std::string> sha = add_recipe_source(c, staged.value());
        if (!sha.has_value()) return forward<ResourceId>(sha);
        stored[entry] = recipe_source_path(c, sha.value());
    }

    // Must-fail ecmat-async-apply: the maps land as later, separate entries.
    if (g_mutant_ecmat_async_apply) {
        action->commit();
        action.reset();
    }
    for (const EcmatMap& m : p.maps) {
        const Symbol64 input{m.input};
        Status s;
        if (m.stock_texture != 0) {
            s = c.use_map_texture(ref, codecs::EditScope::Everywhere, input, m.stock_texture);
        } else {
            const auto body = std::ranges::find(prepared.maps, m.input, &std::pair<u64, importers::TextureImportResult>::first);
            if (body == prepared.maps.end()) return fail<ResourceId>("MAT.FILE.FORMAT", "The map '" + m.input_name + "' was not prepared.", m.input_name);
            if (m.recipe) {
                s = install_recipe_texture(c, ref, codecs::EditScope::Everywhere, input, *m.recipe, std::move(body->second));
            } else {
                EditorController::SlotImport imported;
                const auto source = stored.find(m.png);
                if (source != stored.end()) {
                    imported.file = source->second;
                    imported.stamp = peek_source(imported.file).value_or(SourceStamp{});
                }
                imported.texture = std::move(body->second);
                s = c.replace_material_texture(ref, codecs::EditScope::Everywhere, input, std::move(imported));
            }
        }
        if (!s.ok()) return forward<ResourceId>(s);
    }
    if (action) action->commit();
    Result<ResourceId> out(id);
    for (Diagnostic& d : notes) out.add(std::move(d));
    return out;
}

// ── EcmatImportJob: prepare on a detached worker that owns the shared state; apply on the UI thread's poll.
struct EcmatImportJob::State {
    std::atomic<bool> cancel{};
    std::atomic<bool> prepared{};
    std::optional<Result<PreparedEcmat>> result;   // written by the worker before `prepared` is set
    Step step{Step::Preparing};
    u64 generation{};
    std::string name, error;
    std::optional<ResourceId> imported;
};

EcmatImportJob::EcmatImportJob(const EditorController& c, EcmatPackage package, std::string name) : s_(std::make_shared<State>()) {
    s_->generation = c.document_generation();
    s_->name = std::move(name);
    EcmatImportContext ctx = ecmat_import_context(c, package);
    if (!ctx.fit.fits) {
        s_->step = Step::Failed;
        s_->error = ctx.fit.why;
        return;
    }
    ui::app_detach([state = s_, package = std::move(package), ctx = std::move(ctx)]() mutable {
        state->result.emplace(prepare_ecmat_import(std::move(package), ctx, &state->cancel));
        state->prepared.store(true, std::memory_order_release);
    });
}

EcmatImportJob::~EcmatImportJob() { s_->cancel.store(true, std::memory_order_relaxed); }

EcmatImportJob::Step EcmatImportJob::poll(EditorController& c) {
    State& s = *s_;
    if (s.step != Step::Preparing) return s.step;
    if (s.cancel.load(std::memory_order_relaxed)) return s.step = Step::Cancelled;
    if (!s.prepared.load(std::memory_order_acquire)) return s.step;
    Result<PreparedEcmat>& result = *s.result;
    if (c.document_generation() != s.generation) {
        s.error = "The project changed while the material was being prepared; nothing was imported.";
        return s.step = Step::Stale;
    }
    if (!result.has_value()) {
        s.error = first_message(result.diagnostics());
        const bool was_cancelled = std::ranges::any_of(result.diagnostics(), [](const Diagnostic& d) { return d.code == "E_CANCELLED"; });
        return s.step = was_cancelled ? Step::Cancelled : Step::Failed;
    }
    Result<ResourceId> applied = apply_ecmat_import(c, std::move(result.value()), s.name);
    s.result.reset();
    if (!applied.has_value()) {
        s.error = first_message(applied.diagnostics());
        return s.step = Step::Failed;
    }
    s.imported = applied.value();
    return s.step = Step::Done;
}

void EcmatImportJob::cancel() {
    s_->cancel.store(true, std::memory_order_relaxed);
    if (s_->step == Step::Preparing) s_->step = Step::Cancelled;
}

std::optional<ResourceId> EcmatImportJob::imported() const noexcept { return s_->imported; }
const std::string& EcmatImportJob::error() const noexcept { return s_->error; }

}  // namespace echo::ui
