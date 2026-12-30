#include <ui/app_jobs.hpp>
#include <ui/material_quest_plan.hpp>

#include <ui/material_ball.hpp>
#include <ui/material_library.hpp>
#include <ui/material_schema.hpp>
#include <ui/quest_library.hpp>
#include <ui/session.hpp>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/steps_material.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui {
namespace fs = std::filesystem;

namespace {

constexpr std::string_view kNeedsQuest = "Quest check needs the Quest game files (Settings > Quest).";
constexpr std::string_view kReading = "Quest check is reading the game files.";


std::vector<u8> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
}

u64 file_key(const fs::path& file) {
    const std::string stem = echo::path_utf8(file.stem());
    return stem.rfind("0x", 0) == 0 ? std::strtoull(stem.c_str(), nullptr, 16) : static_cast<u64>(rad_hash(stem));
}

codecs::ShadersetRowKey row_key(const importers::ShadersetRow& r) { return {r.shaderset, static_cast<u32>(r.element & 0xFFFFFFFFu)}; }

std::optional<codecs::MaterialResource> decode_material(std::span<const u8> bytes) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(bytes.begin(), bytes.end()), error)) return std::nullopt;
    return reader.resource();
}

// One draw of an instanced model, before its run row is known (the row is the placing table's).
struct ModelDraw {
    u64 material{};
    u32 shaderset_index{}, draw{};
    std::vector<codecs::MeshVertexElement> elements;
};

// The PC corpus and Quest data read once per (corpus, Quest data, level): what decide_material needs.
struct QuestWorld {
    fs::path                                                   corpus;
    std::map<u64, std::vector<u8>>                             materials;     // PC stock materials
    std::map<u64, std::vector<codecs::DrawVertexLayout>>       stock_draws;   // every corpus draw, per material
    std::unordered_map<u64, std::vector<ModelDraw>>            model_draws;   // per instanced model
    std::optional<quest::QuestMaterialCapability>              capability;
    quest::QuestMaterialLayouts                                layouts;
    std::string                                                why;           // set: no capability, and why

    mutable std::mutex                                                                             vs_mutex;
    mutable std::map<u64, std::vector<u8>>                                                         shadersets;
    mutable std::map<std::pair<u64, u32>, Result<std::vector<codecs::VertexInputElement>>>         signatures;

    Result<std::vector<codecs::VertexInputElement>> vs_inputs(const codecs::ShadersetRowKey& row) const {
        std::lock_guard lock(vs_mutex);
        const auto key = std::make_pair(row.shaderset, row.element);
        if (const auto hit = signatures.find(key); hit != signatures.end()) return hit->second;
        auto bytes = shadersets.find(row.shaderset);
        if (bytes == shadersets.end())
            bytes = shadersets.emplace(row.shaderset, read_file(corpus / "CGShaderSetResourceWin10" / foundation::HexKey(row.shaderset, foundation::kStemBin))).first;
        return signatures.emplace(key, codecs::vs_input_signature(bytes->second, row.element)).first->second;
    }
};

codecs::MeshVertexElement mesh_element(const codecs::MeshListVertexElement& e) {
    return {e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step};
}

