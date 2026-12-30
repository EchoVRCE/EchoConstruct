// W4-MATLAYERS: material.layers reads or sets a project material's paint layers, the stack the window's Layers list
// edits. Setting replaces the whole stack and bakes it into the material's maps: one op, one undo step.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cmath>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <echo/document-model/document.hpp>
#include <echo/foundation/primitives.hpp>
#include <ui/material_api.hpp>
#include <ui/material_composite.hpp>
#include <ui/stock_copy.hpp>

#include "material_editor_jobs.hpp"
#include "colour_rows.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {

constexpr std::array<std::string_view, ui::kMapTargets> kTargets{"colour", "glow", "metal", "roughness", "opacity"};
constexpr std::array<std::string_view, 8> kBlends{"normal", "multiply", "screen", "overlay", "add", "subtract", "darken", "lighten"};
constexpr std::array<std::string_view, 6> kKinds{"colour", "map", "channel", "noise", "edge_wear", "gradient"};
constexpr std::array<std::string_view, 4> kChannels{"r", "g", "b", "a"};

std::optional<u64> parse_hex(std::string_view text) {
    u64 value{};
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (text.empty() || ec != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}
template <std::size_t N>
std::optional<std::size_t> index_of(const std::array<std::string_view, N>& names, const Json& v) {
    const auto it = std::ranges::find(names, std::string_view(v.as_string()));
    return it == names.end() ? std::nullopt : std::optional<std::size_t>(static_cast<std::size_t>(it - names.begin()));
}
f32 number(const Json& v, f32 fallback) { return v.is_number() ? static_cast<f32>(v.as_number()) : fallback; }

// [r, g, b] or [r, g, b, a] in display sRGB, or one 0..1 value (roughness 0.3).
bool colour_of(const Json& v, std::array<f32, 4>& out) {
    if (v.is_null()) return true;
    if (v.is_number()) {
        out = {number(v, 0.f), number(v, 0.f), number(v, 0.f), 1.f};
        return true;
    }
    if (!v.is_array() || (v.size() != 3 && v.size() != 4)) return false;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (!v[i].is_number()) return false;
        out[i] = std::clamp(number(v[i], 0.f), 0.f, 1.f);
    }
    if (v.size() == 3) out[3] = 1.f;
    return true;
}
Json colour_json(const std::array<f32, 4>& c) {
    Json a = Json::array();
    for (const f32 v : c) a.push(static_cast<double>(std::round(v * 1000.f) / 1000.f));
    return a;
}

// "tex:<hex>" names a project texture, "map:<hex>" a game map.
std::optional<u64> texture_of(const Json& v) {
    const std::optional<ui::SocketId> id = ui::parse_socket_id(v.as_string());
    if (!id || id->kind == ui::SocketKeyKind::Param) return std::nullopt;
    return id->value;
}
std::optional<ResourceId> project_texture(const ui::EditorController& c, u64 name) {
    for (const model::Resource& r : c.document().resources)
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == name) return r.id;
    return std::nullopt;
}
bool is_project_texture(const ui::EditorController& c, u64 name) { return project_texture(c, name).has_value(); }

