#include <ui/mesh_source.hpp>
#include <ui/app_jobs.hpp>
#include <ui/quest_shaderset_provider.hpp>

#include <algorithm>
#include <array>
#include <span>
#include <optional>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <functional>
#include <future>
#include <variant>

#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/backdrop_materials.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/material_author.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/distribution/install_detect.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/spec-registry/registry.hpp>
#include <echo/importers/palette_index.hpp>
#include <ui/gamemode_parts.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>
#include <ui/session.hpp>
#include <system_error>

namespace echo::ui {
namespace {

bool read_all(const std::filesystem::path& path, std::vector<u8>& out) {
    std::error_code ec;
    const auto      size = std::filesystem::file_size(path, ec);
    if (ec) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.resize(static_cast<std::size_t>(size));
    if (!out.empty()) in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(size));
    return in.good() || in.eof();
}

// `0x` followed by exactly sixteen hex digits, and nothing else. Anything looser would read
// `0xE642BFB1ABCF76DF_old.bin` as a hash, and a near-miss filename is exactly how a wrong asset
// gets served under a right-looking key.
bool hash_from_stem(const std::string& stem, u64& out) {
    if (stem.size() != 18 || stem[0] != '0' || (stem[1] != 'x' && stem[1] != 'X')) return false;
    u64 value = 0;
    for (std::size_t i = 2; i < stem.size(); ++i) {
        const char c = stem[i];
        u64        digit = 0;
        if (c >= '0' && c <= '9') digit = static_cast<u64>(c - '0');
        else if (c >= 'a' && c <= 'f') digit = static_cast<u64>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = static_cast<u64>(c - 'A' + 10);
        else return false;
        value = (value << 4) | digit;
    }
    out = value;
    return true;
}

// `dir` is <corpus>/<type folder>, with a Quest level's stage laid over it (data_folder_index).
std::unordered_map<u64, std::filesystem::path> index_bucket(const std::filesystem::path& dir, std::size_t& named) {
    return data_folder_index(dir, &named);
}

// The GPU sidecar bucket is rad_hash(<resource type name> + "gpu") and the extract stores it under
// that hash as a directory name. These are directory NAMES here, not identities the shell computes.
struct BucketPair {
    const char* header;
    const char* gpu;
};

BucketPair buckets_of(MeshBucket which) noexcept {
    switch (which) {
        case MeshBucket::MeshList:
            return {"CGMeshListResourceWin10", "0xE642BFB1ABCF76DF"};
        case MeshBucket::Instanced:
            break;
    }
    return {"CGInstancedModelResourceWin10", "0xE7A8AB5CEAEF49CB"};
}

}  // namespace

CorpusMeshProvider::CorpusMeshProvider(std::filesystem::path corpus_root, MeshBucket bucket)
    : corpus_(std::move(corpus_root)), bucket_(bucket) {}

void CorpusMeshProvider::build_index() {
    indexed_ = true;
    if (corpus_.empty()) return;
    const BucketPair names = buckets_of(bucket_);
    std::size_t      gpu_named = 0;
    headers_ = index_bucket(corpus_ / names.header, named_files_);
    gpus_ = index_bucket(corpus_ / names.gpu, gpu_named);
    if (bucket_ == MeshBucket::MeshList) {
        std::size_t scene_named = 0;
        scenes_ = index_bucket(corpus_ / "CGSceneResourceWin10", scene_named);
    }
}

const CorpusMeshProvider::Index& CorpusMeshProvider::headers() {
    if (!indexed_) build_index();
    return headers_;
}

const CorpusMeshProvider::Index& CorpusMeshProvider::gpus() {
    if (!indexed_) build_index();
    return gpus_;
}

