#include <ui/made_again.hpp>

#include <algorithm>
#include <deque>
#include <map>
#include <numeric>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_surgery.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/document-model/document.hpp>
#include <echo/importers/texture_tint.hpp>
#include <ui/mesh_source.hpp>

namespace echo::ui {
namespace {

using Rows = std::vector<std::vector<codecs::VertexSource>>;
constexpr u32 kLeftOut = 0;   // a light corner that is made again
constexpr const char* kGivenUp = "Opening was cancelled.";

Status refused(std::string message) { return Status(std::vector<Diagnostic>{{Severity::Blocking, "CHANGES.MADE_FROM_GAME", std::move(message), {}, {}}}); }

template <class Answer>
Status status_of(const Answer& answer) {
    return Status(std::vector<Diagnostic>(answer.diagnostics().begin(), answer.diagnostics().end()));
}

bool same_picture(const model::TextureBody& a, const model::TextureBody& b) {
    return a.dxgi_format == b.dxgi_format && a.streaming_disabled == b.streaming_disabled
           && std::ranges::equal(a.mips, b.mips, [](const model::TextureMip& x, const model::TextureMip& y) { return x.width == y.width && x.height == y.height && x.blocks == y.blocks; });
}

// ── Pictures ──

struct PictureSource {
    u64                               game_picture{};
    std::optional<model::TextureTint> tint;   // nullopt: the game's picture as it is
};

// By the Texture resource's name: every picture of the map that is made from one of the game's.
std::map<u64, PictureSource> pictures_from_game(const model::Document& doc) {
    std::unordered_map<u32, u64> name_of;
    std::unordered_set<u64>      own_pictures;
    std::map<u64, PictureSource> sources;
    for (const model::Resource& r : doc.resources) {
        if (r.kind != model::ResourceKind::Texture) continue;
        name_of.emplace(static_cast<u32>(r.id), static_cast<u64>(r.name));
        own_pictures.insert(static_cast<u64>(r.name));
    }
    for (const model::Resource& r : doc.resources) {
        const auto* edit = std::get_if<model::MaterialEditBody>(&r.body);
        if (edit == nullptr) continue;
        for (const model::TextureTint& tint : edit->texture_tints) {
            const auto bound = std::ranges::find(edit->textures, tint.input, &model::TextureBinding::input_name);
            const auto name = bound == edit->textures.end() ? name_of.end() : name_of.find(static_cast<u32>(bound->texture));
            if (name != name_of.end() && !own_pictures.contains(static_cast<u64>(tint.base_texture))) sources.emplace(name->second, PictureSource{static_cast<u64>(tint.base_texture), tint});
        }
    }
    for (const model::DerivedMark& mark : doc.derived_marks)
        if (mark.kind == model::ResourceKind::Texture) sources.emplace(static_cast<u64>(mark.name), PictureSource{mark.stock_name, std::nullopt});
    return sources;
}

class GamePictures {
public:
    explicit GamePictures(const std::filesystem::path& corpus) : files_(corpus) {}

    // Colouring a large picture takes seconds, so each picture and colour is made once.
    const Result<model::TextureBody>& make(const PictureSource& from) {
        const auto same = std::ranges::find_if(made_, [&](const auto& m) { return m.first.game_picture == from.game_picture && same_colour(m.first.tint, from.tint); });
        return same != made_.end() ? same->second : made_.emplace_back(from, make_new(from)).second;
    }

private:
    static bool same_colour(const std::optional<model::TextureTint>& a, const std::optional<model::TextureTint>& b) {
        return a && b ? a->tint == b->tint && a->mode == b->mode && a->hue == b->hue : !a && !b;
    }

    Result<model::TextureBody> make_new(const PictureSource& from) {
        using Made = Result<model::TextureBody>;
        render::TextureBlobs blobs;
        if (!files_.fetch(Symbol64{from.game_picture}, blobs)) return Made(std::vector<Diagnostic>{{Severity::Blocking, "CHANGES.MADE_FROM_GAME", "A picture this map recolours is not in the game files on this PC.", {}, {}}});
        const importers::PackfileFetch fetch = [this](u64 packfile, u32, std::vector<u8>& out) { return files_.fetch_packfile(Symbol64{packfile}, out); };
        if (!from.tint) return importers::read_texture_chain(blobs.resource, blobs.sidecar, fetch);
        const Result<importers::DecodedChain> chain = importers::decode_texture(blobs.resource, blobs.sidecar, fetch);
        if (!chain.has_value()) return Made(std::vector<Diagnostic>(chain.diagnostics().begin(), chain.diagnostics().end()));
        return importers::tint_texture(chain.value(), chain.value().dxgi_format, from.tint->tint, from.tint->mode, from.tint->hue);
    }

