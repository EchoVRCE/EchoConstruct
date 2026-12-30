#include <ui/unbaked_imports.hpp>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/chart_plan.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/importers/mesh/interchange.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/minted_name.hpp>
#include <echo/spec-registry/registry.hpp>
#include <ui/object_names.hpp>
#include <ui/preflight.hpp>

#include <algorithm>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui {
namespace {

// Document meshes an import brought in; a split of a stock prop names the prop it was cut from.
std::unordered_set<u64> imported_meshes(const model::Document& doc) {
    std::unordered_set<u64> meshes;
    for (const model::Resource& r : doc.resources) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        if (r.kind == model::ResourceKind::Mesh && mesh != nullptr && !mesh->split_root) meshes.insert(static_cast<u64>(r.name));
    }
    return meshes;
}

bool is_collision_field(FieldId id) {
    return id == registry::kFieldCollisionPreset || id == registry::kFieldCollisionSurface
        || id == registry::kFieldCollisionCustomFlags || id == registry::kFieldCollisionCustomType
        || id == registry::kFieldCollisionCustomExclusion || id == registry::kFieldCollisionShape;
}

void put_field(model::ComponentInstance& comp, FieldId field, const model::FieldValue& value) {
    auto at = std::lower_bound(comp.fields.begin(), comp.fields.end(), field,
                               [](const auto& held, FieldId id) { return held.first < id; });
    if (at != comp.fields.end() && at->first == field) at->second = value;
    else comp.fields.emplace(at, field, value);
}

Result<u32> refused(std::vector<Diagnostic> why) { return Result<u32>(std::move(why)); }

}  // namespace

std::vector<ActorId> unbaked_import_actors(const model::Document& doc,
                                           const std::optional<bakes::LightingFingerprints>& bake_from,
                                           const std::optional<bakes::LightingFingerprints>& stock) {
    if (imported_meshes(doc).empty()) return {};
    return unbaked_import_actors(doc, bakes::fingerprints_of(doc), bake_from, stock);
}

std::vector<ActorId> unbaked_import_actors(const model::Document& doc, const bakes::LightingFingerprints& now,
                                           const std::optional<bakes::LightingFingerprints>& bake_from,
                                           const std::optional<bakes::LightingFingerprints>& stock) {
    const std::unordered_set<u64> imported = imported_meshes(doc);
    std::vector<ActorId> unbaked;
    if (imported.empty()) return unbaked;
    std::unordered_map<u64, u64> fingerprint_of;   // nodeid -> instance hash, now
    for (const bakes::InstanceFingerprint& f : now.instances) {
        fingerprint_of.emplace(static_cast<u64>(f.nodeid), f.hash);
    }
    const auto lit_by = [&](const std::optional<bakes::LightingFingerprints>& lit, u64 nodeid) {
        if (!lit) return false;
        const auto current = fingerprint_of.find(nodeid);
        const auto& held = lit->instances;
        const auto at = std::lower_bound(held.begin(), held.end(), nodeid,
                                         [](const bakes::InstanceFingerprint& f, u64 id) { return static_cast<u64>(f.nodeid) < id; });
        return current != fingerprint_of.end() && at != held.end() && static_cast<u64>(at->nodeid) == nodeid && at->hash == current->second;
    };
    const auto covered = [&](u64 nodeid) { return lit_by(bake_from, nodeid) || lit_by(stock, nodeid); };
    for (const model::Actor& actor : doc.actors) {
        const std::optional<u64> mesh = importers::static_model_of(actor);
        if (mesh && imported.contains(*mesh) && !covered(static_cast<u64>(actor.nodeid))) unbaked.push_back(actor.id);
    }
    std::sort(unbaked.begin(), unbaked.end());
    return unbaked;
}

static constexpr const char* kUnlitSuffix = "_unbaked";

bool ships_unlit(const model::Actor& actor) {
    const CsNameHash movable_system = codecs::system_of_type("CInstanceModelCRWin10");
    return actor.name.find(kUnlitSuffix) != std::string::npos &&
           std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) { return c.system == movable_system; });
}

