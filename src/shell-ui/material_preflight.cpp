#include "material_sidecar.hpp"
#include <ui/preflight.hpp>
#include <ui/finding_text.hpp>

#include <array>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <echo/foundation/primitives.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/resource_closure.hpp>
#include <ui/material_layers.hpp>
#include <ui/material_library.hpp>
#include <ui/material_quest_plan.hpp>   // MATED S0: P5 findings

namespace echo::ui {
namespace detail {
// material_api.cpp: assignment_fit for each material's targets, with every target's slots read in one call.
std::vector<std::vector<TargetFit>> assignment_fits(const EditorController&, std::span<const ResourceId> ids,
                                                    std::span<const std::vector<AssignTarget>> targets);
}  // namespace detail

namespace {

constexpr std::string_view kTextureType = "cgtextureresourceWin10";

u64 texture_type() { return static_cast<u64>(rad_hash(kTextureType)); }

std::string megabytes(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return text;
}

std::string material_label(const MaterialSummary& m) {
    return "'" + (m.label.empty() ? shown_symbol(m.key) : m.label) + "'";
}

std::string texture_label(u64 name, const TextureSource* source) {
    if (source != nullptr && !source->file.filename().empty()) return "'" + path_utf8(source->file.filename()) + "'";
    return "texture '" + shown_symbol(name) + "'";
}

u64 resident_bytes(const model::TextureBody& body) {
    u64 bytes = 0;
    for (const model::TextureMip& mip : body.mips) bytes += mip.blocks.size();
    return bytes;
}

struct LevelTextureBytes {
    std::unordered_map<u64, u64> per_level;   // stock list level hash -> texture bytes
    u64                          largest{};
};

// One pass over every stock list per corpus index; the corpus index itself is shared per process.
std::shared_ptr<const LevelTextureBytes> level_texture_bytes(const std::shared_ptr<const importers::CorpusResources>& corpus) {
    static std::mutex                                         mutex;
    static std::weak_ptr<const importers::CorpusResources>    memo_corpus;
    static std::shared_ptr<const LevelTextureBytes>           memo;
    std::lock_guard lock(mutex);
    if (memo && memo_corpus.lock() == corpus) return memo;
    const u64 type = texture_type();
    auto bytes = std::make_shared<LevelTextureBytes>();
    std::unordered_set<u64> seen;
    for (const importers::StockList& stock : corpus->stock_lists()) {
        seen.clear();
        u64 total = 0;
        const auto add = [&](const importers::Entry& e) {
            if (e.first == type && seen.insert(e.second).second) total += corpus->file_bytes(e.first, e.second);
        };
        for (const importers::Entry& e : stock.list.entries) add(e);
        if (Result<std::vector<importers::Entry>> archives = corpus->dependency_entries(stock.list); archives.has_value()) {
            for (const importers::Entry& e : archives.value()) add(e);
        }
        bytes->per_level[stock.level] = total;
        bytes->largest = std::max(bytes->largest, total);
    }
    memo_corpus = corpus;
    memo = bytes;
    return memo;
}

std::shared_ptr<const importers::CorpusResources> shared_corpus(const std::filesystem::path& root) {
    if (root.empty()) return nullptr;
    Result<std::shared_ptr<const importers::CorpusResources>> corpus = importers::CorpusResources::shared(root);
    return corpus.has_value() ? corpus.value() : nullptr;
}

// The first of the levels that has a stock list is the level's.
std::optional<TextureBudget> budget_of(const std::shared_ptr<const importers::CorpusResources>& corpus,
                                       std::initializer_list<std::string_view> levels) {
    if (!corpus) return std::nullopt;
    const std::shared_ptr<const LevelTextureBytes> bytes = level_texture_bytes(corpus);
    if (bytes->largest == 0) return std::nullopt;
    TextureBudget budget{.largest_level_bytes = bytes->largest};
    for (std::string_view name : levels) {
        if (name.empty()) continue;
        if (const auto it = bytes->per_level.find(static_cast<u64>(rad_hash(name))); it != bytes->per_level.end()) {
            budget.level_stock_bytes = it->second;
            break;
        }
    }
    return budget;
}

// The existing gates, asked again for every static prop slot that draws a custom material now: a rebase or a
// model change after the assignment can leave a slot the gates would refuse today.
void slot_findings(const EditorController& c, std::span<const MaterialSummary> custom, std::vector<PreflightFinding>& out) {
    if (custom.empty()) return;
    std::unordered_map<u64, std::size_t> custom_by_key;
    for (std::size_t i = 0; i < custom.size(); ++i) custom_by_key.emplace(custom[i].key, i);
    std::vector<std::vector<AssignTarget>> targets(custom.size());
    std::vector<ActorId> props;
    for (const model::Actor& actor : c.document().actors) {
        const bool prop = std::ranges::any_of(actor.components, [](const model::ComponentInstance& comp) {
            return comp.system == codecs::static_instance_system();
        });
        if (prop) props.push_back(actor.id);
    }
    const std::vector<std::vector<EditorController::PropMaterialSlot>> slots_of = c.prop_material_slots(props);
    for (std::size_t p = 0; p < props.size(); ++p) {
        const std::vector<EditorController::PropMaterialSlot>& slots = slots_of[p];
        for (std::size_t s = 0; s < slots.size(); ++s) {
            const auto it = custom_by_key.find(slots[s].material);
            if (it == custom_by_key.end()) continue;
            AssignTarget target;
            target.prop = props[p];
            target.slot = static_cast<u32>(s);
            targets[it->second].push_back(target);
        }
    }
    std::vector<ResourceId> ids;
    ids.reserve(custom.size());
    for (const MaterialSummary& m : custom) ids.push_back(m.id);
    const std::vector<std::vector<TargetFit>> fits = detail::assignment_fits(c, ids, targets);
    for (std::size_t i = 0; i < custom.size(); ++i) {
        for (const TargetFit& fit : fits[i]) {
            if (fit.fits || fit.target >= targets[i].size()) continue;
            out.push_back({Severity::Warning, fit.code,
                           material_label(custom[i]) + " is on a prop slot it no longer fits: " + fit.why,
                           "Assign the slot another material, or rebase the custom material onto one that fits.",
                           {*targets[i][fit.target].prop}, PreflightFix::None, {}, {}});
        }
    }
}

// A surface map whose pixels the editor cannot read leaves the effective value unknown; the slider then bounds it
// from the safe side, since metal adds the map's R (>= 0) and roughness multiplies by its G (<= 1).
std::optional<f32> drawn_value(const MaterialGraph& g, const EffectiveValue& v, std::string_view id) {
    if (v.known) return v.effective;
    const auto s = std::ranges::find_if(g.sockets, [&](const Socket& k) { return k.id == id; });
    if (s == g.sockets.end() || !s->enabled) return std::nullopt;
    return s->value[0];
}

std::string two_places(f32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%.2f", v);
    return text;
}

void looks_findings(const EditorController& c, std::span<const MaterialSummary> custom, std::span<const ProbeLitUse> probe_lit,
                    std::vector<PreflightFinding>& out) {
    for (const MaterialSummary& m : custom) {
        if (m.users == 0) continue;
        Result<MaterialGraph> graph = material_graph(c, m.id);
        if (!graph.has_value()) continue;
        const auto lit = std::ranges::lower_bound(probe_lit, m.id, {}, &ProbeLitUse::material);
        const std::optional<ShinyLook> shiny =
            lit != probe_lit.end() && lit->material == m.id ? shiny_metal(c, graph.value()) : std::nullopt;
        if (shiny) {
            PreflightFinding& f = out.emplace_back();
            f.severity = Severity::Info;
            f.code = "MAT.LOOK.SHINY_MOVING";
            f.message = material_label(m) + " is shiny metal (" + two_places(shiny->metal) + " metal, " + two_places(shiny->roughness)
                        + " roughness) on an object the game lights by probes, moving or not baked yet: "
                        + "it reflects the room like a mirror.";
            f.hint = "Make it matte (Metal 0, Roughness 0.6), or keep it if a mirror is the look you want.";
            f.actors = lit->actors;
            f.fix = PreflightFix::MakeMatte;
            f.fix_label = "Make it matte";
            f.material = m.key;
        }
        const std::vector<std::string> undrawn = undrawn_values(graph.value());
        if (undrawn.empty()) continue;
        std::string listed;
        for (const std::string& value : undrawn) listed += (listed.empty() ? "" : ", ") + value;
        out.push_back({Severity::Warning, "MAT.LAYER.UNDRAWN",
                       material_label(m) + " stores values its base cannot draw, so the game ignores them: " + listed + ".",
                       "Rebase it onto a base that draws them, or turn that layer off.", {}, PreflightFix::None, {}, {}});
    }
}

}  // namespace

std::optional<TextureBudget> stock_texture_budget(const std::filesystem::path& corpus, std::string_view level,
                                                  std::string_view parent) {
    return budget_of(shared_corpus(corpus), {level, parent});
}

std::vector<PreflightFinding> material_findings(const model::Document& doc, const MaterialPreflightInputs& in) {
    std::vector<PreflightFinding> out;
    std::unordered_map<u64, const TextureSource*> source_of;
    for (const TextureSource& source : in.sources) source_of.emplace(source.texture, &source);

    u64 added_bytes = 0;
    for (const model::Resource& r : doc.resources) {
        const auto* body = std::get_if<model::TextureBody>(&r.body);
        if (body == nullptr) continue;
        const u64 name = static_cast<u64>(r.name);
        if (!in.is_stock_texture || !in.is_stock_texture(name)) added_bytes += resident_bytes(*body);
        const auto found = source_of.find(name);
        const TextureSource* source = found == source_of.end() ? nullptr : found->second;
        // The export's own texture writer refuses exactly these bodies.
        if (Result<codecs::TextureResource> checked = codecs::texture_resource_from_body(*body); !checked.has_value()) {
            const std::string why = checked.diagnostics().empty() ? std::string("it cannot be written")
                                                                  : checked.diagnostics().front().message;
            out.push_back({Severity::Blocking, "TEX.FORMAT.UNSUPPORTED",
                           texture_label(name, source) + " is stored in a way the game's textures never are (" + why
                               + "), so Export would stop.",
                           "Import the picture again in Details > Look.", {}, PreflightFix::None, {}, {}});
        }
        if (source == nullptr) continue;
        switch (texture_source_state(*source, body, in.stat)) {
            case SourceState::Missing:
                if (source->file.empty()) break;   // not chosen on this PC, so nobody looked for it
                out.push_back({Severity::Warning, "TEX.SOURCE.MISSING",
                               texture_label(name, source) + " was imported from " + path_utf8(source->file)
                                   + ", which is gone. The project keeps the imported picture and it still ships.",
                               "Put the file back to be able to reload it, or ignore this.", {}, PreflightFix::None, {}, {}});
                break;
            case SourceState::Changed: {
                PreflightFinding& f = out.emplace_back();
                f.severity = Severity::Warning;
                f.code = "TEX.SOURCE.CHANGED";
                f.message = texture_label(name, source) + " changed on disk since it was imported; the project still uses the old picture.";
                f.hint = "Reload it to use the new picture.";
                f.fix = PreflightFix::ReloadTexture;
                f.texture = name;
                break;
            }
            default: break;
        }
    }
    if (in.budget && in.budget->largest_level_bytes > 0) {
        const u64 total = in.budget->level_stock_bytes + added_bytes;
        if (total > in.budget->largest_level_bytes) {
            out.push_back({Severity::Warning, "TEX.BUDGET",
                           "This level's textures take " + megabytes(total) + " (" + megabytes(added_bytes)
                               + " of them imported or edited); the largest original level loads " + megabytes(in.budget->largest_level_bytes) + ".",
                           "The game was never tested with more texture memory: use fewer or smaller pictures, and check the level in game.",
                           {}, PreflightFix::None, {}, {}});
        }
    }

    // MAT.CUSTOM.CROSS_LEVEL is retired: P0a found a foreign shaderset loads (F11_P0.md).
    std::string unused;
    std::size_t unused_count = 0, unnamed_count = 0;
    for (const MaterialSummary& m : in.custom) {
        if (m.users == 0) {
            ++unused_count;
            // A shape's or an imported model's own material, left over when it was given another one.
            if (m.label.empty() && m.origin != MaterialOrigin::Custom) ++unnamed_count;
            else unused += (unused.empty() ? "" : ", ") + material_label(m);
            continue;
        }
        if (!m.preview_exact) {
            out.push_back({Severity::Info, "MAT.PREVIEW.APPROX",
                           material_label(m) + " draws with a shader the preview does not have yet, so the viewport shows an approximation.",
                           "The game draws it with its own shader; check its look in game.", {}, PreflightFix::None, {}, {}});
        }
    }
    if (unnamed_count > 0) {
        unused += (unused.empty() ? "" : ", and ") + std::to_string(unnamed_count)
                + " without a name that shapes or models had before you gave them another material";
    }
    if (unused_count > 0) {
        out.push_back({Severity::Info, "MAT.CUSTOM.UNUSED",
                       (unused_count == 1 ? "1 custom material is" : std::to_string(unused_count) + " custom materials are")
                           + " on nothing: " + unused + ". They still ship with the map.",
                       "Delete them, or assign them to something.", {}, PreflightFix::DeleteUnusedMaterials, {}, {}});
    }
    return out;
}

std::vector<ProbeLitUse> probe_lit_materials(const model::Document& doc, std::span<const ActorId> unbaked) {
    std::unordered_map<u64, const model::MeshBody*> mesh_of;
    for (const model::Resource& r : doc.resources) {
        if (const auto* body = std::get_if<model::MeshBody>(&r.body)) mesh_of.emplace(static_cast<u64>(r.name), body);
    }
    std::vector<std::pair<ResourceId, ActorId>> drawn;
    const auto add = [&](std::optional<u64> mesh, ActorId actor) {
        const auto found = mesh ? mesh_of.find(*mesh) : mesh_of.end();
        if (found == mesh_of.end()) return;
        for (const model::MeshSubmesh& s : found->second->submeshes) drawn.emplace_back(s.material, actor);
    };
    if (detail::g_looks_mutant != detail::LooksMutant::NoMovableRoute) {
        for (const model::Actor& actor : doc.actors) add(imported_movable_model(doc, actor), actor.id);
    }
    if (detail::g_looks_mutant != detail::LooksMutant::NoUnbakedRoute) {
        for (const ActorId id : unbaked) {
            if (const model::Actor* actor = model::find_actor(doc, id)) add(importers::static_model_of(*actor), id);
        }
    }
    std::ranges::sort(drawn);
    drawn.erase(std::unique(drawn.begin(), drawn.end()), drawn.end());
    std::vector<ProbeLitUse> out;
    for (const auto& [material, actor] : drawn) {
        if (out.empty() || out.back().material != material) out.push_back({material, {}});
        out.back().actors.push_back(actor);
    }
    return out;
}

std::optional<ShinyLook> shiny_metal(const EditorController& c, const MaterialGraph& g) {
    const std::optional<f32> metal = drawn_value(g, effective_metal(c, g), "metal");
    const std::optional<f32> rough = drawn_value(g, effective_roughness(c, g), "roughness");
    if (!metal || !rough || *metal < kShinyMetal || *rough > kShinyRoughness) return std::nullopt;
    return ShinyLook{*metal, *rough};
}

Status make_matte(EditorController& c, u64 material) {
    const std::vector<model::Resource>& resources = c.document().resources;
    const auto found = std::ranges::find_if(resources, [&](const model::Resource& r) { return static_cast<u64>(r.name) == material; });
    if (found == resources.end()) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "E_NOT_FOUND", "The material is no longer in the project.", {}, {}}});
    }
    const std::array<SocketWrite, 2> writes{SocketWrite{"metal", std::array<f32, 4>{kMatteMetal, 0.f, 0.f, 0.f}, {}},
                                            SocketWrite{"roughness", std::array<f32, 4>{kMatteRoughness, 0.f, 0.f, 0.f}, {}}};
    // Sealed on both sides: a slider drag in progress must not absorb the fix into its undo entry.
    c.end_material_edit();
    Status done = set_material(c, found->id, writes);
    c.end_material_edit();
    return done;
}