// The corpus walk the QS1 capability is graded on: instanced models through the static tables' run rows, mesh lists
// through their scene's +2888 records. Returns false when `stale` says the result is no longer wanted.
template <class Stale>
bool walk_corpus(QuestWorld& w, const Stale& stale) {
    const fs::path& pc = w.corpus;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(pc / "CGMaterialResourceWin10", ec)) w.materials[file_key(e.path())] = read_file(e.path());
    std::unordered_set<u64> pc_shadersets;
    for (const auto& e : fs::directory_iterator(pc / "CGShaderSetResourceWin10", ec)) pc_shadersets.insert(file_key(e.path()));
    if (stale()) return false;

    std::unordered_map<u64, std::vector<codecs::ShadersetRowKey>> model_rows;
    for (const auto& e : fs::directory_iterator(pc / "CGStaticInstanceResourceWin10", ec)) {
        Result<codecs::StaticInstanceResource> si = codecs::decode_static_instance_resource(read_file(e.path()));
        if (!si.ok()) continue;
        for (const codecs::StaticInstanceAsset& a : si.value().assets) {
            std::vector<codecs::ShadersetRowKey>& rows = model_rows[a.model];
            if (!rows.empty()) continue;
            for (u32 r = 0; r < a.shaderset_row_count && a.first_shaderset + r < si.value().shadersets.size(); ++r) {
                const codecs::KeyValue64& row = si.value().shadersets[a.first_shaderset + r];
                rows.push_back({row.key, static_cast<u32>(row.value & 0xFFFFFFFFu)});
            }
        }
    }
    if (stale()) return false;
    for (const auto& e : fs::directory_iterator(pc / "CGInstancedModelResourceWin10", ec)) {
        if (stale()) return false;
        const u64 model = file_key(e.path());
        const std::vector<u8> header = read_file(e.path());
        Result<codecs::MeshImage> image = codecs::decode_mesh_image(header, read_file(pc / "0xE7A8AB5CEAEF49CB" / e.path().filename()));
        Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
        if (!image.ok() || !facts.ok()) continue;
        const auto& res = image.value().resource;
        const codecs::ModelLoadFacts& f = facts.value();
        const auto rows = model_rows.find(model);
        std::vector<ModelDraw>& mine = w.model_draws[model];
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= f.shaderset_materials.size() || f.shaderset_materials[s] >= f.materials.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                const u64 material = f.materials[f.shaderset_materials[s]];
                const std::vector<codecs::MeshVertexElement>& elements = res.vertex_buffers[mesh.vertex_buffer].elements;
                mine.push_back({material, s, d, elements});
                if (rows != model_rows.end() && s < rows->second.size()) w.stock_draws[material].push_back({model, d, elements, rows->second[s]});
            }
        }
    }
    for (const auto& e : fs::directory_iterator(pc / "CGSceneResourceWin10", ec)) {
        if (stale()) return false;
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(read_file(e.path()));
        codecs::MeshListReader list;
        std::string error;
        if (!scene.ok() || !list.decode(read_file(pc / "CGMeshListResourceWin10" / e.path().filename()),
                                        read_file(pc / "0xE642BFB1ABCF76DF" / e.path().filename()), error))
            continue;
        const codecs::SceneResource& sc = scene.value();
        const auto& res = list.resource();
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= sc.table_2888.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                const u8* record = sc.table_2888[s].data();
                u64 shaderset = 0;
                u32 element = 0, material_row = 0;
                std::memcpy(&shaderset, record, 8);
                std::memcpy(&element, record + 16, 4);
                std::memcpy(&material_row, record + 20, 4);
                if (shaderset == 0 || material_row >= sc.symbols_2832.size() || !pc_shadersets.contains(shaderset)) continue;
                codecs::DrawVertexLayout layout{file_key(e.path()), d, {}, {shaderset, element}};
                for (const auto& v : res.vertex_buffers[mesh.vertex_buffer].elements) layout.elements.push_back(mesh_element(v));
                w.stock_draws[sc.symbols_2832[material_row]].push_back(std::move(layout));
            }
        }
    }
    return true;
}

std::shared_ptr<const QuestWorld> build_world(fs::path corpus, const quest::QuestSource& source, const auto& stale) {
    auto w = std::make_shared<QuestWorld>();
    w->corpus = std::move(corpus);
    const u64 shaderset_type = static_cast<u64>(rad_hash("CGShaderSetResourceWin10"));
    std::unordered_set<u64> quest_shadersets;
    for (const quest::AndroidKey key : source.keys()) {
        const std::optional<quest::Win10Key> pc = quest::to_win10(key);
        if (pc && pc->type == shaderset_type) quest_shadersets.insert(pc->name);
    }
    w->layouts = quest::load_quest_material_layouts(source);
    if (quest_shadersets.empty() || w->layouts.layouts.empty()) {
        w->why = "The Quest game files list no shaders, so the Quest check cannot run (Settings > Quest).";
        return w;
    }
    if (!walk_corpus(*w, stale)) return nullptr;
    std::vector<quest::StockMaterialUse> uses;
    uses.reserve(w->materials.size());
    for (const auto& [key, bytes] : w->materials) {
        const auto drawn = w->stock_draws.find(key);
        uses.push_back({key, bytes, drawn == w->stock_draws.end() ? std::span<const codecs::DrawVertexLayout>{}
                                                                  : std::span<const codecs::DrawVertexLayout>(drawn->second)});
    }
    w->capability.emplace(std::move(quest_shadersets), uses);
    return w;
}

// One world per process, like the capability index: the editor has one controller and a level change replaces it.
struct WorldSlot {
    std::mutex                        mutex;
    std::string                       wanted, ready_key;
    std::shared_ptr<const QuestWorld> ready;
};
WorldSlot& world_slot() {
    static WorldSlot* slot = new WorldSlot;   // never destroyed: a worker may still publish during exit
    return *slot;
}

std::atomic<u32> g_world_generation{0};

struct WorldRead {
    std::shared_ptr<const QuestWorld> world;   // set: the capability (or its absence, world->why) is known
    std::string                       why;     // world unset: kNeedsQuest, kReading, or no level
};

WorldRead quest_world(const EditorController& c) {
    if (!c.session().is_open()) return {nullptr, "Open a level before the Quest check."};
    const quest::QuestSource* source = c.quest_library().source();
    if (source == nullptr) return {nullptr, std::string(kNeedsQuest)};
    char tail[32];
    std::snprintf(tail, sizeof tail, "|%p", static_cast<const void*>(source));
    const std::string key = path_utf8(c.session().corpus()) + "|" + path_utf8(c.quest_library().packages()) + "|" +
                            c.session().settings().level_name + tail;
    WorldSlot& slot = world_slot();
    {
        std::lock_guard lock(slot.mutex);
        if (slot.ready_key == key) return {slot.ready, {}};
        if (slot.wanted == key) return {nullptr, std::string(kReading)};
        slot.wanted = key;
    }
    ui::app_detach([source = *source, corpus = c.session().corpus(), key] {
        const auto stale = [&key] {
            WorldSlot& s = world_slot();
            std::lock_guard lock(s.mutex);
            return s.wanted != key;
        };
        std::shared_ptr<const QuestWorld> built = build_world(corpus, source, stale);
        if (built == nullptr) return;
        WorldSlot& s = world_slot();
        std::lock_guard lock(s.mutex);
        if (s.wanted != key) return;
        s.ready = std::move(built);
        s.ready_key = key;
        g_world_generation.fetch_add(1);
    });
    return {nullptr, std::string(kReading)};
}

