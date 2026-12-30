#include <ui/particle_fork.hpp>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/codecs/particle_effect_edit.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/document-model/particle_params.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/derived_marks.hpp>
#include <echo/persistence/edit_ops.hpp>
#include <echo/persistence/project.hpp>
#include <ui/controller.hpp>
#include <ui/particle_parts.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/stream_sinks.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

namespace echo::ui {
namespace {

constexpr std::array<std::string_view, 3> kTextureTypes{"CGTextureResourceWin10", "CGTextureStreamingResourceWin10", "RawTexturePackfileWin10"};

Diagnostic blocking(std::string code, std::string message, std::string subject) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = std::move(subject);
    return d;
}

Status refused(std::string code, std::string message) { return Status({blocking(std::move(code), std::move(message), {})}); }

template <class T>
Status status_of(const Result<T>& r) { return Status(std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end())); }

std::string effect_name(u64 effect) { return foundation::id_name(effect, foundation::IdKind::Asset); }

Diagnostic about_effect(std::string code, std::string message, u64 effect) {
    Diagnostic d = blocking(std::move(code), std::move(message), effect_name(effect));
    d.subject_id = effect, d.subject_kind = foundation::IdKind::Asset;
    return d;
}

u64 rad_hash_of(std::span<const u8> bytes) {
    return static_cast<u64>(rad_hash(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())));
}

template <class Comp>
auto asset_field(Comp& comp) -> decltype(&comp.fields.front().second) {
    const std::optional<FieldId> id = codecs::record_field_id(comp.system, "assetname");
    if (!id) return nullptr;
    for (auto& [fid, v] : comp.fields) {
        if (fid == *id) return &v;
    }
    return nullptr;
}

bool stock_file(const EditorController& c, u64 type, u64 name, std::vector<u8>& out) {
    const std::shared_ptr<const importers::CorpusResources> corpus = c.corpus_resources();
    const std::filesystem::path* path = corpus ? corpus->find(type, name) : nullptr;
    if (path == nullptr) return false;
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(*path);
    if (!bytes.has_value()) return false;
    out = std::move(bytes.value());
    return true;
}

struct Base { std::vector<u8> cpu, gpu; };

Result<Base> base_files(const EditorController& c, u64 effect) {
    Base b;
    if (!stock_file(c, static_cast<u64>(rad_hash(codecs::kEffectType)), effect, b.cpu) || !stock_file(c, codecs::kEffectGpuType, effect, b.gpu)) {
        return Result<Base>(std::vector<Diagnostic>{about_effect("PARTICLE.EDIT.BASE_MISSING", "the game files do not hold the effect " + effect_name(effect)
                                                                                               + " (set the extracted game files in Settings)", effect)});
    }
    return b;
}

bool is_texture(const EditorController& c, u64 key) {
    for (const model::Resource& r : c.document().resources) {
        if (r.kind == model::ResourceKind::Texture && static_cast<u64>(r.name) == key) return true;
    }
    const std::shared_ptr<const importers::CorpusResources> corpus = c.corpus_resources();
    return corpus && std::ranges::any_of(kTextureTypes, [&](std::string_view t) { return corpus->find(static_cast<u64>(rad_hash(t)), key) != nullptr; });
}

template <class Rows>
void upsert(Rows& rows, u32 row, Symbol64 key) {
    const auto at = std::ranges::lower_bound(rows, row, {}, &Rows::value_type::first);
    if (at != rows.end() && at->first == row) at->second = key;
    else rows.insert(at, {row, key});
}

std::atomic<u64>       g_target{0};
std::function<void()>& opener() {
    static std::function<void()> f;
    return f;
}

}  // namespace

std::optional<u64> played_effect(const model::ComponentInstance& comp) {
    const model::FieldValue* v = asset_field(comp);
    if (v == nullptr) return std::nullopt;
    if (const Symbol64* s = std::get_if<Symbol64>(&v->v)) return static_cast<u64>(*s);
    if (const u64* w = std::get_if<u64>(&v->v)) return *w;
    return std::nullopt;
}

