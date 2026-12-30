#include <echo/quest/budget.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <queue>
#include <set>
#include <unordered_map>

#include <meshoptimizer.h>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {
namespace fs = std::filesystem;
namespace {

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

// An extract file stem names its row as 0x<hex> or as the resolved string itself.
u64 hash_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64                    value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return hash_of(stem);
}

const u64 kModel = hash_of("CGInstancedModelResourceWin10");
const u64 kMeshList = hash_of("CGMeshListResourceWin10");
const u64 kTexture = hash_of("cgtextureresourceWin10");
const u64 kMeshListGpu = hash_of("CGMeshListResourceWin10gpu");
const u64 kModelGpu = hash_of("CGInstancedModelResourceWin10gpu");
const u64 kScene = hash_of("CGSceneResourceWin10");
const u64 kStaticInstances = hash_of("CGStaticInstanceResourceWin10");
const u64 kInstanceModelCr = hash_of("CInstanceModelCRWin10");
const u64 kSoundBank = hash_of("CWWiseSoundBankResourceWin10");
const u64 kProbeSet = hash_of("CGReflectionProbeResourceWin10");

std::vector<Diagnostic> blocking(std::string code, std::string message, std::string subject) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}};
}

std::string hex16(u64 v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<std::vector<u8>> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>(std::istreambuf_iterator<char>(in), {});
}

