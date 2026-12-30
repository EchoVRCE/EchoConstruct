#include <ui/material_presets.hpp>

#include <algorithm>
#include <array>
#include <tuple>

namespace echo::ui {
namespace {

constexpr u32 kLit = kCapColour | kCapMetal | kCapRough;

constexpr std::array<PresetValue, 2> kPainted{{{"metal", 0.f}, {"roughness", 0.6f}}};
constexpr std::array<PresetValue, 2> kMetal{{{"metal", 1.f}, {"roughness", 0.35f}}};
constexpr std::array<PresetValue, 2> kPlastic{{{"metal", 0.f}, {"roughness", 0.4f}}};
constexpr std::array<PresetValue, 1> kGlowing{{{"glow_strength", 1.f}}};
constexpr std::array<PresetValue, 1> kLightPanel{{{"glow_strength", 1.5f}}};
constexpr std::array<PresetValue, 1> kDecal{{{"cutoff", 0.5f}}};

const std::array<MaterialPreset, 10> kPresets{{
    {PresetId::Standard, "Standard", "standard", "A solid surface: colour, roughness, metal and maps.", kLit, MaterialPass::Opaque, {}},
    {PresetId::Painted, "Painted", "painted", "Matte paint: no metal, roughness 0.6.", kLit, MaterialPass::Opaque, kPainted},
    {PresetId::Metal, "Metal", "metal", "Bare metal: metal 1, roughness 0.35.", kLit, MaterialPass::Opaque, kMetal},
    {PresetId::Plastic, "Plastic", "plastic", "Smooth plastic: no metal, roughness 0.4.", kLit, MaterialPass::Opaque, kPlastic},
    {PresetId::Glowing, "Glowing", "glowing", "Gives off its own light.", kCapGlow, MaterialPass::Opaque, kGlowing},
    {PresetId::LightPanel, "Light panel", "light_panel", "A bright glowing panel: glow strength 1.5.", kCapGlow, MaterialPass::Opaque, kLightPanel},
    {PresetId::CutOut, "Cut out", "cut_out", "Holes where the base map is transparent: fences, grates, leaves.", kCapBaseMap, MaterialPass::Cutout, {}},
    {PresetId::DecalCutOut, "Decal cut-out", "decal_cut_out", "A cut-out with its edge at half opacity (cutoff 0.5).", kCapBaseMap | kCapCutoff,
     MaterialPass::Cutout, kDecal},
    {PresetId::SeeThrough, "See-through", "see_through", "Partly transparent, like tinted plastic.", kCapSeeThrough, MaterialPass::Translucent, {}},
    {PresetId::Glass, "Glass", "glass", "Clear, reflective glass.", 0, MaterialPass::Glass, {}},
}};

Status refused(std::string code, std::string message) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return s;
}

Status status_of(std::span<const Diagnostic> diagnostics) {
    Status s;
    for (const Diagnostic& d : diagnostics) s.add(d);
    return s;
}

Result<ResourceId> failed(const Status& s) {
    return Result<ResourceId>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
}

const char* lower_pass(MaterialPass p) noexcept {
    switch (p) {
        case MaterialPass::Opaque: return "opaque";
        case MaterialPass::Cutout: return "cut-out";
        case MaterialPass::Translucent: return "see-through";
        case MaterialPass::Additive: return "additive";
        case MaterialPass::Glass: return "glass";
        case MaterialPass::Other: break;
    }
    return "other";
}

std::string unavailable(const MaterialPreset& p) {
    return std::string("Not available: no ") + lower_pass(p.pass) + " game material in this level or the other levels draws " + p.name +
           " (MAT.CUSTOM.NO_PRESET).";
}

// A game material's own glow map is drawn for one part: on any other object its black areas land anywhere.
Status glow_evenly(EditorController& c, const MaterialGraph& graph) {
    if (graph.summary.origin != MaterialOrigin::Custom) return {};
    for (const Socket& s : graph.sockets) {
        if (s.kind != SocketKind::Texture || s.role != codecs::InputRole::Emissive || !s.enabled || s.edited) continue;
        const Status even = c.use_map_texture({graph.summary.key, graph.summary.id}, codecs::EditScope::Everywhere, Symbol64{s.id.key()->value},
                                              static_cast<u64>(rad_hash("common_white")));
        if (!even.ok()) return even;
    }
    return {};
}

Status write_values(EditorController& c, ResourceId id, const MaterialPreset& p) {
    if (p.values.empty()) return {};
    const Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) return status_of(graph.diagnostics());
    if ((p.want & kCapGlow) != 0) {
        if (const Status even = glow_evenly(c, graph.value()); !even.ok()) return even;
    }
    std::vector<SocketWrite> writes;
    for (const PresetValue& v : p.values) {
        const auto s = std::ranges::find(graph.value().sockets, edited_socket(v.socket), &Socket::id);
        if (s == graph.value().sockets.end() || !s->enabled) {
            return refused("MAT.CUSTOM.NO_PRESET", std::string(p.name) + " sets " + v.socket + ", which this game material has no control for.");
        }
        std::array<f32, 4> value = s->value;
        value[0] = std::clamp(v.value, s->min, s->max);
        writes.push_back({s->id, value, std::nullopt});
    }
    return set_material(c, id, writes);
}

}  // namespace

