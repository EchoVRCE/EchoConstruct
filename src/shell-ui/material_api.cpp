#include <ui/material_api.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/planted_text.hpp>
#include <ui/material_capability.hpp>
#include <ui/material_recipe.hpp>
#include <ui/finding_text.hpp>
#include <ui/stock_copy.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/object_names.hpp>
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/minted_name.hpp>

#include "material_refusals.hpp"
#include "material_sidecar.hpp"

#include <echo/bakes/bake_types.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/material_params.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/model_rest.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/resource_refs.hpp>
#include <echo/codecs/texture_resource.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/importers/mesh/lightmap_uv.hpp>
#include <echo/importers/model_import.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/texture_tint.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/project.hpp>
#include <echo/renderer/shader_programs.hpp>

#include <algorithm>
#include <bit>
#include <map>
#include <ranges>
#include <set>
#include <tuple>
#include <cctype>
#include <charconv>
#include <iterator>
#include <ostream>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

namespace echo::ui {

struct MaterialApiAccess {
    static ImportSources& import_records(EditorController& c) { return c.import_sources_; }
    static const std::string& corpus_stamp(const EditorController& c) {
        c.check_material_cache();
        return c.material_cache_level_;
    }
    static bool fetch_texture(const EditorController& c, u64 key, render::TextureBlobs& out) {
        c.check_material_cache();
        return c.corpus_textures().fetch(Symbol64{key}, out);
    }
    static std::shared_ptr<const std::vector<u8>> stock_material(const EditorController& c, u64 key) {
        c.check_material_cache();
        return c.stock_material(key);
    }
    static std::optional<codecs::ShadersetRowKey> material_row(const EditorController& c, u64 key) {
        c.check_material_cache();
        return c.material_row(key);
    }
    static std::vector<codecs::ShaderInputInfo> row_inputs(const EditorController& c, const codecs::ShadersetRowKey& row) {
        codecs::ColourUse use{};
        return c.row_inputs(row, use);
    }
    static std::size_t material_users(const EditorController& c, u64 key) { return c.material_users(key); }
    static std::unordered_map<u64, std::size_t> all_material_users(const EditorController& c) { return c.all_material_users(codecs::RestModels(c.document())); }
    static const void* resource_catalog(const EditorController& c) { return c.resource_catalog_.get(); }
    static Status apply(EditorController& c, Result<persist::AuthoredCommand> command, const std::string& label) {
        return c.apply_grouped(std::move(command), c.material_edit_key_, label, "custom material");
    }
    static Status stock_draw_refusal(EditorController& c, u64 material) { return c.stock_draw_refusal(material); }
    static Status repoint_stock_draws(EditorController& c, u64 from, u64 to, const std::string& label) {
        return c.repoint_stock_draws(from, to, c.material_edit_key_, label);
    }
    static Status write_edit(EditorController& c, u64 key, model::MaterialEditBody next, const std::string& label) {
        return c.write_material_edit(key, std::move(next), c.material_edit_key_, label);
    }
    static Status write_body(EditorController& c, const EditableMaterial& editable, model::MaterialBody next, const std::string& label);
    static bool texture_bound_elsewhere(const EditorController& c, ResourceId texture, ResourceId except) {
        return c.texture_bound_elsewhere(texture, except);
    }
    static std::vector<EditorController::PropMaterialSlot> import_slots(const EditorController& c, u64 mesh, bool movable) {
        return c.import_material_slots(mesh, movable);
    }
    static Status swap_import(EditorController& c, u64 mesh, bool movable, u32 slot, u64 material, std::optional<u32> submesh) {
        return c.swap_import_material(mesh, movable, slot, material, submesh);
    }
    template <class Id>
    static std::optional<std::pair<u64, bool>> drawn_import_of(const EditorController& c, Id id) {
        return c.drawn_import_of(id);
    }
    static CommandId& edit_key(EditorController& c) { return c.material_edit_key_; }
};

namespace detail {
bool g_edit_only_lookup = false;   // test mutant: resolve stock edits only, as before imported materials were listed
bool g_mutant_no_game_files_refuse_all = false;   // must-fail (no-game-files-refuse-all): audit R5-1's refusal of every edit
bool g_mutant_no_game_files_stock_key  = false;   // must-fail (no-game-files-stock-key): the game's key is edited as it is
bool g_mutant_game_copy_as_imported    = false;   // must-fail (game-copy-as-imported): a converted game material fits as an imported model's
bool g_mutant_game_copy_arm_dropped    = false;   // must-fail (game-copy-arm-dropped): the copy rule's copy fits as an imported model's
bool g_copy_mutant_no_write            = false;   // must-fail (copy-no-write): the write takes the own copy, then skips the edit
extern bool g_mutant_census_drops_movables;   // controller_materials.cpp
bool g_mutant_game_material_static_draws = false;   // must-fail (game-material-static-draws): game_material_of counts static draws only
bool g_mutant_undrawn_is_game          = false;   // must-fail (undrawn-is-game): a copy nothing draws fits as the game material
bool g_mutant_draw_key_keeps_edits     = false;   // must-fail (draw-key-keeps-edits): a published edit keeps the old draw answers
bool g_mutant_both_sides_unrecorded    = false;   // must-fail (unrecorded): Both sides reads back faces from import records only, as before the mesh kept them
bool g_mutant_both_sides_blank_name    = false;   // must-fail (blank-name): Both sides' reason quotes the material's own label alone, '' when it has none
}

namespace detail {
extern bool g_copy_mutant_in_place;   // stock_copy.cpp
extern bool g_copy_mutant_rekey;      // stock_copy.cpp
extern bool g_copy_mutant_refuse_late;   // stock_copy.cpp
// stock_copy.cpp: appends the derived_from mark the copy (copy_kind, copy) of (source_kind, source) carries, if any.
Status copy_mark(const EditorController&, model::ResourceKind source_kind, u64 source, model::ResourceKind copy_kind, u64 copy,
                 std::vector<model::DerivedMark>& marks);
// controller_materials.cpp: `edit` on the game material's current version when each setting it changes is still
// there (MAT.STALE_BASE otherwise), and the notice that says it was carried over.
Result<model::MaterialEditBody> carried_edit(const EditorController&, const model::MaterialEditBody& edit, u64 stock,
                                             const std::vector<u8>& now_bytes, const model::Sha256& now_sha);
Diagnostic carried_notice(const EditorController&, u64 stock);
}  // namespace detail

namespace {

using Access = MaterialApiAccess;

Status refused(std::string code, std::string message) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return s;
}

template <class T>
Status status_of(const Result<T>& r) {
    return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end()));
}

// Journals the mark a first edit of a game asset owes. It goes first and takes the edit's label, which the History
// step then shows; it joins the open material key or batch. The Status carries the notice.
Status journal_game_mark(EditorController& c, const model::DerivedMark& mark, const std::string& label) {
    Status marked = Access::apply(c, Result<persist::AuthoredCommand>(persist::author_derived_marks(c.document(), std::span(&mark, 1), label)), label);
    if (marked.ok()) marked.add(game_edit_notice(c, mark));
    return marked;
}

// A converted material still under the key of the game material it was converted from.
bool converted_under_game_key(const model::Resource& r) {
    const auto* body = std::get_if<model::MaterialBody>(&r.body);
    return body != nullptr && body->converted_from && static_cast<u64>(*body->converted_from) == static_cast<u64>(r.name);
}

Diagnostic own_copy_needs_game_files(const EditorController& c, u64 name) {
    std::string who(c.session().names().lookup(name));
    who = who.empty() ? std::string("This material") : "'" + who + "'";
    return {Severity::Blocking, "MAT.CONVERTED.NO_GAME_FILES",
            who + " is one of the game's materials. Its first edit makes the map's own copy, and that copy is made from the "
            "game's files, which are not set up yet. Set them up first (Settings > Game), then edit it.", {}, {}};
}

// ER-15: the copy that moves a converted material off the game's key; nullopt when the key is the map's own already.
// With no game files read there is nothing to copy from: only a material the map itself shows under the game's key
// needs the copy, so only its edit is refused, and nothing is ever written under that key.
Result<std::optional<model::DuplicatePlan>> own_copy_plan(const EditorController& c, const model::Resource& material) {
    using Out = Result<std::optional<model::DuplicatePlan>>;
    const u64 name = static_cast<u64>(material.name);
    const Result<std::optional<model::DerivedMark>> mark = stock_source_mark(c, model::ResourceKind::Material, name);
    if (!mark.has_value()) {
        const std::span<const Diagnostic> why = mark.diagnostics();
        const bool no_game_files = !why.empty() && why.front().code == "DUP.NO_CORPUS" && !detail::g_mutant_no_game_files_refuse_all;
        if (!no_game_files) return Out(std::vector<Diagnostic>(why.begin(), why.end()));
        if (!converted_under_game_key(material) || detail::g_mutant_no_game_files_stock_key) return Out(std::optional<model::DuplicatePlan>{});
        return Out(std::vector<Diagnostic>{own_copy_needs_game_files(c, name)});
    }
    if (!mark.value()) return Out(std::optional<model::DuplicatePlan>{});
    Result<model::DuplicatePlan> plan = duplicate_plan(c, model::ResourceKind::Material, name);
    if (!plan.has_value()) return Out(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    return Out(std::optional<model::DuplicatePlan>(std::move(plan.value())));
}

struct AnyField {
    template <class T> operator T&() const&&;
};
template <class T, class... Fields> consteval std::size_t field_count() {
    if constexpr (requires { T{Fields{}..., AnyField{}}; }) return field_count<T, Fields..., AnyField>();
    else return sizeof...(Fields);
}
// A field same_body doesn't compare would make an edit of only that field read as a no-op (FWR-169 C6).
static_assert(field_count<model::MaterialBody>() == 14, "MaterialBody changed: compare the new field in same_body");

bool same_body(const model::MaterialBody& a, const model::MaterialBody& b) {
    const auto same_colour = [](const Vec4& x, const Vec4& y) { return x.x == y.x && x.y == y.y && x.z == y.z && x.w == y.w; };
    const auto same_binding = [](const model::TextureBinding& x, const model::TextureBinding& y) {
        return x.input_name == y.input_name && x.texture == y.texture;
    };
    return a.blendmode == b.blendmode && a.mattype == b.mattype && a.flags == b.flags && same_colour(a.bakecolor, b.bakecolor) &&
           a.shaderset == b.shaderset && std::ranges::equal(a.bindings, b.bindings, same_binding) && a.scalar_params == b.scalar_params &&
           a.params == b.params && a.converted_from == b.converted_from && a.converted_from_sha == b.converted_from_sha &&
           a.stock_textures == b.stock_textures && a.label == b.label && a.user_edited == b.user_edited && a.look == b.look;
}

// Takes back what a failed step added on top of `depth` groups, `held` commands in its top group, with no redo entry:
// a key that joined an open entry leaves it as it was, and an entry of its own goes whole (FWR-167 N2).
void drop_back_to(EditorController& c, std::size_t depth, std::size_t held) {
    const std::size_t base = depth > 0 ? depth - 1 : 0;
    while (c.session().commands().commands_above(base) > held && c.session().drop_last_command(base)) {}
}

}  // namespace

// ER-15 for every route that edits a converted material: under the game's key the edit would publish over the game's
// own material everywhere, so the first edit moves it to the map's own name. The caller holds the undo step open.
Result<ResourceId> make_own_copy(EditorController& c, ResourceId material, const std::string& label) {
    using Out = Result<ResourceId>;
    const model::Resource* r = model::find_resource(c.document(), material);
    if (r == nullptr || !std::holds_alternative<model::MaterialBody>(r->body) || g_mutant_converted_stock_key) return Out(material);
    Result<std::optional<model::DuplicatePlan>> plan = own_copy_plan(c, *r);
    if (!plan.has_value()) return Out(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    std::optional<model::DuplicatePlan>& copy = plan.value();
    if (!copy || copy->renames.empty()) return Out(copy && copy->reused ? *copy->reused : material);
    if (copy->reused) return Out(*copy->reused);
    if (detail::g_copy_mutant_in_place) copy->renames.front().mark.stock_sha256 = {};
    const u64 game_key = static_cast<u64>(r->name);
    const u64 copy_name = static_cast<u64>(copy->renames.front().name);
    // FWR-173: the physics/scripted refusal runs once per edit, here before anything is written (the refuse-late
    // mutant moves it after the copy).
    const bool refused_first = !detail::g_copy_mutant_rekey && !detail::g_copy_mutant_refuse_late;
    if (refused_first) {
        if (const Status blocked = Access::stock_draw_refusal(c, game_key); !blocked.ok())
            return Out(std::vector<Diagnostic>(blocked.diagnostics().begin(), blocked.diagnostics().end()));
    }
    const auto&       history = c.session().commands();
    const std::size_t depth = history.undo_depth();
    const std::size_t held = history.commands_above(depth > 0 ? depth - 1 : 0);
    const Status copied = Access::apply(c, persist::author_duplicate_asset(c.document(), *copy, label), label);
    if (!copied.ok()) {
        drop_back_to(c, depth, held);
        return Out(std::vector<Diagnostic>(copied.diagnostics().begin(), copied.diagnostics().end()));
    }
    // The game's models draw the material by the game's key, so the edit is seen only once they draw the copy.
    if (!detail::g_copy_mutant_rekey) {
        Status drawn = refused_first ? Status{} : Access::stock_draw_refusal(c, game_key);
        if (drawn.ok()) drawn = Access::repoint_stock_draws(c, game_key, copy_name, label);
        if (!drawn.ok()) {
            if (!detail::g_copy_mutant_refuse_late) drop_back_to(c, depth, held);
            return Out(std::vector<Diagnostic>(drawn.diagnostics().begin(), drawn.diagnostics().end()));
        }
    }
    for (const model::Resource& own : c.document().resources) {
        if (own.kind == model::ResourceKind::Material && static_cast<u64>(own.name) == copy_name) return Out(own.id);
    }
    drop_back_to(c, depth, held);
    return Out(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, "MAT.CONVERTED.COPY",
                                                  "The map's own copy of this material is missing after the copy, so it was not changed.", {}, {}}});
}

std::optional<u64> own_copy_key(const EditorController& c, ResourceId material) {
    const model::Resource* r = model::find_resource(c.document(), material);
    if (r == nullptr || !std::holds_alternative<model::MaterialBody>(r->body)) return std::nullopt;
    const Result<std::optional<model::DuplicatePlan>> plan = own_copy_plan(c, *r);
    if (!plan.has_value() || !plan.value() || plan.value()->reused || plan.value()->renames.empty()) return std::nullopt;
    return static_cast<u64>(plan.value()->renames.front().name);
}

Result<EditableMaterial> take_editable(EditorController& c, ResourceId id, const std::string& label) {
    using Out = Result<EditableMaterial>;
    const model::Resource* r = model::find_resource(c.document(), id);
    if (r != nullptr && std::holds_alternative<model::MaterialBody>(r->body) && !g_mutant_converted_stock_key) {
        // FWR-167 B2: the copy is the first write's (write_target), so an edit that changes nothing makes none.
        const Result<std::optional<model::DuplicatePlan>> plan = own_copy_plan(c, *r);
        if (!plan.has_value()) return Out(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
        if (const std::optional<model::DuplicatePlan>& copy = plan.value()) {
            if (copy->reused) return Out(EditableMaterial(*copy->reused, {}));
            if (!copy->renames.empty()) return Out(EditableMaterial(id, {}, static_cast<u64>(copy->renames.front().name), label));
        }
    }
    const Result<std::optional<model::DerivedMark>> mark = game_edit_mark(c, id);
    if (!mark.has_value()) return Out(std::vector<Diagnostic>(mark.diagnostics().begin(), mark.diagnostics().end()));
    if (!mark.value()) return Out(EditableMaterial(id, {}));
    Status marked = journal_game_mark(c, *mark.value(), label);
    if (!marked.ok()) return Out(std::vector<Diagnostic>(marked.diagnostics().begin(), marked.diagnostics().end()));
    return Out(EditableMaterial(id, std::move(marked)));
}

ResourceId current_target(const EditorController& c, const EditableMaterial& editable) {
    if (editable.copy_owed_ == 0) return editable.id_;
    for (const model::Resource& r : c.document().resources) {
        if (r.kind != model::ResourceKind::Material || static_cast<u64>(r.name) != editable.copy_owed_) continue;
        editable.id_ = r.id;
        editable.copy_owed_ = 0;
        break;
    }
    return editable.id_;
}

Result<ResourceId> write_target(EditorController& c, const EditableMaterial& editable) {
    const ResourceId now = current_target(c, editable);
    if (editable.copy_owed_ == 0) return Result<ResourceId>(now);
    const Result<ResourceId> own = make_own_copy(c, now, editable.label_);
    if (own.has_value()) {
        editable.id_ = own.value();
        editable.copy_owed_ = 0;
    }
    return own;
}

Status MaterialApiAccess::write_body(EditorController& c, const EditableMaterial& editable, model::MaterialBody next, const std::string& label) {
    const ResourceId       before = current_target(c, editable);
    const model::Resource* now = model::find_resource(c.document(), before);
    const auto* body = now != nullptr ? std::get_if<model::MaterialBody>(&now->body) : nullptr;
    if (body != nullptr && same_body(*body, next)) return {};
    const Result<ResourceId> target = write_target(c, editable);
    if (!target.has_value()) return status_of(target);
    if (detail::g_copy_mutant_no_write && target.value() != before) return {};
    persist::ResourceChange change{target.value(), model::ModelFragment{std::move(next)}};
    return c.apply_grouped(persist::author_resource_set(c.document(), std::span(&change, 1), label), c.material_edit_key_, label, "material edit");
}

Status write_material_body(EditorController& c, const EditableMaterial& editable, model::MaterialBody next, const std::string& label) {
    return Access::write_body(c, editable, std::move(next), label);
}

namespace {

using DrawRows = std::vector<std::pair<u64, u32>>;

// FWR-173: what the draw answers below are read from, in O(1). A published edit, undo or redo bumps the edit
// revision; a level switch or reload is a new document generation and a new stack. A write inside an open undo step
// (a held publish, a dropped command) changes the stack's depths or the top step's command count, and the table's
// generation token follows its bytes exactly.
struct DrawKey {
    const model::Document* doc{};
    const void*            catalog{};   // a material only other levels draw takes its row from it
    u64                    stack{}, document{}, edit{}, scene{}, table{};
    std::size_t            actors{}, resources{}, undo{}, redo{}, top{};
    MaterialApiMutant      mutant{};
    bool operator==(const DrawKey&) const = default;
};

DrawKey draw_state(const EditorController& c) {
    static const auto table_name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(codecs::static_instance_emitter().type_name)));
    const model::CommandStack& stack = c.session().commands();
    const std::size_t undo = stack.undo_depth();
    if (detail::g_mutant_draw_key_keeps_edits) return {&c.document(), Access::resource_catalog(c), stack.serial(), c.document_generation()};
    return {&c.document(), Access::resource_catalog(c), stack.serial(), c.document_generation(), c.edit_revision(), c.scene_revision(),
            stack.resource_generation({model::ResourceKind::Opaque, table_name}), c.document().actors.size(),
            c.document().resources.size(), undo, stack.redo_depth(), stack.commands_above(undo > 0 ? undo - 1 : 0),
            material_api_mutant()};
}

// FWR-170 C3: the rows materials are drawn with, kept until the document's draw state changes.
struct DrawLookup {
    std::optional<DrawKey>                                          key;
    std::string                                                     corpus;        // Access::corpus_stamp
    std::unordered_map<u64, DrawRows>                               static_rows;   // by material ResourceId
    std::unordered_map<u64, bool>                                   game_drawn;    // by material key
    std::unordered_map<u64, std::optional<codecs::ShadersetRowKey>> game_rows;     // by game material key
    std::optional<std::unordered_map<u64, std::size_t>>             materials;     // Material resources by key, first in document order
};

DrawLookup& draw_lookup(const EditorController& c) {
    thread_local DrawLookup lookup;
    const DrawKey key = draw_state(c);
    const std::string& corpus = Access::corpus_stamp(c);
    if (lookup.key != key || lookup.corpus != corpus) {
        lookup = DrawLookup{};
        lookup.key = key;
        lookup.corpus = corpus;
    }
    return lookup;
}

const DrawRows& static_rows_of(const EditorController& c, DrawLookup& lookup, ResourceId material) {
    const auto [at, fresh] = lookup.static_rows.try_emplace(static_cast<u64>(material));
    if (fresh) at->second = codecs::document_material_rows(c.document(), material);
    return at->second;
}

// A game model's props draw `material` through a model copy that remaps one of the model's materials to it
// (repoint_stock_draws): the props place the copy, while the static-instance table still names the game's model.
bool drawn_by_game_models(const EditorController& c, DrawLookup& lookup, u64 material) {
    const auto [at, fresh] = lookup.game_drawn.try_emplace(material, false);
    if (!fresh) return at->second;
    std::unordered_set<u64> copies;
    for (const model::Resource& r : c.document().resources) {
        const auto* edit = std::get_if<model::ModelEditBody>(&r.body);
        if (edit != nullptr && std::ranges::any_of(edit->materials, [&](const auto& m) { return static_cast<u64>(m.second) == material; }))
            copies.insert(static_cast<u64>(r.name));
    }
    if (copies.empty()) return false;
    // FWR-185: a movable placing the copy draws it too, with its own model file's row.
    for (const model::Actor& a : c.document().actors) {
        for (const importers::DrawnModel& drawn : importers::drawn_models(a)) {
            const bool counted = drawn.path == importers::DrawPath::StaticInstance ||
                                 (drawn.path == importers::DrawPath::InstanceModel && !detail::g_mutant_census_drops_movables &&
                                  !detail::g_mutant_game_material_static_draws);
            if (counted && copies.contains(drawn.asset)) return at->second = true;
        }
    }
    return false;
}

