// MAT P3b (MATERIALS_SPLITTER §6.2, §11 "shared-model pair") on mpl_arena_a: two props share a stock model; an
// Only-selected colour edit on one makes it unique and recolours its copy, and the other is unchanged in the
// Document, in the preview's providers and in the export. The change is one undo entry, a drag of it too, and
// undo restores the sharing and the unedited export. Must-fail: the same checks go red for an Everywhere edit.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/controller.hpp>
#include <ui/document_providers.hpp>
#include <ui/material_api.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_presets.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>

#include "scratch_dir.hpp"

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

std::string hex(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

const u64 kModelType = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));
const u64 kMaterialType = static_cast<u64>(rad_hash("CGMaterialResourceWin10"));

using Key = std::pair<u64, u64>;
using Rows = std::map<Key, std::vector<u8>>;

struct Export {
    bool                    ok{};
    Rows                    rows;
    std::vector<Diagnostic> diagnostics;
};

Export export_level(ui::EditorController& c) {
    Export out;
    Result<ui::BuiltMap> built = ui::build_map_file(ui::snapshot_for_export(c.session()), {}, "material_scope_tests");
    out.diagnostics.assign(built.diagnostics().begin(), built.diagnostics().end());
    if (!built.has_value()) return out;
    out.ok = true;
    for (const dist::MapResource& r : built.value().map.resources) out.rows[{r.type_hash, r.resource_hash}] = std::vector<u8>(r.bytes.begin(), r.bytes.end());
    return out;
}

void print_blocking(const Export& e) {
    for (const Diagnostic& d : e.diagnostics)
        if (d.severity == Severity::Blocking) std::printf("     %s %s %s\n", d.code.c_str(), d.message.c_str(), d.subject.c_str());
}

void print_status(const Status& s) {
    for (const Diagnostic& d : s.diagnostics()) std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
}

FieldId asset_field() { return *codecs::record_field_id(codecs::static_instance_system(), "asset"); }

std::optional<u64> asset_of(const model::Document& doc, ActorId id) {
    const model::Actor* a = model::find_actor(doc, id);
    if (a == nullptr) return std::nullopt;
    for (const model::ComponentInstance& comp : a->components) {
        if (comp.system != codecs::static_instance_system()) continue;
        for (const auto& [f, v] : comp.fields)
            if (const auto* s = f == asset_field() ? std::get_if<Symbol64>(&v.v) : nullptr) return static_cast<u64>(*s);
    }
    return std::nullopt;
}

// The model each exported CStaticInstanceModelCR row names, by owner nodeid.
std::map<u64, u64> exported_assets(const Export& e) {
    std::map<u64, u64> by_owner;
    const codecs::CrEmitter* emitter = codecs::cr_emitter_for_system(codecs::static_instance_system());
    for (const auto& [key, bytes] : e.rows) {
        if (emitter == nullptr || key.first != static_cast<u64>(emitter->type)) continue;
        Result<codecs::CrTable> table = codecs::decode_cr_table(*emitter, bytes);
        if (!table.has_value()) continue;
        for (const codecs::ComponentRecord& r : table.value().records)
            for (const auto& [f, v] : r.fields)
                if (const auto* s = f == asset_field() ? std::get_if<Symbol64>(&v.v) : nullptr) by_owner[static_cast<u64>(r.owner)] = static_cast<u64>(*s);
    }
    return by_owner;
}

bool plain_prop(const model::Actor& a) {
    const CsNameHash script = codecs::system_of_type("CScriptCRWin10");
    const bool scripted = std::ranges::any_of(a.components, [&](const model::ComponentInstance& c) { return c.system == script; });
    return !scripted && model::physics::components(a).empty();
}