const model::MaterialEditBody* custom_body(const EditorController& c, ResourceId id, u64* key) {
    const model::Resource* r = model::find_resource(c.document(), id);
    const auto* body = r != nullptr && r->kind == model::ResourceKind::MaterialEdit ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
    if (body == nullptr || !body->label) return nullptr;
    if (key != nullptr) *key = static_cast<u64>(r->name);
    return body;
}

// Every draw of `material` in the Document: static props (their model's draws through any ModelEdit remap, each with
// the placing table's run row) and imported submeshes naming `id` (their row, and the vertex layout the export feeds).
std::vector<codecs::DrawVertexLayout> document_draws_of(const EditorController& c, const QuestWorld& w, u64 material,
                                                        std::optional<ResourceId> id) {
    std::vector<codecs::DrawVertexLayout> out;
    const model::Document& doc = c.document();
    std::map<std::pair<u64, u32>, codecs::ShadersetRowKey> rows;
    if (Result<std::vector<importers::ShadersetRowUser>> users = importers::level_shaderset_row_users(doc); users.has_value()) {
        for (const importers::ShadersetRowUser& u : users.value()) rows.emplace(std::pair{u.model, u.index}, row_key(u.row));
    }
    std::unordered_map<u64, const model::ModelEditBody*> edits;
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::ModelEdit) continue;
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) edits.emplace(static_cast<u64>(r.name), edit);
    }
    std::set<u64> models;
    for (const model::Actor& actor : doc.actors)
        if (const std::optional<u64> m = importers::static_model_of(actor)) models.insert(*m);
    for (const u64 placed : models) {
        u64 base = placed;
        const model::ModelEditBody* edit = nullptr;
        if (const auto hit = edits.find(placed); hit != edits.end()) {
            edit = hit->second;
            base = static_cast<u64>(edit->base);
        }
        const auto drawn = w.model_draws.find(base);
        if (drawn == w.model_draws.end()) continue;
        for (const ModelDraw& d : drawn->second) {
            u64 draws = d.material;
            if (edit != nullptr) {
                const auto copy = std::ranges::find_if(edit->materials, [&](const auto& m) { return static_cast<u64>(m.first) == d.material; });
                if (copy != edit->materials.end()) draws = static_cast<u64>(copy->second);
            }
            if (draws != material) continue;
            const auto row = rows.find({placed, d.shaderset_index});
            if (row != rows.end()) out.push_back({placed, d.draw, d.elements, row->second});
        }
    }
    if (!id) return out;
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (mesh == nullptr) continue;
        for (u32 part = 0; part < mesh->submeshes.size(); ++part) {
            if (mesh->submeshes[part].material != *id) continue;
            const u64 name = static_cast<u64>(r.name);
            const auto row = rows.find({name, part});
            if (row == rows.end()) continue;
            out.push_back({name, part, imported_vertex_elements(std::span(mesh, 1)), row->second});
        }
    }
    return out;
}

u64 socket_handle(const Socket& s) {
    if (const std::optional<u64> handle = key_value(s.id, SocketKeyKind::Param)) return *handle;
    std::string_view text;
    if (s.backing.rfind("handle ", 0) == 0) text = std::string_view(s.backing).substr(7);
    else return 0;
    if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0) text.remove_prefix(2);
    const bool hex = !text.empty() && std::ranges::all_of(text, [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
    if (hex && text.size() == 16) return std::strtoull(std::string(text).c_str(), nullptr, 16);
    return static_cast<u64>(rad_hash(s.backing.substr(7)));
}

bool is_opacity(const Socket& s) {
    static const u64 scale = static_cast<u64>(rad_hash("opacityscale")), alpha = static_cast<u64>(rad_hash("k_alpha"));
    if (s.id == "see_through") return true;
    const u64 h = socket_handle(s);
    return s.kind == SocketKind::Scalar && (h == scale || h == alpha);
}

const Socket* socket_by_label(const MaterialGraph& g, std::string_view label) {
    const auto it = std::ranges::find(g.sockets, label, &Socket::label);
    return it == g.sockets.end() ? nullptr : &*it;
}

// The schema's label and section for each socket; the API's own label when the schema has no row for it.
struct SocketNames {
    std::vector<std::string> label, section;
    std::vector<int>         tiling_group;   // index into schema.tiling.groups, -1: not a tiling field
};
SocketNames socket_names(const MaterialGraph& g, const MaterialSchema& schema) {
    SocketNames n;
    n.label.resize(g.sockets.size());
    n.section.resize(g.sockets.size());
    n.tiling_group.assign(g.sockets.size(), -1);
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        n.label[i] = g.sockets[i].label;
        n.section[i] = "Advanced";
    }
    for (const Control& control : schema.controls) {
        if (control.socket >= g.sockets.size()) continue;
        if (!control.label.empty()) n.label[control.socket] = control.label;
        const auto section = std::ranges::find(schema.sections, control.section, &Section::id);
        if (section != schema.sections.end() && !section->label.empty()) n.section[control.socket] = section->label;
    }
    for (std::size_t gi = 0; gi < schema.tiling.groups.size(); ++gi)
        for (const std::size_t s : schema.tiling.groups[gi].sockets)
            if (s < g.sockets.size()) n.tiling_group[s] = static_cast<int>(gi);
    return n;
}