std::vector<std::string> undrawn_values(const MaterialGraph& g) {
    std::vector<std::string> out;
    if (detail::g_looks_mutant == detail::LooksMutant::NoUndrawn) return out;
    for (const Layer& layer : material_layers(g)) {
        for (const std::size_t i : layer.sockets) {
            const Socket& s = g.sockets[i];
            if (s.edited && !s.enabled) out.push_back(layer.label + ": " + s.label);
        }
    }
    return out;
}

namespace {

void texture_and_slot_findings(const EditorController& c, std::vector<PreflightFinding>& out) {
    const std::vector<MaterialSummary> custom = project_materials(c);
    const std::shared_ptr<const importers::CorpusResources> corpus = shared_corpus(c.session().corpus());
    MaterialPreflightInputs in;
    in.custom = custom;
    in.sources = c.texture_sources();
    const persist::ProjectSettings& settings = c.session().settings();
    // A hosted level replaces a stock sub-level, whose textures it no longer loads.
    in.budget = budget_of(corpus, {settings.level_name, settings.replaces_sublevel.value_or(std::string()),
                                   settings.parent_level_name.value_or(std::string())});
    if (corpus) {
        in.is_stock_texture = [corpus, type = texture_type()](u64 name) { return corpus->find(type, name) != nullptr; };
    }
    out = material_findings(c.document(), in);
    slot_findings(c, custom, out);
}

void quest_and_offer_findings(const EditorController& c, std::vector<PreflightFinding>& out) {
    material_quest_findings(c, out);
    for (const EditorController::TextureAlphaOffer& offer : c.texture_alpha_offers()) {
        PreflightFinding f{Severity::Info, "UI.IMPORT.TEXTURE_ALPHA", texture_alpha_sentence(offer.label, offer.cut_out),
                           offer.cut_out ? "Cut it out where its base map is transparent." : "Draw it see-through where its base map is.",
                           {}, PreflightFix::UseTextureAlpha};
        f.material = offer.material;
        out.push_back(std::move(f));
    }
    for (const EditorController::KeptEditsOffer& offer : c.kept_edits_offers()) {
        PreflightFinding f{Severity::Info, "UI.REIMPORT.KEPT_EDITS",
                           "'" + offer.label + "' kept the values you edited (" + offer.kept_labels + ") over its re-imported file's.",
                           "Take the file's values for them, forgetting the edits.", {}, PreflightFix::UseFileValues};
        f.material = offer.material;
        out.push_back(std::move(f));
    }
}

}  // namespace

