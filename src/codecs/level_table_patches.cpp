#include <echo/codecs/level_table_patches.hpp>
#include <echo/foundation/work_counters.hpp>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/splice_builder.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace echo::codecs {
namespace {

using model::Actor;
using model::ComponentInstance;
using model::Document;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

}  // namespace

const model::Resource* table_state(const Document& doc, std::string_view type_name) {
    const auto name = static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
    for (const model::Resource& r : doc.resources) {
        if (r.kind == model::ResourceKind::Opaque && r.name == name) return &r;
    }
    return nullptr;
}

Result<std::optional<model::BodyPatch>> space_patch(const Document& doc, std::span<const u64> add,
                                                    std::span<const u64> remove, std::span<const std::size_t> add_at) {
    using Out = std::optional<model::BodyPatch>;
    const model::Resource* state = table_state(doc, component_space_emitter().type_name);
    const auto* body = state ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) {
        return refuse<Out>("E1.TABLE.NO_COMPONENT_SPACE",
                           "This level declares no component space, so a table cannot be added to or taken out of it.");
    }
    Result<ComponentSpace> space = component_space_state_from_body(*body);
    if (!space.has_value()) return Result<Out>(std::vector<Diagnostic>(space.diagnostics().begin(), space.diagnostics().end()));
    std::vector<Symbol64>& systems = space.value().systems;
    const bool dense = space.value().meta.capacity == systems.size();
    bool changed = false;
    for (const u64 key : remove) changed = std::erase(systems, static_cast<Symbol64>(key)) != 0 || changed;
    // Ascending positions, so each key lands where it was once the ones before it are back.
    std::vector<std::pair<std::size_t, u64>> placed;
    for (std::size_t i = 0; i < add.size(); ++i) {
        placed.emplace_back(i < add_at.size() ? add_at[i] : SIZE_MAX, add[i]);
    }
    std::ranges::stable_sort(placed, {}, &std::pair<std::size_t, u64>::first);
    for (const auto& [at, key] : placed) {
        if (std::ranges::find(systems, static_cast<Symbol64>(key)) != systems.end()) continue;
        // A key with no remembered position goes where the export writes it: the engine binary-searches
        // the table in signed order, so a re-import reads it back there.
        const auto where = at != SIZE_MAX ? systems.begin() + static_cast<std::ptrdiff_t>(std::min(at, systems.size()))
                                          : std::ranges::lower_bound(systems, static_cast<i64>(key), {}, [](Symbol64 s) { return static_cast<i64>(static_cast<u64>(s)); });
        systems.insert(where, static_cast<Symbol64>(key));
        changed = true;
    }
    if (!changed) return Result<Out>(Out{});
    auto& capacity = space.value().meta.capacity;
    if (dense || capacity < systems.size()) capacity = static_cast<std::remove_reference_t<decltype(capacity)>>(systems.size());
    model::BodyPatch patch;
    patch.kind = state->kind;
    patch.name = state->name;
    patch.before = *body;
    patch.after = component_space_state_body(space.value(), body->layout);
    return Result<Out>(Out{std::move(patch)});
}

std::optional<std::size_t> space_position(const Document& doc, u64 key) {
    const model::Resource* state = table_state(doc, component_space_emitter().type_name);
    const auto* body = state ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return std::nullopt;
    Result<ComponentSpace> space = component_space_state_from_body(*body);
    if (!space.has_value()) return std::nullopt;
    const std::vector<Symbol64>& systems = space.value().systems;
    const auto it = std::ranges::find(systems, static_cast<Symbol64>(key));
    if (it == systems.end()) return std::nullopt;
    return static_cast<std::size_t>(it - systems.begin());
}