bool CorpusMeshProvider::fetch(Symbol64 asset, render::MeshBlobs& out) {
    ++requested_;
    const Index& header_index = headers();
    const Index& gpu_index = gpus();
    const auto   header = header_index.find(static_cast<u64>(asset));
    if (header == header_index.end()) return false;
    const auto gpu = gpu_index.find(static_cast<u64>(asset));
    if (gpu == gpu_index.end()) return false;
    // Both halves or neither: a header without its GPU blob decodes to confident garbage, because
    // the positions live in the sidecar rather than in the header file.
    if (!read_all(header->second, out.header)) return false;
    if (!read_all(gpu->second, out.gpu)) return false;
    out.scene.clear();
    if (const auto scene = scenes_.find(static_cast<u64>(asset)); scene != scenes_.end() && !read_all(scene->second, out.scene)) {
        out.scene.clear();
    }
    ++found_;
    return true;
}

bool CorpusMeshProvider::fetch_header(Symbol64 asset, std::vector<u8>& out) {
    const Index& index = headers();
    const auto   header = index.find(static_cast<u64>(asset));
    return header != index.end() && gpus().contains(static_cast<u64>(asset)) && read_all(header->second, out);
}

CorpusMaterialProvider::CorpusMaterialProvider(std::filesystem::path corpus_root)
    : corpus_(std::move(corpus_root)) {}

bool read_game_file(const std::filesystem::path& path, std::vector<u8>& out) { return read_all(path, out); }

std::optional<std::filesystem::path> CorpusMaterialProvider::file_of(Symbol64 asset) {
    if (!indexed_) {
        indexed_ = true;
        if (!corpus_.empty()) {
            std::size_t named = 0;
            index_ = index_bucket(corpus_ / "CGMaterialResourceWin10", named);
            files_ = index_.size();
        }
    }
    const auto found = index_.find(static_cast<u64>(asset));
    return found != index_.end() ? std::optional(found->second) : std::nullopt;
}

bool CorpusMaterialProvider::fetch(Symbol64 asset, std::vector<u8>& out) {
    ++requested_;
    const std::optional<std::filesystem::path> file = file_of(asset);
    if (!file || !read_all(*file, out)) return false;
    ++found_;
    return true;
}

CorpusTextureProvider::CorpusTextureProvider(std::filesystem::path corpus_root)
    : corpus_(std::move(corpus_root)) {}

std::unique_ptr<render::TextureProvider> CorpusTextureProvider::packfile_reader() const {
    return std::make_unique<CorpusTextureProvider>(corpus_);
}

const CorpusTextureProvider::Index& CorpusTextureProvider::headers() {
    if (!indexed_) {
        indexed_ = true;
        if (!corpus_.empty()) {
            std::size_t named = 0;
            headers_ = index_bucket(corpus_ / "cgtextureresourceWin10", named);
            sidecars_ = index_bucket(corpus_ / "0xBEAC1969CB7B8861", named);
            files_ = headers_.size();
        }
    }
    return headers_;
}

const CorpusTextureProvider::Index& CorpusTextureProvider::sidecars() {
    headers();
    return sidecars_;
}

const CorpusTextureProvider::Index& CorpusTextureProvider::packfiles() {
    if (!packfiles_indexed_) {
        packfiles_indexed_ = true;
        if (!corpus_.empty()) {
            std::size_t named = 0;
            packfiles_ = index_bucket(corpus_ / "RawTexturePackfileWin10", named);
            packfile_files_ = packfiles_.size();
        }
    }
    return packfiles_;
}

bool CorpusTextureProvider::fetch(Symbol64 asset, render::TextureBlobs& out) {
    ++requested_;
    const Index& header_index = headers();
    const Index& sidecar_index = sidecars();
    const auto   header = header_index.find(static_cast<u64>(asset));
    if (header == header_index.end()) return false;
    const auto sidecar = sidecar_index.find(static_cast<u64>(asset));
    // ★ BOTH FILES OR NEITHER. The header word at +192 says which of them holds the DDS, and the
    //   sidecar exists for all 12,275/12,275 assets -- holding sixteen zero bytes when the payload
    //   is inline. A missing half is not a texture with a missing half; it is a different asset.
    if (sidecar == sidecar_index.end()) return false;
    if (!read_all(header->second, out.resource)) return false;
    if (!read_all(sidecar->second, out.sidecar)) return false;
    bytes_read_ += out.resource.size() + out.sidecar.size();
    ++found_;
    return true;
}