bool material_findings_step(const EditorController& c, std::span<const ActorId> unbaked, MaterialCheckPlace& at, std::vector<PreflightFinding>& out) {
    // One material can read a shader file, so the next one starts only while there is time.
    const auto some_materials = [&](auto&& check) {
        constexpr std::chrono::milliseconds kStepTime{4};
        const auto until = std::chrono::steady_clock::now() + kStepTime;
        while (at.next < at.custom.size() && std::chrono::steady_clock::now() < until) check(std::span<const MaterialSummary>(&at.custom[at.next++], 1));
        return at.next == at.custom.size();
    };
    switch (at.part) {
    case 0: texture_and_slot_findings(c, out); break;
    case 1:
        at.custom = project_materials(c);
        at.probe_lit = probe_lit_materials(c.document(), unbaked);
        break;
    case 2:
        if (!some_materials([&](std::span<const MaterialSummary> one) { looks_findings(c, one, at.probe_lit, out); })) return false;
        at.next = 0;
        break;
    case 3: mated::recipe_findings(c, out); break;
    case 4:
        if (!some_materials([&](std::span<const MaterialSummary> one) { mated::uv_findings(c, one, out); })) return false;
        break;
    case 5: quest_and_offer_findings(c, out); return true;
    }
    ++at.part;
    return false;
}