u32 read_u32(std::span<const u8> b, std::size_t at) {
    u32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

u32 level_dim(u32 dim, u32 level) { return std::max<u32>(1, dim >> std::min<u32>(level, 31)); }

u32 max_dim(const BudgetTexture& t, u32 drop) { return std::max(level_dim(t.width, drop), level_dim(t.height, drop)); }

u64 chain_bytes(const BudgetTexture& t, u32 drop) {
    u64 sum = 0;
    for (std::size_t i = drop; i < t.level_bytes.size(); ++i) sum += t.level_bytes[i];
    return sum;
}

// Leading levels to drop so the larger side is at most `cap`; the last level always stays.
u32 drops_for_cap(const BudgetTexture& t, u32 cap) {
    u32 k = 0;
    while (k + 1 < t.level_bytes.size() && max_dim(t, k) > cap) ++k;
    return k;
}

u32 blocks_across(u32 texels, u32 block) { return (texels + std::max(block, 1u) - 1) / std::max(block, 1u); }

// The levels from `drop` on at footprint `to`: each level's bytes follow its block count, whatever its layers are.
u64 chain_bytes_at(const BudgetTexture& t, Footprint to, u32 drop) {
    if (to == t.footprint) return chain_bytes(t, drop);
    u64 sum = 0;
    for (std::size_t i = drop; i < t.level_bytes.size(); ++i) {
        const u32 w = level_dim(t.width, static_cast<u32>(i)), h = level_dim(t.height, static_cast<u32>(i));
        const u64 now = u64{blocks_across(w, t.footprint.w)} * blocks_across(h, t.footprint.h) * std::max(t.block_bytes, 1u);
        const u64 then = u64{blocks_across(w, to.w)} * blocks_across(h, to.h) * 16;
        sum += t.level_bytes[i] * then / now;
    }
    return sum;
}

struct FitTexture {
    const BudgetTexture* texture{};
    Footprint            footprint{};
    u32                  drop{};
    bool                 owner_drop{};
    bool                 later{};
    u64   bytes() const { return chain_bytes_at(*texture, footprint, drop); }
    float density() const {
        constexpr float kUsualMetres = 4.f;   // one copy of a texture whose size in the map is not known
        const float     full = texture->pixels_per_metre > 0.f ? texture->pixels_per_metre : static_cast<float>(max_dim(*texture, 0)) / kUsualMetres;
        return std::ldexp(full, -static_cast<int>(drop));
    }
    // A glow, sign or window shows a loss sooner than a wall.
    float shown_density() const { return texture->use == TextureUse::Material ? density() / 2 : density(); }
    bool  reducible() const { return !texture->user_sized && !texture->shipped && texture->role != TextureRole::Hdr; }
};

u64 texture_total(std::span<const FitTexture> textures) {
    u64 sum = 0;
    for (const FitTexture& t : textures) sum += t.bytes();
    return sum;
}

void shrink_textures(std::span<FitTexture> textures, u64& total, u64 target) {
    const auto softer = [](const FitTexture* a, const FitTexture* b) {   // `a` would show the loss more
        return a->shown_density() != b->shown_density() ? a->shown_density() < b->shown_density() : a->texture->key > b->texture->key;
    };
    const auto saving = [](const FitTexture& t, Footprint to) {
        const u64 now = t.bytes(), then = chain_bytes_at(*t.texture, to, t.drop);
        return now - std::min(now, then);
    };
    const auto recompress = [&](FitTexture& t, Footprint to, u64 worth = 1) {
        const u64 saved = saving(t, to);
        if (saved < worth) return;
        t.footprint = to;
        total -= saved;
    };
    std::map<TextureUse, std::vector<FitTexture*>> by_use;
    for (FitTexture& t : textures)
        if (t.reducible()) by_use[t.texture->use].push_back(&t);
    for (auto& [use, order] : by_use) std::ranges::sort(order, [&](const FitTexture* a, const FitTexture* b) { return softer(b, a); });
    struct Pass {
        TextureUse use;
        u64        worth;   // the least a step must free
    };
    constexpr u64 kLarge = 1u << 20;
    // The few large pictures first: dozens of small ones free no more than one of them.
    for (const auto& [use, worth] : {Pass{TextureUse::Surface, kLarge}, Pass{TextureUse::Material, kLarge}, Pass{TextureUse::Surface, 1}, Pass{TextureUse::Material, 1},
                                     Pass{TextureUse::Elsewhere, 1}})
        for (const Footprint to : {Footprint{4, 4}, Footprint{6, 6}, Footprint{8, 8}})
            for (FitTexture* t : by_use[use]) {
                if (total <= target) return;
                if (t->footprint.w < to.w && to.w <= t->texture->sparsest.w) recompress(*t, to, worth);
            }
    const auto halve = [&](std::vector<FitTexture*> candidates, u32 floor) {
        std::priority_queue<FitTexture*, std::vector<FitTexture*>, decltype(softer)> sharpest(softer, std::move(candidates));
        while (total > target && !sharpest.empty()) {
            FitTexture* t = sharpest.top();
            sharpest.pop();
            if (t->drop + 1 >= t->texture->level_bytes.size() || max_dim(*t->texture, t->drop + 1) < floor) continue;
            const u64 now = t->bytes();
            ++t->drop;
            total -= now - t->bytes();
            sharpest.push(t);
        }
    };
    std::vector<FitTexture*> shrinks = by_use[TextureUse::Surface];
    shrinks.insert(shrinks.end(), by_use[TextureUse::Material].begin(), by_use[TextureUse::Material].end());
    std::vector<FitTexture*> all = shrinks;
    all.insert(all.end(), by_use[TextureUse::Elsewhere].begin(), by_use[TextureUse::Elsewhere].end());
    halve(all, 2048);
    for (FitTexture* t : all) {   // no smaller level to fall back on; 8x8 saves as much and keeps the pixels
        if (total <= target) return;
        if (t->texture->level_bytes.size() == 1 && !t->footprint.raw() && max_dim(*t->texture, 0) >= 2048) recompress(*t, Footprint{8, 8});
    }
    halve(shrinks, 1024);   // a small screen or line of text is unreadable
    halve(shrinks, kTextureFitFloor);
}

// The order plan_budget documents. `total` is the textures' sum on entry and on return.
void fit_textures(std::span<FitTexture> textures, u64& total, u64 target) {
    const std::vector<FitTexture> before(textures.begin(), textures.end());
    shrink_textures(textures, total, target);
    if (total >= target) return;
    // One large picture can free more than all the small ones before it, which then lost their quality for nothing.
    std::vector<std::pair<u64, std::size_t>> saved;
    for (std::size_t i = 0; i < textures.size(); ++i)
        if (const u64 was = before[i].bytes(), now = textures[i].bytes(); now < was) saved.emplace_back(was - now, i);
    std::ranges::sort(saved);
    for (const auto& [bytes, i] : saved) {
        if (total + bytes > target) return;
        textures[i] = before[i];
        total += bytes;
    }
}

struct MeshLadder {
    std::vector<MeshStep> steps;
    u64                   triangles{};
};

MeshLadder run_mesh_ladder(std::span<const BudgetMesh* const> meshes, u64 triangles, const QuestBudget& budget) {
    MeshLadder       out;
    std::vector<u64>                    current(meshes.size());
    std::unordered_map<std::size_t, std::size_t> step_of;
    for (std::size_t j = 0; j < meshes.size(); ++j) current[j] = meshes[j]->triangles;
    for (const float ratio : kMeshLodRatios) {
        for (std::size_t j = 0; j < meshes.size() && triangles > budget.triangles; ++j) {
            const BudgetMesh& m = *meshes[j];
            if (m.lod_bias) continue;
            const u64 target = static_cast<u64>(std::floor(static_cast<double>(m.triangles) * ratio));
            if (target >= current[j]) continue;
            triangles -= current[j] - target;
            current[j] = target;
            const auto [it, added] = step_of.emplace(j, out.steps.size());
            if (added) out.steps.push_back(MeshStep{m.key, m.name, ratio, m.triangles, target});
            out.steps[it->second].ratio = ratio;
            out.steps[it->second].to_triangles = target;
        }
    }
    out.triangles = triangles;
    return out;
}

std::string kb(u64 bytes) { return std::to_string((bytes + 1023) / 1024) + " KB"; }
std::string mb(u64 bytes) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buf;
}
std::string ratio_text(float r) { return r == 0.5f ? "0.5" : r == 0.25f ? "0.25" : std::to_string(r); }

std::string memory_text(u64 bytes) { return mb(bytes) + " of textures and models"; }

std::string budget_text(const QuestBudget& b) {
    return "the heaviest stock Quest level, " + stock_level_text(b.texture_level) + ", brings " + memory_text(b.memory_limit());
}

// The stock level that set a column's maximum (the first by name on a tie).
std::string level_of(const QuestBudget& b, u64 LevelLoad::* column) {
    const LevelLoad* best = nullptr;
    for (const LevelLoad& l : b.levels)
        if (best == nullptr || l.*column > best->*column) best = &l;
    return best != nullptr && best->*column != 0 ? stock_level_text(best->level) : "a stock Quest level";
}

// The columns no step reduces: each over a measured reference (non-zero) is one QS.BUDGET.HEAVY naming the column.
struct FixedColumn {
    u64 BudgetPlan::* project;
    u64 QuestBudget::* reference;
    u64 LevelLoad::*   level;
    const char*        unit;
    const char*        helps;
};
constexpr FixedColumn kFixedColumns[] = {
    {&BudgetPlan::live_lights, &QuestBudget::live_lights, &LevelLoad::live_lights, "runtime lights", "Finished only on the lights that need not shine live"},
    {&BudgetPlan::audio_bytes, &QuestBudget::audio_bytes, &LevelLoad::audio_bytes, "of sound banks", "shorter or fewer project sounds"},
};