bool CorpusTextureProvider::fetch_packfile(Symbol64 asset, std::vector<u8>& out) {
    ++packfiles_requested_;
    const Index& index = packfiles();
    const auto   found = index.find(static_cast<u64>(asset));
    if (found == index.end()) return false;
    if (!read_all(found->second, out)) return false;
    bytes_read_ += out.size();
    ++packfiles_found_;
    return true;
}

CorpusShaderSetProvider::CorpusShaderSetProvider(std::filesystem::path corpus_root,
                                                 std::string level_name, LevelTable level_table)
    : corpus_(std::move(corpus_root)), level_(std::move(level_name)), level_table_(std::move(level_table)) {}

void CorpusShaderSetProvider::build_index() {
    indexed_ = true;
    if (corpus_.empty()) return;
    std::size_t named = 0;
    shadersets_ = index_bucket(corpus_ / "CGShaderSetResourceWin10", named);
    files_ = shadersets_.size();

    std::size_t level_named = 0;
    const std::unordered_map<u64, std::filesystem::path> levels =
        index_bucket(corpus_ / "CGStaticInstanceResourceWin10", level_named);
    level_files_ = levels.size();
    if (level_.empty()) return;
    const auto found = levels.find(static_cast<u64>(rad_hash(level_)));
    if (found == levels.end()) return;
    level_path_ = found->second;
    level_present_ = true;
}

bool CorpusShaderSetProvider::fetch_level_static_instances(std::vector<u8>& out) {
    if (level_table_ && level_table_(out)) return true;
    if (!indexed_) build_index();
    if (!level_present_) return false;
    return read_all(level_path_, out);
}

std::optional<std::filesystem::path> CorpusShaderSetProvider::file_of(Symbol64 shaderset) {
    if (!indexed_) build_index();
    const auto found = shadersets_.find(static_cast<u64>(shaderset));
    return found != shadersets_.end() ? std::optional(found->second) : std::nullopt;
}

bool CorpusShaderSetProvider::fetch_shaderset(Symbol64 asset, std::vector<u8>& out) {
    ++requested_;
    const std::optional<std::filesystem::path> file = file_of(asset);
    if (!file || !read_all(*file, out)) return false;
    ++found_;
    return true;
}

namespace {
std::unordered_map<u64, std::filesystem::path> index_packages(const std::filesystem::path& root, const char* bucket) {
    std::unordered_map<u64, std::filesystem::path> out;
    if (root.empty()) return out;
    out = data_folder_index(root / bucket);
    std::error_code ec;
    for (const auto& pkg : std::filesystem::directory_iterator(root, ec)) {
        if (!pkg.is_directory(ec)) continue;
        const std::filesystem::path dir = pkg.path() / bucket;
        if (!std::filesystem::is_directory(dir, ec)) continue;
        for (auto& [key, path] : data_folder_index(dir)) out.emplace(key, std::move(path));
    }
    return out;
}
}  // namespace

CorpusQuestShaderSetProvider::CorpusQuestShaderSetProvider(std::filesystem::path quest_root, std::filesystem::path pc_root)
    : quest_root_(std::move(quest_root)), pc_root_(std::move(pc_root)) {}

void CorpusQuestShaderSetProvider::build_index() {
    indexed_ = true;
    bodies_ = index_packages(quest_root_, "CGShaderSetResourceAndroid");
    streams_ = index_packages(quest_root_, "0x0594EE663256AAD3");
    const auto pc_sets = index_packages(pc_root_, "CGShaderSetResourceWin10");

    std::vector<u64> keys;
    keys.reserve(bodies_.size());
    for (const auto& [key, path] : bodies_) {
        if (streams_.contains(key)) keys.push_back(key);
        else ++streamless_;
    }
    std::sort(keys.begin(), keys.end());
    for (const u64 key : keys)
        if (!pc_sets.contains(key)) quest_only_.push_back(static_cast<Symbol64>(key));
}