struct StandIn {
    std::set<codecs::InputRole> roles;
    bool tint{}, alpha_pass{};
    f32  cutoff{.5f};
    std::string label;
};

StandIn stand_in_of(const quest::QuestMaterialCandidate& pick) {
    StandIn s;
    for (const u64 input : pick.inputs) s.roles.insert(codecs::shader_input_role(input));
    s.tint = pick.tint;
    s.label = "a basic Quest material";
    if (const std::optional<codecs::MaterialResource> m = decode_material(pick.bytes)) {
        const MaterialPass pass = pass_of(m->blend_mode, m->material_type);
        s.alpha_pass = pass != MaterialPass::Opaque && pass != MaterialPass::Other;
        if (const std::optional<std::array<f32, 4>> t = codecs::read_param(*m, rad_hash("opacitythreshold"))) s.cutoff = (*t)[0];
    }
    return s;
}

std::array<importers::ChannelOp, 4> identity_ops() { return {}; }

// Every edited socket on a stand-in gets exactly one entry: kept (no loss), Converted, or a loss (Ignored, MapLost,
// Clipped). The conversions describe what the Quest export folds into the PC maps.
void stand_in_losses(const EditorController& c, ResourceId id, const MaterialGraph& g, const codecs::MaterialResource& pc,
                     const StandIn& to, QuestMaterialPlan& plan) {
    const MaterialSchema schema = material_schema(g);
    const SocketNames names = socket_names(g, schema);
    std::map<codecs::InputRole, u64> bound;
    for (const auto& [input, texture] : pc.texture_bindings) bound.emplace(codecs::shader_input_role(input), input);
    const auto map_for = [&](codecs::InputRole role) -> u64 {
        const auto it = bound.find(role);
        return it != bound.end() && to.roles.contains(role) ? it->second : 0;
    };
    const u64 alpha_map = map_for(codecs::InputRole::Opacity) != 0 ? map_for(codecs::InputRole::Opacity)
                                                                    : (to.alpha_pass ? map_for(codecs::InputRole::Albedo) : 0);
    const auto value_of = [&](const Socket* s, std::size_t lane, f32 otherwise) { return s != nullptr ? s->value[lane] : otherwise; };
    const auto add_conversion = [&](QuestConversion conv) {
        const auto same = std::ranges::find_if(plan.conversions, [&](const QuestConversion& q) { return q.kind == conv.kind; });
        if (same == plan.conversions.end()) plan.conversions.push_back(std::move(conv));
    };
    const auto lose = [&](std::size_t i, QuestLossKind kind, std::string sentence) {
        plan.losses.push_back({g.sockets[i].id, names.label[i], kind, std::move(sentence)});
    };
    const std::string dropped_tail = ", so Quest draws '" + to.label + "' without it.";

    u32 mesh_parts = 0;
    for (const model::Resource& r : c.document().resources)
        if (const auto* mesh = std::get_if<model::MeshBody>(&r.body))
            for (const model::MeshSubmesh& s : mesh->submeshes) mesh_parts += s.material == id ? 1 : 0;
    const u32 stock_props = g.summary.users > mesh_parts ? g.summary.users - mesh_parts : 0;

    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        const Socket& s = g.sockets[i];
        if (!s.edited) continue;
        const std::string& label = names.label[i];
        if (s.kind == SocketKind::Texture) {
            if (s.role != codecs::InputRole::Unknown && to.roles.contains(s.role)) continue;   // re-encoded for Quest
            lose(i, QuestLossKind::MapLost, label + ": the Quest stand-in has no slot for this map" + dropped_tail);
            continue;
        }
        if (s.kind == SocketKind::Pass) continue;   // the stand-in has the same pass class
        if (s.id == "colour" || label == "Colour strength" || s.label == "Colour strength") {
            if (const u64 map = map_for(codecs::InputRole::Albedo)) {
                const Socket* tint = find_socket(g, "colour");
                const f32 intensity = value_of(socket_by_label(g, "Colour strength"), 0, 1.f);
                QuestConversion conv{QuestConversionKind::FoldBaseIntoColourMap, map, identity_ops()};
                for (std::size_t ch = 0; ch < 3; ++ch) conv.ops[ch].mul = value_of(tint, ch, 1.f) * intensity;
                add_conversion(conv);
                lose(i, QuestLossKind::Converted, label + ": on Quest this is baked into the base map.");
            } else if (s.id == "colour" && to.tint) {
                continue;   // the stand-in takes the tint itself
            } else {
                lose(i, QuestLossKind::Ignored, label + ": the material has no base map to carry it" + dropped_tail);
            }
            continue;
        }
        if (s.id == "glow_colour" || s.id == "glow_strength") {
            if (const u64 map = map_for(codecs::InputRole::Emissive)) {
                const Socket* colour = find_socket(g, "glow_colour");
                const f32 strength = value_of(find_socket(g, "glow_strength"), 0, 1.f);
                QuestConversion conv{QuestConversionKind::FoldGlowIntoGlowMap, map, identity_ops()};
                f32 peak = 0.f;
                for (std::size_t ch = 0; ch < 3; ++ch) {
                    conv.ops[ch].mul = value_of(colour, ch, 1.f) * strength;
                    peak = std::max(peak, conv.ops[ch].mul);
                }
                add_conversion(conv);
                // A map texel at full brightness times more than 1 cannot be stored: the glow clips there.
                if (peak > 1.f) lose(i, QuestLossKind::Clipped, label + ": glow is dimmer on Quest, where the glow map stops at full brightness.");
                else lose(i, QuestLossKind::Converted, label + ": on Quest this is baked into the glow map.");
            } else {
                lose(i, QuestLossKind::Ignored, label + ": the Quest stand-in has no glow map to carry it" + dropped_tail);
            }
            continue;
        }
        if (s.id == "bump") {
            if (const u64 map = map_for(codecs::InputRole::Normal)) {
                QuestConversion conv{QuestConversionKind::FoldBumpIntoNormalMap, map, identity_ops()};
                conv.normal_scale = s.value[0];
                add_conversion(conv);
                lose(i, QuestLossKind::Converted, label + ": on Quest this is baked into the normal map.");
            } else {
                lose(i, QuestLossKind::Ignored, label + ": the Quest stand-in has no normal map to carry it" + dropped_tail);
            }
            continue;
        }
        if (s.id == "metal" || s.id == "roughness") {
            if (const u64 map = map_for(codecs::InputRole::Surface)) {
                QuestConversion conv{QuestConversionKind::FoldSurfaceIntoSurfaceMap, map, identity_ops()};
                conv.ops[0].add = value_of(find_socket(g, "metal"), 0, 0.f);
                conv.ops[1].mul = std::sqrt(std::max(0.f, value_of(find_socket(g, "roughness"), 0, 1.f)));
                add_conversion(conv);
                lose(i, QuestLossKind::Converted, label + ": on Quest this is baked into the surface map.");
            } else {
                lose(i, QuestLossKind::Ignored, label + ": the Quest stand-in has no surface map to carry it" + dropped_tail);
            }
            continue;
        }
        if (is_opacity(s)) {
            if (g_mutant_quest_opacity_kept) continue;
            if (alpha_map != 0) {
                QuestConversion conv{QuestConversionKind::FoldOpacityIntoMap, alpha_map, identity_ops()};
                for (const Socket& o : g.sockets)
                    if (is_opacity(o)) conv.ops[3].mul *= o.value[0];
                add_conversion(conv);
                lose(i, QuestLossKind::Converted, label + ": on Quest this is baked into the map's transparency.");
            } else {
                lose(i, QuestLossKind::Ignored, label + ": no map carries transparency to Quest" + dropped_tail);
            }
            continue;
        }
        if (s.id == "cutoff") {
            if (alpha_map != 0) {
                QuestConversion conv{QuestConversionKind::RemapCutoff, alpha_map, identity_ops()};
                conv.cutoff_from = s.value[0];
                conv.cutoff_to = to.cutoff;
                add_conversion(conv);
                lose(i, QuestLossKind::Converted, label + ": on Quest the map's transparency is adjusted so the same parts cut out.");
            } else {
                lose(i, QuestLossKind::Ignored, label + ": no map carries transparency to Quest" + dropped_tail);
            }
            continue;
        }
        if (const int gi = names.tiling_group[i]; gi >= 0) {
            const UvGroup& group = schema.tiling.groups[static_cast<std::size_t>(gi)];
            if (mesh_parts > 0) {
                QuestConversion conv{QuestConversionKind::TilingIntoMeshUv, 0, identity_ops()};
                const auto field = [&](std::size_t f, f32 otherwise) {
                    return group.sockets[f] < g.sockets.size() ? g.sockets[group.sockets[f]].value[0] : otherwise;
                };
                conv.uv = {field(0, 1.f), field(1, 1.f), field(2, 0.f), field(3, 0.f), 0.f, field(4, 0.f)};
                add_conversion(conv);
            }
            if (stock_props > 0) {
                lose(i, QuestLossKind::Ignored, label + ": " + std::to_string(stock_props) + (stock_props == 1 ? " game prop" : " game props") +
                                                     " drawing this material stay untiled on Quest" +
                                                     (mesh_parts > 0 ? "; imported parts keep the tiling in their mesh." : "."));
            } else {
                lose(i, QuestLossKind::Converted, label + ": on Quest the tiling is written into the imported parts' mesh.");
            }
            continue;
        }
        lose(i, QuestLossKind::Ignored, names.section[i] + ": " + label + " is not drawn on Quest" + dropped_tail);
    }
}

