#include <ui/material_uv.hpp>
#include <ui/material_api.hpp>
#include <ui/material_schema.hpp>

#include "material_sidecar.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <unordered_map>

namespace echo::ui {

UvTransform compose_linked(const UvTransform& stock, const UvTransform& linked) noexcept {
    UvTransform t = stock;
    t.tile_u = stock.tile_u * linked.tile_u;
    t.tile_v = stock.tile_v * linked.tile_v;
    t.offset_u = stock.offset_u + linked.offset_u;
    t.offset_v = stock.offset_v + linked.offset_v;
    t.scroll = stock.scroll + linked.scroll;
    t.rotation_deg = stock.rotation_deg;
    return t;
}

namespace mated {
namespace {

Status refused(std::string code, std::string message) {
    Status s;
    s.add({Severity::Blocking, std::move(code), std::move(message), {}, {}});
    return s;
}

template <class T>
Status status_of(const Result<T>& r) {
    Status s;
    for (const Diagnostic& d : r.diagnostics()) s.add(d);
    return s;
}

bool near(f32 a, f32 b) { return std::fabs(a - b) <= 1e-5f * std::max(1.f, std::fabs(b)); }

bool same(const UvTransform& a, const UvTransform& b) {
    return near(a.tile_u, b.tile_u) && near(a.tile_v, b.tile_v) && near(a.offset_u, b.offset_u) && near(a.offset_v, b.offset_v) &&
           near(a.rotation_deg, b.rotation_deg) && near(a.scroll, b.scroll);
}

bool is_identity(const UvTransform& t) { return same(t, UvTransform{}); }

f32 wrap(f32 v, f32 period) {
    f32 w = std::fmod(v, period);
    if (w < 0) w += period;
    return w >= period * (1.f - 1e-6f) ? 0.f : w;
}

f32 clamp_tile(f32 t) {
    const f32 magnitude = std::clamp(std::fabs(t), kMinTile, kMaxTile);
    return t < 0 ? -magnitude : magnitude;
}

std::optional<UvTransform> clamped(const UvTransform& t) {
    for (const f32 v : {t.tile_u, t.tile_v, t.offset_u, t.offset_v, t.rotation_deg, t.scroll})
        if (!std::isfinite(v)) return std::nullopt;
    UvTransform out = t;
    out.tile_u = clamp_tile(t.tile_u);
    out.tile_v = clamp_tile(t.tile_v);
    out.offset_u = wrap(t.offset_u, 1.f);
    out.offset_v = wrap(t.offset_v, 1.f);
    out.rotation_deg = wrap(t.rotation_deg, 360.f);
    return out;
}

Status bad_args() { return refused("E_ARGS", "Tiling values must be finite numbers. Nothing was changed."); }

// uv' = S·R·uv + o, in double so a chain of edits does not drift.
struct Affine {
    double m00{1}, m01{}, m10{}, m11{1}, ou{}, ov{};
};

Affine affine_of(const UvTransform& t) {
    const double r = double(t.rotation_deg) * std::numbers::pi / 180.0, c = std::cos(r), s = std::sin(r);
    return {t.tile_u * c, -t.tile_u * s, t.tile_v * s, t.tile_v * c, t.offset_u, t.offset_v};
}

Affine inverse_of(const Affine& a) {
    const double det = a.m00 * a.m11 - a.m01 * a.m10;
    Affine i{a.m11 / det, -a.m01 / det, -a.m10 / det, a.m00 / det, 0, 0};
    i.ou = -(i.m00 * a.ou + i.m01 * a.ov);
    i.ov = -(i.m10 * a.ou + i.m11 * a.ov);
    return i;
}

std::array<double, 2> apply(const Affine& a, double u, double v) { return {a.m00 * u + a.m01 * v + a.ou, a.m10 * u + a.m11 * v + a.ov}; }

u64 part_uv_hash(const model::MeshBody& body, const model::MeshSubmesh& part) {
    u64 h = 0xcbf29ce484222325ull;
    const std::size_t end = std::min<std::size_t>(body.indices.size(), std::size_t{part.first_index} + part.index_count);
    for (std::size_t i = part.first_index; i < end; ++i) {
        const u32 v = body.indices[i];
        if (v >= body.uv0.size()) continue;
        u32 bits[2];
        std::memcpy(&bits[0], &body.uv0[v].x, 4);
        std::memcpy(&bits[1], &body.uv0[v].y, 4);
        for (const u32 b : bits) {
            h ^= b;
            h *= 0x100000001b3ull;
        }
    }
    return h;
}

const MeshUvRecord* record_for(const MaterialSidecar& s, u64 mesh, u32 part, u64 uv0) {
    for (auto r = s.mesh_uv.rbegin(); r != s.mesh_uv.rend(); ++r)
        if (r->mesh == mesh && r->part == part && r->uv0 == uv0) return &*r;
    return nullptr;
}

u64 key_of(const model::Document& doc, ResourceId material) {
    const model::Resource* r = model::find_resource(doc, material);
    return r != nullptr ? static_cast<u64>(r->name) : 0;
}

// The transform each imported mesh's vertices carry now, from the sidecar records of the parts holding them.
struct MeshSnap {
    ResourceId               mesh{};
    std::vector<u16>         vertex;       // index into `transforms`; empty: every vertex is untransformed
    std::vector<UvTransform> transforms{UvTransform{}};
};

void for_each_mesh(const model::Document& doc, const auto& visit) {
    for (const model::Resource& r : doc.resources)
        if (const auto* body = r.kind == model::ResourceKind::Mesh ? std::get_if<model::MeshBody>(&r.body) : nullptr) visit(r, *body);
}

std::vector<std::pair<ResourceId, u32>> parts_drawing(const model::Document& doc, ResourceId material) {
    std::vector<std::pair<ResourceId, u32>> out;
    for_each_mesh(doc, [&](const model::Resource& r, const model::MeshBody& body) {
        for (u32 p = 0; p < body.submeshes.size(); ++p)
            if (body.submeshes[p].material == material) out.emplace_back(r.id, p);
    });
    return out;
}

std::vector<MeshSnap> snapshot(const EditorController& c) {
    const MaterialSidecar& s = sidecar(c);
    std::vector<MeshSnap> out;
    for_each_mesh(c.document(), [&](const model::Resource& r, const model::MeshBody& body) {
        MeshSnap snap{r.id};
        for (u32 p = 0; p < body.submeshes.size(); ++p) {
            const MeshUvRecord* rec = record_for(s, static_cast<u64>(r.name), p, part_uv_hash(body, body.submeshes[p]));
            if (rec == nullptr || is_identity(rec->applied)) continue;
            if (snap.vertex.empty()) snap.vertex.assign(body.positions.size(), 0);
            snap.transforms.push_back(rec->applied);
            const model::MeshSubmesh& part = body.submeshes[p];
            for (std::size_t i = part.first_index; i < std::size_t{part.first_index} + part.index_count && i < body.indices.size(); ++i)
                if (body.indices[i] < snap.vertex.size()) snap.vertex[body.indices[i]] = static_cast<u16>(snap.transforms.size() - 1);
        }
        out.push_back(std::move(snap));
    });
    return out;
}

bool shader_tiles(const EditorController&, ResourceId material);

// The Mesh-channel transform a material's parts carry: the first recorded part (none recorded: untiled), else its
// unused value.
UvTransform mesh_transform(const EditorController& c, ResourceId material) {
    const MaterialSidecar& s = sidecar(c);
    const model::Document& doc = c.document();
    const std::vector<std::pair<ResourceId, u32>> parts = parts_drawing(doc, material);
    for (const auto& [mesh, part] : parts) {
        const model::Resource* r = model::find_resource(doc, mesh);
        const auto& body = std::get<model::MeshBody>(r->body);
        if (const MeshUvRecord* rec = record_for(s, static_cast<u64>(r->name), part, part_uv_hash(body, body.submeshes[part]))) return rec->applied;
    }
    if (!parts.empty()) return {};
    const u64 key = key_of(doc, material);
    for (const auto& [m, uv] : s.unused_uv)
        if (m == key) return uv;
    return {};
}

// Rewrites every imported part's UV0 from the transform its vertices carry (`before`) to `wanted(material)`.
// A vertex shared by parts that want different transforms is split first, so the other parts keep their UVs.
// `also` names materials that may have lost every part, so their value is kept for the editor.
Status reconcile(EditorController& c, const std::vector<MeshSnap>& before, const std::function<UvTransform(ResourceId)>& wanted,
                 std::span<const ResourceId> also = {}) {
    std::unordered_map<u64, UvTransform> wants;
    const auto want = [&](ResourceId m) {
        const auto [it, fresh] = wants.try_emplace(static_cast<u64>(m));
        if (fresh) it->second = m == ResourceId{} ? UvTransform{} : wanted(m);
        return it->second;
    };
    for (const ResourceId m : also) (void)want(m);
    std::vector<ResourceId> meshes;
    for_each_mesh(c.document(), [&](const model::Resource& r, const model::MeshBody&) { meshes.push_back(r.id); });
    for (const ResourceId id : meshes) {
        const model::Resource* resource = model::find_resource(c.document(), id);
        const model::MeshBody& body = std::get<model::MeshBody>(resource->body);
        const auto snap = std::ranges::find(before, id, &MeshSnap::mesh);
        const bool carried = snap != before.end() && !snap->vertex.empty();
        std::vector<UvTransform> part_want(body.submeshes.size());
        bool any = carried;
        for (u32 p = 0; p < body.submeshes.size(); ++p) {
            part_want[p] = want(body.submeshes[p].material);
            any = any || !is_identity(part_want[p]);
        }
        if (!any || body.uv0.size() != body.positions.size()) continue;

        model::MeshBody next = body;
        const std::size_t count = body.positions.size();
        constexpr u32 kFree = std::numeric_limits<u32>::max();
        std::vector<u32> owner(count, kFree);
        const UvTransform untransformed{};
        const auto moved = [&](u32 v, u32 p) {
            const UvTransform& from = carried && v < snap->vertex.size() ? snap->transforms[snap->vertex[v]] : untransformed;
            const Affine undo = g_mutant_uv_compound ? Affine{} : inverse_of(affine_of(from));
            const std::array<double, 2> plain = apply(undo, body.uv0[v].x, body.uv0[v].y);
            const std::array<double, 2> out = apply(affine_of(part_want[p]), plain[0], plain[1]);
            return Vec2{static_cast<f32>(out[0]), static_cast<f32>(out[1])};
        };
        for (u32 p = 0; p < body.submeshes.size(); ++p) {
            std::unordered_map<u32, u32> split;
            const model::MeshSubmesh& part = body.submeshes[p];
            for (std::size_t i = part.first_index; i < std::size_t{part.first_index} + part.index_count && i < body.indices.size(); ++i) {
                const u32 v = body.indices[i];
                if (v >= count) continue;
                if (owner[v] == kFree) {
                    owner[v] = p;
                    next.uv0[v] = moved(v, p);
                    continue;
                }
                if (owner[v] == p || same(part_want[owner[v]], part_want[p])) continue;
                auto [copy, fresh] = split.try_emplace(v, static_cast<u32>(next.positions.size()));
                if (fresh) {
                    next.positions.push_back(body.positions[v]);
                    if (body.normals.size() == count) next.normals.push_back(body.normals[v]);
                    if (body.tangents.size() == count) next.tangents.push_back(body.tangents[v]);
                    next.uv0.push_back(moved(v, p));
                    if (body.uv1_lightmap.size() == count) next.uv1_lightmap.push_back(body.uv1_lightmap[v]);
                    if (body.colors_rgba8.size() == count) next.colors_rgba8.push_back(body.colors_rgba8[v]);
                }
                next.indices[i] = copy->second;
            }
        }
        MaterialSidecar& s = sidecar(c);
        const u64 name = static_cast<u64>(resource->name);
        for (u32 p = 0; p < next.submeshes.size(); ++p) {
            if (is_identity(part_want[p])) continue;
            const u64 hash = part_uv_hash(next, next.submeshes[p]);
            const MeshUvRecord* known = record_for(s, name, p, hash);
            if (known == nullptr || !same(known->applied, part_want[p]))
                s.mesh_uv.push_back({name, p, hash, part_want[p], key_of(c.document(), next.submeshes[p].material)});
        }
        const bool changed = next.uv0.size() != body.uv0.size() ||
                             !std::equal(next.uv0.begin(), next.uv0.end(), body.uv0.begin(), [](const Vec2& a, const Vec2& b) { return a.x == b.x && a.y == b.y; });
        if (!changed) continue;
        if (Status w = write_mesh_body(c, *resource, std::move(next), "Tiling"); !w.ok()) return w;
    }
    // A Mesh-channel material left with no parts keeps its value for the editor to show. The sidecar isn't on the undo
    // stack, so a value is only replaced, never dropped for a material that gains parts or tiles in its shader: undoing
    // that action must find it again.
    MaterialSidecar& s = sidecar(c);
    for (const auto& [m, t] : wants) {
        const ResourceId id{static_cast<u32>(m)};
        const u64 key = key_of(c.document(), id);
        if (key == 0 || !parts_drawing(c.document(), id).empty() || shader_tiles(c, id)) continue;
        std::erase_if(s.unused_uv, [&](const auto& e) { return e.first == key; });
        if (!is_identity(t)) s.unused_uv.emplace_back(key, t);
    }
    return {};
}

// One undo entry for the writes inside it, or a part of the open material gesture or agent group.
class UvWrites {
public:
    UvWrites(EditorController& c, std::size_t writes) : c_(c) {
        const bool joined = c.session().agent_group_open() || c.material_edit_open();
        if (!joined && writes > 1) scope_.emplace(c, "Tiling", false);
        if (!c.material_edit_open()) {
            c.begin_material_edit();
            opened_ = !scope_;
        }
    }
    UvWrites(const UvWrites&) = delete;
    UvWrites& operator=(const UvWrites&) = delete;
    ~UvWrites() {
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

constexpr std::array<std::string_view, 5> kFields{"uscale", "vscale", "uoffset", "voffset", "scrollspeed"};

f32 field_of(const UvTransform& t, std::size_t k) {
    const std::array<f32, 5> v{t.tile_u, t.tile_v, t.offset_u, t.offset_v, t.scroll};
    return v[k];
}

UvTransform from_fields(const std::array<f32, 5>& v) { return {v[0], v[1], v[2], v[3], 0.f, v[4]}; }

struct ShaderGroup {
    UvGroup     facts;
    UvTransform value, stock;
    bool        marked{};   // in the sidecar's override set
};
struct ShaderState {
    MaterialGraph            graph;
    std::vector<ShaderGroup> groups;
    UvTransform              linked;
    u64                      key{};
    u64                      values{};   // hash of every group's values, the key of its LinkedUvRecord
};

bool marked(const MaterialSidecar& s, u64 key, std::string_view prefix) {
    return std::ranges::any_of(s.overrides, [&](const UvOverride& o) { return o.material == key && o.prefix == prefix; });
}

UvTransform linked_from(const ShaderGroup& g) {
    UvTransform l;
    l.tile_u = g.stock.tile_u != 0 ? g.value.tile_u / g.stock.tile_u : 1.f;
    l.tile_v = g.stock.tile_v != 0 ? g.value.tile_v / g.stock.tile_v : 1.f;
    l.offset_u = wrap(g.value.offset_u - g.stock.offset_u, 1.f);
    l.offset_v = wrap(g.value.offset_v - g.stock.offset_v, 1.f);
    l.scroll = g.value.scroll - g.stock.scroll;
    return l;
}

bool overridden(const ShaderGroup& g, const UvTransform& linked) { return g.marked && !same(g.value, compose_linked(g.stock, linked)); }

// Newest first: the record of exactly these group values, else (unless `exact`) the material's newest record, for
// groups last written by something other than a tiling write.
std::optional<UvTransform> kept_linked(const MaterialSidecar& s, u64 key, u64 values, bool exact) {
    const LinkedUvRecord* newest = nullptr;
    for (auto r = s.linked_uv.rbegin(); r != s.linked_uv.rend(); ++r) {
        if (r->material != key) continue;
        if (r->groups == values) return r->linked;
        if (newest == nullptr) newest = &*r;
    }
    if (exact || newest == nullptr) return std::nullopt;
    return newest->linked;
}

void keep_linked(const EditorController& c, const ShaderState& st, const UvTransform& linked) {
    std::vector<LinkedUvRecord>& kept = sidecar(c).linked_uv;
    std::erase_if(kept, [&](const LinkedUvRecord& r) { return r.material == st.key && r.groups == st.values; });
    kept.push_back({st.key, st.values, linked});
    const auto own = [&](const LinkedUvRecord& r) { return r.material == st.key; };
    if (static_cast<std::size_t>(std::ranges::count_if(kept, own)) > kLinkedRecordsPerMaterial) kept.erase(std::ranges::find_if(kept, own));
}

// The material's tileable groups with their values now and their stock values. Linked comes from the record kept
// with exactly these values, else from the first group not set on its own, else from the material's newest record:
// undo and redo of any tiling write leave every value consistent, also when every group is set on its own.
std::optional<ShaderState> shader_state(const EditorController& c, ResourceId material) {
    Result<MaterialGraph> graph = material_graph(c, material);
    if (!graph.has_value()) return std::nullopt;
    const TilingFacts facts = tiling_facts(graph.value());
    if (!facts.material_side()) return std::nullopt;
    const Result<MaterialGraph> stock = stock_values_graph(c, material);
    ShaderState st;
    st.key = graph.value().summary.key;
    const MaterialSidecar& s = sidecar(c);
    st.values = 0xcbf29ce484222325ull;
    for (const UvGroup& g : facts.groups) {
        std::array<f32, 5> now{1, 1, 0, 0, 0}, base{1, 1, 0, 0, 0};
        for (std::size_t k = 0; k < kFields.size(); ++k) {
            if (g.sockets[k] == kNoSocket || g.sockets[k] >= graph.value().sockets.size()) continue;
            const Socket& here = graph.value().sockets[g.sockets[k]];
            now[k] = here.value[0];
            if (const Socket* at_stock = stock.has_value() ? find_socket(stock.value(), here.id) : nullptr) base[k] = at_stock->value[0];
        }
        for (const f32 v : now) {
            u32 bits;
            std::memcpy(&bits, &v, 4);
            st.values ^= bits;
            st.values *= 0x100000001b3ull;
        }
        st.groups.push_back({g, from_fields(now), from_fields(base), marked(s, st.key, g.prefix)});
    }
    const auto free = std::ranges::find_if(st.groups, [](const ShaderGroup& g) { return !g.marked; });
    const bool records = !g_mutant_uv_linked_unkept;
    if (const std::optional<UvTransform> exact = records ? kept_linked(s, st.key, st.values, true) : std::nullopt)
        st.linked = *exact;
    else if (free != st.groups.end())
        st.linked = linked_from(*free);
    else if (const std::optional<UvTransform> newest = records ? kept_linked(s, st.key, st.values, false) : std::nullopt)
        st.linked = *newest;
    st.graph = std::move(graph.value());
    return st;
}

void add_writes(const ShaderState& st, const ShaderGroup& g, const UvTransform& target, std::vector<SocketWrite>& out) {
    for (std::size_t k = 0; k < kFields.size(); ++k) {
        if (g.facts.sockets[k] == kNoSocket || g.facts.sockets[k] >= st.graph.sockets.size()) continue;
        const f32 v = field_of(target, k);
        if (near(v, field_of(g.value, k))) continue;
        out.push_back({st.graph.sockets[g.facts.sockets[k]].id, std::array<f32, 4>{v, 0.f, 0.f, 0.f}, std::nullopt});
    }
}

// Every group not set on its own takes compose_linked(stock, linked).
std::vector<SocketWrite> linked_writes(const ShaderState& st, const UvTransform& linked) {
    std::vector<SocketWrite> writes;
    for (const ShaderGroup& g : st.groups) {
        if (overridden(g, st.linked)) continue;
        add_writes(st, g, g_mutant_uv_absolute_link ? linked : compose_linked(g.stock, linked), writes);
    }
    return writes;
}

bool shader_tiles(const EditorController& c, ResourceId material) {
    const Result<MaterialGraph> g = material_graph(c, material);
    return g.has_value() && tiling_facts(g.value()).material_side();
}

std::string channel_why(u32 stock_users) {
    if (stock_users == 0) return "This base can't tile in its shader, so the imported models' UVs are rewritten instead.";
    return "This base can't tile in its shader, so only the imported models' UVs are rewritten; " + std::to_string(stock_users) +
           (stock_users == 1 ? " game prop" : " game props") + " using it stay untiled.";
}

}  // namespace

struct UvBefore {
    struct Was {
        ResourceId  material{};
        bool        shader{};
        UvTransform linked;
        bool        named{};
    };
    std::vector<MeshSnap> meshes;
    std::vector<Was>      materials;
};

namespace {
thread_local int g_hook_depth = 0;
}

UvHook::UvHook(EditorController& c, std::span<const ResourceId> named) : c_(c) {
    if (g_hook_depth++ != 0 || !c.session().is_open()) return;
    before_ = std::make_unique<UvBefore>();
    before_->meshes = snapshot(c);
    std::vector<ResourceId> seen;
    const auto note = [&](ResourceId m, bool is_named) {
        if (m == ResourceId{} || std::ranges::find(seen, m) != seen.end()) return;
        seen.push_back(m);
        const std::optional<ShaderState> st = shader_state(c, m);
        before_->materials.push_back({m, st.has_value(), st ? st->linked : mesh_transform(c, m), is_named});
    };
    for (const ResourceId m : named) note(m, true);
    for_each_mesh(c.document(), [&](const model::Resource&, const model::MeshBody& body) {
        for (const model::MeshSubmesh& p : body.submeshes) note(p.material, false);
    });
}

UvHook::~UvHook() { --g_hook_depth; }

Status UvHook::finish() {
    if (!before_) return {};
    for (const UvBefore::Was& w : before_->materials) {
        const std::optional<ShaderState> st = shader_state(c_, w.material);
        if (!st || (w.shader && !w.named)) continue;
        // A rebase keeps linked tiling relative to the new base; a move from the Mesh channel brings the parts' transform.
        UvTransform linked = w.linked;
        linked.rotation_deg = 0;
        std::vector<SocketWrite> writes = linked_writes(*st, linked);
        if (writes.empty()) continue;
        if (Status s = set_material(c_, w.material, writes); !s.ok()) return s;
    }
    std::vector<ResourceId> before_materials;
    for (const UvBefore::Was& w : before_->materials) before_materials.push_back(w.material);
    return reconcile(c_, before_->meshes, [&](ResourceId m) {
        if (shader_tiles(c_, m)) return UvTransform{};
        const auto was = std::ranges::find(before_->materials, m, &UvBefore::Was::material);
        if (was == before_->materials.end()) return mesh_transform(c_, m);
        UvTransform t = was->linked;
        if (was->shader) t.scroll = 0;
        return t;
    }, before_materials);
}

void uv_findings(const EditorController& c, std::span<const MaterialSummary> custom, std::vector<PreflightFinding>& out) {
    if (!c.session().is_open()) return;
    for (const MaterialSummary& m : custom) {
        const UvPlan plan = material_uv_plan(c, m.id);
        if (plan.channel != UvChannel::Mesh || plan.stock_users == 0 || is_identity(mesh_transform(c, m.id))) continue;
        out.push_back({Severity::Warning, "MAT.UV.STOCK_UNTILED",
                       std::to_string(plan.stock_users) + (plan.stock_users == 1 ? " game prop" : " game props") + " using " +
                           (m.label.empty() ? std::string("this material") : m.label) + " stay untiled.",
                       "Change its base to one whose shader tiles (the Tiling section lists them); then every object using it tiles."});
    }
}

}  // namespace mated

UvPlan material_uv_plan(const EditorController& c, ResourceId material) {
    UvPlan plan;
    const Result<MaterialGraph> g = c.session().is_open() ? material_graph(c, material) : Result<MaterialGraph>(std::vector<Diagnostic>{});
    if (!g.has_value()) {
        plan.why = g.diagnostics().empty() ? "Open a level or project first." : g.diagnostics().front().message;
        return plan;
    }
    const TilingFacts facts = tiling_facts(g.value());
    if (facts.material_side()) {
        plan.channel = UvChannel::Shader;
        plan.scroll = std::ranges::any_of(facts.groups, [](const UvGroup& u) { return u.sockets[4] != kNoSocket; });
        return plan;
    }
    plan.mesh_parts = mated::parts_drawing(c.document(), material);
    if (plan.mesh_parts.empty()) {
        plan.why = "This base can't tile in its shader, and no imported model uses this material. Assign it to an imported model to tile "
                   "that model's UVs, or change its base to one that tiles.";
        return plan;
    }
    plan.channel = UvChannel::Mesh;
    plan.rotation = true;
    const u32 users = g.value().summary.users, parts = static_cast<u32>(plan.mesh_parts.size());
    plan.stock_users = users > parts ? users - parts : 0;
    plan.why = mated::channel_why(plan.stock_users);
    return plan;
}

MaterialUv material_uv(const EditorController& c, ResourceId material) {
    MaterialUv out;
    if (!c.session().is_open()) return out;
    const std::optional<mated::ShaderState> st = mated::shader_state(c, material);
    if (!st) {
        out.linked = mated::mesh_transform(c, material);
        return out;
    }
    out.linked = st->linked;
    for (const mated::ShaderGroup& g : st->groups)
        out.groups.push_back({g.facts.prefix, g.facts.label, g.value, g.stock, mated::overridden(g, st->linked), g.facts.previewed});
    return out;
}

Status set_material_uv(EditorController& c, ResourceId material, const UvTransform& linked) {
    const std::optional<UvTransform> t = mated::clamped(linked);
    if (!t) return mated::bad_args();
    const UvPlan plan = material_uv_plan(c, material);
    if (plan.channel == UvChannel::None) return mated::refused("MAT.UV.NONE", plan.why);
    if (plan.channel == UvChannel::Shader) {
        if (t->rotation_deg != 0) return mated::refused("MAT.UV.NO_ROTATION", "This base's shader can't rotate its maps. Rotate the texture 90° in Paint.");
        const std::optional<mated::ShaderState> st = mated::shader_state(c, material);
        if (!st) return mated::refused("MAT.UV.NONE", "This material's tiling can't be read.");
        const std::vector<SocketWrite> writes = mated::linked_writes(*st, *t);
        const std::vector<mated::MeshSnap> meshes = g_mutant_uv_both_channels ? mated::snapshot(c) : std::vector<mated::MeshSnap>{};
        mated::UvWrites scope(c, g_mutant_uv_both_channels ? 2 : 1);
        if (!writes.empty()) {
            if (Status s = set_material(c, material, writes); !s.ok()) return s;
        }
        if (g_mutant_uv_both_channels) {
            if (Status s = mated::reconcile(c, meshes, [&](ResourceId m) { return m == material ? *t : UvTransform{}; }); !s.ok()) return s;
        }
        scope.commit();
        if (!g_mutant_uv_linked_no_before) mated::keep_linked(c, *st, st->linked);
        if (const std::optional<mated::ShaderState> now = mated::shader_state(c, material)) mated::keep_linked(c, *now, *t);
        return {};
    }
    if (t->scroll != 0) return mated::refused("MAT.UV.NO_SCROLL", "Only a base whose shader scrolls can scroll; an imported model's UVs can only tile, move and turn.");
    const std::vector<mated::MeshSnap> meshes = mated::snapshot(c);
    mated::UvWrites scope(c, 2);
    const ResourceId target = material;
    if (Status s = mated::reconcile(c, meshes, [&](ResourceId m) { return m == target ? *t : mated::mesh_transform(c, m); }, std::span(&target, 1));
        !s.ok())
        return s;
    scope.commit();
    return {};
}

Status set_material_uv_group(EditorController& c, ResourceId material, std::string_view prefix, const UvTransform& absolute) {
    const std::optional<UvTransform> t = mated::clamped(absolute);
    if (!t) return mated::bad_args();
    if (t->rotation_deg != 0) return mated::refused("MAT.UV.NO_ROTATION", "This base's shader can't rotate its maps. Rotate the texture 90° in Paint.");
    const std::optional<mated::ShaderState> st = c.session().is_open() ? mated::shader_state(c, material) : std::nullopt;
    if (!st) return mated::refused("MAT.UV.NONE", "Only a base whose shader tiles has separate tiling per map group.");
    const auto g = std::ranges::find_if(st->groups, [&](const mated::ShaderGroup& x) { return x.facts.prefix == prefix; });
    if (g == st->groups.end()) return mated::refused("E_ARGS", "This material's base has no tiling group " + std::string(prefix) + ".");
    std::vector<SocketWrite> writes;
    mated::add_writes(*st, *g, *t, writes);
    mated::UvWrites scope(c, 1);
    if (!writes.empty()) {
        if (Status s = set_material(c, material, writes); !s.ok()) return s;
    }
    scope.commit();
    if (!g_mutant_uv_linked_no_before) mated::keep_linked(c, *st, st->linked);
    if (const std::optional<mated::ShaderState> now = mated::shader_state(c, material)) mated::keep_linked(c, *now, st->linked);
    mated::MaterialSidecar& s = mated::sidecar(c);
    if (!g->marked) s.overrides.push_back({st->key, std::string(prefix)});
    return {};
}

Status reset_material_uv_group(EditorController& c, ResourceId material, std::string_view prefix) {
    const std::optional<mated::ShaderState> st = c.session().is_open() ? mated::shader_state(c, material) : std::nullopt;
    if (!st) return mated::refused("MAT.UV.NONE", "Only a base whose shader tiles has separate tiling per map group.");
    const auto g = std::ranges::find_if(st->groups, [&](const mated::ShaderGroup& x) { return x.facts.prefix == prefix; });
    if (g == st->groups.end()) return mated::refused("E_ARGS", "This material's base has no tiling group " + std::string(prefix) + ".");
    std::vector<SocketWrite> writes;
    mated::add_writes(*st, *g, compose_linked(g->stock, st->linked), writes);
    mated::UvWrites scope(c, 1);
    if (!writes.empty()) {
        if (Status s = set_material(c, material, writes); !s.ok()) return s;
    }
    scope.commit();
    std::erase_if(mated::sidecar(c).overrides, [&](const mated::UvOverride& o) { return o.material == st->key && o.prefix == prefix; });
    return {};
}

}  // namespace echo::ui