bool CorpusQuestShaderSetProvider::fetch(Symbol64 set, std::vector<u8>& data, std::vector<u8>& gpu) {
    if (!indexed_) build_index();
    const auto body = bodies_.find(static_cast<u64>(set));
    const auto stream = streams_.find(static_cast<u64>(set));
    if (body == bodies_.end() || stream == streams_.end()) return false;
    return read_all(body->second, data) && read_all(stream->second, gpu);
}

void CorpusQuestShaderSetProvider::list_quest_only(std::vector<Symbol64>& out) {
    if (!indexed_) build_index();
    out = quest_only_;
}

CorpusLightmapProvider::CorpusLightmapProvider(std::filesystem::path corpus_root, std::string level_name)
    : corpus_(corpus_root), level_(std::move(level_name)), textures_(corpus_root) {}

bool CorpusLightmapProvider::fetch_level_file(const char* bucket, std::vector<u8>& out) const {
    if (corpus_.empty() || level_.empty()) return false;
    std::size_t named = 0;
    const std::unordered_map<u64, std::filesystem::path> files = index_bucket(corpus_ / bucket, named);
    const auto found = files.find(static_cast<u64>(rad_hash(level_)));
    return found != files.end() && read_all(found->second, out);
}

bool CorpusLightmapProvider::fetch_static_instances(std::vector<u8>& out) {
    return fetch_level_file("CGStaticInstanceResourceWin10", out);
}

bool CorpusLightmapProvider::fetch_light_uv_pool(std::vector<u8>& out) {
    return fetch_level_file("0xDD3FF9850E4EED35", out);
}

bool CorpusLightmapProvider::fetch_light_maps(std::vector<u8>& out) {
    return fetch_level_file("CGLightMapResourceWin10", out);
}

bool CorpusLightmapProvider::fetch_scene(std::vector<u8>& out) {
    return fetch_level_file("CGSceneResourceWin10", out);
}

void CorpusLightmapProvider::fetch_companion_scenes(std::vector<std::vector<u8>>& out) {
    if (corpus_.empty()) return;
    std::size_t named = 0;
    const std::unordered_map<u64, std::filesystem::path> files = index_bucket(corpus_ / "CGSceneResourceWin10", named);
    for (const std::string& companion : dist::stock_level_companions(level_)) {
        const auto found = files.find(static_cast<u64>(rad_hash(companion)));
        if (found == files.end()) continue;
        std::vector<u8> bytes;
        if (read_all(found->second, bytes)) out.push_back(std::move(bytes));
    }
}

bool CorpusLightmapProvider::fetch_probe_resource(std::vector<u8>& out) {
    return fetch_level_file("CGReflectionProbeResourceWin10", out);
}

bool CorpusLightmapProvider::fetch_probe_sidecar(std::vector<u8>& out) {
    return fetch_level_file("0x5004F0B9F6645271", out);
}

bool CorpusLightmapProvider::fetch_decals(std::vector<u8>& out) {
    return fetch_level_file("CDecalCRWin10", out);
}

CorpusEnvironmentProvider::CorpusEnvironmentProvider(std::filesystem::path corpus_root, std::string level_name,
                                                     const model::Document* document)
    : corpus_(std::move(corpus_root)), level_(std::move(level_name)), document_(document) {}

bool CorpusEnvironmentProvider::fetch_named_file(const char* bucket, const std::string& name, std::vector<u8>& out) const {
    if (corpus_.empty() || name.empty()) return false;
    std::size_t named = 0;
    const std::unordered_map<u64, std::filesystem::path> files = index_bucket(corpus_ / bucket, named);
    const auto found = files.find(static_cast<u64>(rad_hash(name)));
    return found != files.end() && read_all(found->second, out);
}

