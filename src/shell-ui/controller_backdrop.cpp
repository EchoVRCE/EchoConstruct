// BACKDROP2: material swaps on the level's backdrop pieces (Document::backdrop_materials).
#include <algorithm>
#include <cstring>
#include <format>
#include <iterator>
#include <map>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <echo/codecs/backdrop_materials.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/importers/resource_closure.hpp>
#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/scene_emit.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/persistence/backdrop_edits.hpp>
#include <ui/backdrop_choice.hpp>
#include <ui/controller.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace {

Status refused(std::string code, std::string message) {
    return Status(std::vector{Diagnostic{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

// `doc` given: the pieces of the backdrop it draws (a grafted donor's); null: the level's own.
std::vector<model::BackdropPiece> pieces_of(const std::filesystem::path& corpus, const std::string& level, const model::Document* doc) {
    std::vector<model::BackdropPiece> out;
    CorpusEnvironmentProvider provider(corpus, level, doc);
    render::MeshBlobs blobs;
    codecs::MeshListReader reader;
    std::string error;
    if (!provider.fetch_scene_meshes(blobs) || !reader.decode(blobs.header, blobs.gpu, error)) return out;
    const codecs::MeshListResource& list = reader.resource();
    for (u32 row = 0; row < list.meshes.size(); ++row) {
        for (const u32 d : list.distinct_draws(row)) out.push_back({row, list.draws[d].first_index});
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<codecs::Triangle> piece_triangles(const std::filesystem::path& corpus, const std::string& level, const model::Document* drawn,
                                              std::span<const model::BackdropPiece> pieces) {
    CorpusEnvironmentProvider provider(corpus, level, drawn);
    render::MeshBlobs         blobs;
    codecs::MeshListReader    reader;
    std::string               error;
    if (pieces.empty() || !provider.fetch_scene_meshes(blobs) || !reader.decode(blobs.header, blobs.gpu, error)) return {};
    return codecs::meshlist_piece_triangles(reader, std::vector<model::BackdropPiece>(pieces.begin(), pieces.end()));
}

}  // namespace

// As the export gathers them (map_builder delete_backdrop_pieces, replaced_backdrop_triangles): the deleted pieces of
// the backdrop the level draws, and a replaced backdrop's every own piece unless the stock world is gone already.
std::vector<codecs::Triangle> removed_backdrop_triangles(const std::filesystem::path& corpus, const std::string& level,
                                                         const model::Document& doc) {
    std::vector<codecs::Triangle> out = piece_triangles(corpus, level, &doc, doc.deleted_backdrop);
    if (!doc.backdrop_source.level.empty() && !codecs::stock_world_removed(doc)) {
        const std::vector<codecs::Triangle> own = piece_triangles(corpus, level, nullptr, pieces_of(corpus, level, nullptr));
        out.insert(out.end(), own.begin(), own.end());
    }
    return out;
}

std::vector<codecs::MeshVertexElement> EditorController::backdrop_vertex_elements(model::BackdropPiece piece) const {
    std::vector<codecs::MeshVertexElement> out;
    if (!session_.is_open()) return out;
    CorpusEnvironmentProvider provider(session_.corpus(), session_.settings().level_name, &document());
    render::MeshBlobs blobs;
    codecs::MeshListReader reader;
    std::string error;
    if (!provider.fetch_scene_meshes(blobs) || !reader.decode(blobs.header, blobs.gpu, error)) return out;
    const codecs::MeshListResource& list = reader.resource();
    if (piece.mesh_row >= list.meshes.size() || list.meshes[piece.mesh_row].vertex_buffer >= list.vertex_buffers.size()) return out;
    for (const codecs::MeshListVertexElement& e : list.vertex_buffers[list.meshes[piece.mesh_row].vertex_buffer].elements) {
        out.push_back({e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step});
    }
    return out;
}

// The materials the piece can draw: the backdrop's own looks and every material a static prop draws, each with the
// shader row it is drawn with there, kept only when that row's vertex shader reads nothing the piece's vertices lack.
std::vector<EditorController::LevelMaterial> EditorController::backdrop_material_choices(model::BackdropPiece piece, PickScope scope) const {
    std::vector<LevelMaterial> out;
    const std::vector<codecs::MeshVertexElement> provided = backdrop_vertex_elements(piece);
    if (provided.empty()) return out;
    std::vector<LevelMaterial> candidates;
    if (Result<codecs::SceneResource> scene = codecs::stored_scene_resource(document()); scene.has_value()) {
        const codecs::SceneResource& tables = scene.value();
        for (const codecs::SceneRecord<24>& row : tables.table_2888) {
            u64 shaderset = 0;
            u32 element = 0, material_row = 0;
            std::memcpy(&shaderset, row.data(), 8);
            std::memcpy(&element, row.data() + 16, 4);
            std::memcpy(&material_row, row.data() + 20, 4);
            if (shaderset == 0 || material_row >= tables.symbols_2832.size()) continue;
            candidates.push_back({tables.symbols_2832[material_row], {shaderset, element}, false});
        }
    }
    for (const model::BackdropSourceRow& row : document().backdrop_source.rows) {
        if (row.shaderset != 0) candidates.push_back({row.material, {row.shaderset, row.element}, false});
    }
    for (const LevelMaterial& m : level_materials()) {
        if (!m.movable_only && m.shader.shaderset != 0) candidates.push_back(m);
    }
    std::map<std::pair<u64, u32>, bool> fits;
    const auto vertices_feed = [&](const importers::ShadersetRow& row) {
        const auto element = static_cast<u32>(row.element & 0xFFFFFFFFu);
        const auto [at, fresh] = fits.try_emplace({row.shaderset, element}, false);
        if (fresh) {
            std::vector<u8> bytes;
            if (shaderset_bytes(row.shaderset, bytes)) {
                const Result<std::vector<codecs::VertexInputElement>> reads = codecs::vs_input_signature(bytes, element);
                at->second = reads.has_value() && !codecs::first_missing_input(reads.value(), provided);
            }
        }
        return at->second;
    };
    std::unordered_set<u64> here, taken;   // a material whose first row fails may fit with another
    for (const LevelMaterial& m : candidates) {
        if (m.material == 0 || taken.contains(m.material)) continue;
        here.insert(m.material);
        if (vertices_feed(m.shader) && taken.insert(m.material).second) out.push_back({m.material, {m.shader.shaderset, static_cast<u32>(m.shader.element & 0xFFFFFFFFu)}, false});
    }
    if (scope == PickScope::ThisLevel || resource_catalog_ == nullptr) return out;

    // Same GI rule as a prop slot whose model has no other lit slot: the level's own k, or none.
    const u8 level_k = level_lit_k();
    for (LevelMaterial& m : out) {
        if (const importers::CatalogMaterial* known = resource_catalog_->material(m.material)) {
            m.level = known->levels.front();
            m.level_count = static_cast<u32>(known->levels.size());
        }
    }
    for (const importers::CatalogMaterial& m : resource_catalog_->materials()) {
        if (taken.contains(m.material) || m.rows.empty()) continue;
        LevelMaterial entry{m.material, m.rows.front().row, false, here.contains(m.material), m.levels.front(), static_cast<u32>(m.levels.size()), {}};
        bool gi_blocked = false;
        const importers::CatalogShaderRow* fit = nullptr;
        for (const importers::CatalogShaderRow& r : m.rows) {
            if (r.gi_k != 0 && r.gi_k != level_k) {
                gi_blocked = true;
                continue;
            }
            if (!vertices_feed(r.row)) continue;
            fit = &r;
            break;
        }
        if (fit != nullptr) {
            entry.shader = fit->row;
        } else if (gi_blocked && level_k == 0) {
            entry.why_not = "Lit, and this level has no finished lighting for it to use.";
        } else if (gi_blocked) {
            entry.why_not = "Lit for a level whose lighting reads " + std::to_string(m.rows.front().gi_k) + " slices per set; this level reads " +
                            std::to_string(level_k) + ", so it would light wrongly.";
        } else {
            entry.why_not = "Its shader needs vertex data this backdrop piece does not have.";
        }
        out.push_back(std::move(entry));
    }
    return out;
}

std::vector<model::BackdropPiece> EditorController::backdrop_pieces() const {
    if (!session_.is_open()) return {};
    return pieces_of(session_.corpus(), session_.settings().level_name, &document());
}

void EditorController::select_backdrop(std::span<const BackdropPick> picks, SelectMode mode) {
    std::vector<BackdropPick> held;
    if (mode != SelectMode::Replace) held.assign(selection_.backdrop().begin(), selection_.backdrop().end());
    for (const BackdropPick& pick : picks) {
        const auto at = std::ranges::find(held, pick.piece, &BackdropPick::piece);
        const bool want = mode == SelectMode::Toggle ? at == held.end() : mode != SelectMode::Remove;
        if (at != held.end()) held.erase(at);
        if (want) held.push_back(pick);
    }
    if (held.empty()) {
        clear_selection();
        return;
    }
    const u32 shown = held.back().draw;
    select_scene_object(SceneObjectRef{SceneObjectRef::Type::BackdropDraw, shown, shown});
    if (selection_.scene_object_) selection_.backdrop_ = std::move(held);
}

Status EditorController::delete_backdrop_pieces(std::vector<model::BackdropPiece> pieces) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (pieces.empty()) {
        for (const BackdropPick& pick : selection_.backdrop()) pieces.push_back(pick.piece);
    }
    if (pieces.empty()) return refused("UI.BACKDROP.DELETE", "Select backdrop pieces to delete.");
    const std::string label = pieces.size() == 1 ? "Delete backdrop piece" : "Delete " + std::to_string(pieces.size()) + " backdrop pieces";
    std::vector<model::BackdropPiece> next = document().deleted_backdrop;
    next.insert(next.end(), pieces.begin(), pieces.end());
    clear_selection();
    if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_deleted_backdrop(document(), std::move(next), label)), "backdrop change").ok()) {
        return refused("UI.BACKDROP.DELETE", "The backdrop pieces could not be deleted.");
    }
    return {};
}

Status EditorController::show_all_backdrop_pieces() {
    if (!session_.is_open() || document().hidden_backdrop.empty()) return {};
    return apply_authored(Result<persist::AuthoredCommand>(persist::author_set_hidden_backdrop(document(), {}, "Show every backdrop piece")), "backdrop change");
}

Status EditorController::reset_backdrop_materials() {
    if (!session_.is_open() || document().backdrop_materials.empty()) return {};
    return apply_authored(Result<persist::AuthoredCommand>(persist::author_set_backdrop_materials(document(), {}, "Backdrop: reset material swaps")), "backdrop change");
}

Status EditorController::restore_deleted_backdrop() {
    if (!session_.is_open() || document().deleted_backdrop.empty()) return {};
    if (!apply_authored(Result<persist::AuthoredCommand>(
            persist::author_set_deleted_backdrop(document(), {}, "Restore deleted backdrop pieces")), "backdrop change").ok()) {
        return refused("UI.BACKDROP.DELETE", "The deleted backdrop pieces could not be restored.");
    }
    return {};
}

Status EditorController::set_backdrop_pieces_hidden(std::span<const model::BackdropPiece> pieces, bool hide) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::vector<model::BackdropPiece> next = document().hidden_backdrop;
    std::size_t                       changed = 0;
    for (const model::BackdropPiece& piece : pieces) {
        const auto at = std::ranges::find(next, piece);
        if ((at != next.end()) == hide) continue;
        if (hide) next.push_back(piece);
        else next.erase(at);
        ++changed;
    }
    if (changed == 0) return refused("UI.BACKDROP.HIDE", hide ? "Every piece named is already hidden." : "No piece named is hidden.");
    const std::string label = changed == 1 ? (hide ? "Hide backdrop piece" : "Show backdrop piece")
                                           : (hide ? "Hide " : "Show ") + std::to_string(changed) + " backdrop pieces";
    if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_hidden_backdrop(document(), std::move(next), label)), "backdrop change").ok()) {
        return refused("UI.BACKDROP.HIDE", "The backdrop pieces could not be hidden or shown.");
    }
    return {};
}