std::vector<EmitterRef> emitters_playing(const model::Document& doc, u64 effect) {
    std::vector<EmitterRef> out;
    for (const model::Actor& a : doc.actors) {
        for (u32 i = 0; i < a.components.size(); ++i) {
            if (model::particle::is_particle(a.components[i]) && played_effect(a.components[i]) == effect) out.push_back({a.id, i});
        }
    }
    return out;
}

const model::Resource* effect_fork(const model::Document& doc, u64 key) {
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::ParticleEffectEdit && static_cast<u64>(r.name) == key) return &r;
    }
    return nullptr;
}

const model::ParticleEffectEditBody* effect_fork_body(const model::Document& doc, u64 key) {
    const model::Resource* r = effect_fork(doc, key);
    return r ? std::get_if<model::ParticleEffectEditBody>(&r->body) : nullptr;
}

Result<std::pair<std::vector<u8>, std::vector<u8>>> lower_effect_fork(const EditorController& c, const model::ParticleEffectEditBody& body) {
    Result<Base> base = base_files(c, static_cast<u64>(body.base));
    if (!base.has_value()) return Result<std::pair<std::vector<u8>, std::vector<u8>>>(std::vector<Diagnostic>(base.diagnostics().begin(), base.diagnostics().end()));
    const u64 graph_type = static_cast<u64>(rad_hash(codecs::kEffectGraphType));
    const codecs::EffectGraphFetch graphs = [&](u64 key, std::vector<u8>& out) { return stock_file(c, graph_type, key, out); };
    return codecs::lower_particle_effect_edit(body, base.value().cpu, base.value().gpu, bakes::texture_base_sha(base.value().cpu, base.value().gpu), graphs);
}

std::string fork_texture_lock(const EditorController& c, const model::ParticleEffectEditBody& body, u64 wanted) {
    const u64 base = static_cast<u64>(body.base);
    std::vector<u8> gpu;
    if (!stock_file(c, codecs::kEffectGpuType, base, gpu)) {
        return "PARTICLE.EDIT.BASE_MISSING: the game files do not hold the effect " + effect_name(base) + " (set the extracted game files in Settings)";
    }
    if (gpu.empty()) return {};
    std::string why = "PARTICLE.EDIT.GPU_HALF_TEXTURE_BOUND: this effect has a GPU half, which may be built from its texture's sprite outlines, "
                      "so another texture could draw wrongly; its graphs and input defaults can still change. For a different texture, fork "
                      "a game effect that already uses it (Effect in Details, Make a copy)";
    if (wanted == 0) return why + ".";
    std::string users;
    int named = 0;
    if (const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog()) {
        for (const importers::StockEffect& e : catalog->all()) {
            if (e.name == base || std::ranges::find(e.textures, wanted) == e.textures.end()) continue;
            users += (named ? ", " : "") + (e.label.empty() ? effect_name(e.name) : e.label);
            if (++named == 3) break;
        }
    }
    const std::string texture = foundation::id_name(wanted, foundation::IdKind::Texture);
    return why + (named ? "; effects that use " + texture + ": " + users + "."
                        : "; no game effect uses " + texture + ", so none is a safe base for it.");
}

namespace detail {
// stock_copy.cpp: appends the derived_from mark the copy (copy_kind, copy) of (source_kind, source) carries, if any.
Status copy_mark(const EditorController&, model::ResourceKind source_kind, u64 source, model::ResourceKind copy_kind, u64 copy,
                 std::vector<model::DerivedMark>& marks);
}  // namespace detail