    CorpusTextureProvider                                             files_;
    std::deque<std::pair<PictureSource, Result<model::TextureBody>>> made_;
};

// Counted before the first part is made, which can take minutes.
Status within_limits(const model::Document& doc) {
    std::size_t pictures = 0, models = 0, cuts = 0;
    for (const model::Resource& r : doc.resources) {
        if (const auto* body = std::get_if<model::TextureBody>(&r.body)) pictures += body->mips.empty();
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) ++models, cuts += edit->cuts.size();
    }
    const auto more = [](std::size_t most, const char* what) { return refused("This map has more than " + std::to_string(most) + " " + what + ", which is more than a small file can hold."); };
    if (pictures > kMostGamePictures) return more(kMostGamePictures, "recoloured pictures from the game");
    if (models > kMostGameModels) return more(kMostGameModels, "changed models from the game");
    if (cuts > kMostCuts) return more(kMostCuts, "cuts in models from the game");
    return {};
}

// ── Light choices of changed models ──

template <class Doc>
auto* table_in(Doc& doc, std::string_view type) {
    const u64  name = static_cast<u64>(rad_hash(type));
    const auto found = std::ranges::find_if(doc.resources, [&](const model::Resource& r) { return r.kind == model::ResourceKind::Opaque && static_cast<u64>(r.name) == name; });
    return found == doc.resources.end() ? nullptr : std::get_if<model::OpaqueBody>(&found->body);
}

// Every object's light corners in one list, and where each object's run of them starts.
struct LightCorners {
    codecs::StaticInstanceResource objects;
    std::vector<u32>               corners;

    // nullptr: the object has no such run, or one of another length.
    u32* run(u64 nodeid, u32 mesh, std::size_t count) {
        const codecs::StaticInstanceMesh* at = codecs::find_lightmap_mesh(objects, codecs::lightmap_mesh_key(nodeid, mesh));
        if (at == nullptr || at->lightmap_vertex_count != count || u64{at->first_lightmap_vertex} + count > corners.size()) return nullptr;
        return corners.data() + at->first_lightmap_vertex;
    }
};
std::optional<LightCorners> light_corners(const model::Document& doc) {
    const model::OpaqueBody* objects = table_in(doc, codecs::static_instance_emitter().type_name);
    const model::OpaqueBody* corners = table_in(doc, codecs::lightmap_uv_emitter().type_name);
    if (objects == nullptr || corners == nullptr) return std::nullopt;
    const Result<std::vector<u8>> bytes = codecs::static_instance_model_from_body(*objects);
    if (!bytes.has_value()) return std::nullopt;
    Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes.value());
    Result<std::vector<u32>>               values = codecs::lightmap_uvs_from_body(*corners);
    if (!table.has_value() || !values.has_value()) return std::nullopt;
    return LightCorners{std::move(table.value()), std::move(values.value())};
}

// The object's corners of one mesh, taken from those its owner has in the base. Empty: the base doesn't have them.
std::vector<u32> corners_from_base(LightCorners& base, const codecs::CarryRecipe& recipe, const std::vector<codecs::VertexSource>& picks) {
    std::vector<u32> made;
    made.reserve(picks.size());
    for (const codecs::VertexSource pick : picks) {
        const u32* run = pick.row < recipe.owner_counts.size() ? base.run(recipe.owner, pick.row, recipe.owner_counts[pick.row]) : nullptr;
        if (run == nullptr || pick.vertex >= recipe.owner_counts[pick.row]) return {};
        made.push_back(run[pick.vertex]);
    }
    return made;
}

// What an uncut copy records: every corner of the game's model, in order.
Rows all_corners(const codecs::CarryRecipe& recipe) {
    Rows rows(recipe.owner_counts.size());
    for (u32 m = 0; m < rows.size(); ++m)
        for (u32 v = 0; v < recipe.owner_counts[m]; ++v) rows[m].push_back({m, v});
    return rows;
}