Result<std::vector<model::BodyPatch>> withdrawn_import_patches(const Document& doc, std::span<const u64> leaving) {
    perf::PhaseScope phase(perf::Phase::withdrawn_import_patches);
    using Patches = std::vector<model::BodyPatch>;
    const model::Resource* si = table_state(doc, static_instance_emitter().type_name);
    const auto* si_body = si != nullptr ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (si_body == nullptr || !asset_field) return Result<Patches>(Patches{});

    std::unordered_set<u64> mesh_bodies;
    for (const model::Resource& r : doc.resources)
        if (std::holds_alternative<model::MeshBody>(r.body)) mesh_bodies.insert(static_cast<u64>(r.name));
    const std::unordered_set<u64> gone(leaving.begin(), leaving.end());
    const auto model_of = [&](const Actor& a) -> std::optional<u64> {
        for (const ComponentInstance& comp : a.components) {
            if (comp.system != static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields)
                if (const auto* sym = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr) return static_cast<u64>(*sym);
        }
        return std::nullopt;
    };
    // A movable drawing the model (an unbaked import's, ui::ship_unbaked_imports_as_movables) still needs its asset row
    // and shaderset run: they are where its materials' families (constants, texture map) are found.
    const CsNameHash movable_system = system_of_type("CInstanceModelCRWin10");
    const std::optional<FieldId> movable_asset_field = record_field_id(movable_system, "asset");
    std::vector<u64> withdrawn_actors;
    std::unordered_set<u64> still_placed;
    for (const Actor& a : doc.actors) {
        if (movable_asset_field) {
            for (const ComponentInstance& comp : a.components) {
                if (comp.system != movable_system) continue;
                for (const auto& [id, value] : comp.fields)
                    if (const auto* sym = id == *movable_asset_field ? std::get_if<Symbol64>(&value.v) : nullptr) still_placed.insert(static_cast<u64>(*sym));
            }
        }
        const std::optional<u64> m = model_of(a);
        if (!m) continue;
        if (gone.contains(static_cast<u64>(a.nodeid))) withdrawn_actors.push_back(static_cast<u64>(a.nodeid));
        else still_placed.insert(*m);
    }
    if (withdrawn_actors.empty()) return Result<Patches>(Patches{});

    Result<std::vector<u8>> si_bytes = static_instance_model_from_body(*si_body);
    if (!si_bytes.has_value()) return Result<Patches>(std::vector<Diagnostic>(si_bytes.diagnostics().begin(), si_bytes.diagnostics().end()));
    Result<StaticInstanceResource> decoded = decode_static_instance_resource(si_bytes.value());
    if (!decoded.has_value()) return Result<Patches>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    StaticInstanceResource& table = decoded.value();

    std::unordered_map<u64, std::size_t> asset_index;
    for (std::size_t i = 0; i < table.assets.size(); ++i) asset_index.emplace(table.assets[i].model, i);
    std::unordered_map<u64, u64> model_of_actor;
    for (const Actor& a : doc.actors)
        if (const std::optional<u64> m = model_of(a)) model_of_actor.emplace(static_cast<u64>(a.nodeid), *m);
    std::unordered_set<u64> has_row;
    for (const StaticInstance& r : table.instances) has_row.insert(r.actor);
    // The instance a copy was made from carries the model's row and chart for it, so a leaving one hands
    // them to a staying instance of the model that has none of its own. Any model: a stock or foreign
    // row left behind would name an actor the export no longer places.
    // A copy of the leaving instance comes first, so its sibling copies can follow it to the row.
    const auto copied_from = [](const Actor& a) -> std::optional<u64> {
        for (const ComponentInstance& comp : a.components)
            for (const auto& [id, value] : comp.fields)
                if (const auto* source = id == copied_from_field() ? std::get_if<u64>(&value.v) : nullptr) return *source;
        return std::nullopt;
    };
    const auto heir_of = [&](u64 leaving, u64 model) -> std::optional<u64> {
        std::optional<u64> any;
        for (const Actor& a : doc.actors) {
            const u64 nodeid = static_cast<u64>(a.nodeid);
            if (gone.contains(nodeid) || has_row.contains(nodeid) || model_of(a) != model) continue;
            if (copied_from(a) == leaving) return nodeid;
            if (!any) any = nodeid;
        }
        return any;
    };
    const auto signed_less = [](u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); };
    std::vector<StaticInstanceMesh> spans;
    bool changed = false;
    for (const u64 actor : withdrawn_actors) {
        const auto row = std::find_if(table.instances.begin(), table.instances.end(), [actor](const StaticInstance& r) { return r.actor == actor; });
        const std::optional<u64> heir = row != table.instances.end() ? heir_of(actor, model_of_actor.at(actor)) : std::nullopt;
        if (heir) {
            row->actor = *heir;
            std::sort(table.instances.begin(), table.instances.end(), [&](const auto& a, const auto& b) { return signed_less(a.actor, b.actor); });
            const std::vector<StaticInstanceMesh> chart = lightmap_meshes_of(table, actor);
            for (u32 m = 0; m < chart.size(); ++m) {
                std::erase_if(table.meshes, [&](const StaticInstanceMesh& x) { return x.bake_id == chart[m].bake_id; });
                put_lightmap_mesh(table, {lightmap_mesh_key(*heir, m), chart[m].first_lightmap_vertex, chart[m].lightmap_vertex_count});
            }
            if (const auto member = std::ranges::find(table.actor_set, actor); member != table.actor_set.end()) {
                *member = *heir;
                std::sort(table.actor_set.begin(), table.actor_set.end(), signed_less);
            }
            has_row.insert(*heir);
            changed = true;
            continue;
        }
        if (!mesh_bodies.contains(model_of_actor.at(actor))) continue;
        if (row != table.instances.end()) {
            // A copy owns a row with a later slot than its source's, so the slots close up to stay a permutation.
            const u32 freed = row->model_slot;
            table.instances.erase(row);
            for (StaticInstance& r : table.instances)
                if (r.model_slot > freed) --r.model_slot;
            changed = true;
        }
        for (const StaticInstanceMesh& span : lightmap_meshes_of(table, actor)) {
            spans.push_back(span);
            std::erase_if(table.meshes, [&span](const StaticInstanceMesh& m) { return m.bake_id == span.bake_id; });
            changed = true;
        }
        const u64 model = model_of_actor.at(actor);
        const auto asset = asset_index.find(model);
        if (still_placed.contains(model) || asset == asset_index.end()) continue;
        const std::size_t at = static_cast<std::size_t>(
            std::find_if(table.assets.begin(), table.assets.end(), [model](const StaticInstanceAsset& a) { return a.model == model; })
            - table.assets.begin());
        const StaticInstanceAsset gone_asset = table.assets[at];
        if (u64{gone_asset.first_shaderset} + gone_asset.shaderset_row_count > table.shadersets.size()) continue;
        table.shadersets.erase(table.shadersets.begin() + gone_asset.first_shaderset,
                               table.shadersets.begin() + gone_asset.first_shaderset + gone_asset.shaderset_row_count);
        table.assets.erase(table.assets.begin() + static_cast<std::ptrdiff_t>(at));
        for (StaticInstanceAsset& a : table.assets)
            if (a.first_shaderset > gone_asset.first_shaderset) a.first_shaderset -= gone_asset.shaderset_row_count;
        asset_index.erase(asset);
        for (std::size_t i = 0; i < table.assets.size(); ++i) asset_index[table.assets[i].model] = i;
        changed = true;
    }
    if (!changed) return Result<Patches>(Patches{});

    Patches patches;
    const model::Resource* uv = table_state(doc, lightmap_uv_emitter().type_name);
    const auto* uv_body = uv != nullptr ? std::get_if<model::OpaqueBody>(&uv->body) : nullptr;
    Result<std::vector<u8>> pool = uv_body ? lightmap_uv_model_from_body(*uv_body) : Result<std::vector<u8>>(std::vector<Diagnostic>{});
    if (pool.has_value() && pool.value().size() == table.lightmap_uv_bytes && !spans.empty()) {
        // Latest first, so each removal leaves the earlier spans' vertex numbers valid. A span another
        // row still reads stays.
        std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) { return a.first_lightmap_vertex > b.first_lightmap_vertex; });
        std::vector<u8>& uvs = pool.value();
        for (const StaticInstanceMesh& span : spans) {
            const u64 lo = span.first_lightmap_vertex, hi = lo + span.lightmap_vertex_count;
            const bool shared = std::any_of(table.meshes.begin(), table.meshes.end(), [&](const StaticInstanceMesh& m) {
                return m.first_lightmap_vertex < hi && lo < u64{m.first_lightmap_vertex} + m.lightmap_vertex_count;
            });
            if (shared || hi * kLightmapUvBytes > uvs.size()) continue;
            uvs.erase(uvs.begin() + static_cast<std::ptrdiff_t>(lo * kLightmapUvBytes), uvs.begin() + static_cast<std::ptrdiff_t>(hi * kLightmapUvBytes));
            for (StaticInstanceMesh& m : table.meshes)
                if (m.first_lightmap_vertex >= hi) m.first_lightmap_vertex -= span.lightmap_vertex_count;
        }
        table.lightmap_uv_bytes = uvs.size();
        model::BodyPatch patch;
        patch.kind = uv->kind;
        patch.name = uv->name;
        patch.before = *uv_body;
        patch.after = lightmap_uv_body_with_pool(*uv_body, std::move(uvs));
        patches.push_back(std::move(patch));
    }
    Result<std::vector<u8>> encoded = encode_static_instance_resource(table);
    if (!encoded.has_value()) return Result<Patches>(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
    model::BodyPatch patch;
    patch.kind = si->kind;
    patch.name = si->name;
    patch.before = *si_body;
    patch.after = static_instance_model_to_body(std::move(encoded.value()));
    patches.insert(patches.begin(), std::move(patch));
    return Result<Patches>(std::move(patches));
}