// XLEVEL X4: the scene and mesh list the export ships: a grafted donor's rows first, then the material swaps' rows.
bool CorpusEnvironmentProvider::fetch_scene(std::vector<u8>& out) {
    if (!fetch_level_file("CGSceneResourceWin10", out)) return false;
    if (document_ == nullptr || (document_->backdrop_materials.empty() && document_->backdrop_source.level.empty())) return true;
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(out);
    if (!scene.has_value()) return true;
    codecs::add_backdrop_source_rows(scene.value(), document_->backdrop_source);
    codecs::add_backdrop_material_rows(scene.value(), document_->backdrop_materials);
    if (Result<std::vector<u8>> swapped = codecs::encode_scene_resource(scene.value()); swapped.has_value()) out = std::move(swapped.value());
    return true;
}

bool CorpusEnvironmentProvider::fetch_probe_resource(std::vector<u8>& out) {
    return fetch_level_file("CGReflectionProbeResourceWin10", out);
}

bool CorpusEnvironmentProvider::fetch_scene_meshes(render::MeshBlobs& out) {
    const std::string& owner = document_ != nullptr && !document_->backdrop_source.level.empty() ? document_->backdrop_source.level : level_;
    if (!fetch_named_file("CGMeshListResourceWin10", owner, out.header) || !fetch_named_file("0xE642BFB1ABCF76DF", owner, out.gpu)) return false;
    if (document_ == nullptr || (document_->backdrop_materials.empty() && document_->backdrop_source.level.empty())) return true;
    std::vector<u8> scene_bytes;
    codecs::MeshListReader reader;
    std::string error;
    if (!fetch_level_file("CGSceneResourceWin10", scene_bytes) || !reader.decode(out.header, out.gpu, error)) return true;
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(scene_bytes);
    if (!scene.has_value()) return true;
    if (!document_->backdrop_source.level.empty()) {
        const codecs::BackdropMaterialRows grafted =
            codecs::plan_backdrop_source_rows(scene.value().symbols_2832, scene.value().table_2888, document_->backdrop_source);
        if (!codecs::repoint_meshlist_draws(out.header, reader.resource(), document_->backdrop_source, grafted)) return false;
        codecs::add_backdrop_source_rows(scene.value(), document_->backdrop_source);
    }
    if (document_->backdrop_materials.empty()) return true;
    const codecs::BackdropMaterialRows plan =
        codecs::plan_backdrop_material_rows(scene.value().symbols_2832, scene.value().table_2888, document_->backdrop_materials);
    codecs::swap_meshlist_materials(out.header, reader.resource(), plan, document_->backdrop_materials);
    return true;
}

render::LightmapScene build_level_lightmaps(const std::filesystem::path& corpus_root, const std::string& level_name,
                                            const model::Document& doc, const render::SceneData& scene,
                                            const render::MeshScene& mesh) {
    CorpusLightmapProvider provider(corpus_root, level_name);
    return build_level_lightmaps(provider, doc, scene, mesh);
}

render::LightmapScene build_level_lightmaps(render::LightmapProvider& provider, const model::Document& doc,
                                            const render::SceneData& scene, const render::MeshScene& mesh) {
    render::LightmapScene lightmaps = render::build_lightmap_scene(doc, scene, mesh, provider);
    // BK6a's routing (LightAssignment's defaults): the stock level's lights as the game draws them.
    Result<std::vector<bakes::BakeLight>> lights = bakes::document_lights(doc, bakes::LightAssignment{});
    for (const Diagnostic& d : lights.diagnostics()) lightmaps.diagnostics.push_back(d);
    if (lights.ok()) lightmaps.runtime_lights = std::move(lights.value());
    return lightmaps;
}

PostEffects game_post_effects(std::string_view gametype) {
    // mp_player_alias_manager (every multiplayer level) leaves automatic_fsfx off only on its social-body path:
    // its arena and combat land entries disable it, swap the player actor and enable it again.
    constexpr std::string_view social = "social";
    if (gametype.size() < social.size()) return PostEffects::Level;
    for (std::size_t i = 0; i < social.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(gametype[i])) != social[i]) return PostEffects::Level;
    }
    return PostEffects::EngineDefault;
}