// Same: the Quest layout chosen by key coverage carries every key, but a key it does not name is read by no shader.
void same_losses(const MaterialGraph& g, std::span<const u8> pc, const quest::QuestMaterialLayouts& layouts, QuestMaterialPlan& plan) {
    const Result<quest::QuestMaterial> q = quest::transform_material(pc, layouts);
    if (!q.ok() || q.value().layout >= layouts.layouts.size()) return;
    const quest::QuestMaterialLayout& layout = layouts.layouts[q.value().layout];
    const MaterialSchema schema = material_schema(g);
    const SocketNames names = socket_names(g, schema);
    for (std::size_t i = 0; i < g.sockets.size(); ++i) {
        const Socket& s = g.sockets[i];
        if (!s.edited || (s.kind != SocketKind::Scalar && s.kind != SocketKind::Colour)) continue;
        const u64 handle = socket_handle(s);
        if (handle == 0 || layout.find(handle) != nullptr) continue;
        plan.losses.push_back({s.id, names.label[i], QuestLossKind::Ignored,
                               names.label[i] + ": Quest's version of this shader has no such setting, so it is not drawn on Quest."});
    }
}

QuestMaterialPlan unknown(std::string why) {
    QuestMaterialPlan p;
    p.summary = "Quest: not checked (" + why + ")";
    p.why = std::move(why);
    return p;
}