bool EditorController::backdrop_is_none() const {
    const std::vector<model::BackdropPiece>& hidden = document().hidden_backdrop;
    return !hidden.empty() && hidden == backdrop_pieces();
}

Status EditorController::set_backdrop_none(bool none) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (!document().backdrop_source.level.empty()) {
        if (!none) return set_backdrop_source("");
        std::vector<model::BackdropPiece> own = pieces_of(session_.corpus(), session_.settings().level_name, nullptr);
        if (own.empty()) return refused("UI.BACKDROP.NONE", "This level's backdrop could not be read, so its pieces cannot be hidden.");
        if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_backdrop_source(document(), {}, std::move(own), "Backdrop: none")), "backdrop change").ok()) {
            return refused("UI.BACKDROP.NONE", "The backdrop could not be changed.");
        }
        return {};
    }
    std::vector<model::BackdropPiece> next;
    if (none) {
        next = backdrop_pieces();
        if (next.empty()) return refused("UI.BACKDROP.NONE", "This level's backdrop could not be read, so its pieces cannot be hidden.");
    }
    if (next == document().hidden_backdrop) return {};
    const char* label = none ? "Backdrop: none" : "Backdrop: its own";
    if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_hidden_backdrop(document(), std::move(next), label)), "backdrop change").ok()) {
        return refused("UI.BACKDROP.NONE", "The backdrop could not be changed.");
    }
    return {};
}