namespace {

std::optional<FieldId> field_id(const registry::CrLayout* layout, std::string_view name) {
    if (layout == nullptr || layout->record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& f : layout->record->fields) {
        if (f.name == name) return f.id;
    }
    return std::nullopt;
}

bool holds_one_of(const model::ComponentInstance& c, std::optional<FieldId> field, std::span<const u64> values) {
    if (!field) return false;
    for (const auto& [id, v] : c.fields) {
        if (id != *field) continue;
        u64 bits = 0;
        if (const Symbol64* s = std::get_if<Symbol64>(&v.v)) bits = static_cast<u64>(*s);
        else if (const u64* u = std::get_if<u64>(&v.v)) bits = *u;
        if (std::ranges::find(values, bits) != values.end()) return true;
    }
    return false;
}

}  // namespace

std::vector<ActorId> body_swap_actors(const model::Document& doc) {
    // evt/nevt_entered_{arena,combat}_land: mp_player_alias_manager swaps the chassis on them (the combat chassis zones).
    constexpr std::array<u64, 4> kLandEvents{0x003AECFF85E4E60AULL, 0x2C448E7060E7E332ULL, 0xE0ED102827299A0AULL,
                                             0x0206FE71903C19B2ULL};
    static const registry::CrLayout* trigger = registry::cr_layout_for_type(registry::type_key_of_name("CEventCRWin10"));
    static const registry::CrLayout* script = registry::cr_layout_for_type(registry::type_key_of_name("CScriptCRWin10"));
    static const std::optional<FieldId> enter = field_id(trigger, "enterevent"), exit = field_id(trigger, "exitevent");
    static const std::optional<FieldId> asset = field_id(script, "scriptasset");
    const CsNameHash trigger_system = trigger ? registry::system_key_of(*trigger) : CsNameHash{};
    const CsNameHash script_system = script ? registry::system_key_of(*script) : CsNameHash{};
    std::vector<ActorId> out;
    for (const model::Actor* actor : model::actors_in_canonical_order(doc)) {
        const bool swaps = std::ranges::any_of(actor->components, [&](const model::ComponentInstance& c) {
            if (trigger && c.system == trigger_system) return holds_one_of(c, enter, kLandEvents) || holds_one_of(c, exit, kLandEvents);
            return script && c.system == script_system && holds_one_of(c, asset, kArenaLauncherScripts);
        });
        if (swaps) out.push_back(actor->id);
    }
    return out;
}

PostEffects game_post_effects(const model::Document& doc, std::string_view level, std::string_view parent) {
    if (doc.level.own_post_effects) return PostEffects::Level;
    // The tutorial levels load mp_tut_master, which enables automatic_fsfx again after its transition disables it.
    if (level.starts_with("mpl_tutorial")) return PostEffects::Level;
    // Stock combat levels hold no body-swap actor and draw the engine default: a red-fog mpl_combat_dyson export
    // matched the unedited one in game (LEVELFIX34), so no level name earns the level's look.
    const PostEffects by_gametype = game_post_effects(default_gametype(doc, level, parent));
    if (by_gametype == PostEffects::Level && body_swap_actors(doc).empty()) return PostEffects::EngineDefault;
    return by_gametype;
}

PostEffects game_post_effects(const EditorSession& session) {
    const persist::ProjectSettings& project = session.settings();
    return game_post_effects(session.document(), project.level_name, project.parent_level_name.value_or(""));
}

Status apply_game_look(const EditorSession& session, bool baked_gi_live, render::PreviewRenderer& renderer) {
    return apply_default_look(session.document(), game_post_effects(session), baked_gi_live, renderer);
}

Status apply_default_look(const model::Document& doc, bool baked_gi_live, render::PreviewRenderer& renderer) {
    return apply_default_look(doc, PostEffects::Level, baked_gi_live, renderer);
}