struct GameJudgement {
    std::optional<u64> game;
    bool               undrawn_copy = false;
};

const model::Resource* material_by_key(const EditorController& c, u64 material) {
    if (!c.session().is_open()) return nullptr;   // the closed document holds nothing, and no stack
    DrawLookup& lookup = draw_lookup(c);
    const std::vector<model::Resource>& resources = c.document().resources;
    if (!lookup.materials) {
        lookup.materials.emplace();
        for (std::size_t i = 0; i < resources.size(); ++i)
            if (resources[i].kind == model::ResourceKind::Material) lookup.materials->try_emplace(static_cast<u64>(resources[i].name), i);
    }
    const auto at = lookup.materials->find(material);
    return at != lookup.materials->end() ? &resources[at->second] : nullptr;
}

const std::optional<codecs::ShadersetRowKey>& game_row_of(const EditorController& c, DrawLookup& lookup, u64 game) {
    const auto [at, fresh] = lookup.game_rows.try_emplace(game);
    if (fresh) at->second = Access::material_row(c, game);
    return at->second;
}

GameJudgement judge_game_material(const EditorController& c, u64 material) {
    const model::Resource* r = material_by_key(c, material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    if (detail::g_mutant_game_copy_as_imported || body == nullptr || !body->converted_from) return {};
    const u64 game = static_cast<u64>(*body->converted_from);
    if (game == material) return {game};
    if (detail::g_mutant_game_copy_arm_dropped) return {};
    const model::DerivedMark* mark = model::find_derived_mark(c.document(), model::ResourceKind::Material, r->name);
    if (mark == nullptr || static_cast<u64>(mark->stock_name) != game) return {};
    // FWR-170: the game's own models draw only the copy rule's copy, through their model copies. An import's slot
    // draws the copy on the game's row it took (or the lit row "Use a lit shader" moved it to), and a slot-approx
    // body on the import's own row. Neither body says which it is, so a material nothing draws is not a game material.
    DrawLookup&     lookup = draw_lookup(c);
    const DrawRows& rows = static_rows_of(c, lookup, r->id);
    if (rows.empty()) {
        if (drawn_by_game_models(c, lookup, material) || detail::g_mutant_undrawn_is_game) return {game};
        return {std::nullopt, true};
    }
    const std::optional<codecs::ShadersetRowKey>& stock_row = game_row_of(c, lookup, game);
    const codecs::MaterialFamily* family = stock_row ? codecs::material_family(stock_row->shaderset, stock_row->element) : nullptr;
    const bool on_game_rows = std::ranges::all_of(rows, [&](const std::pair<u64, u32>& row) {
        return stock_row && (row == std::pair{stock_row->shaderset, stock_row->element}
                             || (family != nullptr && codecs::material_family(row.first, row.second) == family));
    });
    if (on_game_rows) return {game};
    const bool game_family_rows = std::ranges::all_of(rows, [](const std::pair<u64, u32>& row) { return codecs::material_family(row.first, row.second) != nullptr; });
    if (game_family_rows && drawn_by_game_models(c, lookup, material)) return {game};
    return {};
}

}  // namespace

std::optional<u64> game_material_of(const EditorController& c, u64 material) { return judge_game_material(c, material).game; }

bool undrawn_game_copy(const EditorController& c, u64 material) { return judge_game_material(c, material).undrawn_copy; }