Result<u32> ship_unbaked_imports_as_movables(model::Document& doc, std::span<const ActorId> unbaked,
                                             std::string_view map_name) {
    if (unbaked.empty()) return Result<u32>(0u);
    const CsNameHash static_system = codecs::static_instance_system();
    const CsNameHash movable_system = codecs::system_of_type("CInstanceModelCRWin10");
    const std::unordered_set<u32> converting = [&] {
        std::unordered_set<u32> ids;
        for (ActorId id : unbaked) ids.insert(static_cast<u32>(id));
        return ids;
    }();

    // A mesh some static keeps drawing gets a copy for the movables.
    std::unordered_set<u64> kept_static;
    bool static_left = false;
    for (const model::Actor& actor : doc.actors) {
        if (converting.contains(static_cast<u32>(actor.id))) continue;
        if (const std::optional<u64> mesh = importers::static_model_of(actor)) kept_static.insert(*mesh);
        for (const model::ComponentInstance& comp : actor.components) static_left = static_left || comp.system == static_system;
    }
    if (!static_left) {
        return refused({{Severity::Blocking, std::string(kNoStaticLeft),
                         "Every static object in this map is an unbaked import. The game cannot load a map with no "
                         "static object, so these imports cannot play as movables: bake lighting first.",
                         std::string(map_name), {}}});
    }
    std::unordered_map<u64, u64> movable_mesh_of;
    ResourceId next_id{};
    for (const model::Resource& r : doc.resources) next_id = std::max(next_id, static_cast<ResourceId>(static_cast<u32>(r.id) + 1));
    const auto movable_mesh = [&](u64 mesh) -> u64 {
        if (!kept_static.contains(mesh)) return mesh;
        if (const auto done = movable_mesh_of.find(mesh); done != movable_mesh_of.end()) return done->second;
        char tag[40];
        std::snprintf(tag, sizeof tag, "unbaked_movable/%016llx", static_cast<unsigned long long>(mesh));
        const u64 copy_name = static_cast<u64>(rad_hash(tag));
        const model::Resource* source = nullptr;
        for (const model::Resource& r : doc.resources) {
            if (static_cast<u64>(r.name) == mesh && r.kind == model::ResourceKind::Mesh) source = &r;
        }
        if (source == nullptr) return copy_name;
        model::Resource copy = *source;
        copy.id = next_id;
        copy.name = static_cast<ResourceNameHash>(copy_name);
        next_id = static_cast<ResourceId>(static_cast<u32>(next_id) + 1);
        // The static keeps drawing the mesh's materials with the static shaderset row; the movable draws with the
        // movable row, whose constants differ in layout, so one material file cannot serve both (ASM.MAT.ROWS).
        std::unordered_map<u32, ResourceId> material_copy_of;
        std::vector<model::Resource> material_copies;
        if (auto* body = std::get_if<model::MeshBody>(&copy.body)) {
            for (model::MeshSubmesh& sm : body->submeshes) {
                const auto done = material_copy_of.find(static_cast<u32>(sm.material));
                if (done != material_copy_of.end()) {
                    sm.material = done->second;
                    continue;
                }
                const model::Resource* material = model::find_resource(doc, sm.material);
                if (material == nullptr || material->kind != model::ResourceKind::Material) continue;
                model::Resource material_copy = *material;
                material_copy.id = next_id;
                next_id = static_cast<ResourceId>(static_cast<u32>(next_id) + 1);
                std::snprintf(tag, sizeof tag, "unbaked_movable/%016llx", static_cast<unsigned long long>(material->name));
                material_copy.name = static_cast<ResourceNameHash>(rad_hash(tag));
                material_copy_of.emplace(static_cast<u32>(sm.material), material_copy.id);
                sm.material = material_copy.id;
                material_copies.push_back(std::move(material_copy));
            }
        }
        doc.resources.push_back(std::move(copy));
        for (model::Resource& m : material_copies) doc.resources.push_back(std::move(m));
        movable_mesh_of.emplace(mesh, copy_name);
        return copy_name;
    };

    struct Conversion {
        ActorId                  source;
        persist::ActorTemplate   tmpl;
        Trs                      at;
    };
    std::vector<Conversion> conversions;
    for (ActorId id : unbaked) {
        const model::Actor* actor = model::find_actor(doc, id);
        const std::optional<u64> mesh = actor != nullptr ? importers::static_model_of(*actor) : std::nullopt;
        if (!mesh) continue;
        const model::ComponentInstance* drawn = nullptr;
        for (const model::ComponentInstance& comp : actor->components) {
            if (comp.system == static_system) drawn = &comp;
        }
        if (drawn == nullptr) continue;
        Result<std::vector<model::ComponentInstance>> rows =
            importers::mesh::movable_mesh_components(static_cast<ResourceNameHash>(movable_mesh(*mesh)));
        if (!rows.has_value()) return refused({rows.diagnostics().begin(), rows.diagnostics().end()});
        for (model::ComponentInstance& comp : rows.value()) {
            if (comp.system != movable_system) continue;
            codecs::set_imported_collision(comp, {});
            for (const auto& [field, value] : drawn->fields) {
                if (is_collision_field(field)) put_field(comp, field, value);
            }
        }
        persist::ActorTemplate tmpl;
        const std::string shown = persistence::shown_actor_name(actor->name);
        const std::size_t slash = shown.rfind('/');
        tmpl.name = (slash == std::string::npos ? shown : shown.substr(slash + 1)) + kUnlitSuffix;
        tmpl.components = std::move(rows.value());
        conversions.push_back({id, std::move(tmpl), actor->transform});
    }

    model::CommandStack stack(doc);
    for (const Conversion& c : conversions) {
        Result<persist::AuthoredCommand> added = persist::author_add(doc, c.tmpl, c.at, map_name);
        if (!added.has_value()) return refused({added.diagnostics().begin(), added.diagnostics().end()});
        stack.apply(std::move(added.value().command));
    }
    std::vector<ActorId> sources;
    for (const Conversion& c : conversions) sources.push_back(c.source);
    Result<persist::AuthoredCommand> removed = persist::author_delete(doc, sources);
    if (!removed.has_value()) return refused({removed.diagnostics().begin(), removed.diagnostics().end()});
    stack.apply(std::move(removed.value().command));
    std::vector<Diagnostic> blocking;
    for (const Diagnostic& d : stack.diagnostics()) {
        if (d.severity == Severity::Blocking) blocking.push_back(d);
    }
    if (!blocking.empty()) return refused(std::move(blocking));
    return Result<u32>(static_cast<u32>(conversions.size()));
}