Result<ui::PaintLayer> layer_of(const ui::EditorController& c, const Json& j, std::size_t index) {
    const std::string at = "material.layers: set[" + std::to_string(index) + "]";
    const auto bad = [&](std::string why) { return Result<ui::PaintLayer>(std::vector<Diagnostic>{agent_error("E_ARGS", at + " " + why)}); };
    if (!j.is_object()) return bad("is a layer object {paints, source, blend?, opacity?, mask?, name?}");
    ui::PaintLayer l;
    const std::optional<std::size_t> target = index_of(kTargets, j["paints"]);
    if (!target) return bad("paints is one of colour, glow, metal, roughness, opacity");
    l.target = static_cast<ui::MapTarget>(*target);
    if (!j["blend"].is_null()) {
        const std::optional<std::size_t> blend = index_of(kBlends, j["blend"]);
        if (!blend) return bad("blend is one of normal, multiply, screen, overlay, add, subtract, darken, lighten");
        l.blend = static_cast<ui::BlendMode>(*blend);
    }
    l.opacity = std::clamp(number(j["opacity"], 1.f), 0.f, 1.f);
    if (!j["mask"].is_null()) {
        const std::optional<u64> name = texture_of(j["mask"]);
        const std::optional<ResourceId> mask = name ? project_texture(c, *name) : std::nullopt;
        if (!mask) return bad("mask names a project texture (tex:<hex>), as material.describe lists the material's maps");
        l.mask = mask;
    }
    const Json& src = j["source"];
    const std::optional<std::size_t> kind = index_of(kKinds, src["kind"]);
    if (!kind) return bad("source.kind is one of colour, map, channel, noise, edge_wear, gradient");
    l.src.kind = static_cast<ui::LayerSourceKind>(*kind);
    if (!colour_of(src["colour"], l.src.colour) || !colour_of(src["to"], l.src.colour_b))
        return bad("source.colour and source.to are [r, g, b(, a)] in 0..1, or one 0..1 value");
    if (l.src.kind == ui::LayerSourceKind::Texture || l.src.kind == ui::LayerSourceKind::TextureChannel) {
        const std::optional<u64> map = texture_of(src["map"]);
        if (!map) return bad("source.map is a texture (tex:<hex> or map:<hex>)");
        l.src.texture = *map;
        if (l.src.kind == ui::LayerSourceKind::TextureChannel) {
            const std::optional<std::size_t> channel = index_of(kChannels, src["channel"]);
            if (!channel) return bad("source.channel is one of r, g, b, a");
            l.src.channel = static_cast<u8>(*channel);
        }
    }
    l.src.scale = std::clamp(number(src["size"], l.src.scale), 1.f, 64.f);
    l.src.seed = static_cast<u32>(std::max(0.f, number(src["seed"], 1.f)));
    l.src.amount = std::clamp(number(src["wear"], l.src.amount), 0.f, 1.f);
    l.src.angle_deg = number(src["angle"], 0.f);
    l.src.radial = src["round"].as_bool(false);
    l.name = j["name"].is_string() ? j["name"].as_string() : std::string(kKinds[*kind]);
    return l;
}

Json layer_json(const ui::EditorController& c, const ui::PaintLayer& l) {
    Json j = Json::object();
    j.set("name", l.name);
    j.set("paints", kTargets[static_cast<std::size_t>(l.target)]);
    j.set("blend", kBlends[static_cast<std::size_t>(l.blend)]);
    j.set("opacity", static_cast<double>(l.opacity));
    if (l.mask)
        if (const model::Resource* r = model::find_resource(c.document(), *l.mask)) set_socket_id(j, "mask", ui::SocketId{ui::SocketKeyKind::Tex, static_cast<u64>(r->name)}, IdKind::Texture);
    Json src = Json::object();
    src.set("kind", kKinds[static_cast<std::size_t>(l.src.kind)]);
    src.set("colour", colour_json(l.src.colour));
    switch (l.src.kind) {
        case ui::LayerSourceKind::Colour: break;
        case ui::LayerSourceKind::Texture:
        case ui::LayerSourceKind::TextureChannel:
            set_socket_id(src, "map", ui::SocketId{is_project_texture(c, l.src.texture) ? ui::SocketKeyKind::Tex : ui::SocketKeyKind::Map, l.src.texture},
                          IdKind::Texture);
            if (l.src.kind == ui::LayerSourceKind::TextureChannel) src.set("channel", kChannels[l.src.channel]);
            break;
        case ui::LayerSourceKind::Noise:
            src.set("to", colour_json(l.src.colour_b));
            src.set("size", static_cast<double>(l.src.scale));
            src.set("seed", static_cast<unsigned>(l.src.seed));
            break;
        case ui::LayerSourceKind::EdgeWear:
            src.set("wear", static_cast<double>(l.src.amount));
            src.set("size", static_cast<double>(l.src.scale));
            src.set("seed", static_cast<unsigned>(l.src.seed));
            break;
        case ui::LayerSourceKind::Gradient:
            src.set("to", colour_json(l.src.colour_b));
            src.set("angle", static_cast<double>(l.src.angle_deg));
            src.set("round", l.src.radial);
            break;
    }
    j.set("source", std::move(src));
    return j;
}