std::vector<EditorController::BackdropDonor> EditorController::backdrop_donors(const std::filesystem::path& corpus_root,
                                                                               const std::string& own_level) const {
    std::vector<BackdropDonor> out;
    if (corpus_root.empty()) return out;
    Result<std::shared_ptr<const importers::CorpusResources>> corpus = importers::CorpusResources::shared(corpus_root);
    if (!corpus.has_value()) return out;
    const u64 list_type = static_cast<u64>(rad_hash("CGMeshListResourceWin10"));
    constexpr u64 kEmptyListBytes = 56;   // the r14 globals' list: a header and no rows
    const u64 own = static_cast<u64>(rad_hash(own_level));
    for (const u64 level : session_.names().roster_levels()) {
        if (level == own) continue;
        const std::filesystem::path* list = corpus.value()->find(list_type, level);
        std::error_code ec;
        if (list == nullptr || std::filesystem::file_size(*list, ec) <= kEmptyListBytes || ec) continue;
        const std::optional<std::string> name = dist::stock_level_name(level);
        if (!name) continue;
        out.push_back({*name, corpus.value()->file_bytes(list_type, level), *name == "mpl_arena_a" || *name == "mpl_combat_dyson"});
    }
    std::ranges::sort(out, {}, &BackdropDonor::level);
    return out;
}