// The draws a material's Quest decision reads. A project material has no corpus draws; the mutant reads the corpus.
std::vector<codecs::DrawVertexLayout> plan_draws(const EditorController& c, const QuestWorld& w, u64 key, u64 base, std::optional<ResourceId> id,
                                                 const MaterialGraph* g) {
    if (g_mutant_quest_corpus_draws) {
        const auto hit = w.stock_draws.find(key);
        return hit == w.stock_draws.end() ? std::vector<codecs::DrawVertexLayout>{} : hit->second;
    }
    std::vector<codecs::DrawVertexLayout> draws = document_draws_of(c, w, key, id);
    if (draws.empty() && g != nullptr && g->summary.display_row) {
        // Unused: as it would draw, on its display row with its base's vertex layout.
        const auto base_draws = w.stock_draws.find(base);
        if (base_draws != w.stock_draws.end() && !base_draws->second.empty())
            draws.push_back({0, 0, base_draws->second.front().elements, row_key(*g->summary.display_row)});
    }
    return draws;
}

Result<quest::MaterialDecision> decide(const QuestWorld& w, u64 key, std::span<const u8> pc, const std::vector<codecs::DrawVertexLayout>& draws) {
    quest::MaterialStepInputs in;
    in.capability = &*w.capability;
    in.layouts = &w.layouts;
    in.vs_inputs = [&w](const codecs::ShadersetRowKey& row) { return w.vs_inputs(row); };
    in.draws_of = [&](u64 m) { return m == key ? std::span<const codecs::DrawVertexLayout>(draws) : std::span<const codecs::DrawVertexLayout>{}; };
    return quest::decide_material(key, pc, in);
}