Status apply_default_look(const model::Document& doc, PostEffects source, bool baked_gi_live, render::PreviewRenderer& renderer) {
    renderer.clear_look();
    renderer.set_fog({});
    if (source == PostEffects::EngineDefault) {
        const render::LookConstants look = render::engine_default_look();
        renderer.set_fog(look.fog);
        return render::look_applies_by_default(baked_gi_live) ? renderer.set_look(look) : Status{};
    }
    for (const model::Resource& resource : doc.resources) {
        if (resource.kind != model::ResourceKind::PostProcessSettings) continue;
        const auto*           body = std::get_if<model::PostProcessBody>(&resource.body);
        render::LookConstants look;
        std::string           why = "the post-process settings resource has no body";
        const bool decoded = body != nullptr && render::decode_look_constants(body->raw, look, why);
        if (decoded) renderer.set_fog(look.fog);
        if (!render::look_applies_by_default(baked_gi_live)) return {};
        if (decoded) return renderer.set_look(look);
        Status status;
        status.add({Severity::Info, "RND.LOOK.OFF", why, "level look", std::nullopt});
        return status;
    }
    return {};
}

ViewportAssets::ViewportAssets(const std::filesystem::path& corpus_root, std::string level_name,
                               CorpusShaderSetProvider::LevelTable level_table,
                               const model::Document* document)
    : statics_(corpus_root, MeshBucket::Instanced),
      documents_(document, &statics_),
      document_models_(document, &documents_),
      dynamics_(corpus_root, MeshBucket::MeshList),
      material_files_(corpus_root),
      textures_(corpus_root),
      document_textures_(document, &textures_),
      document_materials_(document, &material_files_, &document_textures_,
                          [corpus_root](u64 type, u64 key, std::vector<u8>& out) {
                              return dist::read_corpus_file(corpus_root, type, key, out);
                          }),
      catalogue_(&document_materials_),
      environment_(corpus_root, level_name, document),
      shadersets_(corpus_root, std::move(level_name), std::move(level_table)),
      link_(&shadersets_) {
    link_.open();   // false only when the level has no shaderset table: batches then read their material
}

namespace {

struct LayerShaderSets {
    CorpusShaderSetProvider provider;
    render::ShaderSetLink   link{&provider};
    LayerShaderSets(const std::filesystem::path& corpus_root, const std::string& level_name,
                    std::shared_ptr<const model::Document> doc)
        : provider(corpus_root, level_name, [doc = std::move(doc)](std::vector<u8>& out) {
              return importers::document_static_instances(*doc, out);
          }) {}
};

}  // namespace

render::LiveScene::LayerScene viewport_layer(const std::filesystem::path& corpus_root, const std::string& level_name,
                                             std::shared_ptr<const model::Document> doc, u32 index) {
    render::LiveScene::LayerScene out{index, render::build_scene(*doc, 0), {}};
    if (layer_mutant("layer-shared-sources")) return out;
    if (!layer_mutant("layer-no-gi")) {
        CorpusLightmapProvider lightmap_files(corpus_root, level_name);
        auto gi = std::make_shared<render::LightmapScene>(render::build_layer_lightmaps(*doc, lightmap_files));
        if (gi->active()) out.lightmaps = std::move(gi);
    }
    auto sets = std::make_shared<LayerShaderSets>(corpus_root, level_name, std::move(doc));
    if (!sets->link.open()) return out;
    out.link = std::shared_ptr<render::ShaderSetLink>(sets, &sets->link);
    return out;
}

std::vector<render::LiveScene::LayerScene> viewport_layers(const std::filesystem::path& corpus_root,
                                                           const std::vector<LevelLayer>& layers) {
    std::vector<std::future<render::LiveScene::LayerScene>> pending;
    for (u32 i = 0; i < layers.size(); ++i) {
        pending.push_back(ui::app_async(viewport_layer, std::cref(corpus_root), std::cref(layers[i].name), layers[i].doc, i));
    }
    std::vector<render::LiveScene::LayerScene> out;
    for (auto& layer : pending) out.push_back(layer.get());
    return out;
}

}  // namespace echo::ui