// A movable names its own shader row, so what it wears must be written for that row: the row's settings table, its maps,
// its pass. The glowing boxes of emk2_show came out dark because the row had another table and no glow. Worn here, each
// by a movable of its own: a copy of a glowing game material, a copy of one with a shader of its own, a glowing
// imported material, and every preset.
void movables_wear_every_kind(ui::EditorController& c, const fs::path& corpus) {
    struct Worn {
        std::string what;
        ResourceId  id{};
        u64         mesh{};
        bool        glows{}, has_maps{};
    };
    std::vector<Worn> worn;
    const std::size_t depth = c.session().commands().undo_depth();
    for (int i = 0; i < 600 && ui::capability_index(c) == nullptr; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (const ui::MaterialPreset& p : ui::material_presets()) {
        const std::vector<ui::PresetOffer> offers = ui::preset_offers(ui::capability_index(c).get());
        const auto offer = std::ranges::find(offers, &p, &ui::PresetOffer::preset);
        if (offer == offers.end() || !offer->entry) {
            std::printf("     %s: no game material for it in this level\n", p.name);
            continue;
        }
        const Result<ResourceId> made = ui::create_from_preset(c, p, "");
        if (!made.has_value()) check(false, std::string("the preset ") + p.name + " makes a material");
        else worn.push_back({p.name, made.value(), 0, (p.want & ui::kCapGlow) != 0});
    }
    ui::ExportSnapshot s = ui::snapshot_for_export(c.session());
    while (c.session().commands().undo_depth() > depth) c.undo();

    u32 next_id = 0;
    for (const model::Resource& r : s.document.resources) next_id = std::max(next_id, static_cast<u32>(r.id) + 1);
    const auto add = [&](model::ResourceKind kind, u64 name, model::ModelFragment body) {
        s.document.resources.push_back({static_cast<ResourceId>(next_id), kind, static_cast<ResourceNameHash>(name), std::move(body)});
        return static_cast<ResourceId>(next_id++);
    };
    constexpr u64 kCutOut = 0x4416D03962C79193ull;
    for (const u64 base : {0xDF548B90AEF66527ull, 0xBB7F29AEB4AA145Full, kCutOut}) {
        std::ifstream in(corpus / "CGMaterialResourceWin10" / (hex(base).starts_with("0x") ? hex(base) + ".bin" : "0x" + hex(base) + ".bin"), std::ios::binary);
        const std::vector<u8> stock((std::istreambuf_iterator<char>(in)), {});
        model::MaterialEditBody copy;
        copy.base = static_cast<Symbol64>(base);
        copy.base_sha = bakes::material_base_sha(stock);
        copy.label = "box";
        const bool own_shader = base == 0xBB7F29AEB4AA145Full;
        const bool cut_out = base == kCutOut;
        worn.push_back({own_shader ? "copy of a material with its own shader" : cut_out ? "copy of a cut-out material" : "copy of a glowing material",
                        add(model::ResourceKind::MaterialEdit, 0xB0C5000000000000ull + (own_shader ? 2 : cut_out ? 5 : 1), copy), 0, !own_shader && !cut_out,
                        own_shader});
    }
    model::MaterialBody lamp;
    lamp.mattype = codecs::kMaterialTypeOpaque;
    lamp.bakecolor = {1.f, 1.f, 1.f, 1.f};
    for (const char* channel : {"emissive.r", "emissive.g", "emissive.b"}) lamp.scalar_params.emplace_back(rad_hash(channel), 2.f);
    worn.push_back({"imported glowing material", add(model::ResourceKind::Material, 0xB0C5000000000003ull, lamp), 0, true});
    model::MaterialBody pane;
    pane.mattype = 2;
    pane.bakecolor = {1.f, 1.f, 1.f, 0.5f};
    worn.push_back({"imported see-through material", add(model::ResourceKind::Material, 0xB0C5000000000004ull, pane), 0, false});

    const CsNameHash movable = codecs::system_of_type("CInstanceModelCRWin10");
    const std::optional<FieldId> asset = codecs::record_field_id(movable, "asset");
    const auto draws = [&](const model::ComponentInstance& row) { return row.system == movable; };
    std::vector<model::Actor*> movables;
    for (model::Actor& a : s.document.actors)
        if (std::ranges::any_of(a.components, draws)) movables.push_back(&a);
    std::ranges::stable_sort(movables, {}, [](const model::Actor* a) { return a->components.size(); });
    if (movables.size() < worn.size() || !asset) return check(false, "the level has a movable for each material");
    for (std::size_t i = 0; i < worn.size(); ++i) {
        model::MeshBody mesh;
        mesh.positions = {{0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}};
        mesh.normals.assign(3, {0.f, 0.f, 1.f});
        mesh.tangents.assign(3, {1.f, 0.f, 0.f, 1.f});
        mesh.uv0 = {{0.f, 0.f}, {1.f, 0.f}, {0.f, 1.f}};
        mesh.indices = {0, 1, 2};
        mesh.submeshes = {{0, 3, worn[i].id}};
        worn[i].mesh = 0xB0C5000000000100ull + i;
        add(model::ResourceKind::Mesh, worn[i].mesh, mesh);
        for (auto& [field, value] : std::ranges::find_if(movables[i]->components, draws)->fields)
            if (field == *asset) value.v = static_cast<Symbol64>(worn[i].mesh);
    }

    Result<ui::BuiltMap> built = ui::build_map_file(s, {}, "material_scope_tests");
    for (const Diagnostic& d : built.diagnostics())
        if (d.severity == Severity::Blocking || d.code == "ASM.MESH.MOVABLE.LOOK") std::printf("     %s %s\n", d.code.c_str(), d.message.c_str());
    if (!built.has_value()) return check(false, "movables that wear every kind of material export");
    const auto shipped = [&](u64 type, u64 name) -> std::span<const u8> {
        for (const dist::MapResource& r : built.value().map.resources)
            if (r.type_hash == type && r.resource_hash == name) return r.bytes;
        return {};
    };
    std::set<Key> listed;
    for (const dist::MapResource& r : built.value().map.resources) {
        if (r.type_hash != static_cast<u64>(rad_hash("carchiveresourceWin10"))) continue;
        const Result<importers::LoadList> list = importers::decode_load_list(r.bytes);
        if (list.has_value()) listed.insert(list.value().entries.begin(), list.value().entries.end());
    }
    for (const Worn& w : worn) {
        const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(shipped(kModelType, w.mesh));
        if (!facts.has_value() || facts.value().shaderset_rows.empty()) {
            check(false, w.what + ": its movable is in the map");
            continue;
        }
        const auto [shaderset, element] = facts.value().shaderset_rows.front();
        const std::span<const u8> bytes = shipped(kMaterialType, facts.value().materials.front());
        const codecs::MaterialFamily* family = codecs::material_family(shaderset, element);
        codecs::MaterialReader reader;
        std::string error;
        if (family == nullptr || !reader.decode({bytes.begin(), bytes.end()}, error)) {
            check(false, w.what + ": its material is in the map and its row known (" + hex(shaderset) + "/" + std::to_string(element) + ")");
            continue;
        }
        const codecs::MaterialResource& m = reader.resource();
        const auto setting = [&](const char* name) { return codecs::read_param(m, rad_hash(name)).value_or(std::array<f32, 4>{})[0]; };
        const bool table = std::ranges::equal(family->handles, m.prop_handles, [](const auto& row, const auto& mine) {
            return row.first == mine.first && row.second == codecs::pack_prop_handle(mine.second);
        });
        const std::optional<codecs::MaterialRefusal> refusal = codecs::material_constants_refusal(m, *family);
        const f32 strength = setting("layer0.emissive.intensity");
        std::printf("     %-40s row %s/%u type %u blend %u glow %.2f maps %zu%s\n", w.what.c_str(), hex(shaderset).c_str(), element, m.material_type, m.blend_mode,
                    strength, m.texture_bindings.size(), refusal ? (" " + refusal->message).c_str() : "");
        const auto maps_albedo = [&] {
            const u64 input = static_cast<u64>(rad_hash("layer0_basecolor_map"));
            const u64* map = m.find_texture(input);   // the row's own default is another material's picture
            return map != nullptr && std::ranges::find(family->bindings, std::pair{input, *map}) == family->bindings.end();
        };
        if (const codecs::MatPropHandle* on = m.find_property(static_cast<u64>(rad_hash("layer0.emissive.enabled"))))
            std::printf("     glow switched %s\n", m.properties[on->offset / 4] != 0 ? "on" : "off");
        check(table && !refusal && (!w.glows || strength > 0.f) && (!w.has_maps || maps_albedo()),
              w.what + ": a movable draws it with a row that has its settings table" + (w.glows ? " and its glow" : w.has_maps ? ", with its maps" : ""));
        if (w.what.find("cut-out") != std::string::npos) check(m.material_type == 10, w.what + ": it is still cut out");
        if (w.what.find("see-through") != std::string::npos) check(codecs::material_type_is_transparent(m.material_type) && strength == 0.f, w.what + ": it is see-through and doesn't glow");
        const u64* glow_map = m.find_texture(static_cast<u64>(rad_hash("layer0_emissive_map")));
        std::printf("     material %s glow map %s\n", hex(facts.value().materials.front()).c_str(), hex(glow_map != nullptr ? *glow_map : 0).c_str());
        check(listed.contains({kMaterialType, facts.value().materials.front()}), w.what + ": the load list names the material its movable draws");
    }
}

const model::Resource* named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

std::optional<std::array<f32, 4>> param_in(const std::vector<u8>& bytes, Symbol64 handle) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(bytes, error)) return std::nullopt;
    return codecs::read_param(reader.resource(), handle);
}