QuestMaterialPlan compute_plan(const EditorController& c, const QuestWorld& w, ResourceId id, const MaterialGraph& g) {
    u64 key = 0;
    const model::MaterialEditBody* body = custom_body(c, id, &key);
    if (body == nullptr) return unknown("the Quest check covers custom materials; imported materials are checked when the level is exported to Quest");
    const auto base = w.materials.find(static_cast<u64>(body->base));
    if (base == w.materials.end()) return unknown("this material's game material is not in the game files this editor reads");
    const Result<std::vector<u8>> pc = bakes::lower_document_material_edit(c.document(), *body, base->second);
    if (!pc.has_value()) return unknown(pc.diagnostics().empty() ? std::string("the material cannot be read") : pc.diagnostics().front().message);
    const std::vector<codecs::DrawVertexLayout> draws = plan_draws(c, w, key, base->first, id, &g);
    const Result<quest::MaterialDecision> decided = decide(w, key, pc.value(), draws);

    QuestMaterialPlan plan;
    if (!decided.has_value()) {
        const bool none = std::ranges::any_of(decided.diagnostics(), [](const Diagnostic& d) { return d.code == "QUEST.MATERIAL.NO_FALLBACK"; });
        if (!none) return unknown(decided.diagnostics().empty() ? std::string("the Quest check failed") : decided.diagnostics().front().message);
        plan.outcome = QuestOutcome::NotAvailable;
        plan.summary = "Quest: no stand-in; this surface may not draw on Quest";
        return plan;
    }
    const quest::MaterialDecision& d = decided.value();
    if (d.outcome == quest::MaterialOutcome::Same) {
        plan.outcome = QuestOutcome::Same;
        plan.summary = "Quest: same look";
        same_losses(g, pc.value(), w.layouts, plan);
        return plan;
    }
    const auto pick = std::ranges::find(w.capability->candidates(), d.template_material, &quest::QuestMaterialCandidate::material);
    if (pick == w.capability->candidates().end()) return unknown("the chosen Quest material is not in the Quest check's list");
    const std::optional<codecs::MaterialResource> decoded = decode_material(pc.value());
    if (!decoded) return unknown("the material cannot be read");
    StandIn to = stand_in_of(*pick);
    if (const std::string named(c.session().names().lookup(pick->material)); !named.empty()) to.label = named;
    plan.outcome = d.outcome == quest::MaterialOutcome::Nearest ? QuestOutcome::StandIn : QuestOutcome::BasicStandIn;
    plan.stand_in = d.template_material;
    plan.stand_in_label = to.label;
    plan.summary = plan.outcome == QuestOutcome::StandIn ? "Quest: drawn as '" + to.label + "'" : "Quest: basic stand-in, '" + to.label + "'";
    stand_in_losses(c, id, g, *decoded, to, plan);
    return plan;
}

struct PlanCache {
    std::shared_ptr<const QuestWorld>                        world;   // held: a freed world's address may be reused
    std::map<std::pair<u64, u64>, QuestMaterialPlan>         plans;   // (resource id, material_fingerprint)
};
PlanCache& plan_cache() {
    static PlanCache cache;   // UI thread only
    return cache;
}

std::string join(const std::vector<std::string>& parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) out += (i == 0 ? "" : ", ") + parts[i];
    return out;
}

void add_unique(std::vector<std::string>& to, const std::string& s) {
    if (std::ranges::find(to, s) == to.end()) to.push_back(s);
}

}  // namespace

namespace quest_plan_detail {
// Test seams (material_quest_plan_main.cpp declares the same): the Document draws of a material, and the decision for
// a stock material from its Document draws. Empty / refused until the Quest world is read.
std::vector<codecs::DrawVertexLayout> document_draws(const EditorController& c, ResourceId material) {
    const WorldRead read = quest_world(c);
    u64 key = 0;
    if (read.world == nullptr || custom_body(c, material, &key) == nullptr) return {};
    return document_draws_of(c, *read.world, key, material);
}
Result<quest::MaterialDecision> decide_stock(const EditorController& c, u64 stock_material) {
    const WorldRead read = quest_world(c);
    const auto refused = [](std::string why) { return Result<quest::MaterialDecision>(std::vector<Diagnostic>{{Severity::Blocking, "E_STATE", std::move(why), {}, {}}}); };
    if (read.world == nullptr) return refused(read.why);
    if (!read.world->capability) return refused(read.world->why);
    const auto bytes = read.world->materials.find(stock_material);
    if (bytes == read.world->materials.end()) return refused("not a stock material");
    const std::vector<codecs::DrawVertexLayout> draws = document_draws_of(c, *read.world, stock_material, std::nullopt);
    return decide(*read.world, stock_material, bytes->second, draws);
}
bool world_pending(const EditorController& c) { return quest_world(c).why == kReading; }
}  // namespace quest_plan_detail

QuestMaterialPlan quest_material_plan(const EditorController& c, ResourceId material) {
    const WorldRead read = quest_world(c);
    if (read.world == nullptr) return unknown(read.why);
    if (!read.world->capability) return unknown(read.world->why);
    const Result<MaterialGraph> g = material_graph(c, material);
    if (!g.has_value()) return unknown(g.diagnostics().empty() ? std::string("the material cannot be read") : g.diagnostics().front().message);
    PlanCache& cache = plan_cache();
    if (cache.world != read.world || cache.plans.size() > 256) {
        cache.plans.clear();
        cache.world = read.world;
    }
    const std::pair<u64, u64> key{static_cast<u64>(material), material_fingerprint(g.value())};
    if (const auto hit = cache.plans.find(key); hit != cache.plans.end()) return hit->second;
    QuestMaterialPlan plan = compute_plan(c, *read.world, material, g.value());
    cache.plans.emplace(key, plan);
    return plan;
}

u32 quest_world_generation() noexcept { return g_world_generation.load(); }

const QuestLoss* quest_loss_of(const QuestMaterialPlan& plan, const EditedSocket& socket_id) {
    for (const QuestLoss& l : plan.losses)
        if (l.socket_id == socket_id) return &l;
    return nullptr;
}
const QuestLoss* quest_loss_of(const QuestMaterialPlan& plan, std::string_view name) {
    for (const QuestLoss& l : plan.losses)
        if (l.socket_id == name) return &l;
    return nullptr;
}

