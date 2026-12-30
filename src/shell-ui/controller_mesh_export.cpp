#include <ui/controller.hpp>
#include <ui/names.hpp>
#include <ui/document_providers.hpp>
#include <unordered_map>
#include <unordered_set>
#include <echo/foundation/work_counters.hpp>

#include <echo/bakes/chart_plan.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/importers/mesh/gltf_writer.hpp>
#include <echo/importers/palette_index.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <map>
#include <set>

namespace echo::ui {
namespace {

Quat mul(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Vec3 rotate(const Quat& q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t{2.f * (u.y * v.z - u.z * v.y), 2.f * (u.z * v.x - u.x * v.z), 2.f * (u.x * v.y - u.y * v.x)};
    return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z), v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}

// parent * child, the way the scene composes poses (scale stays per axis).
Trs compose(const Trs& parent, const Trs& child) {
    const Vec3 scaled{child.pos.x * parent.scale.x, child.pos.y * parent.scale.y, child.pos.z * parent.scale.z};
    const Vec3 moved = rotate(parent.rot, scaled);
    return {mul(parent.rot, child.rot), {parent.pos.x + moved.x, parent.pos.y + moved.y, parent.pos.z + moved.z},
            {parent.scale.x * child.scale.x, parent.scale.y * child.scale.y, parent.scale.z * child.scale.z}};
}

std::vector<u64> actor_models(const model::Actor& actor) {
    static const CsNameHash system = codecs::system_of_type("CInstanceModelCRWin10");
    static const std::optional<FieldId> asset = codecs::record_field_id(system, "asset");
    std::vector<u64> models;
    if (const std::optional<u64> sim = importers::static_model_of(actor)) models.push_back(*sim);
    if (!asset) return models;
    for (const model::ComponentInstance& comp : actor.components) {
        if (comp.system != system || static_cast<u64>(comp.instance_name) == codecs::kLowspecInstanceModelRow) continue;
        for (const auto& [field, value] : comp.fields) {
            const auto* model = field == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
            const u64 key = model != nullptr ? static_cast<u64>(*model) : 0;
            if (key != 0 && key != ~0ull && std::ranges::find(models, key) == models.end()) models.push_back(key);
        }
    }
    return models;
}

std::size_t mesh_list_models(const model::Actor& actor) {
    static const CsNameHash system = codecs::system_of_type("CModelCRWin10");
    if (static_cast<u64>(system) == 0) return 0;
    return static_cast<std::size_t>(std::ranges::count_if(actor.components, [](const model::ComponentInstance& c) { return c.system == system; }));
}

// `root`, then with whole_object every actor parented under it, breadth first in document order.
std::vector<const model::Actor*> object_actors(const model::Document& doc, const model::Actor& root, bool whole_object) {
    std::vector<const model::Actor*> out{&root};
    // Most objects have no children: one scan, no map (the Inspector lists an object's models every frame).
    if (!whole_object || std::ranges::none_of(doc.actors, [&](const model::Actor& a) { return a.parent && *a.parent == root.id; })) return out;
    std::multimap<u32, const model::Actor*> children;
    for (const model::Actor& a : doc.actors)
        if (a.parent) children.emplace(static_cast<u32>(*a.parent), &a);
    // The cap stops a malformed parent cycle from looping forever.
    for (std::size_t i = 0; i < out.size() && out.size() <= doc.actors.size(); ++i) {
        const auto [first, last] = children.equal_range(static_cast<u32>(out[i]->id));
        for (auto it = first; it != last; ++it) out.push_back(it->second);
    }
    return out;
}

// Blender renames a duplicate object "name.001", which no longer maps back; a repeat gets " 2", " 3" instead.
void make_names_unique(std::vector<EditorController::MeshExportPart>& parts) {
    std::set<std::string> taken;
    for (EditorController::MeshExportPart& p : parts) {
        std::string name = p.name;
        for (int n = 2; !taken.insert(name).second; ++n) name = p.name + " " + std::to_string(n);
        p.name = std::move(name);
    }
}

const model::Resource* resource_named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

std::vector<Vec2> as_vec2(const std::vector<float>& f) {
    std::vector<Vec2> out(f.size() / 2);
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = {f[2 * i], f[2 * i + 1]};
    return out;
}

// The level's lightmap rows and UV pool, or nothing when the level has no static-instance table.
struct LightmapPool {
    codecs::StaticInstanceResource table;
    std::vector<u8>                pool;
};
std::optional<LightmapPool> lightmap_pool(const model::Document& doc) {
    const auto opaque = [&](std::string_view type_name) -> const model::OpaqueBody* {
        const model::Resource* r = resource_named(doc, model::ResourceKind::Opaque, rad_hash_seeded(~0ull, type_name));
        return r != nullptr ? std::get_if<model::OpaqueBody>(&r->body) : nullptr;
    };
    const model::OpaqueBody* si = opaque(codecs::static_instance_emitter().type_name);
    const model::OpaqueBody* uv = opaque(codecs::lightmap_uv_emitter().type_name);
    if (si == nullptr || uv == nullptr) return std::nullopt;
    Result<std::vector<u8>> table = codecs::static_instance_model_from_body(*si);
    Result<std::vector<u8>> pool = codecs::lightmap_uv_model_from_body(*uv);
    if (!table.has_value() || !pool.has_value()) return std::nullopt;
    Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(table.value());
    if (!decoded.has_value()) return std::nullopt;
    return LightmapPool{std::move(decoded.value()), std::move(pool.value())};
}

bool inside_folder(const std::filesystem::path& file, const std::filesystem::path& folder) {
    const auto resolved = [](const std::filesystem::path& p) {
        std::error_code ec;
        std::filesystem::path out = std::filesystem::weakly_canonical(p, ec);
        if (ec) out = std::filesystem::absolute(p, ec);
        return out.lexically_normal();
    };
    const std::filesystem::path f = resolved(file), d = resolved(folder);
    auto at = f.begin();
    for (const std::filesystem::path& part : d) {
        if (part.empty()) continue;
        if (at == f.end() || _wcsicmp(at->c_str(), part.c_str()) != 0) return false;
        ++at;
    }
    return true;
}

bool g_broken_slot_token = false;

}  // namespace

Status EditorController::export_mesh_glb(std::ostream& stream, std::span<const ActorId> actors, MeshExportOptions options) const {
    const auto refused = [](std::string code, std::string message) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    if (!session_.is_open()) return refused("MESH.EXPORT.NO_LEVEL", "Open a level first.");
    if (actors.empty()) return refused("MESH.EXPORT.EMPTY", "Select one or more props to export.");
    check_material_cache();
    const model::Document& doc = document();
    std::map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : doc.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    const auto world_pose = [&](const model::Actor& a) {
        Trs pose = a.transform;
        for (std::optional<ActorId> up = a.parent; up;) {
            const auto it = by_id.find(static_cast<u32>(*up));
            if (it == by_id.end()) break;
            pose = compose(it->second->transform, pose);
            up = it->second->parent;
        }
        return pose;
    };

    importers::mesh::GltfScene scene;
    std::map<std::pair<u64, std::string>, u32> material_of_slot;
    std::map<std::pair<u64, u64>, u32> image_of_input;
    const std::optional<LightmapPool> lightmaps = lightmap_pool(doc);
    DocumentModelProvider derived(&doc, &corpus_models());
    std::map<u64, std::string_view> imported_material_names;
    std::unordered_map<u64, std::unordered_set<u64>> back_faces_of;   // model -> the triangle keys of its generated back faces
    for (const ImportSource& source : import_sources_) {
        for (const auto& [material, name] : source.materials) imported_material_names.emplace(material, name);
        for (const FaceOverride& f : source.faces) {
            if (f.back_face && f.part < source.meshes.size() && !perf::mutant("export_back_faces")) back_faces_of[source.meshes[f.part]].insert(f.triangle_key);
        }
    }
    // The token reads as the project's name for the material: a custom's or an import's label.
    std::unordered_map<u64, std::string_view> label_of;
    for (const model::Resource& r : doc.resources) {
        const auto* edit = std::get_if<model::MaterialEditBody>(&r.body);
        const auto* body = std::get_if<model::MaterialBody>(&r.body);
        if (edit != nullptr && edit->label && !edit->label->empty()) label_of.emplace(static_cast<u64>(r.name), *edit->label);
        if (body != nullptr && body->label && !body->label->empty()) label_of.emplace(static_cast<u64>(r.name), *body->label);
    }

    const auto slot_material = [&](u64 game_material, ActorId owner) -> u32 {
        const auto labelled = label_of.find(game_material);
        std::string readable(labelled != label_of.end() ? labelled->second : session_.names().lookup(game_material));
        if (const auto imported = imported_material_names.find(game_material); readable.empty() && imported != imported_material_names.end())
            readable = imported->second;
        if (readable.empty()) readable = display_symbol(session_.names(), game_material);
        std::string slot_name = readable;
        std::replace(slot_name.begin(), slot_name.end(), ':', '_');
        std::pair<u64, std::string> slot{game_material, slot_name};
        if (const auto hit = material_of_slot.find(slot); hit != material_of_slot.end()) return hit->second;
        importers::mesh::GltfMaterial mat;
        mat.name = std::move(slot_name);
        if (!g_broken_slot_token) mat.game_material = game_material;   // the mutant's slot names lose their token
        for (const PanelMaterial& pm : options.maps ? panel_materials(std::span<const ActorId>(&owner, 1)) : std::vector<PanelMaterial>{}) {
            if (pm.ref.stock != game_material) continue;
            for (const codecs::ShaderInputInfo& input : pm.inputs) {
                const std::pair<u64, u64> key{game_material, static_cast<u64>(input.name)};
                auto image = image_of_input.find(key);
                if (image == image_of_input.end()) {
                    Result<std::vector<u8>> png = material_slot_png(pm.ref, input.name);
                    if (!png.has_value()) continue;   // the input samples no map
                    std::string input_name(session_.names().lookup(static_cast<u64>(input.name)));
                    if (input_name.empty()) input_name = display_symbol(session_.names(), static_cast<u64>(input.name));
                    scene.images.push_back({readable + " " + input_name, std::move(png.value())});
                    image = image_of_input.emplace(key, static_cast<u32>(scene.images.size() - 1)).first;
                }
                std::string input_name(session_.names().lookup(static_cast<u64>(input.name)));
                if (input_name.empty()) input_name = display_symbol(session_.names(), static_cast<u64>(input.name));
                mat.textures.emplace_back(input_name, image->second);
                if (input.role == codecs::InputRole::Albedo && !mat.base_colour) mat.base_colour = image->second;
                if (input.role == codecs::InputRole::Normal && !mat.normal) mat.normal = image->second;
            }
            break;
        }
        scene.materials.push_back(std::move(mat));
        return material_of_slot.emplace(std::move(slot), static_cast<u32>(scene.materials.size() - 1)).first->second;
    };

    // Where each node sits with whole_object: relative to the selected object, which keeps only its scale.
    const auto object_pose = [&](const model::Actor& a, const model::Actor& root) {
        Trs frame;
        frame.scale = world_pose(root).scale;
        if (&a == &root) return frame;
        Trs pose = a.transform;
        for (std::optional<ActorId> up = a.parent; up && *up != root.id;) {
            const auto it = by_id.find(static_cast<u32>(*up));
            if (it == by_id.end()) break;
            pose = compose(it->second->transform, pose);
            up = it->second->parent;
        }
        return compose(frame, pose);
    };

    if (options.part && actors.size() != 1) return refused("MESH.EXPORT.PART", "Export one model of one object at a time.");
    struct Placed {
        MeshExportPart     part;
        std::optional<Trs> transform;
    };
    std::vector<Placed>     placed;
    std::vector<Diagnostic> left_out;
    const auto leave_out = [&](std::string code, std::string message) { left_out.push_back({Severity::Warning, std::move(code), std::move(message), {}, {}}); };
    for (const ActorId id : actors) {
        const auto found = by_id.find(static_cast<u32>(id));
        if (found == by_id.end()) return refused("MESH.EXPORT.NO_ACTOR", "A selected object is no longer in the level.");
        const model::Actor& root = *found->second;
        std::string root_label(session_.names().lookup(static_cast<u64>(root.nodeid)));
        if (root_label.empty()) root_label = display_symbol(session_.names(), static_cast<u64>(root.nodeid));
        std::vector<MeshExportPart> parts = mesh_export_parts(id, options.whole_object);
        std::size_t mesh_lists = 0;
        for (const model::Actor* a : object_actors(doc, root, options.whole_object)) mesh_lists += mesh_list_models(*a);
        if (options.part) {
            if (*options.part >= parts.size())
                return refused("MESH.EXPORT.NO_PART", root_label + " no longer has model " + std::to_string(*options.part + 1) + "; pick it again.");
            MeshExportPart only = std::move(parts[*options.part]);
            parts.assign(1, std::move(only));
        } else if (parts.empty()) {
            leave_out("MESH.EXPORT.NO_MODEL", mesh_lists != 0 ? root_label + " draws only mesh-list models (CModelCR), which Export mesh cannot write yet."
                                                              : root_label + " draws no model, so it has no mesh to export.");
            continue;
        } else if (mesh_lists != 0) {
            leave_out("MESH.EXPORT.MESH_LIST", root_label + ": " + std::to_string(mesh_lists) + (mesh_lists == 1 ? " mesh-list model" : " mesh-list models") +
                                                   " (CModelCR) left out; Export mesh cannot write those yet.");
        }
        for (MeshExportPart& part : parts) {
            const model::Actor& owner = *by_id.at(static_cast<u32>(part.actor));
            std::optional<Trs> transform;
            if (options.keep_world_position) transform = world_pose(owner);
            else if (options.whole_object && !options.part) transform = object_pose(owner, root);
            placed.push_back({std::move(part), transform});
        }
    }
    {
        std::vector<MeshExportPart> names;
        for (const Placed& p : placed) names.push_back(p.part);
        make_names_unique(names);
        for (std::size_t i = 0; i < placed.size(); ++i) placed[i].part.name = std::move(names[i].name);
    }

    std::vector<std::string> written_names;
    for (const Placed& p : placed) {
        const model::Actor& actor = *by_id.at(static_cast<u32>(p.part.actor));
        const ActorId id = actor.id;
        const std::optional<u64> model_key = p.part.model;
        const std::string& label = p.part.name;
        const std::size_t meshes_before = scene.meshes.size();

        const auto lod_mesh = [&](std::size_t lod) {
            importers::mesh::GltfMesh mesh;
            mesh.name = options.every_lod ? label + "_LOD" + std::to_string(lod) : label;
            mesh.transform = p.transform;
            if (options.every_lod) mesh.extras.emplace_back("emk2_lod", std::to_string(lod));
            mesh.extras.emplace_back("emk2_part", importers::mesh::GltfKeyText({}, {static_cast<u64>(actor.nodeid), p.part.model}));
            return mesh;
        };
        const std::vector<PropMaterialSlot> slots = p.part.primary ? prop_material_slots(id) : std::vector<PropMaterialSlot>{};

        if (const model::Resource* r = resource_named(doc, model::ResourceKind::Mesh, *model_key);
            r != nullptr && std::holds_alternative<model::MeshBody>(r->body)) {
            const auto& body = std::get<model::MeshBody>(r->body);
            importers::mesh::GltfMesh out = lod_mesh(0);
            out.positions = body.positions;
            out.normals = body.normals;
            out.tangents = body.tangents;
            out.uv0 = body.uv0;
            out.uv1 = body.uv1_lightmap;
            out.indices = body.indices;
            for (u32 s = 0; s < body.submeshes.size(); ++s) {
                const auto slot = std::ranges::find_if(slots, [&](const PropMaterialSlot& p) { return std::ranges::find(p.rows, s) != p.rows.end(); });
                const u64 game = slot != slots.end() ? slot->named : 0;
                out.parts.push_back({body.submeshes[s].first_index, body.submeshes[s].index_count, slot_material(game, id)});
            }
            out.extras.emplace_back("emk2_source", "import");
            out.extras.emplace_back("emk2_uv1", body.uv1_lightmap.empty() ? "none" : "import lightmap UV");
            scene.meshes.push_back(std::move(out));
        } else {
            render::MeshBlobs blobs;
            codecs::MeshResourceReader reader;
            std::string error;
            const std::size_t refused_before = derived.refusals().size();
            if (!derived.fetch(Symbol64{*model_key}, blobs)) {
                // MODEL.STALE_BASE and the other ModelEdit refusals stay refusals (MAT P2b); the user is told which one.
                if (derived.refusals().size() > refused_before) {
                    const Diagnostic& why = derived.refusals().back();
                    leave_out(why.code, label + ": its edited model " + display_symbol(session_.names(), *model_key) + " was left out. " + why.message);
                } else {
                    leave_out("MESH.EXPORT.DECODE", label + ": its model " + display_symbol(session_.names(), *model_key) + " does not read.");
                }
                continue;
            }
            if (!reader.decode(blobs.header, blobs.gpu, error)) {
                leave_out("MESH.EXPORT.DECODE", label + ": its model " + display_symbol(session_.names(), *model_key) + " does not read" + (error.empty() ? "" : ": " + error) + ".");
                continue;
            }
            const codecs::MeshResource& res = reader.resource();
            // The level's lightmap rows describe the actor's static instance model, not its other models.
            const std::vector<codecs::StaticInstanceMesh> lightmap_rows =
                lightmaps && importers::static_model_of(actor) == p.part.model ? codecs::lightmap_meshes_of(lightmaps->table, static_cast<u64>(actor.nodeid)) : std::vector<codecs::StaticInstanceMesh>{};
            std::vector<std::vector<u32>> lods;
            if (options.every_lod)
                for (const codecs::MeshLodTier& tier : res.lod_tiers) {
                    if (tier.row_span == 0) continue;   // an empty tier carries first_row 0xFFFF
                    std::vector<u32>& rows = lods.emplace_back();
                    for (u32 i = 0; i < tier.row_span; ++i) rows.push_back(tier.first_row + i);
                }
            if (lods.empty()) lods.push_back(res.rows_for_distance(0.f));
            for (std::size_t lod = 0; lod < lods.size(); ++lod) {
                importers::mesh::GltfMesh out = lod_mesh(lod);
                std::string uv1_source;
                for (const u32 row : lods[lod]) {
                    if (row >= res.meshes.size()) continue;
                    const std::vector<float> pos = reader.positions(row);
                    const std::vector<float> n = reader.normals(row);
                    const std::vector<float> t = reader.tangents(row);
                    const std::vector<float> uv = reader.texcoords(row, 0);
                    const std::vector<u32> idx = reader.indices(row);
                    const std::size_t count = pos.size() / 3;
                    const u32 base = static_cast<u32>(out.positions.size());
                    for (std::size_t v = 0; v < count; ++v) {
                        out.positions.push_back({pos[3 * v], pos[3 * v + 1], pos[3 * v + 2]});
                        if (n.size() == count * 3) out.normals.push_back({n[3 * v], n[3 * v + 1], n[3 * v + 2]});
                        if (t.size() == count * 4) out.tangents.push_back({t[4 * v], t[4 * v + 1], t[4 * v + 2], t[4 * v + 3]});
                        if (uv.size() == count * 2) out.uv0.push_back({uv[2 * v], uv[2 * v + 1]});
                    }
                    // The game's lightmap UV is the instance's own span of the level pool; a prop with no lightmap row
                    // (or a span of another length) gets the model's second UV set.
                    std::vector<Vec2> uv1;
                    if (row < lightmap_rows.size() && lightmap_rows[row].lightmap_vertex_count == count &&
                        (u64{lightmap_rows[row].first_lightmap_vertex} + count) * 4 <= lightmaps->pool.size()) {
                        for (std::size_t v = 0; v < count; ++v) {
                            u32 packed = 0;
                            std::memcpy(&packed, lightmaps->pool.data() + (lightmap_rows[row].first_lightmap_vertex + v) * 4, 4);
                            uv1.push_back(bakes::unpack_lightuv(packed));
                        }
                        uv1_source = uv1_source.empty() || uv1_source == "level lightmap" ? "level lightmap" : "mixed";
                    } else if (std::vector<Vec2> own = as_vec2(reader.texcoords(row, 4)); own.size() == count) {
                        uv1 = std::move(own);
                        uv1_source = uv1_source.empty() || uv1_source == "model set 4" ? "model set 4" : "mixed";
                    }
                    out.uv1.insert(out.uv1.end(), uv1.begin(), uv1.end());
                    const codecs::MeshRow& mesh_row = res.meshes[row];
                    for (u32 d = mesh_row.draw_first; d < mesh_row.draw_first + mesh_row.draw_count && d < res.draws.size(); ++d) {
                        const codecs::MeshDraw& draw = res.draws[d];
                        if (draw.prim_type != 4 || draw.index_count == 0 || u64{draw.first_index} + draw.index_count > idx.size()) continue;
                        const u64 drawn = draw.material_index < res.material_names.size() ? res.material_names[draw.material_index] : 0;
                        const auto slot = std::ranges::find_if(slots, [&](const PropMaterialSlot& s) { return s.material == drawn; });
                        const u32 first = static_cast<u32>(out.indices.size());
                        const auto generated = model_key ? back_faces_of.find(*model_key) : back_faces_of.end();
                        const auto corner = [&](u32 i) {
                            const u32 v = idx[draw.first_index + i];
                            return Vec3{pos[3 * v], pos[3 * v + 1], pos[3 * v + 2]};
                        };
                        for (u32 i = 0; i + 2 < draw.index_count; i += 3) {
                            // A back face the editor added goes back to Blender as the one face it was (N7).
                            if (generated != back_faces_of.end() && generated->second.contains(triangle_key(corner(i), corner(i + 1), corner(i + 2)))) continue;
                            for (u32 k = 0; k < 3; ++k) out.indices.push_back(base + idx[draw.first_index + i + k]);
                        }
                        const u32 written = static_cast<u32>(out.indices.size()) - first;
                        if (written > 0) out.parts.push_back({first, written, slot_material(slot != slots.end() ? slot->named : drawn, id)});
                    }
                }
                // An attribute some rows lack is left out rather than written short.
                const std::size_t total = out.positions.size();
                if (out.normals.size() != total) out.normals.clear();
                if (out.tangents.size() != total || out.normals.empty()) out.tangents.clear();
                if (out.uv0.size() != total) out.uv0.clear();
                if (out.uv1.size() != total) {
                    out.uv1.clear();
                    uv1_source = "none";
                }
                out.extras.emplace_back("emk2_source", importers::mesh::GltfKeyText("stock model ", {*model_key}));
                out.extras.emplace_back("emk2_uv1", uv1_source.empty() ? "none" : uv1_source);
                scene.meshes.push_back(std::move(out));
            }
        }
        if (scene.meshes.size() > meshes_before) written_names.push_back(label);
    }
    if (scene.meshes.empty()) {
        if (left_out.empty()) return refused("MESH.EXPORT.EMPTY", "Select one or more props to export.");
        for (Diagnostic& d : left_out) d.severity = Severity::Blocking;
        return Status(std::move(left_out));
    }
    Status glb = importers::mesh::write_glb(stream, scene);
    if (!glb.ok()) return glb;
    std::string written;
    for (std::size_t i = 0; i < written_names.size() && i < 8; ++i) written += (i == 0 ? "" : ", ") + written_names[i];
    if (written_names.size() > 8) written += ", ...";
    glb.add({Severity::Info, "MESH.EXPORT.PARTS",
             std::to_string(written_names.size()) + (written_names.size() == 1 ? " model: " : " models: ") + written, {}, {}});
    for (Diagnostic& d : left_out) glb.add(std::move(d));
    return glb;
}

std::vector<EditorController::MeshExportPart> EditorController::mesh_export_parts(ActorId object, bool whole_object) const {
    std::vector<MeshExportPart> parts;
    const model::Document& doc = document();
    const model::Actor* root = model::find_actor(doc, object);
    if (root == nullptr) return parts;
    for (const model::Actor* a : object_actors(doc, *root, whole_object)) {
        std::string label(session_.names().lookup(static_cast<u64>(a->nodeid)));
        if (label.empty()) label = display_symbol(session_.names(), static_cast<u64>(a->nodeid));
        const std::vector<u64> models = actor_models(*a);
        for (std::size_t m = 0; m < models.size(); ++m) {
            std::string name = label;
            if (models.size() > 1) {
                const std::string_view model_label = session_.names().lookup(models[m]);
                name += "/" + (model_label.empty() ? display_symbol(session_.names(), models[m]) : std::string(model_label));
            }
            parts.push_back({a->id, models[m], std::move(name), m == 0});
        }
    }
    make_names_unique(parts);
    return parts;
}

Status EditorController::export_mesh_file(std::span<const ActorId> actors, MeshExportOptions options, const std::filesystem::path& file,
                                          const std::filesystem::path& game_folder) const {
    const auto refused = [](std::string code, std::string message) {
        return Status(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
    };
    if (file.empty()) return refused("MESH.EXPORT.NO_FILE", "Choose a file to export to.");
    if (!game_folder.empty() && inside_folder(file, game_folder))
        return refused("MESH.EXPORT.GAME_FOLDER", "Exports never go into the game folder (" + path_utf8(game_folder) + "); choose another folder.");
    std::error_code ec;
    if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), ec);
    std::filesystem::path partial = file;
    partial += ".part";
    Status glb;
    {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        glb = export_mesh_glb(out, actors, options);
        if (!glb.ok()) {
            out.close();
            std::filesystem::remove(partial, ec);
            return glb;
        }
        if (!out.good()) {
            out.close();
            std::filesystem::remove(partial, ec);
            return refused("MESH.EXPORT.WRITE", "Could not write " + path_utf8(file) + ".");
        }
    }
    std::filesystem::rename(partial, file, ec);
    if (ec) {
        std::filesystem::remove(partial, ec);
        return refused("MESH.EXPORT.WRITE", "Could not replace " + path_utf8(file) + ": it may be open in another program.");
    }
    Status done;
    done.add({Severity::Info, "MESH.EXPORT.DONE",
              "Exported " + std::to_string(actors.size()) + (actors.size() == 1 ? " object to " : " objects to ") + path_utf8(file) + ".", {}, {}});
    for (const Diagnostic& d : glb.diagnostics()) done.add(d);
    return done;
}

}  // namespace echo::ui