std::string column_amount(const FixedColumn& c, u64 value) {
    return (c.project == &BudgetPlan::audio_bytes ? mb(value) : std::to_string(value)) + " " + c.unit;
}

std::string joined(std::span<const std::string> names) {
    std::string out;
    for (const std::string& n : names) out += (out.empty() ? "" : ", ") + n;
    return out;
}

std::string encoding_text(u32 dim, Footprint fp, u64 bytes) {
    return std::to_string(dim) + " px, " + (fp.raw() ? std::string("uncompressed") : "ASTC " + footprint_name(fp)) + " (" + kb(bytes) + ")";
}

}  // namespace

std::vector<CostItem> heaviest_items(std::vector<CostItem> items) {
    const auto heavier = [](const CostItem& a, const CostItem& b) { return a.amount != b.amount ? a.amount > b.amount : a.name < b.name; };
    const std::size_t kept = std::min(items.size(), kHeaviestItems);
    std::partial_sort(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(kept), items.end(), heavier);
    items.resize(kept);
    return items;
}

std::string stock_level_text(std::string_view level) {
    constexpr std::string_view kSuffix = "_lowspec";
    if (level.ends_with(kSuffix)) level.remove_suffix(kSuffix.size());
    return std::string(level);
}

void add_later_levels(BudgetInput& in, std::span<const LevelDemand> later, const ShippedTextures* shipped) {
    std::map<AssetKey, BudgetTexture*> held;
    for (BudgetTexture& t : in.textures) held.emplace(t.key, &t);
    std::map<AssetKey, BudgetTexture> added;
    for (const LevelDemand& level : later) {
        in.later_fixed_bytes += level.probe_bytes + level.mesh_bytes;
        for (const BudgetTexture& t : level.textures) {
            const auto     here = held.find(t.key);
            BudgetTexture* known = here != held.end() ? here->second : nullptr;
            if (known == nullptr) {
                if (shipped != nullptr && shipped->contains(t.key)) continue;
                const auto [at, first] = added.try_emplace(t.key, t);
                if (first) continue;
                known = &at->second;
            }
            known->use = std::max(known->use, t.use);
            if (t.pixels_per_metre > 0.f)
                known->pixels_per_metre = known->pixels_per_metre > 0.f ? std::min(known->pixels_per_metre, t.pixels_per_metre) : t.pixels_per_metre;
        }
    }
    for (auto& [key, t] : added) in.later.push_back(std::move(t));
}

BudgetPlan plan_map_memory(std::span<const LevelDemand> levels, const LevelDemand& added, const QuestBudget& budget, const BudgetOptions& options) {
    BudgetInput in;
    in.textures = added.textures;
    in.probe_bytes = added.probe_bytes;
    in.mesh_bytes = added.mesh_bytes;
    add_later_levels(in, levels, nullptr);
    return plan_budget(in, budget, options);
}

QuestMapWeight map_weight(std::span<const BudgetPlan* const> levels, const QuestBudget& budget) {
    QuestMapWeight out;
    out.memory_limit = budget.memory_limit();
    out.limit_level = stock_level_text(budget.texture_level);
    out.stock_triangles = budget.triangles;
    out.stock_mesh_parts = budget.draws;
    out.stock_objects = budget.instances;
    for (const BudgetPlan* level : levels) {
        out.mesh_memory += level->mesh_bytes;
        out.triangles += level->triangles;
        out.mesh_parts += level->draws;
        out.objects += level->instances;
    }
    if (levels.empty()) return out;
    out.memory = levels.back()->memory();
    out.keeps_full_size = levels.back()->mode == BudgetMode::Report;
    out.heaviest_textures = levels.back()->largest;
    return out;
}