Result<importers::RecipeImage> apply_quest_conversion(const QuestConversion& conv, const importers::RecipeImage& map) {
    const auto refused = [](std::string why) { return Result<importers::RecipeImage>(std::vector<Diagnostic>{{Severity::Blocking, "E_ARGS", std::move(why), {}, {}}}); };
    if (conv.kind == QuestConversionKind::TilingIntoMeshUv) return refused("tiling is written into the mesh, not a map's pixels");
    if (map.rgba.size() != std::size_t{map.width} * map.height * 4) return refused("the map's pixels do not match its size");
    importers::RecipeImage out = map;
    Status s;
    switch (conv.kind) {
        case QuestConversionKind::FoldBumpIntoNormalMap: s = importers::scale_normals(out.rgba, conv.normal_scale); break;
        case QuestConversionKind::RemapCutoff: s = importers::remap_cutoff(out.rgba, conv.cutoff_from, conv.cutoff_to); break;
        default: s = importers::apply_channel_ops(out.rgba, conv.ops); break;
    }
    if (!s.ok()) return Result<importers::RecipeImage>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    return out;
}

void material_quest_findings(const EditorController& c, std::vector<PreflightFinding>& out) {
    if (!c.session().is_open()) return;
    const std::vector<MaterialSummary> materials = project_materials(c);
    if (materials.empty()) return;
    const WorldRead read = quest_world(c);
    std::map<u64, std::vector<ActorId>> actors_of_model;
    for (const model::Actor& actor : c.document().actors)
        if (const std::optional<u64> m = importers::static_model_of(actor)) actors_of_model[*m].push_back(actor.id);
    bool unknown_said = false;
    for (const MaterialSummary& m : materials) {
        const QuestMaterialPlan plan = quest_material_plan(c, m.id);
        if (plan.outcome == QuestOutcome::Unknown) {
            if (unknown_said || plan.why == kReading) continue;
            unknown_said = true;
            PreflightFinding f{Severity::Info, "MAT.QUEST.UNKNOWN", plan.why, "Add the Quest game files in Settings > Quest to see how materials look on Quest."};
            f.go_to = "Material";
            out.push_back(std::move(f));
            continue;
        }
        if (m.users == 0) continue;
        std::vector<ActorId> actors;
        if (read.world != nullptr) {
            std::set<u64> models;
            for (const codecs::DrawVertexLayout& d : document_draws_of(c, *read.world, m.key, m.id)) models.insert(d.model);
            for (const u64 model : models)
                if (const auto hit = actors_of_model.find(model); hit != actors_of_model.end()) actors.insert(actors.end(), hit->second.begin(), hit->second.end());
        }
        const auto finding = [&](Severity severity, const char* code, std::string message, std::string hint, std::vector<std::string> details = {}) {
            PreflightFinding f{severity, code, std::move(message), std::move(hint), actors};
            f.go_to = "Material";
            f.material = m.key;
            f.details = std::move(details);
            out.push_back(std::move(f));
        };
        if (plan.outcome == QuestOutcome::NotAvailable) {
            finding(Severity::Warning, "MAT.QUEST.NONE", m.label + ": Quest has no stand-in for this material, so its surfaces may not draw on Quest.",
                    "Start the material from a game material that Quest draws.");
            continue;
        }
        if (plan.outcome == QuestOutcome::StandIn || plan.outcome == QuestOutcome::BasicStandIn)
            finding(Severity::Info, "MAT.QUEST.STANDIN", m.label + ": " + plan.summary + ".", "Open the material to see which settings Quest keeps.");
        std::vector<std::string> converted, lost_sections, lost_details, clipped;
        for (const QuestLoss& l : plan.losses) {
            switch (l.kind) {
                case QuestLossKind::Converted: add_unique(converted, l.label); break;
                case QuestLossKind::Clipped: clipped.push_back(l.sentence); break;
                case QuestLossKind::Ignored:
                case QuestLossKind::MapLost: {
                    const std::size_t colon = l.sentence.find(": ");
                    // The sentence leads with the section (or the control) the loss belongs to.
                    add_unique(lost_sections, colon == std::string::npos ? l.label : l.sentence.substr(0, colon));
                    lost_details.push_back(l.sentence);
                    break;
                }
            }
        }
        if (!converted.empty())
            finding(Severity::Info, "MAT.QUEST.CONVERTED", m.label + ": on Quest these are baked into the maps: " + join(converted) + ".",
                    "Nothing to do; the Quest export converts them.");
        if (g_mutant_quest_silent_losses) continue;
        if (!lost_sections.empty())
            finding(Severity::Warning, "MAT.QUEST.LOSS", m.label + ": Quest drops " + join(lost_sections) + ".",
                    "Open the material: the marked settings do not draw on Quest.", std::move(lost_details));
        if (!clipped.empty())
            finding(Severity::Warning, "MAT.QUEST.CLIPPED", m.label + ": the glow is dimmer on Quest.", "Lower the glow strength to 1 or less to match.",
                    std::move(clipped));
    }
}

}  // namespace echo::ui