// By nodeid: the changed game model each object draws, and the object's name; a null model for every other object.
struct Drawn {
    const model::ModelEditBody* model{};
    u64                         key{};
    std::string                 name;
};
std::unordered_map<u64, Drawn> drawn_models(const model::Document& doc) {
    std::unordered_map<u64, const model::ModelEditBody*> edits;
    for (const model::Resource& r : doc.resources)
        if (const auto* edit = std::get_if<model::ModelEditBody>(&r.body)) edits.emplace(static_cast<u64>(r.name), edit);
    const CsNameHash              system = codecs::static_instance_system();
    const std::optional<FieldId>  asset = codecs::record_field_id(system, "asset");
    std::unordered_map<u64, Drawn> drawn;
    for (const model::Actor& a : doc.actors) {
        Drawn& d = drawn[static_cast<u64>(a.nodeid)];
        d.name = a.name;
        for (const model::ComponentInstance& c : a.components) {
            if (c.system != system) continue;
            for (const auto& [id, value] : c.fields) {
                const auto* key = asset && id == *asset ? std::get_if<Symbol64>(&value.v) : nullptr;
                const auto  edit = key == nullptr ? edits.end() : edits.find(static_cast<u64>(*key));
                if (edit != edits.end()) d = {edit->second, edit->first, a.name};
            }
        }
    }
    return drawn;
}

class GameModels {
public:
    explicit GameModels(const std::filesystem::path& corpus) : files_(corpus, MeshBucket::Instanced) {}

    // Many objects draw one model, so each model is worked out once. Empty: it can't be, or all objects together have more
    // corners than a map can.
    Rows rows_of(const Drawn& drawn, const codecs::CarryRecipe& recipe) {
        if (drawn.model == nullptr) {
            const u64 corners = std::accumulate(recipe.owner_counts.begin(), recipe.owner_counts.end(), u64{0});   // a number from the file
            return within_limit(corners) ? all_corners(recipe) : Rows();
        }
        const auto [at, fresh] = made_.try_emplace(drawn.key);
        if (fresh) {
            render::MeshBlobs root;
            if (files_.fetch(drawn.model->base, root)) {
                Result<codecs::DerivedModel> derived = codecs::derive_model(*drawn.model, root.header, root.gpu, drawn.key);
                if (derived.has_value()) at->second = std::move(derived.value().vertex_source);
            }
        }
        u64 corners = 0;
        for (const auto& row : at->second) corners += row.size();
        return within_limit(corners) ? at->second : Rows();
    }

private:
    bool within_limit(u64 corners) {
        constexpr u64 kMostCorners = 64'000'000;   // half a gigabyte of them
        if (corners > kMostCorners - corners_) return false;
        corners_ += corners;
        return true;
    }

    u64                           corners_ = 0;   // handed out so far
    CorpusMeshProvider            files_;
    std::unordered_map<u64, Rows> made_;
};

}  // namespace

Result<u64> leave_out_made_parts(persist::MapContent& map, const persist::MapContent& base, const std::filesystem::path& corpus) {
    const auto stop = [](const Status& why) { return Result<u64>(std::vector<Diagnostic>(why.diagnostics().begin(), why.diagnostics().end())); };
    model::Document& doc = map.doc;
    model::OpaqueBody*                   table = table_in(doc, codecs::lightmap_uv_emitter().type_name);
    const std::unordered_map<u64, Drawn> drawn = drawn_models(doc);
    codecs::CarryRecipes                 recipes;
    if (table != nullptr) {
        Result<codecs::CarryRecipes> read = codecs::recorded_carry_recipes(*table);
        if (!read.has_value()) return stop(status_of(read));
        recipes = std::move(read.value());
        std::erase_if(recipes, [&](const auto& recipe) { return !drawn.contains(recipe.first); });
        // Copying objects leaves the records out of order, which nothing reads; made again they are sorted.
        *table = codecs::lightmap_uv_body_with_carry_recipes(std::move(*table), recipes);
    }
    const Result<u64> whole = persist::content_hash(map);
    if (!whole.has_value()) return whole;

    const std::map<u64, PictureSource> sources = pictures_from_game(doc);
    GamePictures                       pictures(corpus);
    for (model::Resource& r : doc.resources) {
        auto*      body = std::get_if<model::TextureBody>(&r.body);
        const auto from = body == nullptr ? sources.end() : sources.find(static_cast<u64>(r.name));
        if (from == sources.end()) continue;
        const Result<model::TextureBody> made = pictures.make(from->second);
        if (!made.has_value() || !same_picture(made.value(), *body))
            return stop(refused("This map holds a changed copy of a picture from the game that can't be made again from the game alone, and sending it would send the game's own picture. "
                                "Colour the game's picture again in Materials, or use a picture file of your own there."));
        body->mips.clear();
    }

    if (recipes.empty()) return whole;
    GameModels                  models(corpus);
    std::optional<LightCorners> own = light_corners(doc), before = light_corners(base.doc);
    for (auto& [nodeid, recipe] : recipes) {
        const Drawn& object = drawn.at(nodeid);
        if (recipe.rows.empty() || models.rows_of(object, recipe) != recipe.rows)
            return stop(refused("The detail levels or cuts of \"" + object.name + "\" can't be made again from the game's model alone, and sending them would send lists worked out from it. "
                                "Set its detail levels again, or put the game's model back."));
        for (u32 m = 0; own && before && m < recipe.rows.size(); ++m) {
            u32*                   run = own->run(nodeid, m, recipe.rows[m].size());
            const std::vector<u32> made = corners_from_base(*before, recipe, recipe.rows[m]);
            if (run != nullptr && !made.empty() && std::equal(made.begin(), made.end(), run)) std::fill_n(run, made.size(), kLeftOut);
        }
        recipe.rows.clear();
    }
    if (own) *table = codecs::lightmap_uv_body_with_pool(std::move(*table), codecs::encode_lightmap_uv_pool(own->corners));
    *table = codecs::lightmap_uv_body_with_carry_recipes(std::move(*table), recipes);
    return whole;
}

