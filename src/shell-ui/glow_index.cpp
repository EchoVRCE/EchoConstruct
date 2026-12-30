// GOALFLASH-SCALE §4.4: the glow index. L1 keeps each material's facts while its key holds (stock key, row, the edit
// and body generations, the stack), L2 is the actor walk, rebuilt per published edit, that points into L1.
#include <ui/controller.hpp>
#include <ui/object_glow.hpp>

#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_law.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/model_rest.hpp>
#include <echo/codecs/shader_param_names.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>

namespace echo::ui {

namespace {

// The first glow_paths.tsv type the actor carries decides; only component types are read, so this stays O(components).
ModelPath path_of(const GlowPathRule& paths, const model::Actor& actor) {
    for (const auto& [system, path] : paths.types) {
        if (std::ranges::any_of(actor.components, [&](const model::ComponentInstance& c) { return static_cast<u64>(c.system) == system; })) return path;
    }
    return ModelPath::None;
}

}  // namespace

struct EditorController::GlowCache {
    struct FactKey {
        u64 material{}, shaderset{};
        u32 element{};
        u64 edit{}, body{}, stack{};
        friend bool operator==(const FactKey&, const FactKey&) = default;
    };
    struct FactKeyHash {
        std::size_t operator()(const FactKey& k) const noexcept {
            u64 h = 0xCBF29CE484222325ull;
            for (const u64 v : {k.material, k.shaderset, u64{k.element}, k.edit, k.body, k.stack}) h = (h ^ v) * 0x100000001B3ull ^ (h >> 29);
            return static_cast<std::size_t>(h);
        }
    };
    std::string                                            level;
    u64                                                    document{~u64{0}};
    u64                                                    revision{};
    bool                                                   built{};
    std::unordered_map<FactKey, GlowFacts, FactKeyHash>    facts;
    GlowIndex                                              index;
};

EditorController::GlowFacts EditorController::compute_glow_facts(u64 material, const codecs::ShadersetRowKey& row) const {
    ++glow_fact_computations_;
    GlowFacts facts;
    const codecs::MaterialFamily* family = codecs::material_family(row.shaderset, row.element);
    const std::optional<codecs::MaterialResource> res = edited_material(material, family);
    if (!res) return facts;
    const NameTable& names = session_.names();
    const codecs::EmissiveRule& rule = emissive_rule();
    const std::vector<codecs::ShaderParam> params =
        codecs::named_shader_params(codecs::material_properties(*res, family), rule, [&](u64 hash) { return names.lookup(hash); });
    const auto tint_of = [](const codecs::ShaderParam& p) { return GlowTint{static_cast<u64>(p.symbol), p.name, p.value, p.count}; };
    for (const codecs::ShaderParam& p : params) {
        if (is_emissive_tint(p)) facts.tints.push_back(tint_of(p));
    }
    const codecs::MaterialEmissionTerms emission = codecs::material_emission_terms(*res);
    facts.emission = emission.total;
    facts.lit = !facts.tints.empty() && codecs::glows_now(rule, emission.total);
    if (perf::mutant("flash_param_default")) {
        const auto p = std::ranges::find(params, std::string_view("emissive_tint"), &codecs::ShaderParam::name);
        if (p != params.end()) facts.flash.push_back(tint_of(*p));
        return facts;
    }
    for (const Symbol64 symbol : codecs::flash_parameters(params, emission, rule)) {
        const auto p = std::ranges::find(params, symbol, &codecs::ShaderParam::symbol);
        if (p == params.end()) continue;
        facts.flash.push_back(tint_of(*p));
        facts.first = facts.first || std::ranges::find(rule.flash_first, p->name) != rule.flash_first.end();
    }
    return facts;
}

const EditorController::GlowIndex& EditorController::glow_index() const {
    if (glow_cache_ == nullptr) glow_cache_ = std::make_shared<GlowCache>();
    GlowCache& cache = *glow_cache_;
    if (!session_.is_open()) {
        cache = GlowCache{};
        return cache.index;
    }
    check_material_cache();
    if (cache.level != material_cache_level_ || cache.document != document_generation()) {
        cache.facts.clear();
        cache.level = material_cache_level_;
        cache.document = document_generation();
        cache.built = false;
    }
    if (cache.built && cache.revision == edit_revision_) return cache.index;
    if (perf::mutant("glow_no_memo")) cache.facts.clear();
    const bool stale_material = perf::mutant("glow_stale_material");

    const model::CommandStack& stack = session_.commands();
    const bool table = has_static_instance_table();
    const codecs::RestModels rest(document());
    const std::vector<model::Actor>& actors = document().actors;
    GlowIndex index;
    index.actors.reserve(actors.size());
    index.of_actor.resize(actors.size());
    index.path.reserve(actors.size());
    const GlowPathRule& paths = glow_paths();
    const bool path_ignored = perf::mutant("path_ignored");
    // Facts this walk uses move node by node out of the old map, so their addresses (held by index.facts) stay put and
    // facts no material draws any more are dropped with it.
    decltype(cache.facts) kept;
    std::unordered_map<u64, u32> slot_of;
    for (std::size_t k = 0; k < actors.size(); ++k) {
        index.actors.push_back(actors[k].id);
        index.position.emplace(actors[k].id, static_cast<u32>(k));
        index.path.push_back(path_ignored ? ModelPath::Model : path_of(paths, actors[k]));
        if (!table) continue;
        std::vector<u32>& drawn = index.of_actor[k];
        for_each_drawn_material(actors[k], rest, [&](u64 material, const std::function<codecs::ShadersetRowKey()>& row) {
            if (material == 0 || material == ~u64{0}) return;
            const auto [slot, fresh] = slot_of.try_emplace(material, static_cast<u32>(index.facts.size()));
            if (fresh) {
                const codecs::ShadersetRowKey r = row();
                const ResourceNameHash name{material};
                const GlowCache::FactKey key{material, r.shaderset, r.element,
                                             stale_material ? 0 : stack.resource_generation({model::ResourceKind::MaterialEdit, name}),
                                             stack.resource_generation({model::ResourceKind::Material, name}), stack.serial()};
                auto found = kept.find(key);
                if (found == kept.end()) {
                    if (const auto old = cache.facts.find(key); old != cache.facts.end()) found = kept.insert(cache.facts.extract(old)).position;
                    else found = kept.emplace(key, compute_glow_facts(material, r)).first;
                }
                index.facts.push_back(&found->second);
                index.material.push_back(material);
            }
            if (std::ranges::find(drawn, slot->second) == drawn.end()) drawn.push_back(slot->second);
        });
    }
    cache.facts.swap(kept);
    cache.index = std::move(index);
    cache.revision = edit_revision_;
    cache.built = true;
    return cache.index;
}

}  // namespace echo::ui