BudgetPlan plan_budget(const BudgetInput& in, const QuestBudget& budget, const BudgetOptions& options) {
    std::vector<const BudgetTexture*> textures;
    for (const BudgetTexture& t : in.textures) textures.push_back(&t);
    std::ranges::sort(textures, [](const BudgetTexture* a, const BudgetTexture* b) { return a->key < b->key; });
    std::vector<const BudgetMesh*> meshes;
    for (const BudgetMesh& m : in.meshes) meshes.push_back(&m);
    std::ranges::sort(meshes, [](const BudgetMesh* a, const BudgetMesh* b) {
        return a->triangles != b->triangles ? a->triangles > b->triangles : a->key < b->key;
    });

    BudgetPlan plan;
    plan.mode = options.mode;
    plan.instances = in.instances;
    plan.draws = in.draws;
    plan.live_lights = in.live_lights;
    plan.audio_bytes = in.audio_bytes;
    plan.probe_bytes = in.probe_bytes;
    plan.mesh_bytes = in.mesh_bytes;
    plan.family_bytes = in.family_bytes;
    plan.more_levels = !in.later.empty() || in.later_fixed_bytes != 0;
    plan.texture_count = static_cast<u32>(textures.size());
    constexpr u64 kEstimateSlack = u64{2} << 20;   // a later level can come out slightly larger than measured ahead
    const u64     memory = budget.memory_limit(), taken = in.probe_bytes + in.mesh_bytes + in.family_bytes + in.later_fixed_bytes + (plan.more_levels ? kEstimateSlack : 0);
    const u64     texture_target = memory > taken ? memory - taken : 0;
    for (const BudgetMesh* m : meshes) plan.triangles_before += m->triangles;

    std::vector<FitTexture> applied;
    for (const BudgetTexture* t : textures) {
        plan.texture_bytes_before += chain_bytes(*t, 0);
        FitTexture& f = applied.emplace_back(FitTexture{t, t->footprint});
        if (t->shipped) {
            f.footprint = t->shipped->recompressed.value_or(t->footprint);
            f.drop = drops_for_cap(*t, t->shipped->dim);
        } else if (options.texture_max_dim && !t->user_sized) {
            f.drop = drops_for_cap(*t, *options.texture_max_dim);
            f.owner_drop = f.drop != 0;
        }
    }
    std::vector<const BudgetTexture*> later;
    for (const BudgetTexture& t : in.later) later.push_back(&t);
    std::ranges::sort(later, {}, [](const BudgetTexture* t) { return t->key; });
    const std::size_t own = applied.size();
    for (const BudgetTexture* t : later) applied.push_back(FitTexture{.texture = t, .footprint = t->footprint, .later = true});
    std::vector<FitTexture> fitted = applied;
    u64                     fitted_bytes = texture_total(fitted);
    fit_textures(fitted, fitted_bytes, texture_target);
    if (options.mode == BudgetMode::Fit) {
        for (std::size_t i = 0; i < fitted.size(); ++i) fitted[i].owner_drop &= fitted[i].drop == applied[i].drop;
        applied = std::move(fitted);
    }
    plan.later_bytes = in.later_fixed_bytes + texture_total(std::span(applied).subspan(own));
    applied.resize(own);
    for (const FitTexture& f : applied) {
        const BudgetTexture& t = *f.texture;
        const u64            bytes = f.bytes();
        plan.texture_bytes += bytes;
        if (f.drop == 0 && f.footprint == t.footprint) continue;
        plan.textures.push_back(TextureStep{t.key, t.name, max_dim(t, 0), max_dim(t, f.drop), chain_bytes(t, 0), bytes,
                                            f.owner_drop && f.footprint == t.footprint, t.shipped.has_value(), t.footprint, f.footprint});
    }
    std::ranges::stable_sort(applied, [](const FitTexture& a, const FitTexture& b) { return a.bytes() > b.bytes(); });
    for (std::size_t i = 0; i < applied.size() && i < 3; ++i) plan.largest.push_back(applied[i].texture->name);

    MeshLadder meshes_fit = run_mesh_ladder(meshes, plan.triangles_before, budget);
    if (options.mode == BudgetMode::Fit) {
        plan.meshes = std::move(meshes_fit.steps);
        plan.triangles = meshes_fit.triangles;
    } else {
        plan.triangles = plan.triangles_before;
        plan.suggested_meshes = std::move(meshes_fit.steps);
    }
    plan.suggested_texture_bytes = fitted_bytes;   // the levels still to come included
    plan.suggested_triangles = meshes_fit.triangles;
    return plan;
}

Status report_budget(const BudgetPlan& plan, const QuestBudget& budget, std::string_view level, ConversionReport& report) {
    Status     out;
    const auto add = [&](ConversionEntry e) {
        e.severity = find_rule_code(e.rule)->severity;
        e.step = find_rule_code(e.rule)->step;
        for (const Diagnostic& d : report.add(std::move(e)).diagnostics()) out.add(d);
    };
    const std::string budget_line = budget_text(budget);

    std::size_t fitted = 0, halved = 0;
    for (const TextureStep& s : plan.textures) {
        ConversionEntry e;
        e.rule = "QS.BUDGET.TEXTURE_CAP";
        e.family = "F7";
        e.subject = s.name;
        e.type = s.key.first;
        e.name = s.key.second;
        e.original = encoding_text(s.from_dim, s.from_footprint, s.from_bytes);
        e.replacement = encoding_text(s.to_dim, s.to_footprint, s.to_bytes);
        e.reason = s.user_cap ? "your Quest texture cap" : s.family ? "as in this map's other levels" : "to fit the headset's memory";
        add(std::move(e));
        if (s.user_cap) continue;
        ++fitted;
        halved += s.to_dim < s.from_dim;
    }
    if (fitted != 0) {
        ConversionEntry e;
        e.rule = "QS.BUDGET.FITTED";
        e.family = "F16";
        e.subject = std::string(level);
        e.original = std::to_string(fitted) + " of " + std::to_string(plan.texture_count) + " textures";
        e.replacement = mb(plan.texture_bytes_before) + " down to " + mb(plan.texture_bytes);
        e.reason = std::to_string(fitted - halved) + " only compressed more, " + std::to_string(halved) + " at a smaller size; " + budget_line;
        add(std::move(e));
    }
    for (const MeshStep& s : plan.meshes) {
        ConversionEntry e;
        e.rule = "QS.BUDGET.MESH_LOD";
        e.family = "F16";
        e.subject = s.name;
        e.type = s.key.first;
        e.name = s.key.second;
        e.original = std::to_string(s.from_triangles) + " triangles";
        e.replacement = std::to_string(s.to_triangles) + " triangles (meshopt_simplify " + ratio_text(s.ratio) + ")";
        e.reason = budget_line;
        add(std::move(e));
    }

    const bool over_tex = plan.over_memory(budget) && !plan.more_levels;
    const auto add_fixed_columns = [&] {
        for (const FixedColumn& c : kFixedColumns) {
            const u64 reference = budget.*c.reference;
            if (reference == 0 || plan.*c.project <= reference) continue;
            ConversionEntry e;
            e.rule = "QS.BUDGET.HEAVY";
            e.family = "F16";
            e.subject = std::string(level);
            e.original = column_amount(c, plan.*c.project);
            e.replacement = c.helps;
            e.reason = "at most " + column_amount(c, reference) + ", in " + level_of(budget, c.level);
            add(std::move(e));
        }
    };
    if (plan.mode == BudgetMode::Fit) {
        if (over_tex) {
            ConversionEntry e;
            e.rule = "QS.BUDGET.OVER";
            e.family = "F16";
            e.subject = std::string(level);
            e.original = memory_text(plan.memory()) + ", " + mb(plan.memory() - budget.memory_limit()) + " over the limit,";
            e.replacement = "the heaviest textures (" + joined(plan.largest) + ")";
            e.reason = budget_line;
            add(std::move(e));
        }
        add_fixed_columns();
        return out;
    }
    if (over_tex) {
        ConversionEntry e;
        e.rule = "QS.BUDGET.SUGGEST";
        e.family = "F16";
        e.subject = std::string(level);
        e.original = memory_text(plan.memory());
        e.replacement = "switching off Keep full size textures";
        if (plan.memory() - plan.texture_bytes + plan.suggested_texture_bytes > budget.memory_limit())
            e.replacement += ", then smaller versions of the heaviest textures (" + joined(plan.largest) + ")";
        e.reason = budget_line;
        add(std::move(e));
    }
    add_fixed_columns();
    return out;
}