Status make_left_out_parts(persist::MapContent& map, const persist::MapContent& base, const std::filesystem::path& corpus, const std::function<bool()>& given_up) {
    model::Document& doc = map.doc;
    if (Status small = within_limits(doc); !small.ok()) return small;
    const auto stopped = [&] { return given_up && given_up(); };
    const std::map<u64, PictureSource> sources = pictures_from_game(doc);
    GamePictures                       pictures(corpus);
    u64                                picture_bytes = 0;
    for (model::Resource& r : doc.resources) {
        auto* body = std::get_if<model::TextureBody>(&r.body);
        if (body == nullptr || !body->mips.empty()) continue;
        const auto from = sources.find(static_cast<u64>(r.name));
        if (from == sources.end()) return refused("This map leaves out a picture without saying which of the game's it is made from.");
        if (stopped()) return refused(kGivenUp);
        const Result<model::TextureBody>& made = pictures.make(from->second);
        if (!made.has_value()) return status_of(made);
        for (const model::TextureMip& mip : made.value().mips) picture_bytes += mip.blocks.size();
        if (picture_bytes > kMostGamePictureBytes) return refused("This map recolours more pictures from the game than a small file can hold.");
        *body = made.value();
    }

    model::OpaqueBody* table = table_in(doc, codecs::lightmap_uv_emitter().type_name);
    if (table == nullptr) return {};
    Result<codecs::CarryRecipes> read = codecs::recorded_carry_recipes(*table);
    if (!read.has_value()) return status_of(read);
    codecs::CarryRecipes& recipes = read.value();
    if (recipes.empty()) return {};
    const std::unordered_map<u64, Drawn> drawn = drawn_models(doc);
    GameModels                           models(corpus);
    std::optional<LightCorners>          own = light_corners(doc), before = light_corners(base.doc);
    for (auto& [nodeid, recipe] : recipes) {
        const auto object = drawn.find(nodeid);
        if (!recipe.rows.empty() || object == drawn.end()) continue;
        if (stopped()) return refused(kGivenUp);
        recipe.rows = models.rows_of(object->second, recipe);
        if (recipe.rows.empty()) return refused("The detail levels or cuts of \"" + object->second.name + "\" can't be made from the game files on this PC.");
        for (u32 m = 0; own && before && m < recipe.rows.size(); ++m) {
            u32* run = own->run(nodeid, m, recipe.rows[m].size());
            if (run == nullptr || !std::all_of(run, run + recipe.rows[m].size(), [](u32 corner) { return corner == kLeftOut; })) continue;
            const std::vector<u32> made = corners_from_base(*before, recipe, recipe.rows[m]);
            std::ranges::copy(made, run);
        }
    }
    if (own) *table = codecs::lightmap_uv_body_with_pool(std::move(*table), codecs::encode_lightmap_uv_pool(own->corners));
    *table = codecs::lightmap_uv_body_with_carry_recipes(std::move(*table), recipes);
    return {};
}

}  // namespace echo::ui