template <class T, class U>
Result<T> carry(const Result<U>& r) {
    return Result<T>(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

struct LayersTarget {
    u64        key{};
    ResourceId id{};
};

Result<LayersTarget> layers_target(const ui::EditorController& c, const Json& ref) {
    const std::string text = ref.as_string();
    const std::optional<u64> key = text.starts_with("mat:") ? parse_hex(std::string_view(text).substr(4)) : std::nullopt;
    if (!key) return Result<LayersTarget>(std::vector<Diagnostic>{agent_error("E_ARGS", "material.layers: ref is a material id (mat:<hex>)")});
    for (const ui::MaterialSummary& m : ui::project_materials(c))
        if (m.key == *key) return LayersTarget{*key, m.id};
    return Result<LayersTarget>(std::vector<Diagnostic>{agent_error(
        "MAT.LAYERS.STOCK", "material.layers: " + text + " is not a project material. Make a copy first (material.create from it).")});
}

Result<std::vector<ui::PaintLayer>> layers_of(const ui::EditorController& c, const Json& set) {
    using Layers = std::vector<ui::PaintLayer>;
    if (!set.is_array()) return Result<Layers>(std::vector<Diagnostic>{agent_error("E_ARGS", "material.layers: set is an array of layers, bottom first ([] clears them)")});
    if (set.size() > ui::kMaxPaintLayers) {
        return Result<Layers>(std::vector<Diagnostic>{agent_error("MAT.LAYERS.TOO_MANY", "material.layers: a material takes at most 16 paint layers")});
    }
    Layers layers;
    for (std::size_t i = 0; i < set.size(); ++i) {
        Result<ui::PaintLayer> layer = layer_of(c, set[i], i);
        if (!layer.has_value()) return carry<Layers>(layer);
        layers.push_back(std::move(layer.value()));
    }
    return layers;
}

// ec_job paint_layers' finished bakes, waiting for the material.layers op with the same ref and set.
// A layer stack made for one material; nothing is spelled, so the identity is the two values themselves.
struct BakeKey {
    u64         material{};
    std::string set;   // the stack's dump()
    friend bool operator==(const BakeKey&, const BakeKey&) = default;
};

struct PreparedBake {
    BakeKey                                   key;
    std::shared_ptr<const ui::PaintLayerPlan> plan;
    std::shared_ptr<ui::BakedLayers>          baked;
};

class PreparedBakes {
public:
    void put(PreparedBake bake) {
        std::lock_guard lock(mutex_);
        std::erase_if(bakes_, [&](const PreparedBake& b) { return b.key == bake.key; });
        if (bakes_.size() == kKept) bakes_.pop_front();
        bakes_.push_back(std::move(bake));
    }
    std::optional<PreparedBake> take(const BakeKey& key) {
        std::lock_guard lock(mutex_);
        const auto hit = std::ranges::find(bakes_, key, &PreparedBake::key);
        if (hit == bakes_.end()) return std::nullopt;
        PreparedBake bake = std::move(*hit);
        bakes_.erase(hit);
        return bake;
    }

private:
    static constexpr std::size_t kKept = 4;   // full-size maps: a few materials' worth
    std::mutex                   mutex_;
    std::deque<PreparedBake>     bakes_;
};

PreparedBakes& prepared_bakes() {
    static PreparedBakes bakes;
    return bakes;
}

BakeKey bake_key(u64 material, const Json& set) { return {material, set.dump()}; }

// A bake ec_job paint_layers made for this material and stack installs as it is. Without one, or when the material
// changed after the job planned it (another edit), the stack bakes here.
Status install_layers(ui::EditorController& c, ResourceId material, const BakeKey& key, std::vector<ui::PaintLayer> layers) {
    if (std::optional<PreparedBake> ready = prepared_bakes().take(key); ready && ready->plan->material == material) {
        Status installed = ui::install_paint_layers(c, *ready->plan, *ready->baked);
        const bool stale = std::ranges::any_of(installed.diagnostics(), [](const Diagnostic& d) { return d.code == "MAT.LAYERS.STALE"; });
        if (!stale) return installed;
    }
    return ui::set_paint_layers(c, material, std::move(layers));
}

Result<OpResult> run_layers(OpContext& ctx, const Json& args) {
    const Result<LayersTarget> target = layers_target(ctx.shell, args["ref"]);
    if (!target.has_value()) return failed_from(target);
    const auto [key, id] = target.value();

    OpResult result;
    const Json* set = args.find("set");
    if (set == nullptr) {
        Json layers = Json::array();
        for (const ui::PaintLayer& l : ui::material_paint_layers(ctx.shell, id)) layers.push(layer_json(ctx.shell, l));
        result.value_json = layers.dump();
        return result;
    }
    Result<std::vector<ui::PaintLayer>> layers = layers_of(ctx.shell, *set);
    if (!layers.has_value()) return failed_from(layers);
    if (ctx.dry_run) return result;
    // A held game material keeps its name and is marked with the first slot the install writes; the reply says so.
    const Result<std::optional<model::DerivedMark>> owed = ui::game_edit_mark(ctx.shell, id);
    if (!owed.has_value()) return failed_from(owed);
    // ER-15, FWR-167 N1: the reply names the copy the install's write took, by the key take_editable's plan gives it.
    const std::optional<u64> copy_key = ui::own_copy_key(ctx.shell, id);
    Status status = install_layers(ctx.shell, id, bake_key(key, *set), std::move(layers.value()));
    if (status.ok() && owed.value() && model::find_derived_mark(ctx.shell.document(), owed.value()->kind, owed.value()->name) != nullptr) {
        status.add(ui::game_edit_notice(ctx.shell, *owed.value()));
    }
    u64 changed = key;
    if (const model::Resource* r = model::find_resource(ctx.shell.document(), id)) changed = static_cast<u64>(r->name);
    else if (copy_key) changed = *copy_key;
    result.changed.push_back(KeyText("mat:", HexKey(changed), IdKind::Material));
    return settle(status, std::move(result));
}

}  // namespace

Result<std::function<Result<Json>()>> paint_layers_job(const ui::EditorController& c, const Json& args) {
    using Work = std::function<Result<Json>()>;
    const Result<LayersTarget> target = layers_target(c, args["ref"]);
    if (!target.has_value()) return carry<Work>(target);
    const Json* set = args.find("set");
    if (set == nullptr) return Result<Work>(std::vector<Diagnostic>{agent_error("E_ARGS", "ec_job paint_layers: set is the stack material.layers will install")});
    Result<std::vector<ui::PaintLayer>> layers = layers_of(c, *set);
    if (!layers.has_value()) return carry<Work>(layers);
    Result<std::shared_ptr<const ui::PaintLayerPlan>> plan = ui::plan_paint_layers(c, target.value().id, std::move(layers.value()));
    if (!plan.has_value()) return carry<Work>(plan);
    return Work([key = bake_key(target.value().key, *set), plan = std::move(plan.value())]() -> Result<Json> {
        std::shared_ptr<ui::BakedLayers> baked = ui::bake_paint_layers(*plan, 0);
        if (baked == nullptr || !baked->error.empty()) {
            return Result<Json>(std::vector<Diagnostic>{agent_error("MAT.LAYERS.BAKE", "ec_job paint_layers: the bake failed: " + (baked ? baked->error : std::string("no result")))});
        }
        Json out = Json::object();
        out.set("width", static_cast<u64>(plan->full.width));
        out.set("height", static_cast<u64>(plan->full.height));
        out.set("maps", static_cast<u64>(baked->encoded.size()));
        prepared_bakes().put({key, plan, std::move(baked)});
        return out;
    });
}

namespace {

const bool registered = [] {
    OpDef layers;
    layers.name      = "material.layers";
    layers.signature = "material.layers {ref, set?: [{paints, source: {kind, colour?, to?, map?, channel?, size?, seed?, wear?, angle?, round?}, "
                       "blend?, opacity?, mask?, name?}]}";
    layers.summary   = "A project material's paint layers, bottom first. Without set: reads them. With set: replaces the whole stack and "
                       "bakes it into the material's maps (paints: colour, glow, metal, roughness, opacity), one undo step; [] restores the "
                       "maps from before the layers. Edge wear follows the material's bump map. A game material becomes your copy first.";
    layers.examples  = {R"({"op":"material.layers","ref":"mat:<hex>","set":[{"paints":"colour","source":{"kind":"edge_wear","colour":[0.8,0.8,0.82],"wear":0.6}},{"paints":"metal","source":{"kind":"edge_wear","colour":1,"wear":0.6}}]})"};
    layers.run       = run_layers;
    register_op(std::move(layers));
    return true;
}();

}  // namespace
}  // namespace echo::agent