std::span<const MaterialPreset> material_presets() noexcept { return kPresets; }

const MaterialPreset* find_preset(std::string_view name_or_token) noexcept {
    for (const MaterialPreset& p : kPresets) {
        if (name_or_token == p.name || name_or_token == p.token) return &p;
    }
    return nullptr;
}

std::vector<PresetOffer> preset_offers(const MaterialCapabilityIndex* index) {
    std::vector<PresetOffer> out;
    out.reserve(kPresets.size());
    for (const MaterialPreset& p : kPresets) {
        PresetOffer offer{&p, std::nullopt, {}, {}};
        if (index == nullptr) {
            offer.why = "Looking through the game's materials...";
            out.push_back(std::move(offer));
            continue;
        }
        using Rank = std::tuple<int, bool, i64, u64>;
        std::optional<Rank> best;
        for (const CapEntry& e : index->entries()) {
            if (e.pass != p.pass || e.reach == BaseReach::NotIndexed) continue;
            if (!g_mutant_preset_ignores_want && (e.caps & p.want) != p.want) continue;
            const Rank rank{static_cast<int>(e.reach), (e.caps & kCapPreviewExact) == 0, -static_cast<i64>(e.uses), e.base};
            if (!best || rank < *best) {
                best = rank;
                offer.entry = e;
            }
        }
        if (!offer.entry) offer.why = unavailable(p);
        else if (offer.entry->reach == BaseReach::OtherLevels) offer.note = "Its game material comes from another level (MAT.CUSTOM.CROSS_LEVEL).";
        out.push_back(std::move(offer));
    }
    return out;
}

Result<ResourceId> create_from_preset(EditorController& c, const MaterialPreset& p, std::string label) {
    const std::shared_ptr<const MaterialCapabilityIndex> index = capability_index(c);
    const std::vector<PresetOffer> offers = preset_offers(index.get());
    const auto offer = std::ranges::find(offers, &p, &PresetOffer::preset);
    if (offer == offers.end() || !offer->entry) {
        return failed(refused("MAT.CUSTOM.NO_PRESET", offer == offers.end() ? unavailable(p) : offer->why));
    }
    MaterialAction action(c, std::string("New ") + p.name + " material");
    CreateMaterial request;
    request.from.stock = offer->entry->landing != 0 ? offer->entry->landing : offer->entry->base;
    request.label = std::move(label);
    Result<ResourceId> made = create_material(c, request);
    if (!made.has_value()) return made;
    const Status written = write_values(c, made.value(), p);
    if (!written.ok()) return failed(written);
    action.commit();
    return made;
}

PresetPlan plan_preset(const EditorController& c, ResourceId id, const MaterialPreset& p) {
    PresetPlan plan;
    const Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) {
        plan.why = graph.diagnostics().empty() ? "No such material." : graph.diagnostics().front().message;
        return plan;
    }
    const MaterialGraph& g = graph.value();
    if (g.summary.pass == p.pass && (caps_of_graph(g) & p.want) == p.want) {
        plan.possible = true;
        return plan;
    }
    for (Suggestion& s : suggest(c, id, p.want, 8)) {
        if (s.pass != p.pass) continue;
        plan.why = "Changes the game material to " + s.name;
        if (!s.dropped.empty()) {
            plan.why += "; drops";
            for (const SuggestedSocket& d : s.dropped) plan.why += " " + d.label;
        }
        plan.why += ".";
        plan.rebase = std::move(s);
        plan.possible = true;
        return plan;
    }
    plan.why = std::string("No ") + lower_pass(p.pass) + " game material draws " + p.name + " and keeps what this material uses (MAT.CUSTOM.NO_PRESET).";
    return plan;
}

Status apply_preset(EditorController& c, ResourceId id, const MaterialPreset& p, bool rebase_ok) {
    const PresetPlan plan = plan_preset(c, id, p);
    if (!plan.possible) return refused("MAT.CUSTOM.NO_PRESET", plan.why);
    if (plan.rebase && !rebase_ok) return refused("MAT.PRESET.REBASE", plan.why);
    MaterialAction action(c, std::string("Preset ") + p.name);
    if (plan.rebase) {
        const Status rebased = rebase_material_to(c, id, plan.rebase->base, plan.rebase->pass);
        if (!rebased.ok()) return rebased;
    }
    const Status written = write_values(c, id, p);
    if (!written.ok()) return written;
    action.commit();
    return {};
}

}  // namespace echo::ui
