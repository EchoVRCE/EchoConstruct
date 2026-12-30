#include <ui/app_jobs.hpp>
#include <ui/material_capability.hpp>

#include <ui/mesh_source.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>

#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

namespace echo::ui {

// material_schema.cpp: kCapTiling from the uvtransform groups the base tiles through (edited_only: one the material
// sets). Allocation-free, because callers poll the caps per frame; material_schema.hpp is frozen, so it is declared here.
u32 tiling_cap(const MaterialGraph&, bool edited_only);

namespace {

std::pair<u64, u64> row_id(const importers::ShadersetRow& r) { return {r.shaderset, r.element & 0xFFFFFFFFu}; }

bool see_through_pass(MaterialPass p) { return p == MaterialPass::Translucent || p == MaterialPass::Glass; }
bool alpha_pass(MaterialPass p) { return p == MaterialPass::Cutout || see_through_pass(p); }

struct CapText {
    const char* name;
    const char* missing;
};
constexpr CapText kCapText[kCapCount] = {
    {"colour", "This shader has no colour setting."},
    {"base_map", "This shader takes no base map."},
    {"normal_map", "This shader takes no normal map."},
    {"bump", "This shader has no bump setting."},
    {"metal", "This shader has no metal setting."},
    {"roughness", "This shader has no roughness setting."},
    {"surface_map", "This shader takes no surface map."},
    {"glow", "This shader has no glow input."},
    {"glow_map", "This shader takes no glow map."},
    {"cutoff", "Only a cut-out game material has a cut-out threshold."},
    {"see_through", "Only a see-through or glass game material draws see-through."},
    {"opacity_map", "Only a cut-out, see-through or glass game material reads an opacity map."},
    {"preview_exact", "The preview has no port of this shader, so it draws it with the generic law."},
    {"tiling", "This base does not tile its maps in the shader."},
};

// One index per process: the editor has one controller, and a level change replaces it.
struct IndexSlot {
    std::mutex                                     mutex;
    std::string                                    wanted;
    std::string                                    ready_key;
    std::shared_ptr<const MaterialCapabilityIndex> ready;
};
IndexSlot& index_slot() {
    static IndexSlot* slot = new IndexSlot;   // never destroyed: a worker may still publish during exit
    return *slot;
}

}  // namespace

const char* cap_name(u32 single_bit) noexcept {
    const int i = std::countr_zero(single_bit);
    return single_bit != 0 && i < static_cast<int>(kCapCount) ? kCapText[i].name : "";
}

std::shared_ptr<const std::vector<u8>> StockBytes::get(u64 key) const {
    std::lock_guard lock(mutex_);
    if (const auto hit = cache_.find(key); hit != cache_.end()) return hit->second;
    if (!provider_) provider_ = std::make_unique<CorpusMaterialProvider>(corpus_);
    auto bytes = std::make_shared<std::vector<u8>>();
    std::shared_ptr<const std::vector<u8>> found;
    if (provider_->fetch(Symbol64{key}, *bytes)) found = std::move(bytes);
    cache_.emplace(key, found);
    return found;
}

const IndexInputs::Base* IndexInputs::base(u64 key) const {
    const auto hit = std::ranges::lower_bound(bases, key, {}, &Base::key);
    return hit != bases.end() && hit->key == key ? &*hit : nullptr;
}

std::span<const RowMaterial> IndexInputs::materials_on(const importers::ShadersetRow& row) const {
    const auto hit = std::ranges::lower_bound(row_materials, row_id(row), {}, [](const auto& e) { return row_id(e.first); });
    if (hit == row_materials.end() || row_id(hit->first) != row_id(row)) return {};
    return hit->second;
}

const std::vector<codecs::ShaderInputInfo>* IndexInputs::inputs_of(const importers::ShadersetRow& row) const {
    const auto hit = std::ranges::lower_bound(row_inputs, row_id(row), {}, [](const auto& e) { return row_id(e.first); });
    return hit != row_inputs.end() && row_id(hit->first) == row_id(row) ? &hit->second : nullptr;
}

std::string capability_index_key(const EditorController& c) {
    if (!c.session().is_open()) return {};
    char tail[64];
    std::snprintf(tail, sizeof tail, "|%p|%p", static_cast<const void*>(c.resource_catalog().get()), static_cast<const void*>(&c));
    return path_utf8(c.session().corpus()) + "|" + c.session().settings().level_name + tail;
}

u32 caps_of_socket(const Socket& s, MaterialPass pass) {
    if (s.kind == SocketKind::Texture) {
        switch (s.role) {
            case codecs::InputRole::Albedo: return kCapBaseMap;
            case codecs::InputRole::Normal: return kCapNormalMap;
            case codecs::InputRole::Surface: return kCapSurfaceMap;
            case codecs::InputRole::Emissive: return kCapGlowMap;
            case codecs::InputRole::Opacity: return alpha_pass(pass) ? kCapOpacityMap : 0;
            case codecs::InputRole::Unknown: break;
        }
        return 0;
    }
    if (s.id == "colour") return kCapColour;
    if (s.id == "bump") return kCapBump;
    if (s.id == "metal") return kCapMetal;
    if (s.id == "roughness") return kCapRough;
    if (s.id == "glow_colour" || s.id == "glow_strength") return kCapGlow;
    if (s.id == "cutoff") return pass == MaterialPass::Cutout ? kCapCutoff : 0;   // the threshold is read only by the alpha test
    if (s.id == "see_through") return see_through_pass(pass) ? kCapSeeThrough : 0;
    return 0;
}

u32 caps_of_graph(const MaterialGraph& g) {
    u32 caps = g.summary.preview_exact ? kCapPreviewExact : 0;
    for (const Socket& s : g.sockets) {
        if (s.enabled) caps |= caps_of_socket(s, g.summary.pass);
    }
    return caps | tiling_cap(g, false);
}

u32 caps_in_use(const MaterialGraph& g) {
    u32 caps = 0;
    for (const Socket& s : g.sockets) {
        if (s.enabled && s.edited) caps |= caps_of_socket(s, g.summary.pass);
    }
    return caps | tiling_cap(g, true);
}

Drawability drawability(const MaterialGraph& g, u32 wanted) {
    Drawability d;
    d.missing = wanted & ~caps_of_graph(g);
    for (u32 bits = d.missing; bits != 0; bits &= bits - 1) {
        const int i = std::countr_zero(bits);
        if (i < static_cast<int>(kCapCount)) d.sentences.emplace_back(kCapText[i].missing);
    }
    return d;
}

std::shared_ptr<const MaterialCapabilityIndex> MaterialCapabilityIndex::build(const IndexInputs& in) {
    const auto start = std::chrono::steady_clock::now();
    auto index = std::make_shared<MaterialCapabilityIndex>();
    if (in.stock == nullptr) return index;
    std::vector<MaterialPass> passes;
    for (const IndexInputs::Base& b : in.bases) {
        passes.assign(1, stock_pass(in, b.key));
        for (const RowMaterial& r : in.materials_on(b.row)) {
            const MaterialPass p = stock_pass(in, r.key);
            if (p != MaterialPass::Other && std::ranges::find(passes, p) == passes.end()) passes.push_back(p);
        }
        for (const MaterialPass p : passes) {
            const Result<MaterialGraph> g = base_graph(in, b.key, p);
            if (!g.has_value()) continue;
            index->entries_.push_back({b.key, p, g.value().summary.base, caps_of_graph(g.value()), b.reach, b.uses, g.value().summary.display_row});
        }
    }
    std::ranges::sort(index->entries_, {}, [](const CapEntry& e) { return std::pair{e.base, static_cast<u8>(e.pass)}; });
    index->build_ms_ = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    return index;
}

const CapEntry* MaterialCapabilityIndex::find(u64 base, MaterialPass pass) const noexcept {
    const std::pair key{base, static_cast<u8>(pass)};
    const auto hit = std::ranges::lower_bound(entries_, key, {}, [](const CapEntry& e) { return std::pair{e.base, static_cast<u8>(e.pass)}; });
    return hit != entries_.end() && hit->base == base && hit->pass == pass ? &*hit : nullptr;
}

std::shared_ptr<const MaterialCapabilityIndex> capability_index(const EditorController& c) {
    const std::string key = capability_index_key(c);
    if (key.empty()) return nullptr;
    IndexSlot& slot = index_slot();
    {
        std::lock_guard lock(slot.mutex);
        if (slot.ready_key == key) return slot.ready;
        if (slot.wanted == key) return nullptr;
        slot.wanted = key;
    }
    std::shared_ptr<const IndexInputs> inputs = capture_index_inputs(c);
    foundation::IdNamerSources names{snapshot_id_names(c.document(), c.session().names()),
                                     game_name_source(c.session().names_shared())};
    ui::app_detach([inputs, key, names = std::move(names)] {
        foundation::ScopedIdNamer scope(names);
        std::shared_ptr<const MaterialCapabilityIndex> built = MaterialCapabilityIndex::build(*inputs);
        IndexSlot& s = index_slot();
        std::lock_guard lock(s.mutex);
        if (s.wanted != key) return;
        s.ready = std::move(built);
        s.ready_key = key;
    });
    return nullptr;
}

}  // namespace echo::ui