namespace {

// The texture header fields shared by both platforms (codecs::TextureResource): the per-level byte table at
// +128, the full surface at +196/+200 and the whole chain's level count at +204.
constexpr std::size_t kLevelTable = 128, kFullWidth = 196, kFullHeight = 200, kTotalMips = 204, kArraySize = 208;
constexpr std::size_t kResWidth = 232, kResHeight = 236, kResMips = 240, kPayloadSize = 244, kHeaderMin = 248;
constexpr u32         kNoLevel = 0xFFFFFFFFu;

bool read_surface(std::span<const u8> header, u32& w, u32& h, u32& mips) {
    if (header.size() < kHeaderMin) return false;
    w = read_u32(header, kFullWidth);
    h = read_u32(header, kFullHeight);
    mips = read_u32(header, kTotalMips);
    return w != 0 && h != 0 && mips != 0 && mips <= 16;
}

}  // namespace

std::optional<BudgetTexture> budget_texture_from_header(std::span<const u8> header) {
    BudgetTexture t;
    u32           mips = 0;
    if (!read_surface(header, t.width, t.height, mips)) return std::nullopt;
    if (read_u32(header, kLevelTable) == kNoLevel) {
        // The GPU-stream form (3,859 of 12,275 PC files and 1,841 of 6,478 Quest files): no level table.
        t.width = read_u32(header, kResWidth);
        t.height = read_u32(header, kResHeight);
        const u32 levels = read_u32(header, kResMips);
        const u64 payload = read_u32(header, kPayloadSize);
        if (t.width == 0 || t.height == 0 || levels == 0 || levels > 16 || payload == 0) return std::nullopt;
        u64 texels = 0;
        for (u32 i = 0; i < levels; ++i) texels += static_cast<u64>(level_dim(t.width, i)) * level_dim(t.height, i);
        u64 assigned = 0;
        for (u32 i = 0; i < levels; ++i) {
            const u64 share = i + 1 == levels ? payload - assigned : payload * level_dim(t.width, i) * level_dim(t.height, i) / texels;
            t.level_bytes.push_back(share);
            assigned += share;
        }
        return t;
    }
    for (u32 i = 0; i < mips; ++i) {
        const u32 bytes = read_u32(header, kLevelTable + 4 * i);
        if (bytes == kNoLevel || bytes == 0) return std::nullopt;
        t.level_bytes.push_back(bytes);
    }
    std::ranges::reverse(t.level_bytes);   // the header lists the smallest level first
    return t;
}

std::optional<BudgetTexture> budget_texture_from_pc_header_astc4x4(std::span<const u8> header) {
    BudgetTexture t;
    u32           mips = 0;
    if (!read_surface(header, t.width, t.height, mips)) return std::nullopt;
    for (u32 i = 0; i < mips; ++i) {
        const u64 bw = (level_dim(t.width, i) + 3) / 4, bh = (level_dim(t.height, i) + 3) / 4;
        t.level_bytes.push_back(bw * bh * 16 * std::max(1u, read_u32(header, kArraySize)));
    }
    return t;
}