namespace {
bool g_ignore_movable_light = false;
}  // namespace

void set_ignore_movable_light_fault(bool ignore) { g_ignore_movable_light = ignore; }

bool movables_have_volume_light(const model::Document& doc, const bakes::LightingArtifacts* bound_bake) {
    if (g_ignore_movable_light || !codecs::stock_world_removed(doc)) return true;
    return bound_bake != nullptr && bound_bake->quality >= bakes::BakeQuality::Final && !bound_bake->irradiance_block.empty();
}

std::vector<ActorId> unlit_movers(const model::Document& doc, const bakes::LightingArtifacts* bound_bake) {
    std::vector<ActorId> movers;
    if (bound_bake == nullptr || !bound_bake->irradiance_block.empty() || !codecs::stock_world_removed(doc)) return movers;
    for (const model::Actor& actor : doc.actors)
        if (imported_movable_model(doc, actor)) movers.push_back(actor.id);
    return movers;
}

std::string unlit_movers_text(const model::Document& doc, std::span<const ActorId> movers) {
    constexpr std::size_t kNamed = 3;
    const std::size_t named = std::min(movers.size(), kNamed);
    std::string text;
    for (std::size_t i = 0; i < named; ++i) {
        const model::Actor* mover = model::find_actor(doc, movers[i]);
        if (i != 0) text += i + 1 == movers.size() ? " and " : ", ";
        text += mover != nullptr ? shown_object_name(*mover) : "a moving object";
    }
    if (movers.size() > named) text += " and " + std::to_string(movers.size() - named) + " more";
    return text + " will be black in the game: the finished lighting has no light for objects that move.";
}

std::optional<std::string> unbaked_in_game_note(const bakes::LightingArtifacts* lighting, u64 nodeid) {
    if (lighting == nullptr) return std::nullopt;
    char subject[24];
    std::snprintf(subject, sizeof subject, "0x%016llX", static_cast<unsigned long long>(nodeid));
    for (const Diagnostic& d : lighting->report.warnings) {
        if (d.code == bakes::kUnbakedInGameCode && d.subject == subject) return "Won't show baked lighting in game because " + d.message + ".";
    }
    return std::nullopt;
}

}  // namespace echo::ui