bool same_rgb(const std::optional<std::array<f32, 4>>& v, const std::array<f32, 4>& want) {
    return v && std::abs((*v)[0] - want[0]) < 1e-5f && std::abs((*v)[1] - want[1]) < 1e-5f && std::abs((*v)[2] - want[2]) < 1e-5f;
}

struct Pair {
    ActorId                          a{}, b{};
    u64                              root{};
    ui::EditorController::PanelMaterial material;
    Symbol64                         colour{};
};

// Two plain props drawing one stock model, and a material of it with a colour control that props outside the
// selection {a} also draw.
std::optional<Pair> pick_pair(ui::EditorController& c) {
    const model::Document& doc = c.document();
    std::map<u64, std::vector<ActorId>> by_model;
    for (const model::Actor& a : doc.actors) {
        const std::optional<u64> m = asset_of(doc, a.id);
        if (m && plain_prop(a) && named(doc, model::ResourceKind::Mesh, *m) == nullptr) by_model[*m].push_back(a.id);
    }
    for (const auto& [model, props] : by_model) {
        if (props.size() < 2) continue;
        const ActorId one[] = {props[0]};
        for (const ui::EditorController::PanelMaterial& pm : c.panel_materials(one)) {
            if (!pm.locked.empty() || pm.users <= pm.selected_users) continue;
            const auto colour = std::ranges::find_if(pm.properties, [](const codecs::PropertyInfo& p) { return p.control == codecs::PropertyControl::Colour; });
            if (colour != pm.properties.end()) return Pair{props[0], props[1], model, pm, colour->name};
        }
    }
    return std::nullopt;
}