Result<BudgetInput> measure_level_input(const AssetGraph& graph, std::span<const AssetKey> list_entries, platform::Platform platform,
                                        LevelLoad* load, const std::set<AssetKey>* held_elsewhere) {
    std::set<AssetKey> keys;
    for (const AssetKey& entry : list_entries) {
        if (!AssetGraph::walks(entry.first) || !graph.contains(entry)) continue;
        for (const AssetKey& k : graph.closure(entry))
            if (held_elsewhere == nullptr || !held_elsewhere->contains(k)) keys.insert(k);
    }
    std::optional<u64> mesh_list_gpu = kMeshListGpu;
    std::optional<u64> model_gpu = kModelGpu;
    if (platform != platform::Platform::Win10) {
        mesh_list_gpu = platform::retype_sidecar(kMeshListGpu, platform);
        model_gpu = platform::retype_sidecar(kModelGpu, platform);
    }

    BudgetInput in;
    LevelLoad   counted;
    for (const AssetKey& k : keys) {
        if (k.first != kTexture && k.first != kModel && k.first != kMeshList) continue;
        const std::optional<std::vector<u8>> header = graph.read(k);
        if (!header) {
            ++counted.undecoded;
            counted.undecoded_meshes += k.first != kTexture;
            continue;
        }
        if (k.first == kTexture) {
            std::optional<BudgetTexture> t = platform == platform::Platform::Win10 ? budget_texture_from_pc_header_astc4x4(*header)
                                                                                   : budget_texture_from_header(*header);
            if (!t) {
                ++counted.undecoded;
                continue;
            }
            t->key = k;
            t->name = hex16(k.second);
            counted.texture_bytes += chain_bytes(*t, 0);
            ++counted.textures;
            in.textures.push_back(std::move(*t));
            continue;
        }
        u64         triangles = 0, draws = 0;
        std::string error;
        if (k.first == kModel) {
            codecs::MeshResourceReader reader;
            if (!reader.decode_header(*header, error)) {
                ++counted.undecoded;
                ++counted.undecoded_meshes;
                continue;
            }
            const codecs::MeshResource& res = reader.resource();
            for (const std::uint32_t row : res.rows_for_distance(0.0f)) {
                const codecs::MeshRow& r = res.meshes[row];
                for (u32 d = r.draw_first; d < r.draw_first + r.draw_count && d < res.draws.size(); ++d) {
                    triangles += res.draws[d].index_count / 3;
                    ++draws;
                }
            }
        } else {
            const std::optional<std::vector<u8>> gpu = mesh_list_gpu ? graph.read_sidecar(k, *mesh_list_gpu) : std::nullopt;
            codecs::MeshListReader reader;
            if (!gpu || !reader.decode(*header, *gpu, error)) {
                ++counted.undecoded;
                ++counted.undecoded_meshes;
                continue;
            }
            for (const codecs::MeshListDraw& d : reader.resource().draws) triangles += d.index_count / 3;
            draws += reader.resource().draws.size();
        }
        counted.triangles += triangles;
        counted.draws += draws;
        in.draws += draws;
        ++counted.meshes;
        in.meshes.push_back(BudgetMesh{k, hex16(k.second), triangles, std::nullopt});
        const std::optional<u64> gpu_type = k.first == kMeshList ? mesh_list_gpu : model_gpu;
        if (const std::optional<std::vector<u8>> gpu = gpu_type ? graph.read_sidecar(k, *gpu_type) : std::nullopt) counted.mesh_bytes += gpu->size();
    }
    in.mesh_bytes = counted.mesh_bytes;
    if (load) {
        counted.level = load->level;
        *load = counted;
    }
    return in;
}

namespace {

u64 runtime_lights_of(std::span<const u8> scene_bytes) {
    Result<codecs::SceneResource> scene = codecs::decode_scene_resource(scene_bytes);
    if (!scene.has_value()) return 0;
    return static_cast<u64>(
        std::ranges::count_if(scene.value().lights, [](const codecs::SceneLight& l) { return (l.usage & model::kLightUsageRuntime) != 0; }));
}

std::atomic<bool> g_rows_miss_models{false};

}  // namespace

std::atomic<bool>& budget_rows_miss_models_for_tests() noexcept { return g_rows_miss_models; }

void count_budget_rows(BudgetInput& in, std::span<const BudgetRow> unit_rows) {
    const bool miss_models = g_rows_miss_models.load(std::memory_order_relaxed);
    for (const BudgetRow& row : unit_rows) {
        std::string error;
        if (row.type == kModel && !miss_models) {
            codecs::MeshResourceReader reader;
            if (!reader.decode_header(*row.bytes, error)) continue;
            const codecs::MeshResource& res = reader.resource();
            for (const std::uint32_t r : res.rows_for_distance(0.0f)) {
                const codecs::MeshRow& m = res.meshes[r];
                in.draws += std::min<u64>(m.draw_count, m.draw_first < res.draws.size() ? res.draws.size() - m.draw_first : 0);
            }
        } else if (row.type == kMeshList) {
            const auto gpu = std::ranges::find_if(unit_rows, [](const BudgetRow& r) { return r.type == kMeshListGpu; });
            codecs::MeshListReader reader;
            if (gpu != unit_rows.end() && reader.decode(*row.bytes, *gpu->bytes, error)) in.draws += reader.resource().draws.size();
        } else if (row.type == kScene) {
            in.live_lights += runtime_lights_of(*row.bytes);
        } else if (row.type == kSoundBank) {
            in.audio_bytes += row.bytes->size();
        } else if (row.type == kModelGpu || row.type == kMeshListGpu) {
            in.mesh_bytes += row.bytes->size();
        }
    }
}