std::string undrawn_copy_refusal(const EditorController& c, u64 material) {
    const model::Resource* r = material_by_key(c, material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    const std::string game = body != nullptr && body->converted_from ? c.material_display_name(static_cast<u64>(*body->converted_from)) : "the game material";
    const std::string name = body != nullptr && body->label && !body->label->empty() ? *body->label : "This material";
    return name + " was converted from " + game + ", but no game prop draws it any more, so its shader can't be checked "
           "for this part. Pick " + game + " instead: it is converted for this part.";
}

std::string own_model_refusal(const EditorController& c, u64 material) {
    if (undrawn_game_copy(c, material)) return undrawn_copy_refusal(c, material);
    const model::Resource* r = material_by_key(c, material);
    const auto* body = r != nullptr ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    const std::string name = "'" + (body != nullptr && body->label && !body->label->empty() ? *body->label : c.material_display_name(material)) + "'";
    // The model whose import record lists the material, else the recorded model one of whose parts draws it.
    const auto owner = [&]() -> const ImportSource* {
        if (r == nullptr) return nullptr;
        const auto listed = std::ranges::find_if(c.import_sources(), [&](const ImportSource& s) {
            return std::ranges::any_of(s.materials, [&](const auto& m) { return m.first == material; });
        });
        if (listed != c.import_sources().end()) return &*listed;
        for (const model::Resource& mesh : c.document().resources) {
            const auto* parts = std::get_if<model::MeshBody>(&mesh.body);
            if (parts == nullptr || std::ranges::none_of(parts->submeshes, [&](const model::MeshSubmesh& s) { return s.material == r->id; })) continue;
            const auto placed = std::ranges::find_if(c.import_sources(), [&](const ImportSource& s) {
                return std::ranges::find(s.meshes, static_cast<u64>(mesh.name)) != s.meshes.end();
            });
            if (placed != c.import_sources().end()) return &*placed;
        }
        return nullptr;
    }();
    const std::string model = owner != nullptr ? "the imported model '" + owner->name + "'" : std::string("an imported model");
    return name + " belongs to " + model + " and can't go on another object. Pick one of the game's materials, or drag a picture onto the object.";
}

Status write_material_route(EditorController& c, ResourceId material, model::MaterialBody next, const std::string& label) {
    return mated::with_material_key(c, {}, [&]() -> Status {
        const std::size_t depth = c.session().commands().undo_depth();
        const Result<EditableMaterial> own = take_editable(c, material, label);
        if (!own.has_value()) return Status(std::vector<Diagnostic>(own.diagnostics().begin(), own.diagnostics().end()));
        Status written = write_material_body(c, own.value(), std::move(next), label);
        if (!written.ok()) {
            if (c.session().commands().undo_depth() != depth) c.undo();
            return written;
        }
        for (const Diagnostic& d : own.value().notice().diagnostics()) written.add(d);
        return written;
    });
}

namespace {

// An edit of a material the map holds. The first one of a game asset journals its mark and the edit as one undo
// step: inside an open drag that is the drag's step, otherwise a step of its own that is rolled back when the edit
// is refused or writes nothing. A landed edit carries the notice.
template <class Edit>
Status on_editable(EditorController& c, ResourceId id, const char* label, Edit&& edit) {
    const Result<std::optional<model::DerivedMark>> mark = game_edit_mark(c, id);
    if (!mark.has_value()) return Status(std::vector<Diagnostic>(mark.diagnostics().begin(), mark.diagnostics().end()));
    if (!mark.value()) {
        const Result<EditableMaterial> own = take_editable(c, id, label);
        return own.has_value() ? edit(own.value()) : status_of(own);
    }
    const bool in_drag = c.material_edit_open();
    return mated::with_material_key(c, {}, [&]() -> Status {
        const auto&                   history = c.session().commands();
        const std::size_t             depth = history.undo_depth();
        std::optional<MaterialAction> step;
        if (!in_drag) step.emplace(c, label);
        const Result<EditableMaterial> own = take_editable(c, id, label);
        if (!own.has_value()) return status_of(own);
        Status     done = edit(own.value());
        const bool only_mark = history.undo_depth() == depth + 1 && history.commands_above(depth) == 1;
        if (!done.ok() || only_mark) {
            if (in_drag && only_mark) c.undo();
            return done;
        }
        if (step) step->commit();
        for (const Diagnostic& d : own.value().notice().diagnostics()) done.add(d);
        return done;
    });
}

template <class T>
Result<T> failed(const Status& s) {
    std::vector<Diagnostic> diags;
    for (const Diagnostic& d : s.diagnostics()) diags.push_back(d);
    return Result<T>(std::move(diags));
}

const model::Resource* named(const model::Document& doc, model::ResourceKind kind, u64 name) {
    for (const model::Resource& r : doc.resources)
        if (r.kind == kind && static_cast<u64>(r.name) == name) return &r;
    return nullptr;
}

struct Custom {
    const model::Resource*         resource{};
    const model::MaterialEditBody* body{};
    u64 key() const { return static_cast<u64>(resource->name); }
    u64 base() const { return static_cast<u64>(body->base); }
};

std::optional<Custom> find_custom(const EditorController& c, ResourceId id) {
    if (!c.session().is_open()) return std::nullopt;
    const model::Resource* r = model::find_resource(c.document(), id);
    const auto* body = r != nullptr && r->kind == model::ResourceKind::MaterialEdit ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
    if (body == nullptr || !body->label) return std::nullopt;
    return Custom{r, body};
}

Status no_custom() { return refused("MAT.CUSTOM.UNKNOWN", "That is not one of this project's custom materials."); }

std::optional<u16> header_u16(const std::vector<u8>& bytes, std::size_t at) {
    if (bytes.size() < at + 2) return std::nullopt;
    u16 v;
    std::memcpy(&v, bytes.data() + at, 2);
    return v;
}

MaterialPass pass_of_bytes(const std::shared_ptr<const std::vector<u8>>& bytes) {
    if (!bytes) return MaterialPass::Other;
    const std::optional<u16> blend = header_u16(*bytes, 24), type = header_u16(*bytes, 26);
    return blend && type ? pass_of(*blend, *type) : MaterialPass::Other;
}

std::optional<codecs::MaterialResource> decode(const std::shared_ptr<const std::vector<u8>>& bytes) {
    if (!bytes || bytes->empty()) return std::nullopt;
    codecs::MaterialReader reader;
    std::string            error;
    if (!reader.decode(*bytes, error)) return std::nullopt;
    return reader.resource();
}

u64 element_of(const importers::ShadersetRow& row) { return row.element & 0xFFFFFFFFu; }

codecs::ShadersetRowKey row_key(const importers::ShadersetRow& row) { return {row.shaderset, static_cast<u32>(element_of(row))}; }

bool same_row(const importers::ShadersetRow& a, const importers::ShadersetRow& b) {
    return a.shaderset == b.shaderset && element_of(a) == element_of(b);
}

const char* pass_name(MaterialPass p) {
    switch (p) {
        case MaterialPass::Opaque: return "opaque";
        case MaterialPass::Cutout: return "cut out";
        case MaterialPass::Translucent: return "see-through";
        case MaterialPass::Additive: return "glowing (additive)";
        case MaterialPass::Glass: return "glass";
        case MaterialPass::Other: break;
    }
    return "another pass";
}

using LevelList = std::vector<EditorController::LevelMaterial>;

const EditorController::LevelMaterial* static_in_level(const LevelList& level, u64 material) {
    const auto hit = std::ranges::find_if(level, [&](const auto& m) { return m.material == material && !m.movable_only; });
    return hit != level.end() ? &*hit : nullptr;
}

BaseReach reach_of(const EditorController& c, const LevelList& level, u64 base) {
    if (static_in_level(level, base) != nullptr) return BaseReach::ThisLevel;
    const auto catalog = c.resource_catalog();
    if (catalog != nullptr && catalog->material(base) != nullptr) return BaseReach::OtherLevels;
    return BaseReach::NotIndexed;
}

std::string reach_note(BaseReach reach) {
    switch (reach) {
        case BaseReach::ThisLevel: return {};
        case BaseReach::OtherLevels: return "Uses another level's shader.";
        case BaseReach::NotIndexed: break;
    }
    return "No prop in any level draws this game material, so it can't go on a prop's slot.";
}

// The stock materials drawn with `row`: this level's first (by users), then the catalog's (by levels).
std::vector<RowMaterial> row_materials(const EditorController& c, const LevelList& level, const importers::ShadersetRow& row) {
    std::vector<RowMaterial> out;
    std::unordered_set<u64> seen;
    for (const auto& m : level) {
        if (m.movable_only || !same_row(m.shader, row) || !seen.insert(m.material).second) continue;
        out.push_back({m.material, pass_of_bytes(Access::stock_material(c, m.material)), (u64{1} << 32) + Access::material_users(c, m.material)});
    }
    if (const auto catalog = c.resource_catalog()) {
        for (const importers::CatalogMaterial& m : catalog->materials()) {
            if (seen.contains(m.material)) continue;
            const auto on_row = std::ranges::find_if(m.rows, [&](const importers::CatalogShaderRow& r) { return same_row(r.row, row); });
            if (on_row == m.rows.end()) continue;
            seen.insert(m.material);
            out.push_back({m.material, pass_of_bytes(Access::stock_material(c, m.material)), on_row->levels});
        }
    }
    return out;
}

// The objects that wear a material of the map. A model nobody has placed counts as one, so its material stays in use.
u32 wearers(const EditorController& c, u64 key, ResourceId id) {
    if (const std::size_t placed = Access::material_users(c, key); placed != 0) return static_cast<u32>(placed);
    return std::ranges::any_of(c.document().resources, [&](const model::Resource& r) {
        const auto* mesh = std::get_if<model::MeshBody>(&r.body);
        return mesh != nullptr && std::ranges::find(mesh->submeshes, id, &model::MeshSubmesh::material) != mesh->submeshes.end();
    }) ? 1 : 0;
}

MaterialSummary summarise(const EditorController& c, const LevelList& level, const Custom& m) {
    MaterialSummary s{};
    s.id = m.resource->id;
    s.key = m.key();
    s.label = *m.body->label;
    s.base = m.base();
    s.reach = reach_of(c, level, s.base);
    s.pass = pass_of_bytes(Access::stock_material(c, s.base));
    if (const std::optional<codecs::ShadersetRowKey> row = Access::material_row(c, s.key)) {
        s.display_row = importers::ShadersetRow{row->shaderset, row->element};
        s.preview_exact = render::shader_program(row->shaderset, row->element) != nullptr;
    }
    s.users = wearers(c, s.key, s.id);
    s.note = reach_note(s.reach);
    return s;
}

struct Curated {
    std::string_view label, id, missing;
};
constexpr Curated kCuratedSockets[] = {
    {"Colour", "colour", "This shader has no colour setting."},
    {"Glow colour", "glow_colour", "This shader has no glow input. Start from a game material that glows."},
    {"Glow strength", "glow_strength", "This shader has no glow input. Start from a game material that glows."},
    {"Roughness", "roughness", "This shader has no roughness setting."},
    {"Metal", "metal", "This shader has no metal setting."},
    {"Bumpiness", "bump", "This shader has no bump setting."},
    {"Opacity", "see_through", "This shader has no see-through setting. Change the pass, or start from a see-through game material."},
    {"Cut-out threshold", "cutoff", "Only a cut-out game material has a cut-out threshold."},
};

std::string role_label(codecs::InputRole role, Symbol64 name) {
    switch (role) {
        case codecs::InputRole::Albedo: return "Colour map";
        case codecs::InputRole::Normal: return "Normal map";
        case codecs::InputRole::Surface: return "Surface map";
        case codecs::InputRole::Emissive: return "Glow map";
        case codecs::InputRole::Opacity: return "Opacity map";
        case codecs::InputRole::Unknown: break;
    }
    return "Map " + foundation::id_name(static_cast<u64>(name), foundation::IdKind::Field);
}

// The graph plus, per socket, the handle or input it writes (0 for pass and flag sockets).
struct Built {
    MaterialGraph    graph;
    std::vector<u64> targets;
};

// Everything one graph is built from: the custom path reads it through the controller, the index from its snapshot.
struct GraphParts {
    MaterialSummary                             summary;
    std::shared_ptr<const std::vector<u8>>      bytes;      // the stock base
    std::vector<model::MaterialParam>           params;
    const std::vector<codecs::ShaderInputInfo>* inputs{};   // the display row's; null without a row
    std::vector<std::pair<u64, SocketId>>       textures;   // input -> {Tex, Document texture name} | {Map, stock}; the last one wins
    std::vector<MaterialPass>                   passes;
};

u64 cutoff_handle() {
    static const u64 handle = static_cast<u64>(rad_hash("opacitythreshold"));
    return handle;
}

std::vector<MaterialPass> passes_on(std::span<const RowMaterial> on_row) {
    std::vector<MaterialPass> out;
    for (const RowMaterial& r : on_row) {
        if (r.pass != MaterialPass::Other && std::ranges::find(out, r.pass) == out.end()) out.push_back(r.pass);
    }
    return out;
}

Result<Built> assemble_graph(GraphParts parts) {
    std::optional<codecs::MaterialResource> decoded = decode(parts.bytes);
    if (!decoded) {
        return failed<Built>(refused("MAT.BASE_MISSING", "This material's game material is not in the game files this editor reads. Rebase it onto another."));
    }
    codecs::MaterialResource res = std::move(*decoded);
    if (Status applied = codecs::apply_material_params(res, parts.params); !applied.ok()) return failed<Built>(applied);
    Built out;
    MaterialGraph& g = out.graph;
    g.summary = std::move(parts.summary);

    const auto add = [&](Socket s, u64 target) {
        g.sockets.push_back(std::move(s));
        out.targets.push_back(target);
    };
    const auto set_here = [&](u64 handle) {
        return std::ranges::any_of(parts.params, [&](const model::MaterialParam& p) { return static_cast<u64>(p.name) == handle; });
    };
    // The shader adds emission only with layer0.emissive.enabled set; without it a glow value draws nothing (P-1).
    const bool glows = (codecs::material_law_params(res).flags & codecs::kLawHasEmissive) != 0u;
    std::unordered_set<std::string> used;
    for (const codecs::PropertyInfo& p : codecs::material_properties(res, nullptr)) {
        const bool is_cutoff = static_cast<u64>(p.name) == cutoff_handle();
        const auto curated = is_cutoff ? std::ranges::find(kCuratedSockets, std::string_view("cutoff"), &Curated::id)
                                       : std::ranges::find_if(kCuratedSockets, [&](const Curated& k) { return k.label == p.label; });
        const bool is_curated = curated != std::end(kCuratedSockets) || p.label == "Colour strength";
        const bool named_here = curated != std::end(kCuratedSockets) && used.insert(std::string(curated->id)).second;
        Socket s;
        s.id = named_here ? edited_socket(curated->id) : EditedSocket(SocketId{SocketKeyKind::Param, static_cast<u64>(p.name)});
        s.label = is_cutoff ? std::string(curated->label) : p.label;
        s.kind = p.control == codecs::PropertyControl::Colour || p.control == codecs::PropertyControl::ColourGuess ? SocketKind::Colour : SocketKind::Scalar;
        s.enabled = p.read_only_reason.empty() && p.control != codecs::PropertyControl::ReadOnly;
        s.backing = "handle " + (p.raw_label.empty() ? foundation::id_name(static_cast<u64>(p.name), foundation::IdKind::Field) : p.raw_label);
        if (!s.enabled) s.why = p.read_only_reason.empty() ? "The game reads this value as it is, so it can't be changed here." : p.read_only_reason;
        if (s.enabled && !glows && (s.id == "glow_colour" || s.id == "glow_strength")) {
            s.enabled = false;
            s.why = "This game material has its glow switched off, so a glow setting would draw nothing. Start from a game material that glows.";
        }
        s.value = p.value;
        s.count = p.count;
        s.min = p.min;
        s.max = p.max;
        s.log_scale = p.log_scale;
        s.advanced = !is_curated;
        s.edited = set_here(static_cast<u64>(p.name));
        add(std::move(s), static_cast<u64>(p.name));
    }
    for (const Curated& k : kCuratedSockets) {
        if (used.contains(std::string(k.id))) continue;
        Socket s;
        s.id = edited_socket(k.id);
        s.label = std::string(k.label);
        s.kind = k.id == "colour" || k.id == "glow_colour" ? SocketKind::Colour : SocketKind::Scalar;
        s.why = std::string(k.missing);
        add(std::move(s), 0);
    }

    const std::optional<importers::ShadersetRow>& row = g.summary.display_row;
    if (row && parts.inputs != nullptr) {
        for (const codecs::ShaderInputInfo& in : *parts.inputs) {
            Socket s;
            s.id = EditedSocket(SocketId{SocketKeyKind::Tex, static_cast<u64>(in.name)});
            s.label = role_label(in.role, in.name);
            s.kind = SocketKind::Texture;
            s.enabled = in.overridable || g_mutant_caps_tex_on_engine_input;
            if (s.enabled) s.backing = "overridable input " + foundation::id_name(static_cast<u64>(in.name), foundation::IdKind::Field);
            else s.why = "The game keeps this shader's own map here.";
            s.role = in.role;
            s.advanced = in.role == codecs::InputRole::Unknown;
            for (const auto& [input, bound] : parts.textures) {
                if (input == static_cast<u64>(in.name)) s.bound = bound;
            }
            s.edited = s.bound.has_value();
            add(std::move(s), static_cast<u64>(in.name));
        }
        g.passes = std::move(parts.passes);
        g.shader_line = "Shader " + foundation::id_name(row->shaderset, foundation::IdKind::Shaderset) + " element " + std::to_string(element_of(*row));
    } else {
        g.shader_line = "No shader known for this material yet.";
    }
    g.preview_note = g.summary.preview_exact ? std::string()
                                             : "Approximate: the preview has no port of this shader, so it draws it with the generic law.";

    Socket pass;
    pass.id = edited_socket("pass");
    pass.label = "Pass";
    pass.kind = SocketKind::Pass;
    pass.count = 1;
    pass.value[0] = static_cast<f32>(g.summary.pass);
    pass.enabled = g.passes.size() > 1;
    if (pass.enabled) pass.backing = "stock pass templates on the display row";
    else pass.why = "No other game material draws this shader with another pass.";
    add(std::move(pass), 0);

    Socket sides;
    sides.id = edited_socket("double_sided");
    sides.label = "Both sides";
    sides.kind = SocketKind::Flag;
    sides.count = 1;
    sides.value[0] = parts.bytes->size() > 28 && ((*parts.bytes)[28] & 1u) != 0 ? 1.f : 0.f;
    sides.why = "The game draws only the front of every face; add back faces to the mesh instead.";
    add(std::move(sides), 0);

    if (material_api_mutant() == MaterialApiMutant::PlantedUnbacked) {
        const auto planted = std::ranges::find_if(g.sockets, [](const Socket& s) { return s.enabled; });
        if (planted != g.sockets.end()) planted->backing.clear();
    }
    return out;
}

std::string row_note_of(const EditorController& c, u64 base, const importers::ShadersetRow& row) {
    const auto catalog = c.resource_catalog();
    const importers::CatalogMaterial* known = catalog != nullptr ? catalog->material(base) : nullptr;
    if (known == nullptr || known->rows.size() < 2) return {};
    const auto names = [&](const importers::ShadersetRow& r) {
        std::vector<u64> n;
        for (const codecs::ShaderInputInfo& in : Access::row_inputs(c, row_key(r))) n.push_back(static_cast<u64>(in.name));
        std::ranges::sort(n);
        return n;
    };
    const std::vector<u64> shown = names(row);
    if (std::ranges::none_of(known->rows, [&](const importers::CatalogShaderRow& r) { return names(r.row) != shown; })) return {};
    return "Some objects draw this material with a shader whose maps differ; a map on an input that shader lacks is ignored by the game.";
}

Result<Built> build_graph(const EditorController& c, ResourceId id) {
    const std::optional<Custom> m = find_custom(c, id);
    if (!m) return failed<Built>(no_custom());
    const LevelList level = c.level_materials();
    GraphParts parts;
    parts.summary = summarise(c, level, *m);
    parts.bytes = Access::stock_material(c, m->base());
    parts.params = m->body->params;
    const std::optional<importers::ShadersetRow> row = parts.summary.display_row;
    std::vector<codecs::ShaderInputInfo> inputs;
    if (row) {
        inputs = Access::row_inputs(c, row_key(*row));
        parts.inputs = &inputs;
        for (const model::TextureBinding& b : m->body->textures) {
            const model::Resource* t = model::find_resource(c.document(), b.texture);
            if (t != nullptr) parts.textures.emplace_back(static_cast<u64>(b.input_name), SocketId{SocketKeyKind::Tex, static_cast<u64>(t->name)});
        }
        for (const auto& [input, stock] : m->body->stock_textures) {
            parts.textures.emplace_back(static_cast<u64>(input), SocketId{SocketKeyKind::Map, static_cast<u64>(stock)});
        }
        parts.passes = passes_on(row_materials(c, level, *row));
    }
    Result<Built> built = assemble_graph(std::move(parts));
    if (built.has_value() && row) built.value().graph.row_note = row_note_of(c, m->base(), *row);
    return built;
}

std::optional<importers::ShadersetRow> stock_row(const EditorController& c, const LevelList& level, u64 key) {
    if (const EditorController::LevelMaterial* here = static_in_level(level, key)) return here->shader;
    const auto catalog = c.resource_catalog();
    const importers::CatalogMaterial* known = catalog != nullptr ? catalog->material(key) : nullptr;
    if (known != nullptr && !known->rows.empty()) return known->rows.front().row;
    return std::nullopt;
}

MaterialSummary stock_summary(u64 key, const std::optional<importers::ShadersetRow>& row, BaseReach reach, u32 users, MaterialPass pass) {
    MaterialSummary s{};
    s.key = s.base = key;
    s.reach = reach;
    s.pass = pass;
    s.display_row = row;
    if (row) s.preview_exact = render::shader_program(row->shaderset, static_cast<u32>(element_of(*row))) != nullptr;
    s.users = users;
    s.note = reach_note(reach);
    return s;
}

// A stock material's own graph on its display row: what a fresh copy of it shows.
Result<Built> stock_graph(const EditorController& c, const LevelList& level, u64 key) {
    GraphParts parts;
    parts.bytes = Access::stock_material(c, key);
    const std::optional<importers::ShadersetRow> row = stock_row(c, level, key);
    parts.summary = stock_summary(key, row, reach_of(c, level, key), 0, pass_of_bytes(parts.bytes));
    std::vector<codecs::ShaderInputInfo> inputs;
    if (row) {
        inputs = Access::row_inputs(c, row_key(*row));
        parts.inputs = &inputs;
        parts.passes = passes_on(row_materials(c, level, *row));
    }
    return assemble_graph(std::move(parts));
}

void fill_caps(const EditorController& c, const LevelList& level, std::vector<RowMaterial>& on_row, MaterialPass pass) {
    for (RowMaterial& r : on_row) {
        if (r.pass != pass) continue;
        const Result<Built> g = stock_graph(c, level, r.key);
        r.caps = g.has_value() ? caps_of_graph(g.value().graph) : 0;
    }
}

struct RebasePlan {
    Suggestion              suggestion;
    model::MaterialEditBody next;
    u32                     target_caps{};
    bool                    unchanged{};
};

std::optional<std::size_t> socket_where(const Built& b, const auto& pred) {
    for (std::size_t i = 0; i < b.graph.sockets.size(); ++i) {
        if (pred(b.graph.sockets[i], b.targets[i])) return i;
    }
    return std::nullopt;
}

// What rebase_material_to(base, pass) would write: the landing template, and the material's own params and maps
// carried by socket id and role onto it.
Result<RebasePlan> plan_rebase(const EditorController& c, ResourceId id, u64 base, MaterialPass pass) {
    const std::optional<Custom> m = find_custom(c, id);
    if (!m) return failed<RebasePlan>(no_custom());
    Result<Built> now = build_graph(c, id);
    if (!now.has_value()) return Result<RebasePlan>(std::vector<Diagnostic>(now.diagnostics().begin(), now.diagnostics().end()));
    const Built& from = now.value();
    const LevelList level = c.level_materials();
    const std::optional<importers::ShadersetRow> base_row = stock_row(c, level, base);
    if (!base_row) return failed<RebasePlan>(refused("MAT.REBASE.NO_ROW", "No level draws that game material, so its shader is unknown."));
    u64 landing = base;
    if (pass_of_bytes(Access::stock_material(c, base)) != pass) {
        std::vector<RowMaterial> on_row = row_materials(c, level, *base_row);
        const u32 in_use = caps_in_use(from.graph);
        if (in_use != 0) fill_caps(c, level, on_row, pass);
        const RowMaterial* t = pick_template(on_row, pass, in_use);
        if (t == nullptr) return failed<RebasePlan>(refused("MAT.REBASE.NO_TARGET", std::string("No game material draws that shader ") + pass_name(pass) + "."));
        landing = t->key;
    }
    Result<Built> target = stock_graph(c, level, landing);
    if (!target.has_value()) return Result<RebasePlan>(std::vector<Diagnostic>(target.diagnostics().begin(), target.diagnostics().end()));
    const Built& to = target.value();
    const MaterialSummary& was = from.graph.summary;
    const std::optional<importers::ShadersetRow>& lands_on = to.graph.summary.display_row;
    if (was.users > 0 && was.display_row && (!lands_on || !same_row(*was.display_row, *lands_on))) {
        return failed<RebasePlan>(refused("MAT.REBASE.ROW_IN_USE", "Objects already draw this material with its shader, and that game material needs another one. "
                                                                   "Start a new material from it for them instead."));
    }

    RebasePlan plan;
    Suggestion& s = plan.suggestion;
    plan.next = *m->body;
    plan.next.params.clear();
    plan.next.textures.clear();
    plan.next.stock_textures.clear();
    plan.next.texture_tints.clear();
    for (const model::MaterialParam& p : m->body->params) {
        const std::optional<std::size_t> i =
            socket_where(from, [&](const Socket& k, u64 t) { return k.kind != SocketKind::Texture && t == static_cast<u64>(p.name); });
        const SuggestedSocket sid = i ? SuggestedSocket{from.graph.sockets[*i].id, from.graph.sockets[*i].label}
                                      : SuggestedSocket{EditedSocket(SocketId{SocketKeyKind::Param, static_cast<u64>(p.name)}),
                                                        foundation::id_name(static_cast<u64>(p.name), foundation::IdKind::Field)};
        const std::optional<std::size_t> j = socket_where(to, [&](const Socket& k, u64) { return k.enabled && k.id == sid.id; });
        if (!j) {
            s.dropped.push_back(sid);
            continue;
        }
        const Socket& k = to.graph.sockets[*j];
        model::MaterialParam moved{Symbol64{to.targets[*j]}, k.count, k.value};
        std::copy_n(p.value.begin(), std::min(p.count, k.count), moved.value.begin());
        if (std::ranges::any_of(plan.next.params, [&](const model::MaterialParam& e) { return e.name == moved.name; })) continue;
        plan.next.params.push_back(moved);
        s.carried.push_back(sid);
    }
    std::ranges::sort(plan.next.params, [](const model::MaterialParam& a, const model::MaterialParam& b) {
        return static_cast<i64>(static_cast<u64>(a.name)) < static_cast<i64>(static_cast<u64>(b.name));
    });

    std::vector<u64> taken;
    const auto carry_map = [&](u64 input) -> std::optional<u64> {
        const std::optional<std::size_t> i = socket_where(from, [&](const Socket& k, u64 t) { return k.kind == SocketKind::Texture && t == input; });
        const SuggestedSocket sid{EditedSocket(SocketId{SocketKeyKind::Tex, input}),
                                  i ? from.graph.sockets[*i].label : foundation::id_name(input, foundation::IdKind::Field)};
        const codecs::InputRole role = i ? from.graph.sockets[*i].role : codecs::InputRole::Unknown;
        const auto open = [&](const Socket& k, u64 t) { return k.kind == SocketKind::Texture && k.enabled && std::ranges::find(taken, t) == taken.end(); };
        std::optional<std::size_t> j = socket_where(to, [&](const Socket& k, u64 t) { return open(k, t) && t == input; });
        if (!j && role != codecs::InputRole::Unknown) j = socket_where(to, [&](const Socket& k, u64 t) { return open(k, t) && k.role == role; });
        if (!j) {
            s.dropped.push_back(sid);
            return std::nullopt;
        }
        taken.push_back(to.targets[*j]);
        s.carried.push_back(sid);
        return to.targets[*j];
    };
    for (const model::TextureBinding& b : m->body->textures) {
        const std::optional<u64> input = carry_map(static_cast<u64>(b.input_name));
        if (!input) continue;
        plan.next.textures.push_back({Symbol64{*input}, b.texture});
        for (const model::TextureTint& t : m->body->texture_tints) {
            if (t.input != b.input_name) continue;
            model::TextureTint moved = t;
            moved.input = Symbol64{*input};
            plan.next.texture_tints.push_back(moved);
        }
    }
    for (const auto& [input, stock] : m->body->stock_textures) {
        if (const std::optional<u64> moved = carry_map(static_cast<u64>(input))) plan.next.stock_textures.emplace_back(Symbol64{*moved}, stock);
    }
    std::ranges::sort(plan.next.texture_tints, [](const model::TextureTint& a, const model::TextureTint& b) {
        return static_cast<i64>(static_cast<u64>(a.input)) < static_cast<i64>(static_cast<u64>(b.input));
    });

    const std::shared_ptr<const std::vector<u8>> bytes = Access::stock_material(c, landing);
    std::optional<codecs::MaterialResource> trial = decode(bytes);
    const Result<model::Sha256> sha = bytes ? persist::sha256(*bytes) : Result<model::Sha256>(std::vector<Diagnostic>{});
    if (!trial || !sha.has_value()) return failed<RebasePlan>(refused("MAT.STOCK.MISSING", "The game material to rebase onto can't be read."));
    if (Status applied = codecs::apply_material_params(*trial, plan.next.params); !applied.ok()) return failed<RebasePlan>(applied);
    plan.next.base = Symbol64{landing};
    plan.next.base_sha = sha.value();
    s.base = base;
    s.pass = pass;
    s.name = foundation::id_name(landing, foundation::IdKind::Material);
    s.reach = reach_of(c, level, base);
    plan.target_caps = caps_of_graph(to.graph);
    plan.unchanged = landing == m->base();
    return plan;
}

// One owner per action (§4.5): join an open group, else open a scope when the call makes more than one write. Inside
// either, a fresh material key makes nested ops see an open edit, so the scope is the only rollback.
class Group {
public:
    Group(EditorController& c, std::string label, std::size_t writes, bool force_scope = false) : c_(c) {
        const bool joined = c.session().agent_group_open();
        if (force_scope || (!joined && writes > 1)) scope_.emplace(c, std::move(label), false);
        if (!c.material_edit_open()) {
            c.begin_material_edit();
            opened_ = !scope_ && !joined;
        }
    }
    Group(const Group&) = delete;
    Group& operator=(const Group&) = delete;
    ~Group() {
        if (opened_) c_.end_material_edit();
    }
    void commit() {
        if (scope_) scope_->commit();
    }

private:
    EditorController&         c_;
    std::optional<BatchScope> scope_;
    bool                      opened_{};
};

// A UvHook's finish() writes the linked tiling and the parts' UVs after the action's own writes, in the same step.
std::size_t hooked(std::size_t writes) { return mated::g_mutant_uv_hook_own_entry ? writes : writes + 1; }

std::optional<u64> mint(const EditorController& c, std::unordered_set<u64>& taken, const std::string& local) {
    const std::string map = c.session().export_map_name();
    for (u32 n = 0; n < 1'000'000; ++n) {
        Result<keys::MapScopedKey> key = keys::map_scoped(map, local + std::to_string(n));
        if (!key.has_value()) return std::nullopt;
        const u64 hash = static_cast<u64>(key.value().hash);
        if (taken.insert(hash).second) return hash;
    }
    return std::nullopt;
}

bool has_albedo(const EditorController& c, const importers::ShadersetRow& row) {
    return std::ranges::any_of(Access::row_inputs(c, row_key(row)), [](const codecs::ShaderInputInfo& in) { return in.role == codecs::InputRole::Albedo; });
}

// §5.2: this level's most-used material of the pass on a row with a base-colour input, else the catalog's.
u64 preset_base(const EditorController& c, MaterialPass preset) {
    const LevelList level = c.level_materials();
    u64 best = 0;
    std::size_t best_users = 0;
    for (const auto& m : level) {
        if (m.movable_only || pass_of_bytes(Access::stock_material(c, m.material)) != preset || !has_albedo(c, m.shader)) continue;
        const std::size_t users = Access::material_users(c, m.material);
        if (best == 0 || users > best_users) {
            best = m.material;
            best_users = users;
        }
    }
    if (best != 0) return best;
    const auto catalog = c.resource_catalog();
    if (catalog == nullptr) return 0;
    const std::span<const importers::CatalogMaterial> all = catalog->materials();
    std::vector<std::size_t> order(all.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::ranges::stable_sort(order, [&](std::size_t a, std::size_t b) { return all[a].levels.size() > all[b].levels.size(); });
    for (const std::size_t i : order) {
        if (all[i].rows.empty() || !has_albedo(c, all[i].rows.front().row)) continue;
        if (pass_of_bytes(Access::stock_material(c, all[i].material)) == preset) return all[i].material;
    }
    return 0;
}

// The slots a target names: an import's (mesh, movable) or a static prop's slot indices.
struct Resolved {
    std::optional<std::pair<u64, bool>> import;
    std::vector<u32>                    slots;
    std::optional<u32>                  submesh;   // the mesh form: only this part of its slot
    std::string                         code, why;
    EditorController::SlotRead          read;      // the target's object or mesh, as read_slots read it
};

EditorController::SlotSource source_of(const AssignTarget& t) {
    return {.prop = t.prop, .mesh = t.prop ? std::nullopt : t.mesh};
}

std::vector<EditorController::SlotRead> read_targets(const EditorController& c, std::span<const AssignTarget> targets) {
    std::vector<EditorController::SlotSource> sources;
    sources.reserve(targets.size());
    for (const AssignTarget& t : targets) sources.push_back(source_of(t));
    return c.read_slots(sources);
}

Resolved resolve(const AssignTarget& t, EditorController::SlotRead read) {
    Resolved out;
    const bool prop_form = t.prop.has_value() && (t.slot.has_value() != t.slot_material.has_value());
    const bool mesh_form = t.mesh.has_value() && t.submesh.has_value();
    if (prop_form == mesh_form || (prop_form && (t.mesh || t.submesh)) || (mesh_form && (t.prop || t.slot || t.slot_material))) {
        out.code = "MAT.TARGET.FORM";
        out.why = "Name a prop and a slot, a prop and a material, or a mesh and a submesh.";
        return out;
    }
    out.read = std::move(read);
    out.import = out.read.import;
    const std::vector<EditorController::PropMaterialSlot>& slots = out.read.slots;
    if (mesh_form) {
        if (!out.import) {
            out.code = "MAT.TARGET.NOT_A_MESH";
            out.why = "That resource is not an imported mesh.";
            return out;
        }
        for (u32 i = 0; i < slots.size(); ++i) {
            if (std::ranges::find(slots[i].rows, *t.submesh) != slots[i].rows.end()) out.slots.push_back(i);
        }
        if (material_api_mutant() != MaterialApiMutant::SubmeshWholeSlot) out.submesh = t.submesh;
    } else {
        if (t.slot) {
            if (*t.slot < slots.size()) out.slots.push_back(*t.slot);
        } else {
            for (u32 i = 0; i < slots.size(); ++i) {
                if (slots[i].material == *t.slot_material) out.slots.push_back(i);
            }
        }
    }
    if (out.slots.empty()) {
        out.code = "MAT.SLOT.RANGE";
        out.why = "That object has no such material slot.";
    }
    return out;
}

Resolved resolve(const EditorController& c, const AssignTarget& t) {
    const EditorController::SlotSource source = source_of(t);
    return resolve(t, std::move(c.read_slots(std::span(&source, 1)).front()));
}

// What a fit tests its targets against, read once per fit: level_materials(), and for each (model, slot) asked about
// the catalog gate, since the props that place one model share it. FWR-175: only the materials asked about are gated.
class SlotChoices {
public:
    explicit SlotChoices(const EditorController& c) : c_(c) {}

    const LevelList& level() {
        if (!level_) {
            level_ = c_.level_materials();
            for (std::size_t i = 0; i < level_->size(); ++i) {
                const EditorController::LevelMaterial& m = (*level_)[i];
                first_.try_emplace(m.material, i);
                if (!m.movable_only) first_static_.try_emplace(m.material, i);
            }
        }
        return *level_;
    }

    // static_in_level(level(), material).
    const EditorController::LevelMaterial* static_in_level(u64 material) {
        level();
        const auto hit = first_static_.find(material);
        return hit != first_static_.end() ? &(*level_)[hit->second] : nullptr;
    }

    // The first entry for `material` in prop_material_choices(prop, slot, AllLevels): the level's own entries come
    // first, then the catalog's.
    const EditorController::LevelMaterial* find(const EditorController::SlotRead& read, u32 slot, u64 material) {
        level();
        if (const auto hit = first_.find(material); hit != first_.end()) return &(*level_)[hit->second];
        auto [at, fresh] = slots_.try_emplace({read.same_as, slot});
        Slot& asked = at->second;
        if (fresh) asked.gate = c_.slot_gate(read.slots, read.placed, slot);
        if (asked.gate == nullptr) return nullptr;
        const auto [entry, unread] = asked.catalog.try_emplace(material);
        if (unread) entry->second = c_.slot_material_choice(*asked.gate, material);
        return entry->second ? &*entry->second : nullptr;
    }

private:
    struct Slot {
        std::shared_ptr<const SlotGate>                                          gate;
        std::unordered_map<u64, std::optional<EditorController::LevelMaterial>> catalog;
    };
    const EditorController&                     c_;
    std::optional<LevelList>                    level_;
    std::unordered_map<u64, std::size_t>        first_, first_static_;
    std::map<std::pair<std::size_t, u32>, Slot> slots_;
};

TargetFit fit_one(const EditorController& c, SlotChoices& choices, const AssignTarget& t, EditorController::SlotRead read, u64 base) {
    TargetFit fit;
    const Resolved r = resolve(t, std::move(read));
    if (!r.code.empty()) {
        fit.code = r.code;
        fit.why = r.why;
        return fit;
    }
    if (r.import) {
        // swap_import_material binds exactly only for a static import whose base this level's statics draw.
        const EditorController::LevelMaterial* here = choices.static_in_level(base);
        if (r.import->second || here == nullptr) {
            fit.code = "MAT.CUSTOM.CONVERTS";
            fit.why = "This object can't draw this material with its game shader. Edit the object's own material, or Swap to a game material "
                      "(it will be converted).";
            return fit;
        }
        fit.fits = true;
        fit.row = here->shader;
        return fit;
    }
    const std::vector<EditorController::PropMaterialSlot>& slots = r.read.slots;
    for (const u32 slot : r.slots) {
        const EditorController::LevelMaterial* hit = choices.find(r.read, slot, base);
        if (hit == nullptr) {
            fit.code = c.resource_catalog() != nullptr ? "MAT.SLOT.NOT_INDEXED" : "MAT.SLOT.NO_ROW";
            fit.why = "No prop in any level draws this material's game material, so the shader it needs is unknown.";
            return fit;
        }
        if (!hit->why_not.empty()) {
            fit.code = hit->why_not.starts_with("Lit") ? "MAT.SLOT.GI_MISMATCH" : "MAT.SLOT.VS_INPUT";
            fit.why = hit->why_not;
            return fit;
        }
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (i == slot) continue;
            for (const u32 row : slots[slot].rows) {
                if (std::ranges::find(slots[i].rows, row) == slots[i].rows.end()) continue;
                fit.code = "MAT.SLOT.SHARED_ROW";
                fit.why = "Slot " + std::to_string(slot + 1) + " shares its shader row with slot " + std::to_string(i + 1) + " in this model.";
                return fit;
            }
        }
        if (!fit.row) fit.row = hit->shader;
    }
    fit.fits = true;
    return fit;
}

}  // namespace

bool material_draws_blended(const EditorController& c, const codecs::MaterialRef& ref) {
    std::shared_ptr<const std::vector<u8>> bytes;
    if (ref.document) {
        if (std::optional<std::vector<u8>> authored = c.document_material_bytes(*ref.document)) bytes = std::make_shared<const std::vector<u8>>(std::move(*authored));
    }
    if (!bytes) bytes = Access::stock_material(c, ref.stock);
    if (!bytes) return false;
    const std::optional<u16> blend = header_u16(*bytes, 24), type = header_u16(*bytes, 26);
    if (!blend || !type) return false;
    if (codecs::material_type_is_transparent(*type)) return true;
    const std::optional<codecs::EngineBlendState> state = codecs::engine_blend_state(*blend);
    return state && state->enable;
}

MaterialPass pass_of(u16 blendmode, u16 mattype) noexcept {
    if (blendmode == 12) return MaterialPass::Glass;
    const std::optional<bakes::AlphaMode> alpha = bakes::alpha_class(blendmode, mattype);
    if (!alpha) return MaterialPass::Other;
    switch (*alpha) {
        case bakes::AlphaMode::Opaque: return MaterialPass::Opaque;
        case bakes::AlphaMode::AlphaTest: return MaterialPass::Cutout;
        case bakes::AlphaMode::Blended: return MaterialPass::Translucent;
        case bakes::AlphaMode::Additive: return MaterialPass::Additive;
    }
    return MaterialPass::Other;
}

namespace {

// An imported (or converted) material is the Document's own Material, with no game file behind it: its copy is a
// second Material with copies of its maps (P5), so an edit to one never reaches the other.
Result<ResourceId> copy_document_material(EditorController& c, const model::Resource& source) {
    const auto* source_body = std::get_if<model::MaterialBody>(&source.body);
    if (source_body == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.UNKNOWN", "This material's body can't be read, so it can't be copied."));
    model::MaterialBody body = *source_body;
    const model::Document& doc = c.document();
    std::unordered_set<u64> taken;
    for (const model::Resource& r : doc.resources) taken.insert(static_cast<u64>(r.name));
    const std::optional<u64> name = mint(c, taken, "mat/custom/");
    if (!name) return failed<ResourceId>(refused("MAT.UNIQUE.NAME", "This map has no name to file the material under. Name the map first."));
    std::vector<std::pair<const model::Resource*, u64>> maps;
    for (const model::TextureBinding& b : body.bindings) {
        const model::Resource* t = model::find_resource(doc, b.texture);
        if (t == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.MAP_MISSING", "A map of the material being copied is missing."));
        const std::optional<u64> map_name = mint(c, taken, "tex/custom/");
        if (!map_name) return failed<ResourceId>(refused("MAT.UNIQUE.NAME", "This map has no name to file the material's maps under."));
        maps.emplace_back(t, *map_name);
    }
    std::vector<model::DerivedMark> marks;
    for (const auto& [map, map_name] : maps) {
        if (Status s = detail::copy_mark(c, model::ResourceKind::Texture, static_cast<u64>(map->name), model::ResourceKind::Texture, map_name, marks); !s.ok())
            return failed<ResourceId>(s);
    }
    if (Status s = detail::copy_mark(c, model::ResourceKind::Material, static_cast<u64>(source.name), model::ResourceKind::Material, *name, marks); !s.ok())
        return failed<ResourceId>(s);
    const std::string label = "Copy material";
    Group group(c, label, maps.size() + (marks.empty() ? 1 : 2));
    for (std::size_t i = 0; i < maps.size(); ++i) {
        if (Status s = Access::apply(c, persist::author_resource_add(c.document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(maps[i].second),
                                                                     model::ModelFragment{maps[i].first->body}, label),
                                     label);
            !s.ok())
            return failed<ResourceId>(s);
        const model::Resource* added = named(c.document(), model::ResourceKind::Texture, maps[i].second);
        if (added == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.MAP_MISSING", "A copied map was added but can't be found."));
        body.bindings[i].texture = added->id;
    }
    if (Status s = Access::apply(c, persist::author_resource_add(c.document(), model::ResourceKind::Material, static_cast<ResourceNameHash>(*name),
                                                                 model::ModelFragment{std::move(body)}, label),
                                 label);
        !s.ok())
        return failed<ResourceId>(s);
    if (!marks.empty()) {
        if (Status s = Access::apply(c, Result<persist::AuthoredCommand>(persist::author_derived_marks(c.document(), marks, label)), label); !s.ok())
            return failed<ResourceId>(s);
    }
    const model::Resource* made = named(c.document(), model::ResourceKind::Material, *name);
    if (made == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.UNKNOWN", "The copied material was added but can't be found."));
    const ResourceId id = made->id;
    group.commit();
    return id;
}

}  // namespace

Result<ResourceId> create_material(EditorController& c, const CreateMaterial& request) {
    if (!c.session().is_open()) return failed<ResourceId>(refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    const MaterialSource& from = request.from;
    if (from.stock.has_value() + from.custom.has_value() + from.preset.has_value() != 1) {
        return failed<ResourceId>(refused("MAT.CUSTOM.SOURCE", "A new material starts from exactly one game material, custom material or preset."));
    }
    const model::Document& doc = c.document();
    if (from.stock && !g_mutant_copy_imported_refused) {
        if (const model::Resource* imported = named(doc, model::ResourceKind::Material, *from.stock)) return copy_document_material(c, *imported);
    }
    model::MaterialEditBody body;
    u64 base = 0;
    if (from.stock) {
        base = *from.stock;
        // A Document copy's key names the game material it copies: start from that, so no copy chains.
        if (const model::Resource* r = named(doc, model::ResourceKind::MaterialEdit, base)) {
            if (const auto* copy = std::get_if<model::MaterialEditBody>(&r->body)) base = static_cast<u64>(copy->base);
        }
    } else if (from.custom) {
        const std::optional<Custom> source = find_custom(c, *from.custom);
        if (!source) return failed<ResourceId>(no_custom());
        body = *source->body;
        base = source->base();
    } else {
        base = preset_base(c, *from.preset);
        if (base == 0) {
            return failed<ResourceId>(refused("MAT.CUSTOM.NO_PRESET", std::string("No game material in this level or any other draws ") +
                                                                          pass_name(*from.preset) + " with a base colour."));
        }
    }
    const std::shared_ptr<const std::vector<u8>> bytes = Access::stock_material(c, base);
    if (!bytes || bytes->empty()) {
        return failed<ResourceId>(refused("MAT.STOCK.MISSING", "This material is not in the game files this editor reads, so it can't be copied."));
    }
    const Result<model::Sha256> sha = persist::sha256(*bytes);
    if (!sha.has_value()) return failed<ResourceId>(refused("MAT.STOCK.MISSING", "This material's game file could not be read."));
    const bool carried_over = from.custom && body.base_sha != sha.value();
    if (carried_over) {
        const Result<model::MaterialEditBody> carried = detail::carried_edit(c, body, base, *bytes, sha.value());
        if (!carried.has_value()) return failed<ResourceId>(Status(std::vector<Diagnostic>(carried.diagnostics().begin(), carried.diagnostics().end())));
    }
    body.base = Symbol64{base};
    body.base_sha = sha.value();
    body.label = request.label;

    std::unordered_set<u64> taken;
    for (const model::Resource& r : doc.resources) taken.insert(static_cast<u64>(r.name));
    const std::optional<u64> name = mint(c, taken, "mat/custom/");
    if (!name) return failed<ResourceId>(refused("MAT.UNIQUE.NAME", "This map has no name to file the material under. Name the map first."));
    // P5 rule: a copy's Document maps are copied too, so an edit to one material never takes the other's maps.
    std::vector<std::pair<const model::Resource*, u64>> maps;
    for (const model::TextureBinding& b : body.textures) {
        const model::Resource* t = model::find_resource(doc, b.texture);
        if (t == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.MAP_MISSING", "A map of the material being copied is missing."));
        const std::optional<u64> map_name = mint(c, taken, "tex/custom/");
        if (!map_name) return failed<ResourceId>(refused("MAT.UNIQUE.NAME", "This map has no name to file the material's maps under."));
        maps.emplace_back(t, *map_name);
    }

    std::vector<model::DerivedMark> marks;
    for (const auto& [map, map_name] : maps) {
        if (Status s = detail::copy_mark(c, model::ResourceKind::Texture, static_cast<u64>(map->name), model::ResourceKind::Texture, map_name, marks); !s.ok())
            return failed<ResourceId>(s);
    }
    if (Status s = detail::copy_mark(c, model::ResourceKind::Material, base, model::ResourceKind::MaterialEdit, *name, marks); !s.ok())
        return failed<ResourceId>(s);
    const std::string label = "New material";
    Group group(c, label, maps.size() + (marks.empty() ? 1 : 2));
    for (std::size_t i = 0; i < maps.size(); ++i) {
        const model::Resource& source = *maps[i].first;
        if (Status s = Access::apply(c, persist::author_resource_add(c.document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(maps[i].second),
                                                                     model::ModelFragment{source.body}, label),
                                     label);
            !s.ok())
            return failed<ResourceId>(s);
        const model::Resource* added = named(c.document(), model::ResourceKind::Texture, maps[i].second);
        if (added == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.MAP_MISSING", "A copied map was added but can't be found."));
        body.textures[i].texture = added->id;
    }
    if (Status s = Access::apply(c, persist::author_resource_add(c.document(), model::ResourceKind::MaterialEdit, static_cast<ResourceNameHash>(*name),
                                                                 model::ModelFragment{std::move(body)}, label),
                                 label);
        !s.ok())
        return failed<ResourceId>(s);
    if (!marks.empty()) {
        if (Status s = Access::apply(c, Result<persist::AuthoredCommand>(persist::author_derived_marks(c.document(), marks, label)), label); !s.ok())
            return failed<ResourceId>(s);
    }
    const model::Resource* made = named(c.document(), model::ResourceKind::MaterialEdit, *name);
    if (made == nullptr) return failed<ResourceId>(refused("MAT.CUSTOM.UNKNOWN", "The new material was added but can't be found."));
    Result<ResourceId> id(made->id);
    group.commit();
    if (carried_over) id.add(detail::carried_notice(c, base));
    return id;
}

namespace {

// ── P2: the Document MaterialBody backend (imported or converted materials), MATERIALS v2.1 §5.2.
struct Body {
    const model::Resource*     resource{};
    const model::MaterialBody* body{};
    u64 key() const { return static_cast<u64>(resource->name); }
};

std::optional<Body> find_body(const EditorController& c, ResourceId id) {
    if (!c.session().is_open()) return std::nullopt;
    const model::Resource* r = model::find_resource(c.document(), id);
    const auto* body = r != nullptr && r->kind == model::ResourceKind::Material ? std::get_if<model::MaterialBody>(&r->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    return Body{r, body};
}

const std::vector<model::TextureBinding>* bound_textures(const model::Resource& r) {
    if (const auto* edit = std::get_if<model::MaterialEditBody>(&r.body)) return &edit->textures;
    if (const auto* own = std::get_if<model::MaterialBody>(&r.body)) return &own->bindings;
    return nullptr;
}

// An imported model's material is drawn with its own model's shader row, not a stock base the slot gates can test: it
// fits exactly the slots that draw it already (MATERIALS v2.1 §5.2). A converted game material fits wherever its game
// material fits.
TargetFit fit_own(const EditorController& c, SlotChoices& choices, const AssignTarget& t, EditorController::SlotRead read, const Body& m,
                  const GameJudgement& judged) {
    if (judged.game) return fit_one(c, choices, t, std::move(read), *judged.game);
    const u64 key = m.key();
    TargetFit fit;
    const Resolved r = resolve(t, std::move(read));
    if (!r.code.empty()) {
        fit.code = r.code;
        fit.why = r.why;
        return fit;
    }
    const std::vector<EditorController::PropMaterialSlot>& slots = r.read.slots;
    for (const u32 slot : r.slots) {
        if (slots[slot].material != key) {
            fit.code = "MAT.CUSTOM.OWN_MODEL";
            fit.why = own_model_refusal(c, key);
            return fit;
        }
        if (!fit.row) fit.row = slots[slot].shader;
    }
    fit.fits = true;
    return fit;
}

MaterialSummary summarise_body(const EditorController& c, const Body& m) {
    MaterialSummary s{};
    s.id = m.resource->id;
    s.key = m.key();
    s.label = m.body->label.value_or("");
    s.base = m.body->converted_from ? static_cast<u64>(*m.body->converted_from) : 0;
    s.reach = BaseReach::ThisLevel;
    s.pass = pass_of(m.body->blendmode, m.body->mattype);
    if (const std::optional<codecs::ShadersetRowKey> row = Access::material_row(c, s.key)) {
        s.display_row = importers::ShadersetRow{row->shaderset, row->element};
        s.preview_exact = render::shader_program(row->shaderset, row->element) != nullptr;
    }
    s.users = wearers(c, s.key, s.id);
    s.origin = m.body->converted_from ? MaterialOrigin::Converted : MaterialOrigin::Imported;
    return s;
}

bool has_scalar(const model::MaterialBody& body, std::string_view name) {
    const Symbol64 key = rad_hash(name);
    return std::ranges::any_of(body.scalar_params, [&](const auto& s) { return s.first == key; });
}

// Sockets read from the exported bytes (author_material), so the stack shows what the game draws.
Result<Built> build_body_graph(const EditorController& c, const Body& m) {
    std::optional<std::vector<u8>> bytes = c.document_material_bytes(m.resource->id);
    if (!bytes) {
        return failed<Built>(refused("MAT.BASE_MISSING", "No object draws this material on a shader the editor knows, so it can't be edited here. "
                                                                     "Put it on a prop first, or rebase it onto another game material."));
    }
    GraphParts parts;
    parts.summary = summarise_body(c, m);
    parts.bytes = std::make_shared<const std::vector<u8>>(std::move(*bytes));
    parts.params = m.body->params;
    const std::optional<importers::ShadersetRow> row = parts.summary.display_row;
    std::vector<codecs::ShaderInputInfo> inputs;
    if (row) {
        inputs = Access::row_inputs(c, row_key(*row));
        parts.inputs = &inputs;
        for (const model::TextureBinding& b : m.body->bindings) {
            const model::Resource* t = model::find_resource(c.document(), b.texture);
            if (t != nullptr) parts.textures.emplace_back(static_cast<u64>(b.input_name), SocketId{SocketKeyKind::Tex, static_cast<u64>(t->name)});
        }
        for (const auto& [input, stock] : m.body->stock_textures) {
            parts.textures.emplace_back(static_cast<u64>(input), SocketId{SocketKeyKind::Map, static_cast<u64>(stock)});
        }
        parts.passes = passes_on(row_materials(c, c.level_materials(), *row));
    }
    Result<Built> built = assemble_graph(std::move(parts));
    if (!built.has_value()) return built;
    // An import sets these itself through its file scalars, which author_material applies under the params.
    const bool own = m.body->look == model::BodyLook::OwnLook;
    // The default material of a model without one stores its colour and Metal 0. No person set those, so on a base that
    // cannot draw them they are nobody's lost edit.
    const model::MaterialBody fresh = importers::default_imported_material().body;
    const Vec4 &colour = m.body->bakecolor, &grey = fresh.bakecolor;
    const bool default_colour = colour.x == grey.x && colour.y == grey.y && colour.z == grey.z;
    const bool default_metal = std::ranges::any_of(m.body->scalar_params, [&](const auto& p) { return p == fresh.scalar_params.front(); });
    for (Socket& s : built.value().graph.sockets) {
        if (!s.enabled && ((s.id == "colour" && default_colour) || (s.id == "metal" && default_metal))) continue;
        if ((s.id == "colour" && own) || (s.id == "metal" && has_scalar(*m.body, "metallicFactor")) ||
            (s.id == "roughness" && has_scalar(*m.body, "roughnessFactor")) ||
            ((s.id == "glow_colour" || s.id == "glow_strength") && has_scalar(*m.body, "emissive.r"))) {
            s.edited = true;
        }
    }
    return built;
}

Result<Built> any_graph(const EditorController& c, ResourceId id) {
    if (const std::optional<Body> b = find_body(c, id)) return build_body_graph(c, *b);
    return build_graph(c, id);
}

void mark_edited(model::MaterialBody& body, EditedSocket socket) {
    const auto at = std::ranges::lower_bound(body.user_edited, socket);
    if (at == body.user_edited.end() || *at != socket) body.user_edited.insert(at, std::move(socket));
}

// One map per input (MAT.TEXTURE.TWICE): a Document image, a game map, or neither (the shader's own).
Status write_body_texture(EditorController& c, const EditableMaterial& editable, Symbol64 input, std::optional<ResourceId> texture, std::optional<u64> map) {
    const ResourceId id = current_target(c, editable);
    const std::optional<Body> b = find_body(c, id);
    if (!b) return refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project.");
    model::MaterialBody next = *b->body;
    if (!next.converted_from && !std::ranges::binary_search(next.user_edited, EditedSocket(SocketId{SocketKeyKind::Tex, static_cast<u64>(input)}))) {
        const auto given = std::ranges::find(next.bindings, input, &model::TextureBinding::input_name);
        const model::Resource* picture = given != next.bindings.end() ? model::find_resource(c.document(), given->texture) : nullptr;
        mated::remember_file_map(c, b->key(), input, picture != nullptr ? static_cast<u64>(picture->name) : 0);
    }
    std::erase_if(next.bindings, [&](const model::TextureBinding& t) { return t.input_name == input; });
    std::erase_if(next.stock_textures, [&](const auto& t) { return t.first == input; });
    if (texture) next.bindings.push_back({input, *texture});
    else if (map) next.stock_textures.emplace_back(input, Symbol64{*map});
    if (texture || map) next.flags |= 0x200u;   // bit 9: the shader reads the material's own maps
    mark_edited(next, EditedSocket(SocketId{SocketKeyKind::Tex, static_cast<u64>(input)}));
    return Access::write_body(c, editable, std::move(next), "Edit material");
}

std::optional<u32> header_u32(const std::vector<u8>& bytes, std::size_t at) {
    if (bytes.size() < at + 4) return std::nullopt;
    u32 v;
    std::memcpy(&v, bytes.data() + at, 4);
    return v;
}

// A body stays on its row: the pass takes the header of the row's stock template that pick_template lands on.
Status rebase_body_pass(EditorController& c, const EditableMaterial& editable, const Body& m, MaterialPass pass) {
    const std::optional<codecs::ShadersetRowKey> key_row = Access::material_row(c, m.key());
    if (!key_row) return refused("MAT.REBASE.NO_ROW", "No shader is known for this material, so there is nothing to rebase onto.");
    const LevelList level = c.level_materials();
    std::vector<RowMaterial> candidates = row_materials(c, level, {key_row->shaderset, key_row->element});
    u32 in_use = 0;
    if (const Result<Built> now = build_body_graph(c, m); now.has_value()) in_use = caps_in_use(now.value().graph);
    if (in_use != 0) fill_caps(c, level, candidates, pass);
    const RowMaterial* best = pick_template(candidates, pass, in_use);
    if (best == nullptr) return refused("MAT.REBASE.NO_TARGET", std::string("No game material draws this shader ") + pass_name(pass) + ".");
    const std::shared_ptr<const std::vector<u8>> bytes = Access::stock_material(c, best->key);
    const std::optional<u16> blend = bytes ? header_u16(*bytes, 24) : std::nullopt, type = bytes ? header_u16(*bytes, 26) : std::nullopt;
    const std::optional<u32> flags = bytes ? header_u32(*bytes, 28) : std::nullopt;
    if (!blend || !type || !flags) return refused("MAT.BASE_MISSING", "The game material for that pass is not in the game files this editor reads. Pick another pass.");
    model::MaterialBody next = *m.body;
    next.blendmode = *blend;
    next.mattype = *type;
    next.flags = (*flags & ~0x200u) | (m.body->flags & 0x200u);   // the body's own maps stay read
    if (next.blendmode == m.body->blendmode && next.mattype == m.body->mattype && next.flags == m.body->flags) return {};
    // A re-import binds the file's values onto this family, never the closest one again (N3).
    mark_edited(next, edited_socket("base"));
    mark_edited(next, edited_socket("pass"));
    Group group(c, "Change pass", hooked(1));
    const Result<ResourceId> target = write_target(c, editable);
    if (!target.has_value()) return status_of(target);
    const ResourceId id = target.value();
    mated::UvHook uv(c, std::span(&id, 1));
    Status s = Access::write_body(c, editable, std::move(next), "Change pass");
    if (s.ok()) s = uv.finish();
    if (s.ok()) group.commit();
    return s;
}

// The mean of one channel of a small mip of the map a texture socket draws; nullopt when it cannot be read.
std::optional<f32> map_channel_mean(const EditorController& c, const MaterialGraph& g, const Socket& s, std::size_t channel) {
    Result<importers::DecodedMip> mip = Result<importers::DecodedMip>(std::vector<Diagnostic>{});
    if (s.bound && s.bound->kind == SocketKeyKind::Tex) {
        const model::Resource* t = named(c.document(), model::ResourceKind::Texture, s.bound->value);
        const auto* body = t != nullptr ? std::get_if<model::TextureBody>(&t->body) : nullptr;
        if (body == nullptr) return std::nullopt;
        mip = importers::decode_body_mip(*body, 16);
    } else {
        u64 key = 0;
        if (s.bound && s.bound->kind == SocketKeyKind::Map) {
            key = s.bound->value;
        } else if (g.summary.display_row && s.id.key()) {
            const u64 input = s.id.key()->value;
            for (const codecs::ShaderInputInfo& in : Access::row_inputs(c, row_key(*g.summary.display_row)))
                if (static_cast<u64>(in.name) == input) key = in.element_default;
        }
        if (key == 0) return std::nullopt;
        mip = c.decode_texture_mip(key, 16);
    }
    if (!mip.has_value() || mip.value().rgba.empty()) return std::nullopt;
    const std::vector<f32>& px = mip.value().rgba;
    double sum = 0;
    for (std::size_t i = channel; i < px.size(); i += 4) sum += px[i];
    return static_cast<f32>(sum / static_cast<double>(px.size() / 4));
}

EffectiveValue effective_of(const EditorController& c, const MaterialGraph& g, std::string_view id, std::size_t channel, bool additive) {
    EffectiveValue v;
    const auto slider = std::ranges::find_if(g.sockets, [&](const Socket& s) { return s.id == id; });
    if (slider == g.sockets.end() || !slider->enabled) return v;
    v.shown = slider->value[0];
    const auto map = std::ranges::find_if(g.sockets, [](const Socket& s) { return s.kind == SocketKind::Texture && s.role == codecs::InputRole::Surface; });
    std::optional<f32> mean = map == g.sockets.end() ? std::optional<f32>(additive ? 0.f : 1.f) : map_channel_mean(c, g, *map, channel);
    if (!mean) return v;
    v.map_mean = *mean;
    v.effective = additive ? std::clamp(*mean + v.shown, 0.f, 1.f) : std::max(v.shown * *mean, 0.001f);
    v.known = true;
    return v;
}

}  // namespace

EditedSocket socket_id_of(std::string_view property_label, Symbol64 handle) {
    const auto curated = std::ranges::find_if(kCuratedSockets, [&](const Curated& k) { return k.label == property_label; });
    return curated != std::end(kCuratedSockets) ? edited_socket(curated->id) : EditedSocket(SocketId{SocketKeyKind::Param, static_cast<u64>(handle)});
}

EditedSocket edited_socket_of(const Socket& s) { return s.id; }

const Socket* find_socket(const MaterialGraph& g, const EditedSocket& id) {
    const auto it = std::ranges::find(g.sockets, id, &Socket::id);
    return it != g.sockets.end() ? &*it : nullptr;
}
const Socket* find_socket(const MaterialGraph& g, std::string_view name) {
    const auto it = std::ranges::find_if(g.sockets, [name](const Socket& s) { return s.id == name; });
    return it != g.sockets.end() ? &*it : nullptr;
}
std::string shown_socket(const EditedSocket& s) { return s.key() ? shown_symbol(s.key()->value) : s.name(); }
std::string map_text(const std::optional<SocketId>& bound) { return bound ? saved_text(*bound) : std::string("default"); }

EffectiveValue effective_metal(const EditorController& c, const MaterialGraph& g) { return effective_of(c, g, "metal", 0, true); }
EffectiveValue effective_roughness(const EditorController& c, const MaterialGraph& g) { return effective_of(c, g, "roughness", 1, false); }

Result<MaterialGraph> material_graph(const EditorController& c, ResourceId id) {
    Result<Built> built = any_graph(c, id);
    if (!built.has_value()) return Result<MaterialGraph>(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
    return std::move(built.value().graph);
}

static Status set_material_owned(EditorController& c, const EditableMaterial& editable, std::span<const SocketWrite> writes);

Status set_material(EditorController& c, ResourceId id, std::span<const SocketWrite> writes) {
    return on_editable(c, id, "Edit material", [&](const EditableMaterial& own) { return set_material_owned(c, own, writes); });
}

// The graph without its maps, passes and users, which take a walk over the whole map: enough to write values, and a
// dragged slider writes one on every frame.
static Result<Built> value_graph(const EditorController& c, ResourceId id) {
    GraphParts parts;
    parts.summary.id = id;
    if (const std::optional<Body> own = find_body(c, id)) {
        std::optional<std::vector<u8>> bytes = c.document_material_bytes(id);
        if (!bytes) return any_graph(c, id);   // it says why
        parts.bytes = std::make_shared<const std::vector<u8>>(std::move(*bytes));
        parts.params = own->body->params;
        parts.summary.key = own->key();
    } else if (const std::optional<Custom> custom = find_custom(c, id)) {
        parts.bytes = Access::stock_material(c, custom->base());
        parts.params = custom->body->params;
        parts.summary.key = custom->key();
        parts.summary.base = custom->base();
    } else {
        return failed<Built>(no_custom());
    }
    return assemble_graph(std::move(parts));
}

static bool writes_a_value(const SocketWrite& w) {
    const bool map = w.texture || w.texture_key || w.bound || (w.id.key() && w.id.key()->kind == SocketKeyKind::Tex);
    return !map && w.id != "pass";
}

static Status set_material_owned(EditorController& c, const EditableMaterial& editable, std::span<const SocketWrite> writes) {
    const ResourceId id = editable.id();
    Result<Built> built = std::ranges::all_of(writes, writes_a_value) ? value_graph(c, id) : any_graph(c, id);
    if (!built.has_value()) {
        Status s;
        for (const Diagnostic& d : built.diagnostics()) s.add(d);
        return s;
    }
    const MaterialGraph& g = built.value().graph;
    const std::vector<u64>& targets = built.value().targets;
    const std::optional<Custom> m = find_custom(c, id);

    struct Planned {
        const Socket*             socket{};
        u64                       target{};
        std::optional<ResourceId> texture;   // tex:
        std::optional<u64>        map;       // map:
    };
    std::vector<Planned> plan(writes.size());
    const auto check = [&](std::size_t i) -> Status {
        const SocketWrite& w = writes[i];
        Planned& p = plan[i];
        const auto socket = std::ranges::find_if(g.sockets, [&](const Socket& s) { return s.id == w.id; });
        const std::string at = "Change " + std::to_string(i + 1) + (socket != g.sockets.end() ? " (" + socket->label + "): " : ": ");
        if (socket == g.sockets.end()) return refused("MAT.SOCKET.UNKNOWN", at + "this material has no such setting. Nothing was changed.");
        p.socket = &*socket;
        p.target = targets[static_cast<std::size_t>(socket - g.sockets.begin())];
        if (!socket->enabled) return refused("MAT.SOCKET.DISABLED", at + socket->why + " Nothing was changed.");
        if (socket->kind == SocketKind::Pass || socket->kind == SocketKind::Flag) {
            return refused("MAT.SOCKET.PASS", at + "change the pass with Rebase. Nothing was changed.");
        }
        const bool texture_socket = socket->kind == SocketKind::Texture;
        const bool texture_write = w.texture || w.texture_key || w.bound;
        if ((texture_socket && w.value) || (!texture_socket && texture_write)) {
            return refused("MAT.SOCKET.KIND", at + (texture_socket ? "this setting takes a map, not a value." : "this setting takes a value, not a map.") +
                                                  " Nothing was changed.");
        }
        if (w.value) {
            for (u8 k = 0; k < std::max<u8>(socket->count, 1); ++k) {
                const f32 v = (*w.value)[k];
                if (!std::isfinite(v) || v < socket->min) return refused("MAT.SOCKET.RANGE", at + "the value is out of range. Nothing was changed.");
            }
        }
        const std::optional<SocketId> map = w.bound             ? w.bound
                                            : w.texture_key ? std::optional<SocketId>(SocketId{SocketKeyKind::Map, *w.texture_key})
                                            : w.texture     ? parse_socket_id(*w.texture)
                                                            : std::nullopt;
        if (map && map->kind == SocketKeyKind::Tex) {
            const model::Resource* t = named(c.document(), model::ResourceKind::Texture, map->value);
            if (t == nullptr) return refused("MAT.SOCKET.TEXTURE", at + "that image is not in this project. Nothing was changed.");
            p.texture = t->id;
        } else if (map && map->kind == SocketKeyKind::Map) {
            p.map = map->value;
            bool found = false;
            for (const codecs::InputRole role : {codecs::InputRole::Albedo, codecs::InputRole::Normal, codecs::InputRole::Surface,
                                                 codecs::InputRole::Emissive, codecs::InputRole::Opacity, codecs::InputRole::Unknown}) {
                if (found || !p.map || (socket->role != codecs::InputRole::Unknown && role != socket->role)) continue;
                const std::vector<u64> maps = c.map_textures(role);
                found = std::ranges::binary_search(maps, *p.map);
            }
            if (!found) return refused("MAT.SOCKET.TEXTURE", at + "that is not a game map this level's materials use. Nothing was changed.");
        } else if (map || (w.texture && *w.texture != "default")) {
            return refused("MAT.SOCKET.TEXTURE", at + "name an image (tex:), a game map (map:) or default. Nothing was changed.");
        }
        return {};
    };
    // The pre-check makes the call all or nothing even when it joins an open group, where only the caller rolls back.
    const bool precheck = material_api_mutant() != MaterialApiMutant::NoPrecheck;
    if (precheck) {
        for (std::size_t i = 0; i < writes.size(); ++i) {
            if (Status s = check(i); !s.ok()) return s;
        }
    }

    Group group(c, "Edit material", writes.size());
    codecs::MaterialRef ref{g.summary.key, g.summary.id};
    if (material_api_mutant() == MaterialApiMutant::BaseKeyedSet) ref = {g.summary.base, std::nullopt};
    const std::string label = "Edit material";
    for (std::size_t i = 0; i < writes.size(); ++i) {
        if (!precheck) {
            if (Status s = check(i); !s.ok()) return s;
        }
        const Planned& p = plan[i];
        const SocketWrite& w = writes[i];
        const Symbol64 target{p.target};
        Status s;
        if (p.socket->kind != SocketKind::Texture) {
            s = w.value ? c.set_material_param(ref, codecs::EditScope::Everywhere, target, *w.value)
                        : c.reset_material_param(ref, codecs::EditScope::Everywhere, target);
        } else if (!m) {
            s = write_body_texture(c, editable, target, p.texture, p.map);
        } else if (p.texture) {
            const model::Resource* r = named(c.document(), model::ResourceKind::MaterialEdit, ref.stock);
            const auto* current = r != nullptr ? std::get_if<model::MaterialEditBody>(&r->body) : nullptr;
            model::MaterialEditBody next = current != nullptr ? *current : *m->body;
            std::erase_if(next.textures, [&](const model::TextureBinding& b) { return b.input_name == target; });
            std::erase_if(next.stock_textures, [&](const auto& b) { return b.first == target; });
            std::erase_if(next.texture_tints, [&](const model::TextureTint& t) { return t.input == target; });
            model::TextureBinding binding;
            binding.input_name = target;
            binding.texture = *p.texture;
            next.textures.push_back(binding);
            s = Access::write_edit(c, ref.stock, std::move(next), label);
        } else if (p.map) {
            s = c.use_map_texture(ref, codecs::EditScope::Everywhere, target, *p.map);
        } else {
            s = c.reset_material_texture(ref, codecs::EditScope::Everywhere, target);
        }
        if (!s.ok()) return s;
        // The write that changed something took the own copy (FWR-167 B2): the next writes name the copy.
        if (const ResourceId now = current_target(c, editable); !m && ref.document && now != *ref.document) {
            if (const model::Resource* copy = model::find_resource(c.document(), now)) ref = {static_cast<u64>(copy->name), now};
        }
    }
    group.commit();
    return {};
}

static Status rebase_material_owned(EditorController& c, const EditableMaterial& editable, MaterialPass pass, bool drop);

Status rebase_material(EditorController& c, ResourceId id, MaterialPass pass, bool drop) {
    return on_editable(c, id, "Change pass", [&](const EditableMaterial& own) { return rebase_material_owned(c, own, pass, drop); });
}

static Status rebase_material_owned(EditorController& c, const EditableMaterial& editable, MaterialPass pass, bool drop) {
    const ResourceId id = editable.id();
    if (const std::optional<Body> b = find_body(c, id)) return rebase_body_pass(c, editable, *b, pass);
    const std::optional<Custom> m = find_custom(c, id);
    if (!m) return no_custom();
    const std::optional<codecs::ShadersetRowKey> key_row = Access::material_row(c, m->key());
    if (!key_row) return refused("MAT.REBASE.NO_ROW", "No shader is known for this material, so there is nothing to rebase onto.");
    const importers::ShadersetRow row{key_row->shaderset, key_row->element};
    const LevelList level = c.level_materials();
    std::vector<RowMaterial> candidates = row_materials(c, level, row);
    u32 in_use = 0;
    if (const Result<Built> now = build_graph(c, id); now.has_value()) in_use = caps_in_use(now.value().graph);
    if (in_use != 0) fill_caps(c, level, candidates, pass);
    const RowMaterial* best = pick_template(candidates, pass, in_use);
    if (best == nullptr) return refused("MAT.REBASE.NO_TARGET", std::string("No game material draws this shader ") + pass_name(pass) + ".");
    if (best->key == m->base()) return {};
    const std::shared_ptr<const std::vector<u8>> bytes = Access::stock_material(c, best->key);
    const std::optional<codecs::MaterialResource> res = decode(bytes);
    const Result<model::Sha256> sha = bytes ? persist::sha256(*bytes) : Result<model::Sha256>(std::vector<Diagnostic>{});
    if (!res || !sha.has_value()) return refused("MAT.STOCK.MISSING", "The game material to rebase onto can't be read.");
    std::unordered_set<u64> handles;
    for (const codecs::PropertyInfo& p : codecs::material_properties(*res, nullptr)) handles.insert(static_cast<u64>(p.name));
    model::MaterialEditBody next = *m->body;
    std::string dropped;
    std::size_t drops = 0;
    for (const model::MaterialParam& p : next.params) {
        if (handles.contains(static_cast<u64>(p.name))) continue;
        dropped += (drops++ == 0 ? "" : ", ") + foundation::id_name(static_cast<u64>(p.name), foundation::IdKind::Field);
    }
    if (drops > 0 && !drop) {
        return refused("MAT.REBASE.DROPS", "Changing the pass drops " + std::to_string(drops) + (drops == 1 ? " setting" : " settings") +
                                               " the new game material doesn't have: " + dropped + ". Change anyway to drop them.");
    }
    std::erase_if(next.params, [&](const model::MaterialParam& p) { return !handles.contains(static_cast<u64>(p.name)); });
    next.base = Symbol64{best->key};
    next.base_sha = sha.value();
    codecs::MaterialResource trial = *res;
    if (Status applied = codecs::apply_material_params(trial, next.params); !applied.ok()) return applied;
    Group group(c, "Change pass", hooked(1));
    mated::UvHook uv(c, std::span(&id, 1));
    Status s = Access::write_edit(c, m->key(), std::move(next), "Change pass");
    if (s.ok()) s = uv.finish();
    if (s.ok()) group.commit();
    return s;
}

namespace {

// FWR-174: the targets' slots are `reads`, read for them in one read_slots call.
std::vector<TargetFit> fit_targets(const EditorController& c, std::span<const AssignTarget> targets, ResourceId id,
                                   std::span<const EditorController::SlotRead> reads, SlotChoices& choices) {
    std::vector<TargetFit> out;
    const std::optional<Custom> m = find_custom(c, id);
    const std::optional<Body> own = m || detail::g_edit_only_lookup ? std::nullopt : find_body(c, id);
    const GameJudgement judged = own ? judge_game_material(c, own->key()) : GameJudgement{};
    out.reserve(targets.size());
    for (std::size_t i = 0; i < targets.size(); ++i) {
        TargetFit fit;
        if (m) {
            fit = fit_one(c, choices, targets[i], reads[i], m->base());
        } else if (own) {
            fit = fit_own(c, choices, targets[i], reads[i], *own, judged);
        } else {
            fit.code = "MAT.CUSTOM.UNKNOWN";
            fit.why = "That is not one of this project's custom materials.";
        }
        fit.target = i;
        out.push_back(std::move(fit));
    }
    return out;
}

}  // namespace

std::vector<TargetFit> assignment_fit(const EditorController& c, std::span<const AssignTarget> targets, ResourceId id) {
    SlotChoices choices(c);
    return fit_targets(c, targets, id, read_targets(c, targets), choices);
}

namespace detail {
// material_preflight.cpp: assignment_fit for each material's targets, with every target's slots read in one call.
std::vector<std::vector<TargetFit>> assignment_fits(const EditorController& c, std::span<const ResourceId> ids,
                                                    std::span<const std::vector<AssignTarget>> targets) {
    std::vector<AssignTarget> all;
    for (const std::vector<AssignTarget>& each : targets) all.insert(all.end(), each.begin(), each.end());
    const std::vector<EditorController::SlotRead> reads = read_targets(c, all);
    SlotChoices choices(c);
    std::vector<std::vector<TargetFit>> fits;
    fits.reserve(ids.size());
    std::size_t first = 0;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        if (targets[i].empty()) {
            fits.emplace_back();
            continue;
        }
        fits.push_back(fit_targets(c, targets[i], ids[i], std::span(reads).subspan(first, targets[i].size()), choices));
        first += targets[i].size();
    }
    return fits;
}
}  // namespace detail

Status assign_material(EditorController& c, std::span<const AssignTarget> targets, ResourceId id, codecs::EditScope scope) {
    const std::optional<Custom> m = find_custom(c, id);
    const std::optional<Body> own = m ? std::nullopt : find_body(c, id);
    if (!m && !own) return no_custom();
    for (const TargetFit& fit : assignment_fit(c, targets, id)) {
        if (!fit.fits) return refused(fit.code, (targets.size() > 1 ? "Target " + std::to_string(fit.target + 1) + ": " : std::string()) + fit.why);
    }
    // An imported model's material fits only the slots that draw it already: nothing to write.
    if (!m && !ui::game_material_of(c, own->key())) return {};
    const u64 key = m ? m->key() : own->key();
    // A swap makes several writes (make unique, the model copy, the run rows): always under one owner.
    Group group(c, "Assign material", 2, material_api_mutant() == MaterialApiMutant::OwnScopeInAction);
    mated::UvHook uv(c, std::span(&id, 1));
    Status done;
    const auto keep = [&done](const Status& s) {
        for (const Diagnostic& d : s.diagnostics()) done.add(d);
        return s.ok();
    };
    const std::vector<EditorController::SlotRead>              reads = read_targets(c, targets);
    std::map<ActorId, std::pair<u64, std::set<u32>>>           changes;   // per static prop: its model and the slots
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (!reads[i].import) {
            const Resolved r = resolve(targets[i], reads[i]);
            auto& [model, slots] = changes[*targets[i].prop];
            model = reads[i].placed.value_or(0);
            slots.insert(r.slots.begin(), r.slots.end());
            continue;
        }
        const Resolved r = resolve(c, targets[i]);   // read again: a swap can merge two slots of an imported model
        for (const u32 slot : r.slots) {
            if (const Status s = Access::swap_import(c, r.import->first, r.import->second, slot, key, r.submesh); !keep(s)) return s;
        }
    }
    // Props of one model that change the same slots are written together, so they share one copy of the model.
    std::map<std::pair<u64, std::set<u32>>, std::vector<ActorId>> together;
    for (const auto& [prop, change] : changes) together[change].push_back(prop);
    for (const auto& [change, props] : together) {
        for (const u32 slot : change.second) {
            if (const Status s = c.swap_prop_material(props, slot, key, scope); !keep(s)) return s;
        }
    }
    if (Status s = uv.finish(); !s.ok()) return s;
    group.commit();
    return done;
}

WornTargets targets_wearing(const EditorController& c, u64 worn, codecs::EditScope scope) {
    const std::span<const ActorId> selected = c.selection().actors();
    const auto                     slots = c.prop_material_slots(selected);
    const auto                     is_locked = [&](ActorId id) { return c.visibility().locked.contains(static_cast<u32>(id)); };
    WornTargets                    out;
    std::map<ActorId, bool>        changing;   // and whether its model is imported
    for (std::size_t i = 0; i < selected.size(); ++i) {
        const auto at = std::ranges::find(slots[i], worn, &EditorController::PropMaterialSlot::material);
        if (at == slots[i].end()) continue;
        if (is_locked(selected[i])) {
            ++out.locked;
            continue;
        }
        out.targets.push_back({.prop = selected[i], .slot_material = worn});
        changing.emplace(selected[i], at->imported);
    }
    const auto refuse = [&](WornTargets::Refusal why) {
        out.targets.clear();
        out.refusal = why;
        return out;
    };
    if (out.targets.empty()) return refuse(out.locked > 0 ? WornTargets::Refusal::AllLocked : WornTargets::Refusal::NoneFits);

    const bool everywhere = scope == codecs::EditScope::Everywhere;
    if (!everywhere && std::ranges::none_of(changing, [](const auto& each) { return each.second; })) return out;
    const codecs::RestModels rest(c.document());
    const auto               model_of = [&](const model::Actor& actor) -> std::optional<u64> {
        const std::vector<importers::DrawnModel> drawn = importers::listed_models(rest, actor);
        return drawn.empty() ? std::nullopt : std::optional<u64>(drawn.front().asset);
    };
    std::set<u64> whole_models;   // changed on every object that draws them
    for (const model::Actor& actor : c.document().actors) {
        const auto at = changing.find(actor.id);
        if (at == changing.end() || !(everywhere || at->second)) continue;
        if (const std::optional<u64> drawn = model_of(actor)) whole_models.insert(*drawn);
    }
    bool locked_copy = false;
    for (const model::Actor& actor : c.document().actors) {
        if (changing.contains(actor.id)) continue;
        const std::optional<u64> drawn = model_of(actor);
        if (!drawn || !whole_models.contains(*drawn)) continue;
        if (is_locked(actor.id)) locked_copy = true;
        else if (!everywhere) return refuse(WornTargets::Refusal::SharedImport);
    }
    return locked_copy ? refuse(WornTargets::Refusal::LockedCopy) : out;
}

std::optional<ResourceId> import_mesh_of(const EditorController& c, ActorId prop) {
    const std::optional<std::pair<u64, bool>> drawn = Access::drawn_import_of(c, prop);
    if (!drawn) return std::nullopt;
    for (const model::Resource& r : c.document().resources) {
        if (r.kind == model::ResourceKind::Mesh && static_cast<u64>(r.name) == drawn->first) return r.id;
    }
    return std::nullopt;
}

static Status rename_material_owned(EditorController& c, const EditableMaterial& editable, std::string label);

Status rename_material(EditorController& c, ResourceId id, std::string label) {
    return on_editable(c, id, "Rename material", [&](const EditableMaterial& own) { return rename_material_owned(c, own, std::move(label)); });
}

static Status rename_material_owned(EditorController& c, const EditableMaterial& editable, std::string label) {
    const ResourceId id = editable.id();
    if (const std::optional<Body> b = find_body(c, id)) {
        // No name and an empty name read the same, so renaming one to the other changes nothing (FWR-167 B2).
        if (b->body->label.value_or(std::string()) == label) return {};
        model::MaterialBody next = *b->body;
        next.label = std::move(label);
        Group group(c, "Rename material", 1);
        Status s = Access::write_body(c, editable, std::move(next), "Rename material");
        if (s.ok()) group.commit();
        return s;
    }
    const std::optional<Custom> m = find_custom(c, id);
    if (!m) return no_custom();
    if (*m->body->label == label) return {};
    model::MaterialEditBody next = *m->body;
    next.label = std::move(label);
    Group group(c, "Rename material", 1);
    Status s = Access::write_edit(c, m->key(), std::move(next), "Rename material");
    if (s.ok()) group.commit();
    return s;
}

Status delete_material(EditorController& c, ResourceId id) {
    const std::optional<Custom> m = find_custom(c, id);
    const std::optional<Body> own = m ? std::nullopt : find_body(c, id);
    if (!m && !own) return no_custom();
    const MaterialSummary s = m ? summarise(c, c.level_materials(), *m) : summarise_body(c, *own);
    if (s.users > 0) {
        const std::string name = s.label.empty() ? "This material" : s.label;
        return refused("MAT.CUSTOM.IN_USE", name + " is drawn by " + std::to_string(s.users) + (s.users == 1 ? " object" : " objects") +
                                                ". Replace it on them first (Replace with...), then delete it.");
    }
    std::vector<persist::ResourceChange> changes{{id, std::nullopt}};
    for (const model::TextureBinding& b : *bound_textures(m ? *m->resource : *own->resource)) {
        const bool listed = std::ranges::any_of(changes, [&](const persist::ResourceChange& ch) { return ch.id == b.texture; });
        if (!listed && !Access::texture_bound_elsewhere(c, b.texture, id)) changes.push_back({b.texture, std::nullopt});
    }
    Group group(c, "Delete material", 1);
    Status done = Access::apply(c, persist::author_resource_set(c.document(), changes, "Delete material"), "Delete material");
    if (done.ok()) group.commit();
    return done;
}

Status delete_unused_materials(EditorController& c) {
    if (!c.session().is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const LevelList level = c.level_materials();
    std::vector<persist::ResourceChange> changes;
    std::vector<ResourceId> removed;
    for (const model::Resource& r : c.document().resources) {
        std::optional<u32> users;
        if (const std::optional<Custom> m = find_custom(c, r.id)) users = summarise(c, level, *m).users;
        else if (const std::optional<Body> b = find_body(c, r.id)) users = summarise_body(c, *b).users;
        if (users != 0u) continue;
        changes.push_back({r.id, std::nullopt});
        removed.push_back(r.id);
    }
    for (const ResourceId id : removed) {
        for (const model::TextureBinding& b : *bound_textures(*model::find_resource(c.document(), id))) {
            const bool listed = std::ranges::any_of(changes, [&](const persist::ResourceChange& ch) { return ch.id == b.texture; });
            // Bound only by materials being removed: texture_bound_elsewhere excludes one owner, so check the rest here.
            bool elsewhere = false;
            for (const model::Resource& other : c.document().resources) {
                const std::vector<model::TextureBinding>* bound = bound_textures(other);
                if (bound == nullptr || std::ranges::find(removed, other.id) != removed.end()) continue;
                elsewhere = elsewhere || std::ranges::any_of(*bound, [&](const model::TextureBinding& x) { return x.texture == b.texture; });
            }
            if (!listed && !elsewhere && !Access::texture_bound_elsewhere(c, b.texture, id)) changes.push_back({b.texture, std::nullopt});
        }
    }
    if (changes.empty()) return {};
    Group group(c, "Delete unused materials", 1);
    Status done = Access::apply(c, persist::author_resource_set(c.document(), changes, "Delete unused materials"), "Delete unused materials");
    if (done.ok()) group.commit();
    return done;
}

std::size_t project_material_count(const EditorController& c) {
    if (!c.session().is_open()) return 0;
    return static_cast<std::size_t>(std::ranges::count_if(c.document().resources, [](const model::Resource& r) {
        const auto* edit = std::get_if<model::MaterialEditBody>(&r.body);
        return edit != nullptr ? edit->label.has_value() : std::holds_alternative<model::MaterialBody>(r.body);
    }));
}

std::vector<MaterialSummary> project_materials(const EditorController& c) {
    std::vector<MaterialSummary> out;
    if (project_material_count(c) == 0) return out;   // level_materials() reads every model of the map the first time
    const LevelList level = c.level_materials();
    for (const model::Resource& r : c.document().resources) {
        if (const std::optional<Custom> m = find_custom(c, r.id)) out.push_back(summarise(c, level, *m));
        else if (const std::optional<Body> b = find_body(c, r.id)) out.push_back(summarise_body(c, *b));
    }
    return out;
}

std::string numbered_material_name(std::string name, std::span<const std::string> taken) {
    while (name.starts_with("Copy of ")) name.erase(0, 8);
    if (const std::size_t end = name.find_last_not_of("0123456789"); end != std::string::npos && end + 1 < name.size() && name[end] == ' ') name.resize(end);
    int n = 2;
    while (std::ranges::find(taken, name + " " + std::to_string(n)) != taken.end()) ++n;
    return name + " " + std::to_string(n);
}

std::string free_material_name(const EditorController& c, std::string name) {
    std::vector<std::string> taken;
    for (MaterialSummary& m : project_materials(c)) taken.push_back(std::move(m.label));
    return numbered_material_name(std::move(name), taken);
}

namespace {

// ── P2: faces of an imported model (§5.6, F8, F9).

struct FacesOf {
    const model::Resource* mesh{};
    const model::MeshBody* body{};
    std::vector<u8>        chosen;   // per triangle of the part
    std::size_t            count{};
};

Result<FacesOf> faces_of(const EditorController& c, ResourceId mesh, u32 part, std::span<const u32> triangles) {
    FacesOf f;
    f.mesh = c.session().is_open() ? model::find_resource(c.document(), mesh) : nullptr;
    f.body = f.mesh != nullptr && f.mesh->kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&f.mesh->body) : nullptr;
    if (f.body == nullptr) return failed<FacesOf>(refused("E_ARGS", "That is not an imported model's mesh."));
    if (part >= f.body->submeshes.size()) return failed<FacesOf>(refused("E_ARGS", "The mesh has no part " + std::to_string(part + 1) + "."));
    const u32 in_part = f.body->submeshes[part].index_count / 3;
    if (triangles.empty()) return failed<FacesOf>(refused("E_ARGS", "Choose at least one face."));
    f.chosen.assign(in_part, 0);
    for (const u32 t : triangles) {
        if (t >= in_part) return failed<FacesOf>(refused("E_ARGS", "Face " + std::to_string(t) + " is not in that part."));
        f.count += f.chosen[t] == 0 ? 1 : 0;
        f.chosen[t] = 1;
    }
    return f;
}

// `extra` lands at the end of submesh `part`'s range; every later submesh moves along.
std::vector<u32> indices_with(const model::MeshBody& body, std::vector<model::MeshSubmesh>& submeshes, u32 part,
                              const std::vector<u8>& dropped, std::span<const u32> extra) {
    std::vector<u32> out;
    out.reserve(body.indices.size() + extra.size());
    for (std::size_t k = 0; k < submeshes.size(); ++k) {
        model::MeshSubmesh& s = submeshes[k];
        const std::size_t first = out.size();
        for (u32 t = 0; t < s.index_count / 3; ++t) {
            if (k == part && !dropped.empty() && dropped[t] != 0) continue;
            const std::size_t at = std::size_t{s.first_index} + std::size_t{t} * 3;
            out.insert(out.end(), body.indices.begin() + static_cast<std::ptrdiff_t>(at), body.indices.begin() + static_cast<std::ptrdiff_t>(at + 3));
        }
        if (k == part) out.insert(out.end(), extra.begin(), extra.end());
        s.first_index = static_cast<u32>(first);
        s.index_count = static_cast<u32>(out.size() - first);
    }
    return out;
}

Status write_mesh(EditorController& c, const model::Resource& mesh, model::MeshBody next, const std::string& label) {
    persist::ResourceChange change{mesh.id, model::ModelFragment{std::move(next)}};
    return Access::apply(c, persist::author_resource_set(c.document(), std::span(&change, 1), label), label);
}

enum class FaceRecordEdit : u8 { Add, Remove };

void edit_face_records(std::vector<FaceOverride>& records, u32 part, std::span<const FaceOverride> faces, FaceRecordEdit edit) {
    std::set<std::pair<u64, bool>> named;
    std::vector<FaceOverride>      added;
    for (FaceOverride f : faces) {
        f.part = part;
        if (named.insert({f.triangle_key, f.back_face}).second && edit == FaceRecordEdit::Add) added.push_back(f);
    }
    std::erase_if(records, [&](const FaceOverride& o) { return o.part == part && named.contains({o.triangle_key, o.back_face}); });
    records.insert(records.end(), added.begin(), added.end());
    std::ranges::stable_sort(records, [](const FaceOverride& a, const FaceOverride& b) {
        return std::tie(a.part, a.back_face, a.material) < std::tie(b.part, b.back_face, b.material);
    });
}

// The import records are not part of the Document, so the faces a mesh write adds or takes out leave and come back
// with its command: undo and a rolled-back step restore them, and re-import replays only what the mesh still has.
class FaceRecordStep final : public model::Command {
public:
    struct Faces {
        std::string               record;
        std::vector<FaceOverride> before, after;
    };
    FaceRecordStep(std::unique_ptr<model::Command> inner, ImportSources& records, std::vector<Faces> faces)
        : inner_(std::move(inner)), records_(records), faces_(std::move(faces)) {}
    void apply(model::DocumentEditor& e) override {
        inner_->apply(e);
        put(&Faces::after);
    }
    void revert(model::DocumentEditor& e) override {
        inner_->revert(e);
        put(&Faces::before);
    }
    std::string label() const override { return inner_->label(); }
    CommandId   coalesce_key() const override { return inner_->coalesce_key(); }
    std::size_t approx_bytes() const override {
        std::size_t bytes = inner_->approx_bytes();
        for (const Faces& f : faces_) bytes += (f.before.size() + f.after.size()) * sizeof(FaceOverride);
        return bytes;
    }

private:
    void put(std::vector<FaceOverride> Faces::*side) {
        for (const Faces& f : faces_) {
            const auto record = std::ranges::find(records_, f.record, &ImportSource::name);
            if (record != records_.end()) record->faces = f.*side;
        }
    }
    std::unique_ptr<model::Command> inner_;
    ImportSources&                  records_;
    std::vector<Faces>              faces_;
};

Status write_mesh_with_records(EditorController& c, const model::Resource& mesh, model::MeshBody next,
                               std::span<const FaceOverride> faces, FaceRecordEdit edit, const std::string& label) {
    ImportSources&                     records = Access::import_records(c);
    std::vector<FaceRecordStep::Faces> changed;
    for (const ImportSource& s : records) {
        const auto part = std::ranges::find(s.meshes, static_cast<u64>(mesh.name));
        if (part == s.meshes.end()) continue;
        FaceRecordStep::Faces& f = changed.emplace_back(FaceRecordStep::Faces{s.name, s.faces, s.faces});
        edit_face_records(f.after, static_cast<u32>(part - s.meshes.begin()), faces, edit);
    }
    persist::ResourceChange change{mesh.id, model::ModelFragment{std::move(next)}};
    Result<persist::AuthoredCommand> authored = persist::author_resource_set(c.document(), std::span(&change, 1), label);
    if (authored.has_value() && !changed.empty()) {
        authored.value().command = std::make_unique<FaceRecordStep>(std::move(authored.value().command), records, std::move(changed));
    }
    return Access::apply(c, std::move(authored), label);
}

Status apply_patch(EditorController& c, const model::BodyPatch& patch, const std::string& label) {
    const model::Resource* target = named(c.document(), patch.kind, static_cast<u64>(patch.name));
    if (target == nullptr) return refused("E_ARGS", "The level's table for this model is missing.");
    return Access::apply(c, persist::author_set_resource_body(target->id, target->name, patch.after, patch.before, label), label);
}

}  // namespace

Status assign_import_faces(EditorController& c, ResourceId mesh, u32 part, std::span<const u32> triangles, ResourceId material) {
    Result<FacesOf> faces = faces_of(c, mesh, part, triangles);
    if (!faces.has_value()) return status_of(faces);
    const FacesOf& f = faces.value();
    const std::string label = "Assign material to faces";
    MaterialAction action(c, label);
    mated::UvHook uv(c, std::span(&material, 1));
    std::optional<u32> submesh = part;
    const model::Resource* chosen_material = model::find_resource(c.document(), material);
    std::vector<FaceOverride> recorded;
    const model::MeshSubmesh& in_part = f.body->submeshes[part];
    for (u32 t = 0; t < f.chosen.size() && chosen_material != nullptr; ++t) {
        if (f.chosen[t] == 0) continue;
        const std::size_t at = std::size_t{in_part.first_index} + std::size_t{t} * 3;
        const std::vector<Vec3>& p = f.body->positions;
        recorded.push_back({0, triangle_key(p[f.body->indices[at]], p[f.body->indices[at + 1]], p[f.body->indices[at + 2]]),
                            static_cast<u64>(chosen_material->name), false});
    }
    const bool regrouped = f.count < f.chosen.size();
    const u64 mesh_name = static_cast<u64>(f.mesh->name);
    if (f.count < f.chosen.size()) {
        // Regroup: the chosen triangles become a new last submesh, vertices unchanged, so the lightmap UVs stand.
        const u64 name = static_cast<u64>(f.mesh->name);
        std::vector<importers::ShadersetRow> run;
        if (Result<std::vector<importers::ShadersetRowUser>> users = importers::level_shaderset_row_users(c.document()); users.has_value()) {
            std::vector<importers::ShadersetRowUser> mine;
            for (const importers::ShadersetRowUser& u : users.value()) {
                if (u.model == name) mine.push_back(u);
            }
            std::ranges::sort(mine, {}, &importers::ShadersetRowUser::index);
            for (const importers::ShadersetRowUser& u : mine) run.push_back(u.row);
        }
        model::MeshBody next = *f.body;
        std::vector<u32> moved;
        moved.reserve(f.count * 3);
        const model::MeshSubmesh& from = f.body->submeshes[part];
        for (u32 t = 0; t < f.chosen.size(); ++t) {
            if (f.chosen[t] == 0) continue;
            const auto at = static_cast<std::ptrdiff_t>(std::size_t{from.first_index} + std::size_t{t} * 3);
            moved.insert(moved.end(), f.body->indices.begin() + at, f.body->indices.begin() + at + 3);
        }
        next.indices = indices_with(*f.body, next.submeshes, part, f.chosen, {});
        next.submeshes.push_back({static_cast<u32>(next.indices.size()), static_cast<u32>(moved.size()), from.material});
        next.indices.insert(next.indices.end(), moved.begin(), moved.end());
        submesh = static_cast<u32>(next.submeshes.size() - 1);
        // write_mesh replaces the body f.body points at; the run is judged against the old submesh count.
        const bool run_matches = run.size() == f.body->submeshes.size();
        if (Status s = write_mesh(c, *f.mesh, std::move(next), label); !s.ok()) return s;
        if (run_matches) {
            run.push_back(run[part]);
            // A short run is refused by assign_material's CB.SI.RUN gate; only a long one gets past it.
            if (g_mutant_faces_run_extra_row) run.push_back(run[part]);
            Result<std::optional<model::BodyPatch>> patch = importers::set_model_shaderset_run(c.document(), name, run);
            if (!patch.has_value()) return status_of(patch);
            if (patch.value()) {
                if (Status s = apply_patch(c, *patch.value(), label); !s.ok()) return s;
            }
        }
    }
    const AssignTarget target{.mesh = mesh, .submesh = submesh};
    Status s = assign_material(c, std::span(&target, 1), material, codecs::EditScope::Everywhere);
    if (s.ok()) s = uv.finish();
    if (s.ok()) {
        action.commit();
        c.record_face_overrides(mesh_name, recorded, regrouped);
    }
    return s;
}

Status assign_stock_faces(EditorController& c, ActorId prop, SplitRequest faces, ResourceId material) {
    if (faces.faces.empty()) return refused("E_ARGS", "Choose at least one face.");
    faces.actor = prop;
    faces.delete_faces = false;
    MaterialAction action(c, "Assign material to faces");
    if (Status s = c.start_split(std::move(faces)); !s.ok()) return s;
    if (Status s = c.apply_split(); !s.ok()) return s;
    const std::optional<ActorId> piece = c.selection().primary();
    if (!piece || *piece == prop) return refused("E_ARGS", "The split made no piece to assign.");
    std::vector<AssignTarget> targets;
    const std::size_t piece_slots = c.prop_material_slots(*piece).size();
    for (u32 slot = 0; slot < piece_slots; ++slot) targets.push_back({.prop = *piece, .slot = slot});
    Status s = assign_material(c, targets, material, codecs::EditScope::Everywhere);
    if (s.ok()) action.commit();
    return s;
}

Status add_back_faces(EditorController& c, ResourceId mesh, u32 part, std::span<const u32> triangles) {
    Result<FacesOf> faces = faces_of(c, mesh, part, triangles);
    if (!faces.has_value()) return status_of(faces);
    const FacesOf& f = faces.value();
    const model::MeshBody& body = *f.body;
    model::MeshBody next = body;
    // Flipped normals need their own vertices: same position and UVs, negated normal and tangent (w stays +1).
    constexpr u32 kUnmapped = ~u32{0};
    std::vector<u32> twin(body.positions.size(), kUnmapped);
    const auto twin_of = [&](u32 v) {
        if (twin[v] != kUnmapped) return twin[v];
        twin[v] = static_cast<u32>(next.positions.size());
        next.positions.push_back(body.positions[v]);
        if (v < body.normals.size()) next.normals.push_back({-body.normals[v].x, -body.normals[v].y, -body.normals[v].z});
        if (v < body.tangents.size()) next.tangents.push_back({-body.tangents[v].x, -body.tangents[v].y, -body.tangents[v].z, body.tangents[v].w});
        if (v < body.uv0.size()) next.uv0.push_back(body.uv0[v]);
        if (v < body.uv1_lightmap.size()) next.uv1_lightmap.push_back(body.uv1_lightmap[v]);
        if (v < body.colors_rgba8.size()) next.colors_rgba8.push_back(body.colors_rgba8[v]);
        return twin[v];
    };
    std::vector<u32> reversed;
    std::vector<FaceOverride> generated;   // keyed as the reversed triangles; the mesh export leaves them out (N7)
    reversed.reserve(f.count * 3);
    const model::MeshSubmesh& from = body.submeshes[part];
    for (u32 t = 0; t < f.chosen.size(); ++t) {
        if (f.chosen[t] == 0) continue;
        const std::size_t at = std::size_t{from.first_index} + std::size_t{t} * 3;
        const u32 a = body.indices[at], b = body.indices[at + 1], d = body.indices[at + 2];
        if (g_mutant_back_faces_same_winding) reversed.insert(reversed.end(), {twin_of(a), twin_of(b), twin_of(d)});
        else reversed.insert(reversed.end(), {twin_of(a), twin_of(d), twin_of(b)});
        const std::size_t back = reversed.size() - 3;
        generated.push_back({0, triangle_key(next.positions[reversed[back]], next.positions[reversed[back + 1]], next.positions[reversed[back + 2]]), 0, true});
    }
    if (next.positions.size() > importers::kMaxPartVertices) {
        return refused("UI.FACES.TOO_MANY_VERTICES", "Back faces would take this part past " + std::to_string(importers::kMaxPartVertices) +
                                                         " vertices, the most one part can hold. Choose fewer faces.");
    }
    next.indices = indices_with(body, next.submeshes, part, {}, reversed);
    // The copied lightmap UVs overlap their fronts, so the unwrap charts the whole part again (FACTS_P0 U-12).
    if (importers::mesh::ensure_lightmap_uv(next).origin == importers::mesh::LightmapUvOrigin::None) {
        return refused("UI.FACES.UNWRAP", "The lightmap unwrap could not chart the part with back faces, so nothing was changed.");
    }
    const std::string label = "Add back faces";
    MaterialAction action(c, label);
    const auto vertices = static_cast<u32>(next.positions.size());
    if (Status s = write_mesh_with_records(c, *f.mesh, std::move(next), generated, FaceRecordEdit::Add, label); !s.ok()) return s;
    Result<std::vector<model::BodyPatch>> rows = importers::resize_model_lightmap_rows(c.document(), static_cast<u64>(f.mesh->name), vertices);
    if (!rows.has_value()) return status_of(rows);
    for (const model::BodyPatch& patch : rows.value()) {
        if (Status s = apply_patch(c, patch, label); !s.ok()) return s;
    }
    action.commit();
    return {};
}

namespace {
// Drops the vertices no index reads, keeping the rest in order; a stream shorter than the positions stays as short.
void drop_unused_vertices(model::MeshBody& body) {
    constexpr u32 kGone = ~u32{0};
    std::vector<u32> remap(body.positions.size(), kGone);
    for (const u32 v : body.indices) remap[v] = 0;
    u32 kept = 0;
    for (u32& slot : remap) {
        if (slot != kGone) slot = kept++;
    }
    if (kept == body.positions.size()) return;
    const auto squeeze = [&](auto& stream) {
        std::size_t out = 0;
        for (std::size_t v = 0; v < stream.size(); ++v) {
            if (remap[v] != kGone) stream[out++] = stream[v];
        }
        stream.resize(out);
    };
    squeeze(body.positions);
    squeeze(body.normals);
    squeeze(body.tangents);
    squeeze(body.uv0);
    squeeze(body.uv1_lightmap);
    squeeze(body.colors_rgba8);
    for (u32& v : body.indices) v = remap[v];
}

// Takes out back faces add_back_faces made, with the vertices only they used. One undo entry.
Status remove_back_faces(EditorController& c, ResourceId mesh, u32 part, std::span<const u32> triangles) {
    Result<FacesOf> faces = faces_of(c, mesh, part, triangles);
    if (!faces.has_value()) return status_of(faces);
    const FacesOf& f = faces.value();
    const model::MeshBody& body = *f.body;
    const model::MeshSubmesh& from = body.submeshes[part];
    std::vector<FaceOverride> removed;
    removed.reserve(f.count);
    for (u32 t = 0; t < f.chosen.size(); ++t) {
        if (f.chosen[t] == 0) continue;
        const std::size_t at = std::size_t{from.first_index} + std::size_t{t} * 3;
        const Vec3& a = body.positions[body.indices[at]];
        const Vec3& b = body.positions[body.indices[at + 1]];
        const Vec3& d = body.positions[body.indices[at + 2]];
        removed.push_back({0, triangle_key(a, b, d), 0, true});
    }
    const std::string label = "Both sides off";
    const u64 mesh_name = static_cast<u64>(f.mesh->name);
    if (!g_mutant_both_sides_faces_left) {
        model::MeshBody next = body;
        next.indices = indices_with(body, next.submeshes, part, f.chosen, {});
        drop_unused_vertices(next);
        const auto vertices = static_cast<u32>(next.positions.size());
        MaterialAction action(c, label);
        if (Status s = write_mesh_with_records(c, *f.mesh, std::move(next), removed, FaceRecordEdit::Remove, label); !s.ok()) return s;
        Result<std::vector<model::BodyPatch>> rows = importers::resize_model_lightmap_rows(c.document(), mesh_name, vertices);
        if (!rows.has_value()) return status_of(rows);
        for (const model::BodyPatch& patch : rows.value()) {
            if (Status s = apply_patch(c, patch, label); !s.ok()) return s;
        }
        action.commit();
    }
    return {};
}

// A part drawing the material: its front triangles still without a back face, and its generated back faces.
struct SidedPart {
    ResourceId       mesh{};
    u32              part{};
    std::vector<u32> bare_fronts, backs;
    u32              fronts{};
};

// The mesh is the record of its back faces: a triangle whose reversed twin comes earlier in its part is that twin's
// back face (add_back_faces appends them after the fronts). Every model the user owns reads the same way, whether an
// import record holds it or not, and the state saves and reopens with the geometry.
std::vector<SidedPart> sided_parts(const EditorController& c, ResourceId material) {
    std::vector<SidedPart> out;
    std::unordered_map<u64, std::unordered_set<u64>> record_backs;   // mutant only: mesh name -> its recorded back faces
    if (detail::g_mutant_both_sides_unrecorded) {
        for (const ImportSource& source : c.import_sources()) {
            for (const FaceOverride& face : source.faces) {
                if (!face.back_face) continue;
                for (const u64 mesh : source.meshes) record_backs[mesh].insert(face.triangle_key);
            }
        }
    }
    static const std::unordered_set<u64> kNone;
    for (const model::Resource& r : c.document().resources) {
        const auto* body = r.kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r.body) : nullptr;
        if (body == nullptr) continue;
        const auto found = record_backs.find(static_cast<u64>(r.name));
        const std::unordered_set<u64>& recorded = found == record_backs.end() ? kNone : found->second;
        for (u32 part = 0; part < body->submeshes.size(); ++part) {
            const model::MeshSubmesh& s = body->submeshes[part];
            if (s.material != material) continue;
            SidedPart p{r.id, part, {}, {}, 0};
            std::unordered_map<u64, std::vector<u32>> unbacked;   // triangle key -> its fronts with no back face yet
            for (u32 t = 0; t < s.index_count / 3; ++t) {
                const std::size_t at = std::size_t{s.first_index} + std::size_t{t} * 3;
                const Vec3& a = body->positions[body->indices[at]];
                const Vec3& b = body->positions[body->indices[at + 1]];
                const Vec3& d = body->positions[body->indices[at + 2]];
                const u64 key = triangle_key(a, b, d);
                const u64 reversed = triangle_key(a, d, b);
                if (detail::g_mutant_both_sides_unrecorded) {
                    if (recorded.contains(key)) {
                        p.backs.push_back(t);
                        continue;
                    }
                    ++p.fronts;
                    if (!recorded.contains(reversed)) p.bare_fronts.push_back(t);
                    continue;
                }
                // A degenerate triangle is its own reverse: it needs no back face and is never one.
                if (reversed != key) {
                    if (const auto twin = unbacked.find(reversed); twin != unbacked.end() && !twin->second.empty()) {
                        twin->second.pop_back();
                        p.backs.push_back(t);
                        continue;
                    }
                    unbacked[key].push_back(t);
                }
                ++p.fronts;
            }
            for (const auto& [key, fronts] : unbacked) p.bare_fronts.insert(p.bare_fronts.end(), fronts.begin(), fronts.end());
            std::ranges::sort(p.bare_fronts);
            out.push_back(std::move(p));
        }
    }
    return out;
}
}  // namespace

BothSides both_sides_of(const EditorController& c, ResourceId material) {
    BothSides out;
    out.why = "Both sides is for a material of this map; open one in the Material editor.";
    if (!c.session().is_open()) return out;
    // Not material_graph: a material no model draws has no shader row, so no graph, yet it is still the user's to name.
    std::optional<MaterialSummary> summary;
    if (const std::optional<Body> own = find_body(c, material)) summary = summarise_body(c, *own);
    else if (const std::optional<Custom> custom = find_custom(c, material)) summary = summarise(c, c.level_materials(), *custom);
    if (!summary) return out;
    out.why.clear();
    const MaterialSummary& m = *summary;
    // The name every panel shows (FWR-179): the material's own label, else the controller's shown name, never ''.
    const std::string name = "'" + (m.label.empty() && !detail::g_mutant_both_sides_blank_name ? c.material_display_name(m.key) : m.label) + "'";
    if (!g_mutant_both_sides_on_stock) {
        std::vector<ActorId> ids;
        ids.reserve(c.document().actors.size());
        for (const model::Actor& actor : c.document().actors) ids.push_back(actor.id);
        const std::vector<std::vector<EditorController::PropMaterialSlot>> slots_of = c.prop_material_slots(ids);
        for (std::size_t k = 0; k < ids.size(); ++k) {
            const model::Actor& actor = c.document().actors[k];
            for (const EditorController::PropMaterialSlot& slot : slots_of[k]) {
                if (slot.imported || slot.material != m.key) continue;
                const std::string who = "'" + shown_object_name(actor) + "'";
                out.why = name + " is also drawn by " + who + ", a model from the game. Both sides adds back faces to "
                          "the models you placed only; the game's models keep the faces they ship with. Make a copy of the material "
                          "for your model to turn it on there.";
                return out;
            }
        }
    }
    bool every_front_backed = true;
    for (const SidedPart& p : sided_parts(c, material)) {
        out.fronts += p.fronts;
        out.backs += static_cast<u32>(p.backs.size());
        every_front_backed = every_front_backed && p.bare_fronts.empty();
    }
    if (out.fronts == 0) {
        out.why = "No model you placed draws " + name + ". Assign it to a placed model's faces first.";
        return out;
    }
    out.available = true;
    out.on = every_front_backed;
    return out;
}

Status set_both_sides(EditorController& c, ResourceId material, bool on) {
    const BothSides now = both_sides_of(c, material);
    if (!now.available) return refused("MAT.BOTH_SIDES.UNAVAILABLE", now.why);
    if (now.on == on && (on || now.backs == 0)) return {};
    MaterialAction action(c, on ? "Both sides on" : "Both sides off");
    // Triangles are numbered within their part, and each write changes only its own part's range.
    for (const SidedPart& p : sided_parts(c, material)) {
        const std::vector<u32>& faces = on ? p.bare_fronts : p.backs;
        if (faces.empty()) continue;
        if (Status s = on ? add_back_faces(c, p.mesh, p.part, faces) : remove_back_faces(c, p.mesh, p.part, faces); !s.ok()) return s;
    }
    action.commit();
    return {};
}

Result<std::vector<PartFaces>> import_parts_of(const EditorController& c, ResourceId mesh, std::span<const u32> row_triangles) {
    const model::Resource* r = c.session().is_open() ? model::find_resource(c.document(), mesh) : nullptr;
    const auto* body = r != nullptr && r->kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r->body) : nullptr;
    if (body == nullptr) return failed<std::vector<PartFaces>>(refused("E_ARGS", "That is not an imported model's mesh."));
    if (row_triangles.empty()) return failed<std::vector<PartFaces>>(refused("E_ARGS", "Choose at least one face."));
    std::vector<u32> sorted(row_triangles.begin(), row_triangles.end());
    std::ranges::sort(sorted);
    sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
    std::vector<PartFaces> out;
    std::size_t part = 0;
    for (const u32 t : sorted) {
        while (part < body->submeshes.size() && t >= (body->submeshes[part].first_index + body->submeshes[part].index_count) / 3) ++part;
        if (part == body->submeshes.size()) {
            return failed<std::vector<PartFaces>>(refused("E_ARGS", "Face " + std::to_string(t) + " is not in the model; pick the faces again."));
        }
        if (out.empty() || out.back().part != part) out.push_back({static_cast<u32>(part), {}});
        out.back().triangles.push_back(g_mutant_row_faces_absolute ? t : t - body->submeshes[part].first_index / 3);
    }
    return out;
}

namespace {
template <typename PerPart>
Status over_parts(EditorController& c, ResourceId mesh, std::span<const u32> row_triangles, std::string label, PerPart per_part) {
    Result<std::vector<PartFaces>> parts = import_parts_of(c, mesh, row_triangles);
    if (!parts.has_value()) return status_of(parts);
    MaterialAction action(c, std::move(label));
    // Parts keep their index and their own triangle order through each step: a regroup appends its new submesh last,
    // and back faces go on the end of their part.
    for (const PartFaces& p : parts.value()) {
        if (Status s = per_part(p); !s.ok()) return s;
    }
    action.commit();
    return {};
}
}  // namespace

Status assign_import_row_faces(EditorController& c, ResourceId mesh, std::span<const u32> row_triangles, ResourceId material) {
    // Parts are regrouped one by one; the UVs follow once, from the vertices' transforms before the first.
    MaterialAction action(c, "Assign material to faces");
    mated::UvHook uv(c, std::span(&material, 1));
    Status s = over_parts(c, mesh, row_triangles, "Assign material to faces",
                          [&](const PartFaces& p) { return assign_import_faces(c, mesh, p.part, p.triangles, material); });
    if (s.ok()) s = uv.finish();
    if (s.ok()) action.commit();
    return s;
}

Status add_back_row_faces(EditorController& c, ResourceId mesh, std::span<const u32> row_triangles) {
    return over_parts(c, mesh, row_triangles, "Add back faces", [&](const PartFaces& p) { return add_back_faces(c, mesh, p.part, p.triangles); });
}

std::vector<MaterialSummary> stock_material_catalog(const EditorController& c, std::string_view query, std::size_t limit,
                                                    std::optional<MaterialPass> pass, std::optional<u64> only) {
    std::vector<MaterialSummary> out;
    if (!c.session().is_open() || limit == 0) return out;
    std::string needle(query);
    std::ranges::transform(needle, needle.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    const LevelList level = c.level_materials();
    const auto catalog = c.resource_catalog();
    const std::unordered_map<u64, std::size_t> all_users = only ? std::unordered_map<u64, std::size_t>{} : Access::all_material_users(c);
    const auto users_of = [&](u64 key) {
        if (only) return static_cast<u32>(key == *only ? Access::material_users(c, key) : 0);
        const auto at = all_users.find(key);
        return at != all_users.end() ? static_cast<u32>(at->second) : u32{0};
    };
    std::unordered_set<u64> seen;
    const auto offer = [&](u64 key, std::optional<importers::ShadersetRow> row, u32 users) {
        if (out.size() >= limit || (only && key != *only) || !seen.insert(key).second) return;
        std::string label = c.material_display_name(key);
        if (!needle.empty()) {
            // The words may come from the game's name or from the plain one the lists show, in any order.
            std::string folded = label + " " + plain_stored_name(label, c.session().names());
            std::ranges::transform(folded, folded.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
            const auto has_word = [&](auto&& word) { return folded.find(std::string_view(word.begin(), word.end())) != std::string::npos; };
            if (!std::ranges::all_of(std::views::split(needle, ' '), has_word) && !foundation::HexKey(key).spelled_contains(needle)) return;
        }
        const MaterialPass p = pass_of_bytes(Access::stock_material(c, key));
        if (pass && p != *pass) return;
        MaterialSummary s{};
        s.key = s.base = key;
        s.label = std::move(label);
        s.reach = reach_of(c, level, key);
        s.pass = p;
        s.display_row = row;
        if (row) s.preview_exact = render::shader_program(row->shaderset, static_cast<u32>(element_of(*row))) != nullptr;
        s.users = users;
        s.note = reach_note(s.reach);
        out.push_back(std::move(s));
    };
    for (const auto& m : level) {
        if (!m.movable_only) offer(m.material, m.shader, users_of(m.material));
    }
    if (catalog != nullptr) {
        for (const importers::CatalogMaterial& m : catalog->materials()) {
            if (!m.rows.empty()) offer(m.material, m.rows.front().row, 0);
        }
    }
    for (const auto& m : level) {
        if (m.movable_only) offer(m.material, std::nullopt, users_of(m.material));
    }
    return out;
}

const RowMaterial* pick_template(std::span<const RowMaterial> row_materials, MaterialPass pass, u32 want_or_in_use) {
    const RowMaterial* best = nullptr;
    int best_carried = -1;
    for (const RowMaterial& r : row_materials) {
        if (r.pass != pass) continue;
        const int carried = std::popcount(r.caps & want_or_in_use);
        if (best == nullptr || carried > best_carried || (carried == best_carried && r.weight > best->weight)) {
            best = &r;
            best_carried = carried;
        }
    }
    return best;
}

MaterialPass stock_pass(const IndexInputs& in, u64 key) { return pass_of_bytes(in.stock->get(key)); }

std::shared_ptr<const IndexInputs> capture_index_inputs(const EditorController& c) {
    auto in = std::make_shared<IndexInputs>();
    if (!c.session().is_open()) return in;
    in->level = capability_index_key(c);
    in->stock = std::make_shared<StockBytes>(c.session().corpus());
    const auto id_of = [](const importers::ShadersetRow& r) { return std::pair{r.shaderset, element_of(r)}; };
    std::map<std::pair<u64, u64>, std::pair<importers::ShadersetRow, std::vector<RowMaterial>>> rows;   // each in row_materials' order
    std::unordered_set<u64> here;
    // Drawn here only by movable models: the row their mesh list draws them with, the row a copy of them shows.
    std::unordered_map<u64, importers::ShadersetRow> movable_rows;
    for (const EditorController::LevelMaterial& m : c.level_materials()) {
        if (m.movable_only) {
            const std::optional<codecs::ShadersetRowKey> drawn = Access::material_row(c, m.material);
            if (!drawn) continue;
            const importers::ShadersetRow row{drawn->shaderset, drawn->element};
            if (!movable_rows.try_emplace(m.material, row).second) continue;
            const u32 users = static_cast<u32>(Access::material_users(c, m.material));
            auto& slot = rows.try_emplace(id_of(row), row, std::vector<RowMaterial>{}).first->second;
            slot.second.push_back({m.material, MaterialPass::Other, (u64{1} << 32) + users});
            continue;
        }
        if (!here.insert(m.material).second) continue;
        const u32 users = static_cast<u32>(Access::material_users(c, m.material));
        in->bases.push_back({m.material, m.shader, BaseReach::ThisLevel, users});
        auto& slot = rows.try_emplace(id_of(m.shader), m.shader, std::vector<RowMaterial>{}).first->second;
        slot.second.push_back({m.material, MaterialPass::Other, (u64{1} << 32) + users});
    }
    if (const auto catalog = c.resource_catalog()) {
        for (const importers::CatalogMaterial& m : catalog->materials()) {
            if (m.rows.empty()) continue;
            if (!here.contains(m.material)) {
                const auto drawn = movable_rows.find(m.material);
                in->bases.push_back({m.material, drawn != movable_rows.end() ? drawn->second : m.rows.front().row, BaseReach::OtherLevels, 0});
            }
            for (const importers::CatalogShaderRow& r : m.rows) {
                auto& slot = rows.try_emplace(id_of(r.row), r.row, std::vector<RowMaterial>{}).first->second;
                if (std::ranges::any_of(slot.second, [&](const RowMaterial& e) { return e.key == m.material; })) continue;
                slot.second.push_back({m.material, MaterialPass::Other, r.levels});
            }
        }
    }
    for (auto& [id, slot] : rows) in->row_materials.push_back(std::move(slot));
    std::ranges::sort(in->bases, {}, &IndexInputs::Base::key);
    std::map<std::pair<u64, u64>, importers::ShadersetRow> shown;
    for (const IndexInputs::Base& b : in->bases) shown.try_emplace(id_of(b.row), b.row);
    for (const auto& [id, row] : shown) in->row_inputs.emplace_back(row, Access::row_inputs(c, row_key(row)));
    return in;
}

Result<MaterialGraph> base_graph(const IndexInputs& in, u64 stock_base, MaterialPass pass) {
    const IndexInputs::Base* b = in.base(stock_base);
    if (b == nullptr) return failed<MaterialGraph>(refused("MAT.INDEX.UNKNOWN_BASE", "No level's static props draw that game material."));
    u64 landing = stock_base;
    if (stock_pass(in, stock_base) != pass) {
        const std::span<const RowMaterial> listed = in.materials_on(b->row);
        std::vector<RowMaterial> on_row(listed.begin(), listed.end());
        for (RowMaterial& r : on_row) r.pass = stock_pass(in, r.key);
        const RowMaterial* t = pick_template(on_row, pass, 0);
        if (t == nullptr) return failed<MaterialGraph>(refused("MAT.REBASE.NO_TARGET", std::string("No game material draws that shader ") + pass_name(pass) + "."));
        landing = t->key;
    }
    const IndexInputs::Base* l = in.base(landing);
    if (l == nullptr) l = b;
    GraphParts parts;
    parts.bytes = in.stock->get(landing);
    parts.summary = stock_summary(landing, l->row, l->reach, l->uses, pass_of_bytes(parts.bytes));
    parts.inputs = in.inputs_of(l->row);
    for (const RowMaterial& r : in.materials_on(l->row)) {
        const MaterialPass p = stock_pass(in, r.key);
        if (p != MaterialPass::Other && std::ranges::find(parts.passes, p) == parts.passes.end()) parts.passes.push_back(p);
    }
    Result<Built> built = assemble_graph(std::move(parts));
    if (!built.has_value()) return Result<MaterialGraph>(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
    return std::move(built.value().graph);
}

Result<Suggestion> rebase_preview(const EditorController& c, ResourceId id, u64 base, MaterialPass pass) {
    Result<RebasePlan> plan = plan_rebase(c, id, base, pass);
    if (!plan.has_value()) return Result<Suggestion>(std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end()));
    return std::move(plan.value().suggestion);
}

static Status rebase_material_to_owned(EditorController& c, const EditableMaterial& editable, u64 base, MaterialPass pass);

Status rebase_material_to(EditorController& c, ResourceId id, u64 base, MaterialPass pass) {
    return on_editable(c, id, "Change base", [&](const EditableMaterial& own) { return rebase_material_to_owned(c, own, base, pass); });
}

static Status rebase_material_to_owned(EditorController& c, const EditableMaterial& editable, u64 base, MaterialPass pass) {
    const ResourceId id = editable.id();
    Result<RebasePlan> plan = plan_rebase(c, id, base, pass);
    if (!plan.has_value()) {
        Status s;
        for (const Diagnostic& d : plan.diagnostics()) s.add(d);
        return s;
    }
    if (plan.value().unchanged) return {};
    const std::optional<Custom> m = find_custom(c, id);
    Group group(c, "Change base", hooked(1));
    mated::UvHook uv(c, std::span(&id, 1));
    Status s = Access::write_edit(c, m->key(), std::move(plan.value().next), "Change base");
    if (s.ok()) s = uv.finish();
    if (s.ok()) group.commit();
    return s;
}

std::vector<Suggestion> suggest(const EditorController& c, ResourceId id, u32 want, std::size_t limit) {
    std::vector<Suggestion> out;
    const std::shared_ptr<const MaterialCapabilityIndex> index = capability_index(c);
    if (index == nullptr || limit == 0) return out;
    const Result<MaterialGraph> graph = material_graph(c, id);
    if (!graph.has_value()) return out;
    const MaterialGraph& g = graph.value();
    const MaterialSummary& now = g.summary;
    const u32 need = want | caps_in_use(g);
    using Rank = std::tuple<bool, bool, bool, int, bool, i64, u64, u8>;
    std::vector<std::pair<Rank, const CapEntry*>> fits;
    for (const CapEntry& e : index->entries()) {
        if ((e.caps & need) != need || (e.base == now.base && e.pass == now.pass)) continue;
        if (now.users > 0 && (!e.row || !now.display_row || !same_row(*e.row, *now.display_row))) continue;
        // This level first, then the pass it has, then a row that reads GI (it bakes as the level's statics do).
        const bool reads_gi = e.row && codecs::row_gi_slices(e.row->shaderset, static_cast<u32>(element_of(*e.row))) > 0;
        fits.emplace_back(Rank{e.reach != BaseReach::ThisLevel, e.pass != now.pass, !reads_gi, -std::popcount(e.caps),
                               (e.caps & kCapPreviewExact) == 0, -static_cast<i64>(e.uses), e.base, static_cast<u8>(e.pass)},
                          &e);
    }
    std::ranges::sort(fits, {}, &std::pair<Rank, const CapEntry*>::first);
    std::unordered_set<std::string> landings;
    const std::size_t tries = 4 * limit + 8;   // a few land on a row the material's users can't take
    for (std::size_t i = 0; i < fits.size() && i < tries && out.size() < limit; ++i) {
        Result<RebasePlan> plan = plan_rebase(c, id, fits[i].second->base, fits[i].second->pass);
        if (!plan.has_value() || (plan.value().target_caps & need) != need) continue;
        Suggestion& s = plan.value().suggestion;
        const bool drops_needed = std::ranges::any_of(s.dropped, [&](const SuggestedSocket& d) {
            const auto k = std::ranges::find(g.sockets, d.id, &Socket::id);
            return k != g.sockets.end() && (caps_of_socket(*k, now.pass) & need) != 0;
        });
        if (drops_needed || !landings.insert(s.name + "/" + std::to_string(static_cast<int>(s.pass))).second) continue;
        out.push_back(std::move(s));
    }
    return out;
}

MaterialAction::MaterialAction(EditorController& c, std::string label) {
    if (!c.session().agent_group_open()) scope_.emplace(c, std::move(label), false);
}

void MaterialAction::commit() {
    if (scope_) scope_->commit();
}

MaterialAction::~MaterialAction() = default;   // the scope rolls back unless committed

namespace mated {

Status write_mesh_body(EditorController& c, const model::Resource& mesh, model::MeshBody next, const std::string& label) {
    return write_mesh(c, mesh, std::move(next), label);
}

Result<MaterialGraph> stock_values_graph(const EditorController& c, ResourceId material) {
    std::optional<u64> stock;
    if (const std::optional<Custom> m = find_custom(c, material)) stock = m->base();
    else if (const std::optional<Body> b = find_body(c, material); b && b->body->converted_from) stock = static_cast<u64>(*b->body->converted_from);
    if (!stock) return failed<MaterialGraph>(refused("MAT.UV.NO_STOCK", "This material was imported with no game material under it."));
    Result<Built> built = stock_graph(c, c.level_materials(), *stock);
    if (!built.has_value()) return Result<MaterialGraph>(std::vector<Diagnostic>(built.diagnostics().begin(), built.diagnostics().end()));
    return std::move(built.value().graph);
}

Status with_material_key(EditorController& c, CommandId key, const std::function<Status()>& write) {
    CommandId&      open = Access::edit_key(c);
    const CommandId saved = open;
    if (key != CommandId{}) open = key;
    else if (open == CommandId{}) c.begin_material_edit();   // a fresh key: every write below is one undo entry
    Status written = write();
    open = saved;
    return written;
}

Status bind_body_texture_marked(EditorController& c, ResourceId material, Symbol64 input, u64 name, model::TextureBody body,
                                std::optional<model::DerivedMark> source, CommandId key) {
    return with_material_key(c, key, [&]() -> Status {
        const auto&       history = c.session().commands();
        const std::size_t depth = history.undo_depth();
        const std::size_t held = history.commands_above(depth > 0 ? depth - 1 : 0);
        const auto take_back = [&](Status failed) {
            drop_back_to(c, depth, held);
            return failed;
        };
        const std::string label = "Paint map";
        const Result<EditableMaterial> own = take_editable(c, material, label);
        if (!own.has_value()) return take_back(status_of(own));
        // FWR-169 C2: binding a new map always changes the material, so the copy (and its refusal) comes first.
        const Result<ResourceId> target = write_target(c, own.value());
        if (!target.has_value()) return take_back(status_of(target));
        const std::optional<Body> b = find_body(c, target.value());
        if (!b) return take_back(refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project."));
        std::optional<ResourceId> replaced;
        for (const model::TextureBinding& t : b->body->bindings)
            if (t.input_name == input) replaced = t.texture;
        Result<persist::AuthoredCommand> add = persist::author_resource_add(c.document(), model::ResourceKind::Texture, static_cast<ResourceNameHash>(name),
                                                                            model::ModelFragment{std::move(body)}, label);
        if (source && add.has_value()) {
            source->kind = model::ResourceKind::Texture;
            source->name = static_cast<ResourceNameHash>(name);
            std::vector<persist::AuthoredCommand> parts;
            parts.push_back(std::move(add.value()));
            parts.push_back(persist::author_derived_marks(c.document(), std::span<const model::DerivedMark>(&*source, 1), label));
            add = persist::author_compound(std::move(parts), label);
        }
        Status added = Access::apply(c, std::move(add), label);
        if (!added.ok()) return take_back(added);
        const model::Resource* texture = named(c.document(), model::ResourceKind::Texture, name);
        if (texture == nullptr) return take_back(refused("TEX.SLOT.ADD", "The made texture could not be added."));
        Status bound = write_body_texture(c, own.value(), input, texture->id, std::nullopt);
        if (!bound.ok()) return take_back(bound);
        if (replaced && !Access::texture_bound_elsewhere(c, *replaced, ResourceId{})) {
            persist::ResourceChange gone{*replaced, std::nullopt};
            Status removed = Access::apply(c, persist::author_resource_set(c.document(), std::span(&gone, 1), label), label);
            if (!removed.ok()) return take_back(removed);
        }
        return own.value().notice();
    });
}

Status bind_body_texture(EditorController& c, ResourceId material, Symbol64 input, u64 name, model::TextureBody body, CommandId key) {
    return bind_body_texture_marked(c, material, input, name, std::move(body), std::nullopt, key);
}

Status set_body_slot(EditorController& c, ResourceId material, Symbol64 input, std::optional<u64> map, CommandId key) {
    const std::optional<Body> b = find_body(c, material);
    if (!b) return refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project.");
    const bool bound = std::ranges::any_of(b->body->bindings, [&](const model::TextureBinding& t) { return t.input_name == input; });
    const auto by_key = std::ranges::find_if(b->body->stock_textures, [&](const auto& t) { return t.first == input; });
    const bool keyed = by_key != b->body->stock_textures.end();
    if (!bound && (map ? keyed && static_cast<u64>(by_key->second) == *map : !keyed)) return {};
    return with_material_key(c, key, [&]() -> Status {
        const std::size_t depth = c.session().commands().undo_depth();
        const auto take_back = [&](Status failed) {
            if (c.session().commands().undo_depth() != depth) c.session().commands().undo();
            return failed;
        };
        const std::string label = map ? "Change texture" : "Reset texture";
        const Result<EditableMaterial> own = take_editable(c, material, label);
        if (!own.has_value()) return take_back(status_of(own));
        const std::optional<Body> now = find_body(c, own.value().id());
        if (!now) return take_back(refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project."));
        std::optional<ResourceId> replaced;
        for (const model::TextureBinding& t : now->body->bindings)
            if (t.input_name == input) replaced = t.texture;
        Status written = write_body_texture(c, own.value(), input, std::nullopt, map);
        if (!written.ok()) return take_back(written);
        if (replaced && !Access::texture_bound_elsewhere(c, *replaced, ResourceId{})) {
            persist::ResourceChange gone{*replaced, std::nullopt};
            Status removed = Access::apply(c, persist::author_resource_set(c.document(), std::span(&gone, 1), label), label);
            if (!removed.ok()) return take_back(removed);
        }
        return own.value().notice();
    });
}

Status reset_to_file_map(EditorController& c, ResourceId material, Symbol64 input, CommandId key) {
    const EditedSocket socket(SocketId{SocketKeyKind::Tex, static_cast<u64>(input)});
    const std::optional<Body> b = find_body(c, material);
    if (!b) return refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project.");
    if (!std::ranges::binary_search(b->body->user_edited, socket)) {
        return refused("MAT.SLOT.OWN_MAPS", "This slot already has what the model's file gave it, so there is nothing to reset.");
    }
    const FileMapRecord* given = file_map(c, b->key(), input);
    if (given == nullptr) {
        return refused("MAT.SLOT.OWN_MAPS", "What the model's file gave this slot is not known. Re-import the model, then Reset works. "
                                            "Replace the picture with another file, or use Undo.");
    }
    const model::Resource* picture = given->texture != 0 ? named(c.document(), model::ResourceKind::Texture, given->texture) : nullptr;
    if (given->texture != 0 && picture == nullptr) {
        return refused("TEX.SLOT.FILE_PICTURE_GONE", "The picture from the model's file was removed from the project. Re-import the model, then Reset works.");
    }
    const std::optional<ResourceId> file_picture = picture != nullptr ? std::optional(picture->id) : std::nullopt;
    return with_material_key(c, key, [&]() -> Status {
        const auto&       history = c.session().commands();
        const std::size_t depth = history.undo_depth();
        const std::size_t held = history.commands_above(depth > 0 ? depth - 1 : 0);
        const auto take_back = [&](Status failed) {
            drop_back_to(c, depth, held);
            return failed;
        };
        const std::string label = "Reset texture";
        const Result<EditableMaterial> own = take_editable(c, material, label);
        if (!own.has_value()) return take_back(status_of(own));
        const std::optional<Body> now = find_body(c, own.value().id());
        if (!now) return take_back(refused("MAT.CUSTOM.UNKNOWN", "That material is no longer in this project."));
        std::optional<ResourceId> replaced;
        model::MaterialBody next = *now->body;
        for (const model::TextureBinding& t : next.bindings)
            if (t.input_name == input) replaced = t.texture;
        std::erase_if(next.bindings, [&](const model::TextureBinding& t) { return t.input_name == input; });
        std::erase_if(next.stock_textures, [&](const auto& t) { return t.first == input; });
        if (file_picture) next.bindings.push_back({input, *file_picture});
        std::erase(next.user_edited, socket);
        Status written = Access::write_body(c, own.value(), std::move(next), label);
        if (!written.ok()) return take_back(written);
        if (replaced && replaced != file_picture && !Access::texture_bound_elsewhere(c, *replaced, ResourceId{})) {
            persist::ResourceChange gone{*replaced, std::nullopt};
            Status removed = Access::apply(c, persist::author_resource_set(c.document(), std::span(&gone, 1), label), label);
            if (!removed.ok()) return take_back(removed);
        }
        return own.value().notice();
    });
}

}  // namespace mated

Result<PicturePlace> picture_place(const EditorController& c, u64 material) {
    PicturePlace place{.ref = {material, std::nullopt}};
    const Status none = refused("MAT.PICTURE.NONE", "The material here shows no picture. Give the object another material first, then a picture.");
    if (const model::Resource* own = named(c.document(), model::ResourceKind::Material, material)) {
        const Result<MaterialGraph> graph = material_graph(c, own->id);
        if (!graph.has_value()) return failed<PicturePlace>(status_of(graph));
        const auto socket = std::ranges::find_if(graph.value().sockets, [](const Socket& s) {
            return s.kind == SocketKind::Texture && s.role == codecs::InputRole::Albedo && s.enabled && s.id.key();
        });
        if (socket == graph.value().sockets.end()) return failed<PicturePlace>(none);
        place.input = Symbol64{socket->id.key()->value};
        const Result<RecipeSlotFormat> format = recipe_slot_format(c, {material, own->id}, place.input);
        if (!format.has_value()) return failed<PicturePlace>(status_of(format));
        place.format = format.value().dxgi_format;
        place.role = format.value().role;
        place.census = format.value().census;
        place.picture = socket->bound ? socket->bound->value : 0;
        return place;
    }
    const std::optional<codecs::ShadersetRowKey> row = Access::material_row(c, material);
    const std::vector<codecs::ShaderInputInfo>   inputs = row ? Access::row_inputs(c, *row) : std::vector<codecs::ShaderInputInfo>{};
    const auto colour = std::ranges::find_if(inputs, [](const codecs::ShaderInputInfo& i) { return i.role == codecs::InputRole::Albedo && i.overridable; });
    if (colour == inputs.end()) return failed<PicturePlace>(none);
    place.input = colour->name;
    const Result<EditorController::MaterialSlot> slot = c.material_slot(place.ref, place.input);
    if (!slot.has_value()) return failed<PicturePlace>(status_of(slot));
    if (!slot.value().why.empty()) return failed<PicturePlace>(refused("MAT.SLOT.FIXED", slot.value().why));
    place.format = slot.value().import_format;
    place.role = slot.value().role;
    place.census = slot.value().census;
    place.picture = slot.value().texture;
    return place;
}

std::vector<ActorId> drawing_objects(const EditorController& c, std::span<const ActorId> actors) {
    std::vector<ActorId> drawing;
    for (const ActorId actor : actors) {
        const std::size_t before = drawing.size();
        if (c.prop_material_slots(actor).empty())
            for (const model::Actor& child : c.document().actors)
                if (child.parent == actor && import_mesh_of(c, child.id)) drawing.push_back(child.id);
        if (drawing.size() == before) drawing.push_back(actor);
    }
    return drawing;
}

bool wears_dropped_picture(const EditorController& c, ActorId id) {
    const model::Actor* actor = model::find_actor(c.document(), id);
    if (actor == nullptr) return false;
    const bool copied = std::ranges::any_of(actor->components, [](const model::ComponentInstance& comp) {
        return std::ranges::any_of(comp.fields, [](const auto& f) { return f.first == codecs::copied_from_field(); });
    });
    // What the editor places is named "<map>/<name>" once the map has a name; the game's own names have no slash.
    return copied || actor->name.find('/') != std::string::npos || import_mesh_of(c, id);
}

Result<std::vector<PicturePlace>> picture_places(const EditorController& c, std::span<const ActorId> actors, std::optional<u32> part) {
    using Parts = std::vector<EditorController::PropMaterialSlot>;
    const std::vector<Parts>  objects = c.prop_material_slots(actors);
    std::vector<PicturePlace> places;
    Status                    why = refused("MAT.PICTURE.NONE", "A picture can't go on this object.");
    for (const Parts& parts : objects) {
        for (u32 i = 0; i < parts.size(); ++i) {
            const u64 material = parts[i].material;
            if ((part && *part != i) || std::ranges::any_of(places, [&](const PicturePlace& p) { return p.ref.stock == material; })) continue;
            Result<PicturePlace> place = picture_place(c, material);
            if (!place.has_value()) {
                why = status_of(place);
                continue;
            }
            // The copies of an imported model share its materials; a game prop gets a copy of its own.
            const auto wearing = std::ranges::count_if(objects, [&](const Parts& o) { return std::ranges::find(o, material, &EditorController::PropMaterialSlot::material) != o.end(); });
            const bool shared = !parts[i].imported && Access::material_users(c, material) > static_cast<std::size_t>(wearing);
            place.value().scope = shared ? codecs::EditScope::OnlySelected : codecs::EditScope::Everywhere;
            places.push_back(std::move(place.value()));
        }
    }
    if (places.empty()) return failed<std::vector<PicturePlace>>(why);
    return places;
}

Status put_picture(EditorController& c, std::span<const ActorId> actors, std::span<const PicturePlace> places,
                   std::vector<EditorController::SlotImport> pictures, const std::string& label) {
    c.select(actors, SelectMode::Replace);   // a copy of its own goes to what is selected
    BatchScope step(c, label, false);
    Status     done;
    for (std::size_t i = 0; i < places.size() && i < pictures.size(); ++i) {
        const PicturePlace& place = places[i];
        Status put = c.replace_material_texture(place.ref, place.scope, place.input, std::move(pictures[i]));
        // A colour given to a part without a picture would tint the first one it gets.
        const model::Resource* own = place.picture == 0 && put.ok() ? named(c.document(), model::ResourceKind::Material, place.ref.stock) : nullptr;
        if (own != nullptr) {
            const ResourceId            id = own->id;
            const Result<MaterialGraph> graph = material_graph(c, id);
            const Socket*               colour = graph.has_value() ? find_socket(graph.value(), "colour") : nullptr;
            if (colour != nullptr && colour->enabled) {
                const SocketWrite white("colour", std::array<f32, 4>{1.f, 1.f, 1.f, colour->value[3]});
                put = set_material(c, id, std::span(&white, 1));
            }
        }
        for (const Diagnostic& d : put.diagnostics()) done.add(d);
        if (put.ok()) continue;
        step.rollback();
        return done;
    }
    step.commit();
    return done;
}

}  // namespace echo::ui

namespace echo::ui {
namespace {

std::string_view dxgi_format_words(u32 dxgi) noexcept {
    switch (dxgi) {
        case 2: return "RGBA32F";
        case 10: return "RGBA16F";
        case 26: return "R11G11B10F";
        case 28: return "RGBA8";
        case 29: return "RGBA8 sRGB";
        case 61: return "R8";
        case 71: return "BC1";
        case 72: return "BC1 sRGB";
        case 74: return "BC2";
        case 75: return "BC2 sRGB";
        case 77: return "BC3";
        case 78: return "BC3 sRGB";
        case 80: return "BC4";
        case 83: return "BC5";
        case 87: return "BGRA8";
        case 91: return "BGRA8 sRGB";
        case 95: return "BC6H";
        case 98: return "BC7";
        case 99: return "BC7 sRGB";
        default: return {};
    }
}

std::string memory_words(u64 bytes) {
    char text[32];
    if (bytes >= (u64{1} << 20)) std::snprintf(text, sizeof text, "%.1f MB", static_cast<double>(bytes) / (1 << 20));
    else std::snprintf(text, sizeof text, "%llu KB", static_cast<unsigned long long>((bytes + 1023) / 1024));
    return text;
}

}  // namespace

std::string map_texture_name(const EditorController& c, u64 texture) {
    const std::string_view name = c.session().names().lookup(texture);
    if (!name.empty()) return std::string(name);
    if (g_mutant_map_row_hex) return foundation::planted_text("material-map-row-hex", {.value = texture});
    const std::string& level = c.session().settings().level_name;
    return level.empty() ? std::string("Texture from this level") : "Texture from " + level;
}

namespace {
std::string read_map_texture_facts(const EditorController& c, u64 texture) {
    render::TextureBlobs blobs;
    if (!Access::fetch_texture(c, texture, blobs)) return {};
    codecs::TextureReader reader;
    std::string           error;
    if (!reader.decode(blobs.resource, blobs.sidecar, error)) return {};
    const codecs::TextureResource& res = reader.resource();
    u64 bytes = 0;
    for (u32 i = 0; i < res.total_mips && i < codecs::TextureResource::kMaxMips; ++i)
        if (res.mip_size[i] != 0xFFFFFFFFu) bytes += res.mip_size[i];
    const std::string_view format = dxgi_format_words(res.dxgi_format);
    std::string text = std::to_string(res.full_width) + " x " + std::to_string(res.full_height) + ", ";
    text += format.empty() ? "format " + std::to_string(res.dxgi_format) : std::string(format);
    return text + ", " + memory_words(bytes);
}
}  // namespace

// The popup lists these every frame, and a game texture never changes under one corpus and level, so each texture is
// read once per level.
std::string map_texture_facts(const EditorController& c, u64 texture) {
    static std::string                          stamp;
    static std::unordered_map<u64, std::string> known;
    if (const std::string& now = Access::corpus_stamp(c); now != stamp) {
        known.clear();
        stamp = now;
    }
    if (const auto hit = known.find(texture); hit != known.end()) return hit->second;
    return known.emplace(texture, read_map_texture_facts(c, texture)).first->second;
}

}  // namespace echo::ui