// Prop B's view of its material in the Document, the preview's providers and the export, as one comparable value.
struct BView {
    u64                               model{};
    bool                              stock_edit{};      // a MaterialEdit under the stock key
    std::vector<u8>                   drawn_model;       // header the preview's model provider serves for B
    std::vector<u8>                   drawn_material;    // bytes the preview's material provider serves for B's material
    std::optional<u64>                exported_model;
    std::optional<std::vector<u8>>    exported_material;
    bool operator==(const BView&) const = default;
};

BView view_of_b(ui::EditorController& c, const Pair& p, const fs::path& corpus, const Export& e) {
    BView v;
    v.model = asset_of(c.document(), p.b).value_or(0);
    v.stock_edit = named(c.document(), model::ResourceKind::MaterialEdit, p.material.ref.stock) != nullptr;
    ui::CorpusMeshProvider corpus_models(corpus, ui::MeshBucket::Instanced);
    ui::DocumentModelProvider models(&c.document(), &corpus_models);
    render::MeshBlobs blobs;
    if (models.fetch(Symbol64{v.model}, blobs)) v.drawn_model = blobs.header;
    ui::CorpusMaterialProvider corpus_materials(corpus);
    ui::DocumentMaterialProvider materials(&c.document(), &corpus_materials);
    materials.fetch(Symbol64{p.material.ref.stock}, v.drawn_material);
    const std::map<u64, u64> assets = exported_assets(e);
    const u64 node_b = static_cast<u64>(model::find_actor(c.document(), p.b)->nodeid);
    if (const auto it = assets.find(node_b); it != assets.end()) v.exported_model = it->second;
    if (const auto it = e.rows.find({kMaterialType, p.material.ref.stock}); it != e.rows.end()) v.exported_material = it->second;
    return v;
}