namespace {

// A stock row by Win10 type and name: its bytes, or only its size. The asset graph indexes the walked types only.
struct StockRows {
    std::function<std::optional<std::vector<u8>>(u64 win10_type, u64 name)> read;
    std::function<std::optional<u64>(u64 win10_type, u64 name)>              size;
};

// The columns outside the graph: placed instances (static instance rows plus instance-model component rows),
// runtime lights (scene light rows whose usage has the runtime bit), sound bank bytes, probe set sidecar bytes.
// A row that does not read or decode counts zero.
void measure_level_rows(const StockRows& rows, std::span<const AssetKey> list_entries, LevelLoad& load) {
    const codecs::CrEmitter* instance_model = codecs::cr_emitter_for_type(ResourceTypeHash{kInstanceModelCr});
    std::set<AssetKey>       seen;
    for (const AssetKey& k : list_entries) {
        if (!seen.insert(k).second) continue;
        if (k.first == kSoundBank) {
            if (const std::optional<u64> n = rows.size(k.first, k.second)) load.audio_bytes += *n;
            continue;
        }
        if (k.first != kScene && k.first != kStaticInstances && k.first != kProbeSet && k.first != kInstanceModelCr) continue;
        const std::optional<std::vector<u8>> bytes = rows.read(k.first, k.second);
        if (!bytes) continue;
        if (k.first == kScene) {
            load.live_lights += runtime_lights_of(*bytes);
        } else if (k.first == kStaticInstances) {
            if (Result<codecs::StaticInstanceResource> s = codecs::decode_static_instance_resource(*bytes); s.has_value())
                load.instances += s.value().instances.size();
        } else if (k.first == kProbeSet) {
            if (Result<codecs::ReflectionProbeResource> p = codecs::decode_probe_resource(*bytes); p.has_value()) load.probe_bytes += p.value().gpumemsize;
        } else if (instance_model != nullptr) {
            if (Result<codecs::CrTable> t = codecs::decode_cr_table(*instance_model, *bytes); t.has_value()) load.instances += t.value().records.size();
        }
    }
}

Result<std::vector<AssetKey>> load_list_keys(std::span<const u8> bytes, platform::Platform platform, const std::string& subject) {
    const std::optional<std::vector<std::pair<u64, u64>>> entries = dist::load_list_entries(bytes);
    if (!entries) return blocking("QUEST.CORPUS.MISSING", "the load list does not parse", subject);
    std::unordered_map<u64, u64> win10_of;
    if (platform != platform::Platform::Win10)
        for (const platform::TypeSwap& s : platform::type_swaps()) win10_of.emplace(s.android, s.win10);
    std::vector<AssetKey> out;
    for (const auto& [type, name] : *entries) {
        if (platform == platform::Platform::Win10) {
            out.emplace_back(type, name);
        } else if (const auto it = win10_of.find(type); it != win10_of.end()) {
            out.emplace_back(it->second, name);
        }
    }
    return out;
}

// `lists`: every _lowspec load list by level name, so the walk order never matters.
Result<QuestBudget> budget_from_lists(const AssetGraph& graph, const StockRows& rows, const std::map<std::string, std::vector<u8>>& lists) {
    QuestBudget budget;
    if (const auto parent = lists.find(std::string(kParentLevel)); parent != lists.end()) {
        Result<std::vector<AssetKey>> entries = load_list_keys(parent->second, platform::Platform::Android, parent->first);
        if (!entries.has_value()) return std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end());
        budget.parent_assets.insert(entries.value().begin(), entries.value().end());
    }
    for (const auto& [name, bytes] : lists) {
        Result<std::vector<AssetKey>> entries = load_list_keys(bytes, platform::Platform::Android, name);
        if (!entries.has_value()) return std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end());
        LevelLoad load;
        load.level = name;
        Result<BudgetInput> in = measure_level_input(graph, entries.value(), platform::Platform::Android, &load);
        if (!in.has_value()) return std::vector<Diagnostic>(in.diagnostics().begin(), in.diagnostics().end());
        measure_level_rows(rows, entries.value(), load);
        if (!budget.parent_assets.empty()) {
            LevelLoad           alone;
            Result<BudgetInput> added = measure_level_input(graph, entries.value(), platform::Platform::Android, &alone, &budget.parent_assets);
            if (!added.has_value()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
            load.texture_bytes = alone.texture_bytes;
            load.mesh_bytes = alone.mesh_bytes;
        }
        if (load.memory() > budget.memory_limit()) {
            budget.mesh_bytes = load.mesh_bytes;
            budget.texture_bytes = load.texture_bytes;
            budget.probe_bytes = load.probe_bytes;
            budget.texture_level = name;
        }
        if (load.triangles > budget.triangles) {
            budget.triangles = load.triangles;
            budget.triangle_level = name;
        }
        budget.draws = std::max(budget.draws, load.draws);
        budget.instances = std::max(budget.instances, load.instances);
        budget.live_lights = std::max(budget.live_lights, load.live_lights);
        budget.audio_bytes = std::max(budget.audio_bytes, load.audio_bytes);
        budget.levels.push_back(std::move(load));
    }
    return budget;
}

}  // namespace

Result<std::vector<AssetKey>> read_load_list(const fs::path& list_file, platform::Platform platform) {
    const std::optional<std::vector<u8>> bytes = read_file(list_file);
    if (!bytes) return blocking("QUEST.CORPUS.MISSING", "the load list cannot be read", path_utf8(list_file));
    return load_list_keys(*bytes, platform, path_utf8(list_file));
}