namespace {

// "Dyson" for mpl_combat_dyson.
std::string backdrop_title(std::string_view level) {
    static constexpr std::pair<std::string_view, std::string_view> kNamed[] = {
        {"mpl_arena_a", "Arena"},           {"mpl_lobby_b2", "Lobby"},         {"mpl_lobby_b_arena", "Arena lobby"},
        {"mpl_lobby_b_combat", "Combat lobby"}, {"mnu_master", "Main menu"}, {"mnu_master_mp_ingame", "In-game menu"},
    };
    for (const auto& [stem, title] : kNamed)
        if (level == stem) return std::string(title);
    for (const std::string_view prefix : {"mpl_", "combat_"})
        if (level.starts_with(prefix)) level.remove_prefix(prefix.size());
    std::string title(level);
    std::ranges::replace(title, '_', ' ');
    if (!title.empty() && title.front() >= 'a' && title.front() <= 'z') title.front() = static_cast<char>(title.front() - 'a' + 'A');
    return title;
}

}  // namespace

std::vector<BackdropChoice> backdrop_choices(const EditorController& c, const std::filesystem::path& corpus, const std::string& source_level) {
    using Kind = BackdropChoice::Kind;
    std::vector<BackdropChoice> out;
    for (const EditorController::BackdropDonor& donor : c.backdrop_donors(corpus, source_level)) {
        std::string note = std::format("Adds {:.1f} MB to the map file.", static_cast<double>(donor.bytes) / (1024.0 * 1024.0));
        if (!donor.preview_exact) note += " The viewport shows it approximately; the game draws it correctly.";
        out.push_back({Kind::Level, donor.level, backdrop_title(donor.level), std::move(note)});
    }
    std::ranges::sort(out, {}, &BackdropChoice::title);
    const BackdropChoice first[] = {
        {Kind::None, {}, "No backdrop", "Black all around the map."},
        {Kind::Own, {}, "Its own (" + backdrop_title(source_level) + ")", "The scenery of the level the map is made from."},
    };
    out.insert(out.begin(), std::begin(first), std::end(first));
    return out;
}