namespace {

constexpr u32         kTableField = 1;   // the SI body's file bytes; the UV body's pool
constexpr u64         kSiSlotOffset[6] = {0x000, 0x040, 0x080, 0x0C0, 0x0F8, 0x130};
constexpr u64         kSiStride[6] = {sizeof(StaticInstanceAsset), sizeof(StaticInstance), sizeof(StaticInstanceMesh),
                                      sizeof(KeyValue64),          sizeof(u64),            sizeof(KeyValue64)};
constexpr std::size_t kAssets = 0, kInstances = 1, kMeshes = 2, kShadersets = 3, kActorSet = 4;
constexpr u64         kLightmapUvBytesWord = 0x170;
constexpr u64         kSlotWord = offsetof(StaticInstance, model_slot);
constexpr u64         kFirstShadersetWord = offsetof(StaticInstanceAsset, first_shaderset);
constexpr u64         kShadersetCountWord = offsetof(StaticInstanceAsset, shaderset_row_count);
constexpr u64         kFirstVertexWord = offsetof(StaticInstanceMesh, first_lightmap_vertex);
static_assert(offsetof(StaticInstance, actor) == 0 && offsetof(StaticInstanceAsset, model) == 0 && offsetof(StaticInstanceMesh, bake_id) == 0);

u64 read_u64(std::span<const u8> b, u64 at) {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

u32 read_u32(std::span<const u8> b, u64 at) {
    u32 v = 0;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

void write_u32(std::span<u8> b, u64 at, u32 v) { std::memcpy(b.data() + at, &v, sizeof v); }

template <class T>
std::span<const u8> raw_bytes(const T& v) {
    return {reinterpret_cast<const u8*>(&v), sizeof(T)};
}

bool before_signed(u64 a, u64 b) { return static_cast<i64>(a) < static_cast<i64>(b); }

// The six SI payloads in place, behind the header checks decode_static_instance_resource makes.
struct SiView {
    std::span<const u8> bytes;
    u64                 count[6]{};
    u64                 payload[6]{};

    u64 row_at(std::size_t t, u64 row) const { return payload[t] + row * kSiStride[t]; }
    u64 key(std::size_t t, u64 row) const { return read_u64(bytes, row_at(t, row)); }
    u64 lower_bound(std::size_t t, u64 k) const {
        u64 lo = 0, hi = count[t];
        while (lo < hi) {
            const u64 mid = lo + (hi - lo) / 2;
            if (before_signed(key(t, mid), k)) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::optional<u64> find(std::size_t t, u64 k) const {
        const u64 at = lower_bound(t, k);
        return at < count[t] && key(t, at) == k ? std::optional<u64>(at) : std::nullopt;
    }
};

std::optional<SiView> read_si_view(std::span<const u8> bytes) {
    if (bytes.size() < kStaticInstanceHeaderBytes) return std::nullopt;
    SiView v{bytes};
    u64 payload_bytes = 0;
    for (std::size_t i = 0; i < 6; ++i) {
        const u64 o = kSiSlotOffset[i];
        const u64 count = read_u64(bytes, o + 48);
        if (read_u64(bytes, o) != 0 || read_u64(bytes, o + 16) != 0 || read_u32(bytes, o + 24) != 0 ||
            count > bytes.size() / kSiStride[i] || read_u64(bytes, o + 40) != count || read_u64(bytes, o + 8) != count * kSiStride[i])
            return std::nullopt;
        v.count[i] = count;
        payload_bytes += count * kSiStride[i];
    }
    if (payload_bytes != bytes.size() - kStaticInstanceHeaderBytes) return std::nullopt;
    u64 at = kStaticInstanceHeaderBytes;
    for (std::size_t i = 0; i < 6; ++i) {
        v.payload[i] = at;
        at += v.count[i] * kSiStride[i];
    }
    return v;
}

// One SI table as the withdrawal has left it so far: original rows erased, rows put in, and, once a
// StridedAdjust has run over the table, its adjusted word for every original row.
struct TableOverlay {
    std::unordered_set<u64>                      erased;
    std::vector<std::pair<u64, std::vector<u8>>> inserted;   // (key, row); a handful per command
    std::vector<u32>                             word_now;

    std::vector<u8>* find_inserted(u64 key) {
        for (auto& [k, row] : inserted)
            if (k == key) return &row;
        return nullptr;
    }
};

std::optional<u64> live_row(const SiView& v, std::size_t t, const TableOverlay& o, u64 key) {
    const std::optional<u64> at = v.find(t, key);
    return at && !o.erased.contains(*at) ? at : std::nullopt;
}

u32 word_of(const SiView& v, std::size_t t, const TableOverlay& o, u64 word, u64 row) {
    return o.word_now.empty() ? read_u32(v.bytes, v.row_at(t, row) + word) : o.word_now[row];
}

// today's "for each remaining row: if moves(word) word -= amount", as one StridedAdjust over the original rows
// (marked against the values earlier adjusts left) plus direct edits of the rows this command put in.
template <class Moves>
std::optional<model::StridedAdjust> close_up(const SiView& v, std::size_t t, u64 word, TableOverlay& o, u32 amount, Moves moves) {
    if (o.word_now.empty()) {
        o.word_now.resize(v.count[t]);
        for (u64 r = 0; r < v.count[t]; ++r) o.word_now[r] = read_u32(v.bytes, v.row_at(t, r) + word);
    }
    model::StridedAdjust adjust;
    adjust.field_id = kTableField;
    adjust.base = v.payload[t] + word;
    adjust.stride = static_cast<u32>(kSiStride[t]);
    adjust.rows = static_cast<u32>(v.count[t]);
    adjust.delta = -static_cast<i64>(amount);
    adjust.marked.assign((v.count[t] + 63) / 64, 0);
    u64 marked = 0;
    for (u64 r = 0; r < v.count[t]; ++r) {
        if (!moves(o.word_now[r]) || o.erased.contains(r)) continue;
        o.word_now[r] -= amount;
        adjust.marked[r / 64] |= u64{1} << (r % 64);
        ++marked;
    }
    for (auto& [key, row] : o.inserted) {
        const u32 w = read_u32(row, word);
        if (moves(w)) write_u32(row, word, w - amount);
    }
    perf::counters().words_adjusted += marked;
    if (marked == 0) return std::nullopt;
    return adjust;
}

// Splices hold the bytes they erase as the adjusts leave them (s3.4), so an adjusted word inside one is restated.
void restate_adjusted(std::vector<model::FieldSplice>& splices, const SiView& v, std::size_t t, u64 word, const TableOverlay& o) {
    if (o.word_now.empty()) return;
    const u64 base = v.payload[t] + word, stride = kSiStride[t];
    for (model::FieldSplice& s : splices) {
        const u64 lo = s.at, hi = s.at + s.erased.size();
        for (u64 r = lo <= base ? 0 : (lo - base + stride - 1) / stride; r < v.count[t]; ++r) {
            const u64 at = base + r * stride;
            if (at + sizeof(u32) > hi) break;
            write_u32(s.erased, at - lo, o.word_now[r]);
        }
    }
}

// Takes `n` items at current index `at` out of a sequence some original runs of which are already gone
// (`gone`: sorted, disjoint, original coordinates). Returns the original runs they were, and records them.
std::vector<std::pair<u64, u64>> take_current(std::vector<std::pair<u64, u64>>& gone, u64 at, u64 n) {
    u64         o = at;
    std::size_t i = 0;
    for (; i < gone.size() && gone[i].first <= o; ++i) o += gone[i].second - gone[i].first;
    std::vector<std::pair<u64, u64>> runs;
    while (n > 0) {
        const u64 take = i < gone.size() ? std::min(n, gone[i].first - o) : n;
        if (take > 0) runs.emplace_back(o, o + take);
        n -= take;
        o += take;
        if (n > 0) o = gone[i++].second;
    }
    gone.insert(gone.end(), runs.begin(), runs.end());
    std::ranges::sort(gone);
    return runs;
}

u64 taken(const std::vector<std::pair<u64, u64>>& gone) {
    u64 n = 0;
    for (const auto& [lo, hi] : gone) n += hi - lo;
    return n;
}

const model::OpaqueRawField* field_with_id(const model::OpaqueBody& body, u32 id) {
    for (const model::OpaqueRawField& f : body.fields)
        if (static_cast<u32>(f.id) == id) return &f;
    return nullptr;
}

bool repeats_a_field_id(const model::OpaqueBody& body) {
    std::unordered_set<u32> seen;
    for (const model::OpaqueRawField& f : body.fields)
        if (!seen.insert(static_cast<u32>(f.id)).second) return true;
    return false;
}

ResourceNameHash type_name_hash(std::string_view type_name) {
    return static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(type_name)));
}

}  // namespace

ProducerResult withdrawn_edits(const model::OpaqueBody& si, const model::OpaqueBody* uv, std::span<const u64> leaving,
                               const PlacementQueries& q) {
    ProducerResult out;
    const auto fallback = [&](std::string why) {
        out.patches.clear();
        out.fallback = std::move(why);
        perf::counters().fallbacks += 1;
        return out;
    };

    std::unordered_set<u64>                  gone;
    std::vector<std::pair<u64, u64>>         withdrawn;   // (nodeid, model), document order
    std::unordered_map<u64, u32>             leaving_placements;
    for (const u64 a : leaving) {
        if (!gone.insert(a).second) continue;
        if (const std::optional<u64> m = q.si_model(a)) {
            withdrawn.emplace_back(a, *m);
            ++leaving_placements[*m];
        }
    }
    if (withdrawn.empty()) return out;

    if (repeats_a_field_id(si) || (uv != nullptr && repeats_a_field_id(*uv))) return fallback("withdraw: a field id appears twice in one body");
    const model::OpaqueRawField* si_field = field_with_id(si, kTableField);
    if (si_field == nullptr) return fallback("withdraw: the static-instance body has no file bytes");
    const std::optional<SiView> view = read_si_view(si_field->bytes);
    if (!view) return fallback("withdraw: malformed static-instance table");
    const SiView& v = *view;

    TableOverlay                     rows[6];
    SpliceBuilder                    si_edits(kTableField, si_field->bytes);
    model::BodyPatch                 si_patch;
    std::vector<StaticInstanceMesh>  spans;
    std::vector<std::pair<u64, u64>> shadersets_gone;
    std::unordered_set<u64>          heirs;
    bool                             changed = false;

    const auto erase_original = [&](std::size_t t, u64 row) {
        rows[t].erased.insert(row);
        si_edits.erase(v.row_at(t, row), kSiStride[t]);
    };
    const auto erase_keyed = [&](std::size_t t, u64 key) {
        auto& ins = rows[t].inserted;
        if (const auto it = std::ranges::find(ins, key, &std::pair<u64, std::vector<u8>>::first); it != ins.end()) {
            ins.erase(it);
            return true;
        }
        const std::optional<u64> at = live_row(v, t, rows[t], key);
        if (at) erase_original(t, *at);
        return at.has_value();
    };
    // put_lightmap_mesh and the actor_set re-key: a row already under `key` is replaced.
    const auto put_keyed = [&](std::size_t t, u64 key, std::span<const u8> row) {
        if (std::vector<u8>* have = rows[t].find_inserted(key)) {
            have->assign(row.begin(), row.end());
            return;
        }
        if (const std::optional<u64> at = live_row(v, t, rows[t], key)) erase_original(t, *at);
        rows[t].inserted.emplace_back(key, std::vector<u8>(row.begin(), row.end()));
    };
    const auto has_instance_row = [&](u64 actor) {
        return rows[kInstances].find_inserted(actor) != nullptr || live_row(v, kInstances, rows[kInstances], actor).has_value();
    };
    // lightmap_meshes_of over the overlay; the pool adjusts come after every use, so stored words are current.
    const auto meshes_of = [&](u64 actor) {
        std::vector<StaticInstanceMesh> chart;
        for (u32 m = 0;; ++m) {
            const u64 key = lightmap_mesh_key(actor, m);
            StaticInstanceMesh row;
            if (const std::vector<u8>* ins = rows[kMeshes].find_inserted(key)) std::memcpy(&row, ins->data(), sizeof row);
            else if (const std::optional<u64> at = live_row(v, kMeshes, rows[kMeshes], key)) std::memcpy(&row, v.bytes.data() + v.row_at(kMeshes, *at), sizeof row);
            else break;
            chart.push_back(row);
        }
        return chart;
    };
    // A copy of the leaving actor first, otherwise the first in document order (withdrawn_import_patches' heir_of).
    const auto heir_of = [&](u64 actor, u64 model) -> std::optional<u64> {
        if (perf::mutant("heir_scan_all")) perf::counters().heir_candidates_scanned += q.si_placements(model);
        std::optional<std::pair<std::size_t, u64>> copy, any;
        for (const u64 c : q.rowless_si_placements(model)) {
            perf::counters().heir_candidates_scanned += 1;
            if (gone.contains(c) || heirs.contains(c) || has_instance_row(c)) continue;
            const std::pair<std::size_t, u64> at{q.position(c), c};
            if (!any || at < *any) any = at;
            if (q.copied_from(c) == actor && (!copy || at < *copy)) copy = at;
        }
        if (copy) return copy->second;
        if (any) return any->second;
        return std::nullopt;
    };

    for (const auto& [actor, model] : withdrawn) {
        const std::optional<u64> row = live_row(v, kInstances, rows[kInstances], actor);
        const std::optional<u64> heir = row && !perf::mutant("skip_heir") ? heir_of(actor, model) : std::nullopt;
        if (heir) {
            std::vector<u8> moved(v.bytes.begin() + static_cast<std::ptrdiff_t>(v.row_at(kInstances, *row)),
                                  v.bytes.begin() + static_cast<std::ptrdiff_t>(v.row_at(kInstances, *row) + kSiStride[kInstances]));
            std::memcpy(moved.data(), &*heir, sizeof(u64));
            write_u32(moved, kSlotWord, word_of(v, kInstances, rows[kInstances], kSlotWord, *row));
            erase_original(kInstances, *row);
            rows[kInstances].inserted.emplace_back(*heir, std::move(moved));
            const std::vector<StaticInstanceMesh> chart = meshes_of(actor);
            for (u32 m = 0; m < chart.size(); ++m) {
                erase_keyed(kMeshes, chart[m].bake_id);
                const StaticInstanceMesh handed{lightmap_mesh_key(*heir, m), chart[m].first_lightmap_vertex, chart[m].lightmap_vertex_count};
                put_keyed(kMeshes, handed.bake_id, raw_bytes(handed));
            }
            if (erase_keyed(kActorSet, actor)) {
                // Today's re-key would leave the heir in the set twice, which the encoder refuses.
                if (live_row(v, kActorSet, rows[kActorSet], *heir) || rows[kActorSet].find_inserted(*heir))
                    return fallback("withdraw: the heir is already in actor_set");
                put_keyed(kActorSet, *heir, raw_bytes(*heir));
            }
            heirs.insert(*heir);
            si_patch.row_notes.push_back({actor, false});
            si_patch.row_notes.push_back({*heir, true});
            changed = true;
            continue;
        }
        if (!q.is_mesh_body(model)) continue;
        if (row) {
            // A copy owns a row with a later slot than its source's, so the slots close up to stay a permutation.
            const u32 freed = word_of(v, kInstances, rows[kInstances], kSlotWord, *row);
            erase_original(kInstances, *row);
            if (!perf::mutant("skip_slot_compaction"))
                if (auto adjust = close_up(v, kInstances, kSlotWord, rows[kInstances], 1, [freed](u32 slot) { return slot > freed; }))
                    si_patch.adjusts.push_back(std::move(*adjust));
            si_patch.row_notes.push_back({actor, false});
            changed = true;
        }
        for (const StaticInstanceMesh& span : meshes_of(actor)) {
            spans.push_back(span);
            erase_keyed(kMeshes, span.bake_id);
            changed = true;
        }
        const bool still_placed = q.movable_placements(model) > 0 || q.si_placements(model) > leaving_placements[model];
        const std::optional<u64> asset = still_placed ? std::nullopt : live_row(v, kAssets, rows[kAssets], model);
        if (!asset) continue;
        const u32 first = word_of(v, kAssets, rows[kAssets], kFirstShadersetWord, *asset);
        const u32 run = read_u32(v.bytes, v.row_at(kAssets, *asset) + kShadersetCountWord);
        if (u64{first} + run > v.count[kShadersets] - taken(shadersets_gone)) continue;
        for (const auto& [lo, hi] : take_current(shadersets_gone, first, run))
            si_edits.erase(v.row_at(kShadersets, lo), (hi - lo) * kSiStride[kShadersets]);
        erase_original(kAssets, *asset);
        if (run != 0)
            if (auto adjust = close_up(v, kAssets, kFirstShadersetWord, rows[kAssets], run, [first](u32 f) { return f > first; }))
                si_patch.adjusts.push_back(std::move(*adjust));
        changed = true;
    }
    if (!changed) return out;

    // The pool, only where the legacy function rewrites it: spans latest first, a shared span kept.
    const model::OpaqueRawField* pool = uv != nullptr ? field_with_id(*uv, kTableField) : nullptr;
    std::optional<std::vector<model::FieldSplice>> uv_splices;
    if (pool != nullptr && pool->bytes.size() % kLightmapUvBytes == 0 && pool->bytes.size() == read_u64(v.bytes, kLightmapUvBytesWord) &&
        !spans.empty()) {
        std::sort(spans.begin(), spans.end(), [](const auto& a, const auto& b) { return a.first_lightmap_vertex > b.first_lightmap_vertex; });
        SpliceBuilder                    uv_edits(kTableField, pool->bytes);
        std::vector<std::pair<u64, u64>> vertices_gone;
        u64                              vertices = pool->bytes.size() / kLightmapUvBytes;
        TableOverlay&                    meshes = rows[kMeshes];
        for (const StaticInstanceMesh& span : spans) {
            const u64  lo = span.first_lightmap_vertex, hi = lo + span.lightmap_vertex_count;
            const auto overlaps = [&](u32 first, u32 count) { return first < hi && lo < u64{first} + count; };
            bool       shared = false;
            for (u64 r = 0; r < v.count[kMeshes] && !shared; ++r)
                shared = !meshes.erased.contains(r) &&
                         overlaps(word_of(v, kMeshes, meshes, kFirstVertexWord, r), read_u32(v.bytes, v.row_at(kMeshes, r) + kFirstVertexWord + 4));
            for (const auto& [key, row] : meshes.inserted)
                shared = shared || overlaps(read_u32(row, kFirstVertexWord), read_u32(row, kFirstVertexWord + 4));
            if (shared || hi > vertices) continue;
            for (const auto& [a, b] : take_current(vertices_gone, lo, span.lightmap_vertex_count))
                uv_edits.erase(a * kLightmapUvBytes, (b - a) * kLightmapUvBytes);
            vertices -= span.lightmap_vertex_count;
            if (span.lightmap_vertex_count != 0)
                if (auto adjust = close_up(v, kMeshes, kFirstVertexWord, meshes, span.lightmap_vertex_count, [hi](u32 f) { return f >= hi; }))
                    si_patch.adjusts.push_back(std::move(*adjust));
        }
        si_edits.replace(kLightmapUvBytesWord, raw_bytes(vertices * u64{kLightmapUvBytes}));
        uv_splices = std::move(uv_edits).finish();
        if (!uv_splices) return fallback("withdraw: overlapping pool edits");
    }

    // Rows put in go at their signed sorted places, in table order, so two edits at one offset stay ordered.
    for (const std::size_t t : {kInstances, kMeshes, kActorSet}) {
        auto& ins = rows[t].inserted;
        std::ranges::sort(ins, before_signed, &std::pair<u64, std::vector<u8>>::first);
        for (const auto& [key, row] : ins) si_edits.insert(v.row_at(t, v.lower_bound(t, key)), row);
    }
    for (std::size_t t = 0; t < 5; ++t) {
        const u64 count = t == kShadersets ? v.count[t] - taken(shadersets_gone) : v.count[t] - rows[t].erased.size() + rows[t].inserted.size();
        if (count == v.count[t]) continue;
        const u64 o = kSiSlotOffset[t], size = count * kSiStride[t];
        si_edits.replace(o + 8, raw_bytes(size));
        si_edits.replace(o + 40, raw_bytes(count));
        si_edits.replace(o + 48, raw_bytes(count));
    }
    std::optional<std::vector<model::FieldSplice>> si_splices = std::move(si_edits).finish();
    if (!si_splices) return fallback("withdraw: overlapping static-instance edits");
    restate_adjusted(*si_splices, v, kInstances, kSlotWord, rows[kInstances]);
    restate_adjusted(*si_splices, v, kAssets, kFirstShadersetWord, rows[kAssets]);
    restate_adjusted(*si_splices, v, kMeshes, kFirstVertexWord, rows[kMeshes]);

    // Today's rewrite is static_instance_model_to_body: the emitter's layout and the file bytes alone.
    if (si.layout != static_instance_emitter().layout) return fallback("withdraw: the static-instance body has a foreign layout");
    for (std::size_t i = si.fields.size(); i-- > 0;) {
        if (static_cast<u32>(si.fields[i].id) == kTableField) continue;
        model::FieldOp op;
        op.kind = model::FieldOp::Kind::Erase;
        op.index = static_cast<u32>(i);
        op.field = si.fields[i];
        si_patch.field_ops.push_back(std::move(op));
    }
    si_patch.kind = model::ResourceKind::Opaque;
    si_patch.name = type_name_hash(static_instance_emitter().type_name);
    si_patch.native = true;
    si_patch.field_splices = std::move(*si_splices);
    si_patch.sizes_before.push_back({kTableField, si_field->bytes.size()});
    out.patches.push_back(std::move(si_patch));
    if (uv_splices && !uv_splices->empty()) {
        model::BodyPatch uv_patch;
        uv_patch.kind = model::ResourceKind::Opaque;
        uv_patch.name = type_name_hash(lightmap_uv_emitter().type_name);
        uv_patch.native = true;
        uv_patch.field_splices = std::move(*uv_splices);
        uv_patch.sizes_before.push_back({kTableField, pool->bytes.size()});
        out.patches.push_back(std::move(uv_patch));
    }
    return out;
}

Result<std::optional<model::BodyPatch>> copied_model_rows(const Document& doc, std::span<const ModelCopy> copies) {
    using Patch = std::optional<model::BodyPatch>;
    const model::Resource* si = table_state(doc, static_instance_emitter().type_name);
    const auto* si_body = si != nullptr ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    if (si_body == nullptr) return refuse<Patch>("MAT.UNIQUE.NO_TABLE", "This level has no static-instance table to give the copy a row in.");
    Result<std::vector<u8>> bytes = static_instance_model_from_body(*si_body);
    if (!bytes.has_value()) return Result<Patch>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    Result<StaticInstanceResource> decoded = decode_static_instance_resource(bytes.value());
    if (!decoded.has_value()) return Result<Patch>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    StaticInstanceResource& table = decoded.value();

    const auto signed_less = [](const StaticInstanceAsset& a, u64 m) { return static_cast<i64>(a.model) < static_cast<i64>(m); };
    const auto row_of = [&](u64 model) -> const StaticInstanceAsset* {
        const auto at = std::lower_bound(table.assets.begin(), table.assets.end(), model, signed_less);
        return at != table.assets.end() && at->model == model ? &*at : nullptr;
    };
    bool changed = false;
    for (const ModelCopy& copy : copies) {
        if (row_of(copy.model) != nullptr) continue;
        const StaticInstanceAsset* source = row_of(copy.source);
        if (source == nullptr || u64{source->first_shaderset} + source->shaderset_row_count > table.shadersets.size()) {
            return refuse<Patch>("MAT.UNIQUE.NO_SOURCE_ROW",
                                 "The level's static-instance table does not describe the prop's model, so it cannot be given its own copy.");
        }
        StaticInstanceAsset added = *source;
        const std::vector<KeyValue64> run(table.shadersets.begin() + source->first_shaderset,
                                          table.shadersets.begin() + source->first_shaderset + source->shaderset_row_count);
        const auto at = std::lower_bound(table.assets.begin(), table.assets.end(), copy.model, signed_less);
        // The run sits where the asset row does, as the stock tables lay them out.
        added.model = copy.model;
        added.first_shaderset = at != table.assets.end() ? at->first_shaderset : static_cast<u32>(table.shadersets.size());
        for (StaticInstanceAsset& a : table.assets)
            if (a.first_shaderset >= added.first_shaderset) a.first_shaderset += added.shaderset_row_count;
        table.shadersets.insert(table.shadersets.begin() + added.first_shaderset, run.begin(), run.end());
        table.assets.insert(at, added);
        changed = true;
    }
    if (!changed) return Result<Patch>(Patch{});
    Result<std::vector<u8>> encoded = encode_static_instance_resource(table);
    if (!encoded.has_value()) return Result<Patch>(std::vector<Diagnostic>(encoded.diagnostics().begin(), encoded.diagnostics().end()));
    model::BodyPatch patch;
    patch.kind = si->kind;
    patch.name = si->name;
    patch.before = *si_body;
    patch.after = static_instance_model_to_body(std::move(encoded.value()));
    return Result<Patch>(Patch{std::move(patch)});
}

std::vector<u64> unrowed_placed_models(const Document& doc) {
    std::vector<u64> out;
    const model::Resource* si = table_state(doc, static_instance_emitter().type_name);
    const auto* si_body = si != nullptr ? std::get_if<model::OpaqueBody>(&si->body) : nullptr;
    const std::optional<FieldId> asset_field = record_field_id(static_instance_system(), "asset");
    if (si_body == nullptr || !asset_field) return out;
    Result<std::vector<u8>> bytes = static_instance_model_from_body(*si_body);
    Result<StaticInstanceResource> table = bytes.has_value() ? decode_static_instance_resource(bytes.value())
                                                             : Result<StaticInstanceResource>(std::vector<Diagnostic>{});
    if (!table.has_value()) return out;
    std::unordered_set<u64> rowed;
    for (const StaticInstanceAsset& a : table.value().assets) rowed.insert(a.model);
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) {
            if (comp.system != static_instance_system()) continue;
            for (const auto& [id, value] : comp.fields) {
                const auto* model = id == *asset_field ? std::get_if<Symbol64>(&value.v) : nullptr;
                if (model != nullptr && !rowed.contains(static_cast<u64>(*model))) out.push_back(static_cast<u64>(*model));
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

Result<ComponentSpace> exported_component_space(const Document& doc) {
    const model::Resource* state = table_state(doc, component_space_emitter().type_name);
    const auto*            body = state != nullptr ? std::get_if<model::OpaqueBody>(&state->body) : nullptr;
    if (body == nullptr) return refuse<ComponentSpace>("E1.TABLE.NO_COMPONENT_SPACE", "The level declares no component space.");
    return component_space_state_from_body(*body);
}


namespace {

const CrEmitter* json_config_emitter() {
    return cr_emitter_for_type(static_cast<ResourceTypeHash>(static_cast<u64>(rad_hash(kJsonConfigType))));
}

u64 symbol_of(const model::FieldValue& value) {
    if (const auto* s = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*s);
    if (const auto* v = std::get_if<u64>(&value.v)) return *v;
    return 0;
}

template <class Fields>
u64 field_symbol(const Fields& fields, FieldId id) {
    for (const auto& [field, value] : fields) {
        if (field == id) return symbol_of(value);
    }
    return 0;
}

Status refuse_status(std::string code, std::string message) {
    return Status(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

}  // namespace

std::vector<u64> json_config_assets(const Document& doc) {
    std::vector<u64>       assets;
    const CrEmitter*       emitter = json_config_emitter();
    std::optional<FieldId> asset = emitter ? record_field_id(emitter->system, "asset") : std::nullopt;
    if (!asset) return assets;
    for (const Actor& a : doc.actors) {
        for (const ComponentInstance& comp : a.components) {
            if (comp.system == emitter->system) assets.push_back(field_symbol(comp.fields, *asset));
        }
    }
    return assets;
}

Result<std::vector<u64>> json_config_assets(std::span<const u8> table_bytes) {
    const CrEmitter*       emitter = json_config_emitter();
    std::optional<FieldId> asset = emitter ? record_field_id(emitter->system, "asset") : std::nullopt;
    if (!asset) return refuse<std::vector<u64>>("RULES.JSONCONFIG.NO_LAYOUT", "This build has no layout for CJsonConfigCRWin10.");
    Result<CrTable> table = decode_cr_table(*emitter, table_bytes);
    if (!table.has_value()) return Result<std::vector<u64>>(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    std::vector<u64> assets;
    for (const ComponentRecord& r : table.value().records) assets.push_back(field_symbol(r.fields, *asset));
    return Result<std::vector<u64>>(std::move(assets));
}

Status register_json_config(Document& doc, u64 asset, u64 replaced, ActorId owner, std::span<const u8> donor) {
    const CrEmitter*       emitter = json_config_emitter();
    std::optional<FieldId> asset_field = emitter ? record_field_id(emitter->system, "asset") : std::nullopt;
    if (!asset_field) return refuse_status("RULES.JSONCONFIG.NO_LAYOUT", "This build has no layout for CJsonConfigCRWin10.");

    std::size_t rows = 0;
    for (Actor& a : doc.actors) {
        for (ComponentInstance& comp : a.components) {
            if (comp.system != emitter->system) continue;
            ++rows;
            const u64 registered = field_symbol(comp.fields, *asset_field);
            if (registered == asset) return {};
            if (replaced == 0 || registered != replaced) continue;
            comp.instance_name = static_cast<Symbol64>(asset);
            for (auto& [field, value] : comp.fields) {
                if (field == *asset_field) value.v = static_cast<Symbol64>(asset);
            }
            return {};
        }
    }

    const auto actor = std::ranges::find_if(doc.actors, [&](const Actor& a) { return a.id == owner; });
    if (actor == doc.actors.end()) return refuse_status("RULES.JSONCONFIG.NO_OWNER", "The actor that holds the level's rules is not in the level.");
    Result<CrTable> table = decode_cr_table(*emitter, donor);
    if (!table.has_value()) return Status(std::vector<Diagnostic>(table.diagnostics().begin(), table.diagnostics().end()));
    if (table.value().records.empty()) {
        return refuse_status("RULES.JSONCONFIG.NO_DONOR", "This level's settings-file table (CJsonConfigCR) has no row to copy the layout "
                                                          "of, so a new settings file cannot be added to it. Make the map from a stock level "
                                                          "that has settings files.");
    }
    const ComponentRecord& model_row = table.value().records.front();

    ComponentInstance row;
    row.system = emitter->system;
    row.instance_name = static_cast<Symbol64>(asset);
    row.fields.emplace_back(slot_field(), model::FieldValue{registry::ValueKind::U32, static_cast<u32>(rows)});
    row.fields.emplace_back(bitmap_bit_field(), model::FieldValue{registry::ValueKind::U32, model_row.bitmap_bit ? 1u : 0u});
    for (auto [field, value] : model_row.fields) {
        if (field == *asset_field) value.v = static_cast<Symbol64>(asset);
        row.fields.emplace_back(field, std::move(value));
    }
    std::ranges::sort(row.fields, {}, [](const auto& f) { return static_cast<u32>(f.first); });

    if (rows == 0) {
        const ComponentSpaceKey* key = component_space_key(emitter->system);
        if (key == nullptr) return refuse_status("RULES.JSONCONFIG.NO_SPACE_KEY", "No stock level declares CJsonConfigCRWin10, so this level cannot be given it.");
        Result<std::optional<model::BodyPatch>> space = space_patch(doc, std::span<const u64>(&key->key, 1), {});
        if (!space.has_value()) return Status(std::vector<Diagnostic>(space.diagnostics().begin(), space.diagnostics().end()));
        if (space.value()) {
            for (model::Resource& r : doc.resources) {
                if (r.kind == space.value()->kind && r.name == space.value()->name) r.body = space.value()->after;
            }
        }
        // A new table's capacity is its row count, as in every stock file; the assembler grows it to the rows.
        CrTable meta = std::move(table.value());
        meta.records.clear();
        for (TableSlotMeta& slot : meta.slots) slot.capacity = 0;
        meta.bitmap.capacity = 0;
        u32 next_id = 1;
        for (const model::Resource& r : doc.resources) next_id = std::max(next_id, static_cast<u32>(r.id) + 1);
        doc.resources.push_back({static_cast<ResourceId>(next_id), model::ResourceKind::Opaque,
                                 static_cast<ResourceNameHash>(static_cast<u64>(rad_hash(kJsonConfigType))),
                                 table_meta_to_body(*emitter, meta)});
    }
    actor->components.push_back(std::move(row));
    return {};
}

std::vector<u32> grouped_slots(std::span<const TableRow> live, std::span<const TableRow> incoming) {
    const std::size_t total = live.size() + incoming.size();
    const auto by_slot = [](std::span<const TableRow> rows) {
        std::vector<std::size_t> order(rows.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return rows[a].slot < rows[b].slot; });
        return order;
    };
    const std::vector<std::size_t> live_order = by_slot(live);
    const std::vector<std::size_t> incoming_order = by_slot(incoming);

    // merged[pos]: an index into `live`, or live.size() + an index into `incoming`.
    std::vector<std::size_t> merged;
    merged.reserve(total);
    std::size_t next_live = 0, next_incoming = 0;
    while (merged.size() < total) {
        const bool take_incoming = next_incoming < incoming_order.size()
                                && (next_live == live_order.size() || incoming[incoming_order[next_incoming]].slot <= merged.size());
        merged.push_back(take_incoming ? live.size() + incoming_order[next_incoming++] : live_order[next_live++]);
    }
    const auto owner = [&](std::size_t m) { return m < live.size() ? live[m].actor : incoming[m - live.size()].actor; };

    std::unordered_map<ActorId, std::size_t> anchor_of;
    for (std::size_t pos = 0; pos < total; ++pos) {
        if (merged[pos] < live.size()) anchor_of.try_emplace(owner(merged[pos]), pos);
    }
    for (std::size_t pos = 0; pos < total; ++pos) anchor_of.try_emplace(owner(merged[pos]), pos);
    std::vector<std::size_t> anchor(total);
    for (std::size_t pos = 0; pos < total; ++pos) anchor[pos] = anchor_of.at(owner(merged[pos]));

    std::vector<std::size_t> final_order(total);
    std::iota(final_order.begin(), final_order.end(), std::size_t{0});
    std::stable_sort(final_order.begin(), final_order.end(), [&](std::size_t a, std::size_t b) { return anchor[a] < anchor[b]; });
    std::vector<u32> slots(total);
    for (std::size_t at = 0; at < total; ++at) slots[merged[final_order[at]]] = static_cast<u32>(at);
    return slots;
}

}  // namespace echo::codecs