Result<QuestBudget> derive_quest_budget(std::shared_ptr<const RowSource> quest, const NameOf& level_names) {
    const u64 list_type = static_cast<u64>(rad_hash("carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Android))));
    std::map<std::string, std::vector<u8>> lists;
    for (u64 name : quest->names_of(list_type)) {
        const std::string level = level_names(name);
        if (!level.ends_with("_lowspec")) continue;
        Result<std::vector<u8>> bytes = quest->read(list_type, name);
        if (!bytes.ok()) return std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end());
        lists.emplace(level, std::move(bytes.value()));
    }
    if (lists.empty()) return blocking("QUEST.CORPUS.MISSING", "the Quest data has no _lowspec load list", "");
    StockRows rows;
    rows.read = [quest](u64 win10_type, u64 name) -> std::optional<std::vector<u8>> {
        const std::optional<u64> type = platform::retype(win10_type, platform::Platform::Android);
        if (!type || !quest->has(*type, name)) return std::nullopt;
        Result<std::vector<u8>> bytes = quest->read(*type, name);
        if (!bytes.ok()) return std::nullopt;
        return std::move(bytes.value());
    };
    rows.size = [read = rows.read](u64 win10_type, u64 name) -> std::optional<u64> {
        const std::optional<std::vector<u8>> bytes = read(win10_type, name);
        return bytes ? std::optional<u64>(bytes->size()) : std::nullopt;
    };
    Result<std::unique_ptr<AssetGraph>> graph = AssetGraph::load(std::move(quest));
    if (!graph.has_value()) return std::vector<Diagnostic>(graph.diagnostics().begin(), graph.diagnostics().end());
    return budget_from_lists(*graph.value(), rows, lists);
}

Result<QuestBudget> derive_quest_budget(const fs::path& quest_extract) {
    const std::string list_folder = "carchiveresource" + std::string(platform::platform_suffix(platform::Platform::Android));
    std::map<std::string, std::vector<u8>> lists;
    std::error_code                        ec;
    for (const fs::directory_entry& manifest : fs::directory_iterator(quest_extract, ec)) {
        for (const fs::directory_entry& file : fs::directory_iterator(manifest.path() / list_folder, ec)) {
            const std::string stem = path_utf8(file.path().stem());
            if (!file.is_regular_file(ec) || !stem.ends_with("_lowspec")) continue;
            std::optional<std::vector<u8>> bytes = read_file(file.path());
            if (!bytes) return blocking("QUEST.CORPUS.MISSING", "the load list cannot be read", path_utf8(file.path()));
            lists.emplace(stem, std::move(*bytes));
        }
    }
    if (lists.empty()) return blocking("QUEST.CORPUS.MISSING", "the Quest extract has no _lowspec load list", path_utf8(quest_extract));
    // The row files of the types measure_level_rows reads, by Win10 type and name. A row is <type folder>/<name>.bin with
    // the name as 0x<hex> or as the resolved string: the extract writes named rows (a level's own scene, static
    // instances and probe set) under the level's name.
    std::unordered_map<u64, u64> win10_of_folder;
    for (const u64 win10 : {kScene, kStaticInstances, kProbeSet, kInstanceModelCr, kSoundBank})
        if (const std::optional<u64> android = platform::retype(win10, platform::Platform::Android)) win10_of_folder.emplace(*android, win10);
    std::map<AssetKey, fs::path> files;
    for (const fs::directory_entry& manifest : fs::directory_iterator(quest_extract, ec)) {
        for (const fs::directory_entry& folder : fs::directory_iterator(manifest.path(), ec)) {
            const auto type = win10_of_folder.find(hash_of_stem(path_utf8(folder.path().filename())));
            if (type == win10_of_folder.end() || !folder.is_directory(ec)) continue;
            for (const fs::directory_entry& file : fs::directory_iterator(folder.path(), ec))
                if (file.path().extension() == ".bin") files.try_emplace({type->second, hash_of_stem(path_utf8(file.path().stem()))}, file.path());
        }
    }
    const auto row_file = [files = std::move(files)](u64 win10_type, u64 name) -> std::optional<fs::path> {
        const auto it = files.find({win10_type, name});
        return it == files.end() ? std::nullopt : std::optional<fs::path>(it->second);
    };
    StockRows rows;
    rows.read = [row_file](u64 win10_type, u64 name) -> std::optional<std::vector<u8>> {
        const std::optional<fs::path> file = row_file(win10_type, name);
        return file ? read_file(*file) : std::nullopt;
    };
    rows.size = [row_file](u64 win10_type, u64 name) -> std::optional<u64> {
        const std::optional<fs::path> file = row_file(win10_type, name);
        std::error_code               size_ec;
        const u64                     n = file ? static_cast<u64>(fs::file_size(*file, size_ec)) : 0;
        return file && !size_ec ? std::optional<u64>(n) : std::nullopt;
    };
    Result<std::unique_ptr<AssetGraph>> graph = AssetGraph::load(quest_extract, platform::Platform::Android);
    if (!graph.has_value()) return std::vector<Diagnostic>(graph.diagnostics().begin(), graph.diagnostics().end());
    return budget_from_lists(*graph.value(), rows, lists);
}

std::vector<u32> simplify_triangle_list(std::span<const float> positions_xyz, std::span<const u32> indices, float ratio) {
    const std::size_t vertex_count = positions_xyz.size() / 3;
    if (indices.size() < 3 || vertex_count == 0 || !(ratio > 0.0f && ratio < 1.0f)) return {indices.begin(), indices.end()};
    const std::size_t target = std::max<std::size_t>(3, static_cast<std::size_t>(static_cast<double>(indices.size() / 3) * ratio) * 3);
    std::vector<u32>  out(indices.size());
    const std::size_t written = meshopt_simplify(out.data(), indices.data(), indices.size(), positions_xyz.data(), vertex_count,
                                                 sizeof(float) * 3, target, 1e-2f, meshopt_SimplifyLockBorder, nullptr);
    if (written == 0) return {indices.begin(), indices.end()};
    out.resize(written);
    return out;
}

}  // namespace echo::quest