Status apply_backdrop_choice(EditorController& c, const BackdropChoice& choice) {
    switch (choice.kind) {
        case BackdropChoice::Kind::None: return c.set_backdrop_none(true);
        case BackdropChoice::Kind::Own: return c.backdrop_is_none() ? c.set_backdrop_none(false) : c.set_backdrop_source({});
        case BackdropChoice::Kind::Level: return c.set_backdrop_source(choice.level);
    }
    return {};
}

Status EditorController::set_backdrop_source(const std::string& level) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const bool own = level.empty() || level == session_.settings().level_name;
    if (own) {
        if (document().backdrop_source.level.empty()) return {};
        if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_backdrop_source(document(), {}, {}, "Backdrop: its own")), "backdrop change").ok()) {
            return refused("UI.BACKDROP.SOURCE", "The backdrop could not be changed.");
        }
        return {};
    }
    if (level == document().backdrop_source.level) return {};
    CorpusEnvironmentProvider donor(session_.corpus(), level);
    render::MeshBlobs blobs;
    std::vector<u8> scene_bytes;
    codecs::MeshListReader reader;
    std::string error = "its files are not in the game's level files";
    if (!donor.fetch_scene_meshes(blobs) || !donor.fetch_scene(scene_bytes) || !reader.decode(blobs.header, blobs.gpu, error)) {
        return refused("UI.BACKDROP.SOURCE", "The backdrop of " + level + " cannot be read: " + error + ".");
    }
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(scene_bytes);
    if (!scene.has_value()) return refused("UI.BACKDROP.SOURCE", "The backdrop of " + level + " cannot be read: its scene does not decode.");
    if (reader.resource().draws.empty()) return refused("UI.BACKDROP.SOURCE", level + " has no backdrop to take.");
    std::optional<model::BackdropSource> captured =
        codecs::capture_backdrop_source(level, reader.resource(), scene.value().symbols_2832, scene.value().table_2888, error);
    if (!captured) return refused("UI.BACKDROP.SOURCE", "The backdrop of " + level + " cannot be taken: " + error);
    if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_backdrop_source(document(), std::move(*captured), {}, "Backdrop: " + level)), "backdrop change").ok()) {
        return refused("UI.BACKDROP.SOURCE", "The backdrop could not be changed.");
    }
    return {};
}

Status EditorController::swap_backdrop_material(model::BackdropPiece piece, u64 material) {
    if (!session_.is_open()) return refused("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::vector<model::BackdropMaterial> next = document().backdrop_materials;
    std::erase_if(next, [&](const model::BackdropMaterial& m) { return m.piece == piece; });
    if (material != 0) {
        const std::vector<LevelMaterial> choices = backdrop_material_choices(piece, PickScope::AllLevels);
        const auto chosen = std::ranges::find_if(choices, [&](const LevelMaterial& m) { return m.material == material; });
        if (chosen == choices.end()) {
            return refused("UI.BACKDROP.MATERIAL", "This backdrop piece can't take that material: no prop draws it with a "
                                                   "shader this piece's vertices can feed. Pick another.");
        }
        if (!chosen->why_not.empty()) return refused(chosen->why_not.starts_with("Lit") ? "UI.BACKDROP.GI_MISMATCH" : "UI.BACKDROP.MATERIAL", chosen->why_not);
        next.push_back({piece, material, chosen->shader.shaderset, static_cast<u32>(chosen->shader.element)});
    }
    std::ranges::sort(next, {}, &model::BackdropMaterial::piece);
    if (next == document().backdrop_materials) return {};
    const char* label = material != 0 ? "Swap backdrop material" : "Restore backdrop material";
    if (!apply_authored(Result<persist::AuthoredCommand>(persist::author_set_backdrop_materials(document(), std::move(next), label)), "backdrop change").ok()) {
        return refused("UI.BACKDROP.MATERIAL", "The backdrop material could not be changed.");
    }
    return {};
}

}  // namespace echo::ui