std::vector<PreflightFinding> material_findings(const EditorController& c, std::span<const ActorId> unbaked) {
    std::vector<PreflightFinding> out;
    MaterialCheckPlace            at;
    while (!material_findings_step(c, unbaked, at, out)) {
    }
    return out;
}

Status reload_texture_source(EditorController& c, u64 texture) {
    std::optional<ResourceId> bound;
    for (const model::Resource& r : c.document().resources) {
        if (static_cast<u64>(r.name) == texture && std::holds_alternative<model::TextureBody>(r.body)) bound = r.id;
    }
    std::optional<std::pair<u64, Symbol64>> slot;   // (material key, input)
    for (const model::Resource& r : c.document().resources) {
        const auto* edit = bound ? std::get_if<model::MaterialEditBody>(&r.body) : nullptr;
        if (edit == nullptr || slot) continue;
        for (const model::TextureBinding& b : edit->textures) {
            if (b.texture == *bound) {
                slot.emplace(static_cast<u64>(r.name), b.input_name);
                break;
            }
        }
    }
    if (!slot) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "PRE.FIX.STALE",
                                             "That texture is no longer on a material, so there is nothing to reload.", "TEX.SOURCE.CHANGED", {}}});
    }
    return c.reload_material_texture(codecs::MaterialRef{slot->first, std::nullopt}, codecs::EditScope::Everywhere, slot->second);
}

}  // namespace echo::ui