void run(const fs::path& corpus) {
    ui::EditorController c;
    ui::HeadlessOptions sources;
    sources.corpus = corpus;
    sources.roster = fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv";
    sources.symbol_pool = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "symbol_pool.txt";
    sources.level_names = fs::path(ECHO_SOURCE_DIR) / "recon" / "name_recovery" / "level_names.json";
    ui::load_headless_sources(c.session(), sources);
    c.session().set_solved_lighting_dir({});
    if (!c.open_stock_level(corpus, "mpl_arena_a").ok()) {
        check(false, "arena opens");
        return;
    }
    auto& stack = c.session().commands();
    const model::Document doc0 = c.document();
    const Export e0 = export_level(c);
    check(e0.ok, "the unedited arena exports");
    if (!e0.ok) return print_blocking(e0);
    movables_wear_every_kind(c, corpus);
    const std::optional<Pair> pair = pick_pair(c);
    check(pair.has_value(), "two plain props share a stock model drawing a colourable material others draw too");
    if (!pair) return;
    const Pair& p = *pair;
    std::printf("     root %s, material %s (%zu users), colour %s\n", hex(p.root).c_str(), hex(p.material.ref.stock).c_str(), p.material.users,
                hex(static_cast<u64>(p.colour)).c_str());
    const BView b0 = view_of_b(c, p, corpus, e0);
    check(b0.model == p.root && !b0.drawn_model.empty() && !b0.drawn_material.empty(), "prop B draws the root and its stock material");

    const ActorId only_a[] = {p.a};
    c.select(only_a, ui::SelectMode::Replace);
    const std::array<f32, 4> magenta{1.f, 0.f, 1.f, 1.f};
    const std::size_t depth0 = stack.undo_depth();
    const Status edited = c.set_material_param(p.material.ref, codecs::EditScope::OnlySelected, p.colour, magenta);
    check(edited.ok(), "an Only-selected colour edit on prop A applies");
    if (!edited.ok()) return print_status(edited);
    check(stack.undo_depth() == depth0 + 1, "it is one undo entry (make unique and the edit together)");

    const u64 k = asset_of(c.document(), p.a).value_or(0);
    const model::Resource* model_copy = named(c.document(), model::ResourceKind::ModelEdit, k);
    const auto* recipe = model_copy != nullptr ? std::get_if<model::ModelEditBody>(&model_copy->body) : nullptr;
    const auto remap = recipe != nullptr ? std::ranges::find_if(recipe->materials, [&](const auto& m) { return static_cast<u64>(m.first) == p.material.ref.stock; })
                                         : std::vector<std::pair<Symbol64, Symbol64>>::const_iterator{};
    check(recipe != nullptr && remap != recipe->materials.end(), "prop A draws its own ModelEdit, which remaps the material to a copy");
    if (recipe == nullptr || remap == recipe->materials.end()) return;
    const u64 copy = static_cast<u64>(remap->second);
    const model::Resource* copy_res = named(c.document(), model::ResourceKind::MaterialEdit, copy);
    const auto* copy_edit = copy_res != nullptr ? std::get_if<model::MaterialEditBody>(&copy_res->body) : nullptr;
    const bool copy_has_colour = copy_edit != nullptr && std::ranges::any_of(copy_edit->params, [&](const model::MaterialParam& m) {
                                     return m.name == p.colour && m.value[0] == 1.f && m.value[1] == 0.f && m.value[2] == 1.f;
                                 });
    check(copy_has_colour, "the copy " + hex(copy) + " carries the colour");

    ui::CorpusMaterialProvider corpus_materials(corpus);
    ui::DocumentMaterialProvider materials(&c.document(), &corpus_materials);
    std::vector<u8> copy_bytes;
    check(materials.fetch(Symbol64{copy}, copy_bytes) && same_rgb(param_in(copy_bytes, p.colour), magenta), "the preview serves the copy recoloured");

    const Export e1 = export_level(c);
    check(e1.ok, "the edited level exports");
    if (!e1.ok) return print_blocking(e1);
    const auto shipped_copy = e1.rows.find({kMaterialType, copy});
    check(shipped_copy != e1.rows.end() && same_rgb(param_in(shipped_copy->second, p.colour), magenta), "the export ships the copy recoloured");
    const std::map<u64, u64> assets1 = exported_assets(e1);
    const u64 node_a = static_cast<u64>(model::find_actor(c.document(), p.a)->nodeid);
    check(assets1.contains(node_a) && assets1.at(node_a) == k && e1.rows.contains({kModelType, k}), "prop A ships drawing its own model");

    const BView b1 = view_of_b(c, p, corpus, e1);
    check(b1 == b0, "prop B is unchanged in the Document, the preview's providers and the export");

    // A game map for prop A alone, then saved and opened again: the same rows ship, with the colour and the map.
    const auto input = std::ranges::find_if(p.material.inputs, [](const codecs::ShaderInputInfo& in) { return in.role == codecs::InputRole::Albedo && in.overridable; });
    u64 swapped = 0;
    if (input != p.material.inputs.end()) {
        for (const u64 map : c.map_textures(codecs::InputRole::Albedo)) {
            const std::size_t before = stack.undo_depth();
            if (!c.use_map_texture({copy, std::nullopt}, codecs::EditScope::OnlySelected, input->name, map).ok() || stack.undo_depth() == before) continue;
            swapped = map;
            break;
        }
    }
    check(swapped != 0, "prop A takes a game map of its own");
    if (swapped != 0) {
        const Export with_map = export_level(c);
        const auto   shipped = with_map.rows.find({kMaterialType, copy});
        check(with_map.ok && shipped != with_map.rows.end() && shipped->second != shipped_copy->second, "the export ships the copy with the map");
        check(view_of_b(c, p, corpus, with_map) == b0, "prop B keeps its own map");
        const test::ScratchDir scratch("material_scope_tests");
        const fs::path   project = scratch.path() / "scope.echoproj";
        check(c.save_project(project).ok(), "the map saves");
        ui::EditorController reopened;
        ui::load_headless_sources(reopened.session(), sources);
        reopened.session().set_solved_lighting_dir({});
        check(reopened.open_project(project).ok() && export_level(reopened).rows == with_map.rows, "opened again it exports the same bytes");
        c.undo();
    }

    // A drag is one undo entry too: the first step makes the copy, the later ones only recolour it.
    c.undo();
    const std::size_t depth1 = stack.undo_depth();
    c.begin_material_edit();
    const Status first = c.set_material_param(p.material.ref, codecs::EditScope::OnlySelected, p.colour, {0.f, 1.f, 0.f, 1.f});
    const Status second = c.set_material_param(p.material.ref, codecs::EditScope::OnlySelected, p.colour, {0.f, 0.f, 1.f, 1.f});
    c.end_material_edit();
    const u64 k2 = asset_of(c.document(), p.a).value_or(0);
    check(first.ok() && second.ok() && stack.undo_depth() == depth1 + 1 && k2 != p.root, "a two-step drag is one undo entry");
    if (!second.ok()) print_status(second);
    check(view_of_b(c, p, corpus, e0).model == p.root, "prop B still draws the root after the drag");

    c.undo();
    check(model::field_equal(c.document(), doc0) && asset_of(c.document(), p.a) == p.root, "undo restores the sharing, field for field");
    const Export e2 = export_level(c);
    check(e2.ok && e2.rows == e0.rows, "after undo the export is byte-identical to the unedited one");

    // Must-fail: an Everywhere edit of the same colour reaches prop B, and the same view sees it.
    check(c.set_material_param(p.material.ref, codecs::EditScope::Everywhere, p.colour, magenta).ok(), "an Everywhere edit applies");
    const Export e3 = export_level(c);
    check(!(view_of_b(c, p, corpus, e3) == b0), "must-fail: the B view sees an Everywhere edit change prop B");
    c.undo();

    // Route 4 stays Everywhere only, with a sentence.
    const Status converted = c.convert_material_to_standard(only_a, p.material.ref, codecs::EditScope::OnlySelected, false);
    check(!converted.ok() && std::ranges::any_of(converted.diagnostics(), [](const Diagnostic& d) { return d.code == "MAT.SCOPE.ONLY_SELECTED"; }),
          "an Only-selected conversion refuses (MAT.SCOPE.ONLY_SELECTED)");

    // An Only-selected edit of a converted material reaches prop A alone too.
    const std::size_t before_convert = stack.undo_depth();
    const Status converted_all = c.convert_material_to_standard(only_a, p.material.ref, codecs::EditScope::Everywhere, false, true);
    if (!converted_all.ok()) print_status(converted_all);
    c.select(std::span<const ActorId>(only_a), ui::SelectMode::Replace);
    const BView before_a = view_of_b(c, p, corpus, e3);
    const u64   a_model = asset_of(c.document(), p.a).value_or(0);
    const Status own = c.set_material_param(p.material.ref, codecs::EditScope::OnlySelected, p.colour, magenta);
    if (!own.ok()) print_status(own);
    check(converted_all.ok() && own.ok() && asset_of(c.document(), p.a) != a_model && view_of_b(c, p, corpus, e3) == before_a,
          "an Only-selected edit of a converted material leaves prop B as it is");
    check(c.set_material_param(p.material.ref, codecs::EditScope::Everywhere, p.colour, magenta).ok() && !(view_of_b(c, p, corpus, e3) == before_a),
          "must-fail: the B view sees an Everywhere edit of the converted material");
    while (stack.undo_depth() > before_convert) c.undo();
    const ActorId nobody[] = {ActorId{}};
    c.select(std::span<const ActorId>(nobody, 0), ui::SelectMode::Replace);
    check(!c.set_material_param(p.material.ref, codecs::EditScope::OnlySelected, p.colour, magenta).ok(), "Only selected with no prop selected refuses");
    check(model::field_equal(c.document(), doc0), "the refusals wrote nothing");
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::path corpus;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string(argv[i]) == "--corpus") corpus = argv[i + 1];
        else if (std::string(argv[i]) == "--mutant") {
            ui::g_mutant_converted_scope_refused = std::string(argv[i + 1]) == "converted-scope-refused";
            perf::set_mutants(argv[i + 1]);   // movable-edit-default-row
        }
    if (corpus.empty()) {
        std::printf("usage: material_scope_tests --corpus <corpus> [--mutant converted-scope-refused]\n");
        return 2;
    }
    std::printf("== MAT P3b: Only-selected scope (mpl_arena_a) ==\n");
    run(corpus);
    std::printf("%s (%d failure(s))\n", g_failures == 0 ? "ALL PASS" : "FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