Result<u64> fork_effect(EditorController& c, u64 from, std::span<const EmitterRef> rows) {
    const model::Document& doc = c.document();
    model::ParticleEffectEditBody body;
    if (const model::ParticleEffectEditBody* source = effect_fork_body(doc, from)) {
        body = *source;
    } else {
        const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog();
        const importers::StockEffect* stock = catalog ? catalog->find(from) : nullptr;
        if (stock == nullptr) {
            return Result<u64>(std::vector<Diagnostic>{about_effect("E_FIELD_ENUM", effect_name(from) + " is neither one of the game's effects nor an effect copy in this map", from)});
        }
        Result<Base> base = base_files(c, from);
        if (!base.has_value()) return Result<u64>(std::vector<Diagnostic>(base.diagnostics().begin(), base.diagnostics().end()));
        body.base = static_cast<Symbol64>(from);
        body.base_sha = bakes::texture_base_sha(base.value().cpu, base.value().gpu);
        for (std::size_t t = 0; t < 4; ++t) body.located[t] = stock->table_verified[t] ? stock->table_offset[t] : model::kEffectTableUnlocated;
        body.label = stock->label + " (edited)";
    }
    u64 key = 0;
    for (u32 n = 1; key == 0; ++n) {
        foundation::HashInput fork_name(rad_hash_of);
        fork_name << "fx_fork_" << foundation::HexKey(static_cast<u64>(body.base), foundation::k0xHex16) << '_' << n;
        const u64 k = fork_name.finish();
        const std::shared_ptr<const importers::EffectCatalog> catalog = effect_catalog();
        const bool taken = std::ranges::any_of(doc.resources, [k](const model::Resource& r) { return static_cast<u64>(r.name) == k; })
                        || (catalog && catalog->find(k) != nullptr);
        if (!taken) key = k;
    }
    const std::string label = "Edit the effect's look";
    std::vector<persist::AuthoredCommand> parts;
    Result<persist::AuthoredCommand> add = persist::author_resource_add(doc, model::ResourceKind::ParticleEffectEdit, static_cast<ResourceNameHash>(key), body, label);
    if (!add.has_value()) return Result<u64>(std::vector<Diagnostic>(add.diagnostics().begin(), add.diagnostics().end()));
    parts.push_back(std::move(add.value()));
    // The copy is a recipe over the game's effect (base + base_sha); its mark says so to the publisher. A copy of a copy
    // carries its source's mark.
    std::vector<model::DerivedMark> marks;
    if (const Status s = detail::copy_mark(c, model::ResourceKind::ParticleEffectEdit, from, model::ResourceKind::ParticleEffectEdit, key, marks); !s.ok()) {
        return Result<u64>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    if (!marks.empty()) parts.push_back(persist::author_derived_marks(doc, marks, label));
    for (const EmitterRef& row : rows) {
        const model::Actor* actor = model::find_actor(doc, row.actor);
        if (actor == nullptr || row.component >= actor->components.size() || !model::particle::is_particle(actor->components[row.component])) {
            return Result<u64>(std::vector<Diagnostic>{blocking("E_TARGET_GONE", "the emitter to point at the copy is gone", {})});
        }
        if (g_mutant_fx_fork_no_repoint) continue;
        model::ComponentInstance next = actor->components[row.component];
        model::FieldValue* asset = asset_field(next);
        if (asset == nullptr) return Result<u64>(std::vector<Diagnostic>{blocking("PARTICLE.FIELD_MISSING", "the emitter stores no effect name", {})});
        if (Symbol64* s = std::get_if<Symbol64>(&asset->v)) *s = static_cast<Symbol64>(key);
        else if (u64* w = std::get_if<u64>(&asset->v)) *w = key;
        else return Result<u64>(std::vector<Diagnostic>{blocking("PARTICLE.FIELD_MISSING", "the emitter stores its effect name in a form the editor does not write", {})});
        Result<persist::AuthoredCommand> repoint = persist::author_replace_component(doc, row.actor, std::move(next), label);
        if (!repoint.has_value()) return Result<u64>(std::vector<Diagnostic>(repoint.diagnostics().begin(), repoint.diagnostics().end()));
        parts.push_back(std::move(repoint.value()));
    }
    Result<persist::AuthoredCommand> whole = persist::author_compound(std::move(parts), label);
    if (!whole.has_value()) return Result<u64>(std::vector<Diagnostic>(whole.diagnostics().begin(), whole.diagnostics().end()));
    const Status done = c.submit_command(std::move(whole.value()), label);
    if (!done.ok()) return Result<u64>(std::vector<Diagnostic>(done.diagnostics().begin(), done.diagnostics().end()));
    return key;
}

Status set_effect_recipe(EditorController& c, u64 key, model::ParticleEffectEditBody next, std::string label) {
    const model::Resource* fork = effect_fork(c.document(), key);
    if (fork == nullptr) return refused("E_TARGET_GONE", effect_name(key) + " is not an effect copy in this map");
    for (const auto& [row, texture] : next.textures) {
        if (!is_texture(c, static_cast<u64>(texture))) return refused("E_FIELD_ENUM", "texture " + foundation::id_name(static_cast<u64>(texture), foundation::IdKind::Texture) + " is neither a game texture nor one of this map's");
    }
    if (const Result<std::pair<std::vector<u8>, std::vector<u8>>> lowered = lower_effect_fork(c, next); !lowered.has_value()) return status_of(lowered);
    if (std::get<model::ParticleEffectEditBody>(fork->body) == next) return {};
    const persist::ResourceChange change{fork->id, model::ModelFragment(std::move(next))};
    Result<persist::AuthoredCommand> cmd = persist::author_resource_set(c.document(), std::span(&change, 1), label);
    if (!cmd.has_value()) return status_of(cmd);
    return c.submit_command(std::move(cmd.value()), std::move(label));
}

Status set_fork_texture(EditorController& c, u64 key, u32 row, u64 texture) {
    const model::ParticleEffectEditBody* body = effect_fork_body(c.document(), key);
    if (body == nullptr) return refused("E_TARGET_GONE", effect_name(key) + " is not an effect copy in this map");
    if (const std::string lock = fork_texture_lock(c, *body, texture); !lock.empty()) {
        const std::size_t colon = lock.find(':');
        return refused(lock.substr(0, colon), lock.substr(colon + 2));
    }
    model::ParticleEffectEditBody next = *body;
    upsert(next.textures, row, static_cast<Symbol64>(texture));
    return set_effect_recipe(c, key, std::move(next), "Swap the effect's texture");
}

Status set_fork_graph(EditorController& c, u64 key, u32 row, u64 graph) {
    const model::ParticleEffectEditBody* body = effect_fork_body(c.document(), key);
    if (body == nullptr) return refused("E_TARGET_GONE", effect_name(key) + " is not an effect copy in this map");
    model::ParticleEffectEditBody next = *body;
    upsert(next.graphs, row, static_cast<Symbol64>(graph));
    return set_effect_recipe(c, key, std::move(next), "Swap the effect's graph");
}

Status set_fork_default(EditorController& c, u64 key, const model::particle::EffectParam& value) {
    const model::ParticleEffectEditBody* body = effect_fork_body(c.document(), key);
    if (body == nullptr) return refused("E_TARGET_GONE", effect_name(key) + " is not an effect copy in this map");
    for (f32 v : value.v) {
        if (!std::isfinite(v)) return refused("E_FIELD_RANGE", "an effect input takes finite numbers");
    }
    model::ParticleEffectEditBody next = *body;
    const auto at = std::ranges::find(next.defaults, value.name, &model::particle::EffectParam::name);
    if (at != next.defaults.end()) *at = value;
    else next.defaults.push_back(value);
    return set_effect_recipe(c, key, std::move(next), "Set the effect's input");
}

void open_effect_editor(u64 fork) {
    g_target = fork;
    if (opener()) opener()();
}

u64 effect_editor_target() { return g_target; }

void set_effect_editor_opener(std::function<void()> f) { opener() = std::move(f); }

}  // namespace echo::ui
