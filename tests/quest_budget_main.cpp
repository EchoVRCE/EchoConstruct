// quest_budget_tests [--quest <Quest extract root>] [--corpus <PC extract root>]
//                    [--mutant report-mode-reduces|lod-bias-ignored|unordered|budget-half|count-misses-models]
// QUEST-QS2: the budget ladder (family F16). The synthetic checks always run; the corpus checks need the Quest
// extract (or ECHO_QUEST_CORPUS), and the PC arena check also the PC extract (or ECHO_CORPUS). Both are only read.
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/codecs/irradiance_volumes.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/budget.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/steps_texture.hpp>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include "../src/quest/emit_detail.hpp"

using namespace echo;
using namespace echo::quest;
namespace fs = std::filesystem;

namespace {

int         g_failures = 0;
std::string g_mutant;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failures;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

const u64 kTex = static_cast<u64>(rad_hash("cgtextureresourceWin10"));
const u64 kModel = static_cast<u64>(rad_hash("CGInstancedModelResourceWin10"));

BudgetTexture texture(u64 id, u32 dim, bool user_sized = false) {
    BudgetTexture t;
    t.key = {kTex, id};
    t.name = "tex" + std::to_string(id);
    t.width = t.height = dim;
    for (u32 d = dim;; d /= 2) {
        t.level_bytes.push_back(static_cast<u64>(d) * d);   // 1 byte per texel, ASTC 4x4-like
        if (d == 1) break;
    }
    t.user_sized = user_sized;
    t.use = TextureUse::Surface;
    t.pixels_per_metre = static_cast<float>(dim);
    return t;
}

BudgetMesh mesh(u64 id, u64 triangles, std::optional<std::int8_t> lod_bias = std::nullopt) {
    return BudgetMesh{{kModel, id}, "mesh" + std::to_string(id), triangles, lod_bias};
}

u64 texture_bytes(const BudgetInput& in) {
    u64 sum = 0;
    for (const BudgetTexture& t : in.textures)
        for (u64 b : t.level_bytes) sum += b;
    return sum;
}
u64 triangles(const BudgetInput& in) {
    u64 sum = 0;
    for (const BudgetMesh& m : in.meshes) sum += m.triangles;
    return sum;
}

QuestBudget budget_of(u64 tex, u64 tris) {
    QuestBudget b;
    b.texture_bytes = tex;
    b.triangles = tris;
    b.texture_level = b.triangle_level = "synthetic_lowspec";
    return b;
}

BudgetOptions options(BudgetMode mode, std::optional<u32> cap = std::nullopt) {
    BudgetOptions o;
    o.mode = g_mutant == "report-mode-reduces" ? BudgetMode::Fit : mode;
    o.texture_max_dim = cap;
    return o;
}

BudgetInput under_mutant(BudgetInput in) {
    if (g_mutant == "lod-bias-ignored")
        for (BudgetMesh& m : in.meshes) m.lod_bias.reset();
    return in;
}

std::size_t count_rule(const ConversionReport& r, std::string_view rule) {
    return static_cast<std::size_t>(std::ranges::count_if(r.entries(), [&](const ConversionEntry& e) { return e.rule == rule; }));
}

bool all_added(const Status& s) { return s.diagnostics().empty(); }

// Three PC-sized textures and four meshes: heavier than the synthetic stock levels below.
BudgetInput heavy_level() {
    BudgetInput in;
    in.textures = {texture(1, 4096), texture(2, 2048), texture(3, 1024), texture(4, 512)};
    in.meshes = {mesh(10, 400000), mesh(11, 200000), mesh(12, 100000), mesh(13, 5000)};
    in.instances = 732;
    return in;
}

void test_synthetic() {
    // S1: the budget is the heaviest stock level, so no stock level needs a step (criterion 1).
    std::vector<BudgetInput> stock(3);
    stock[0].textures = {texture(1, 1024), texture(2, 512)};
    stock[0].meshes = {mesh(10, 30000)};
    stock[1].textures = {texture(3, 2048)};
    stock[1].meshes = {mesh(11, 10000), mesh(12, 9000)};
    stock[2].textures = {texture(4, 256)};
    stock[2].meshes = {mesh(13, 50000)};
    u64 max_tex = 0, max_tri = 0;
    for (const BudgetInput& in : stock) max_tex = std::max(max_tex, texture_bytes(in)), max_tri = std::max(max_tri, triangles(in));
    if (g_mutant == "budget-half") max_tex /= 2, max_tri /= 2;
    const QuestBudget stock_budget = budget_of(max_tex, max_tri);
    std::size_t       stock_steps = 0, stock_entries = 0;
    for (const BudgetInput& in : stock) {
        const BudgetPlan p = plan_budget(in, stock_budget, options(BudgetMode::Fit));
        ConversionReport r;
        report_budget(p, stock_budget, "stock", r);
        stock_steps += p.textures.size() + p.meshes.size();
        stock_entries += r.entries().size();
    }
    check(stock_steps == 0 && stock_entries == 0, "S1: the stock lowspec levels need no reduction (" + std::to_string(stock_steps) + " steps)");

    const BudgetInput heavy = heavy_level();
    const QuestBudget budget = budget_of(texture_bytes(heavy) / 6, triangles(heavy) * 3 / 4);

    // S2: the default: over budget, nothing reduced, one Warning per dimension naming the override.
    {
        const BudgetPlan p = plan_budget(heavy, budget, options(BudgetMode::Report));
        ConversionReport r;
        const Status     s = report_budget(p, budget, "mpl_arena_a", r);
        check(p.textures.empty() && p.meshes.empty() && p.texture_bytes == texture_bytes(heavy) && p.triangles == triangles(heavy),
              "S2: Report mode reduces nothing (" + std::to_string(p.textures.size() + p.meshes.size()) + " steps applied)");
        check(all_added(s) && count_rule(r, "QS.BUDGET.SUGGEST") == 1 && r.entries().size() == 1,
              "S2: one QS.BUDGET.SUGGEST Warning over budget, none for the whole map's triangles (" + std::to_string(r.entries().size()) + " entries)");
        const bool names_switch = std::ranges::any_of(r.entries(), [](const ConversionEntry& e) { return e.replacement.find("Keep full size textures") != std::string::npos; });
        check(p.suggested_texture_bytes <= budget.texture_bytes && names_switch, "S2: the texture suggestion names the switch that lets it fit");
        bool severities = true;
        for (const ConversionEntry& e : r.entries()) severities &= e.severity == Severity::Warning;
        check(severities, "S2: the suggestions are Warnings");
        std::printf("     e.g. %s\n", r.entries().empty() ? "" : render_entry(r.entries()[0]).c_str());
    }

    // S3: Fit compresses every texture before it halves one, halves the one with the most pixels per metre, and stops when
    // it fits; then LOD largest first. Every applied step has its entry.
    {
        const BudgetPlan p = plan_budget(heavy, budget, options(BudgetMode::Fit));
        ConversionReport r;
        const Status     s = report_budget(p, budget, "mpl_arena_a", r);
        bool ordered = p.textures.size() == 2;   // halving the largest frees enough to undo the two smallest
        for (const TextureStep& t : p.textures) ordered &= t.key.second <= 2 && t.to_footprint == Footprint{8, 8} && t.to_dim == (t.key.second == 1 ? 2048 : t.from_dim);
        check(ordered && p.texture_bytes <= budget.texture_bytes, "S3: Fit compresses to 8x8, halves only the densest and leaves the two smallest as they were");
        check(p.meshes.size() == 1 && p.meshes[0].key.second == 10 && p.meshes[0].ratio == 0.5f && p.triangles <= budget.triangles,
              "S3: Fit simplifies the largest mesh to 0.5 and stops when it fits");
        check(all_added(s) && count_rule(r, "QS.BUDGET.TEXTURE_CAP") == p.textures.size() && count_rule(r, "QS.BUDGET.MESH_LOD") == p.meshes.size() &&
                  count_rule(r, "QS.BUDGET.OVER") == 0 && count_rule(r, "QS.BUDGET.FITTED") == 1 &&
                  r.entries().size() == p.textures.size() + p.meshes.size() + 1,
              "S3: every reduction has exactly one entry, and one entry sums them up (" + std::to_string(r.entries().size()) + ")");
    }

    // S4: the 512 floor and the 0.25 pass, then a residual Warning naming the heaviest textures.
    {
        const QuestBudget tiny = budget_of(1000, 1000);
        const BudgetPlan  p = plan_budget(heavy, tiny, options(BudgetMode::Fit));
        ConversionReport  r;
        report_budget(p, tiny, "mpl_arena_a", r);
        bool quarter = !p.meshes.empty();
        for (const MeshStep& m : p.meshes) quarter &= m.ratio == 0.25f;
        bool floor = p.textures.size() == 4;
        for (const TextureStep& t : p.textures) floor &= t.to_dim == 512;
        check(floor && quarter && p.meshes.size() == 4, "S4: no texture goes below 512 px and every mesh reaches 0.25");
        const bool named = count_rule(r, "QS.BUDGET.OVER") == 1 &&
                           render_entry(*std::ranges::find(r.entries(), std::string("QS.BUDGET.OVER"), &ConversionEntry::rule)).find("tex1") != std::string::npos;
        check(named, "S4: a residual gives one QS.BUDGET.OVER naming the heaviest textures");
    }

    // S9: a screen or text never loses size, only gains compression; a high range light map stays as it is.
    {
        BudgetInput in;
        in.textures = {texture(1, 2048), texture(2, 2048), texture(3, 2048)};
        in.textures[0].use = TextureUse::Elsewhere;
        in.textures[1].role = TextureRole::Hdr;
        in.textures[2].role = TextureRole::Normal;
        const BudgetPlan p = plan_budget(in, budget_of(1000, 1000), options(BudgetMode::Fit));
        bool sizes = p.textures.size() == 2;
        for (const TextureStep& t : p.textures) sizes &= t.to_footprint == Footprint{8, 8} && t.to_dim == (t.key.second == 1 ? 2048u : 512u) && t.key.second != 2;
        check(sizes, "S9: screens keep their size and light maps stay as they are when the map is far over the limit");
    }

    // S12: one large picture gives way before twelve small ones, also when it is see-through and they are walls.
    {
        BudgetInput in;
        in.textures = {texture(1, 4096)};
        in.textures[0].use = TextureUse::Material;
        for (u64 id = 2; id < 14; ++id) in.textures.push_back(texture(id, 512));
        const BudgetPlan p = plan_budget(in, budget_of(texture_bytes(in) - (3u << 20), ~0ull), options(BudgetMode::Fit));
        check(p.textures.size() == 1 && p.textures[0].key.second == 1 && p.textures[0].to_dim == 4096, "S12: only the large picture is compressed (" + std::to_string(p.textures.size()) + " pictures changed)");
    }

    // S10: a second level of the map ships a shared texture exactly as the first did, and counts what only the first holds.
    {
        BudgetInput in;
        in.textures = {texture(1, 2048), texture(2, 2048)};
        in.textures[0].shipped = ShippedTexture{Footprint{6, 6}, 1024, 1};
        in.family_bytes = 4u << 20;
        const BudgetPlan loose = plan_budget(in, budget_of(~0ull >> 1, ~0ull), options(BudgetMode::Fit));
        const BudgetPlan tight = plan_budget(in, budget_of(4u << 20, ~0ull), options(BudgetMode::Fit));
        const auto same = [](const BudgetPlan& p) {
            const auto t = std::ranges::find_if(p.textures, [](const TextureStep& s) { return s.key.second == 1; });
            return t != p.textures.end() && t->family && t->to_dim == 1024 && t->to_footprint == Footprint{6, 6};
        };
        check(same(loose) && loose.textures.size() == 1 && same(tight) && tight.textures.size() == 2,
              "S10: a texture shared by two levels of a map gets one form, whatever each level needs");
    }

    // S11: the first level leaves room for the second, so the whole map fits and the second keeps at least the first's sizes; a
    // texture the second shows on a screen keeps its size in the first.
    {
        const u64   limit = 7u << 20;
        BudgetInput first, second;
        first.textures = {texture(1, 2048), texture(2, 2048), texture(3, 2048)};
        for (BudgetTexture& t : first.textures) t.use = TextureUse::Surface;
        second.textures = {first.textures[2], texture(4, 2048), texture(5, 2048)};
        second.textures[0].use = TextureUse::Elsewhere;
        second.textures[1].use = second.textures[2].use = TextureUse::Surface;
        const LevelDemand later{second.textures, 1u << 20};
        add_later_levels(first, std::span(&later, 1), nullptr);
        const BudgetPlan p = plan_budget(first, budget_of(limit, ~0ull), options(BudgetMode::Fit));

        ShippedTextures shipped;
        for (const TextureStep& s : p.textures) shipped[s.key] = ShippedTexture{s.to_footprint, s.to_dim, s.to_bytes};
        second.textures[0].shipped = shipped.at(second.textures[0].key);
        for (const auto& [key, t] : shipped)
            if (key.second != 3) second.family_bytes += t.bytes;
        second.probe_bytes = 1u << 20;
        const BudgetPlan q = plan_budget(second, budget_of(limit, ~0ull), options(BudgetMode::Fit));
        const auto       dim = [](const BudgetPlan& plan, u64 name) { return std::ranges::find_if(plan.textures, [&](const TextureStep& s) { return s.key.second == name; })->to_dim; };
        ConversionReport r;
        report_budget(p, budget_of(limit / 2, ~0ull), "first", r);
        check(shipped.size() == 3 && first.textures[2].use == TextureUse::Elsewhere && dim(p, 3) == 2048 && dim(p, 1) <= dim(q, 4) && dim(p, 2) <= dim(q, 5) &&
                  p.memory() <= limit && q.memory() <= limit && count_rule(r, "QS.BUDGET.OVER") == 0,
              "S11: the levels of a map share the limit, and only the last one says the map is over it");
    }

    // S5: a LodBias override is never simplified again, nor suggested.
    {
        BudgetInput in = heavy;
        in.meshes[0].lod_bias = std::int8_t{1};
        in = under_mutant(in);
        const BudgetPlan fit = plan_budget(in, budget, options(BudgetMode::Fit));
        const BudgetPlan rep = plan_budget(in, budget, options(BudgetMode::Report));
        bool untouched = true;
        for (const MeshStep& m : fit.meshes) untouched &= m.key.second != 10;
        for (const MeshStep& m : rep.suggested_meshes) untouched &= m.key.second != 10;
        check(untouched && !fit.meshes.empty(), "S5: a LodBias mesh is not simplified again (" + std::to_string(fit.meshes.size()) + " others were)");
    }

    // S6: the user's cap applies in Report mode, one F7 entry per texture; a texture they sized stays.
    {
        BudgetInput in = heavy;
        in.textures.push_back(texture(5, 2048, true));
        const BudgetPlan p = plan_budget(in, budget_of(~0ull, ~0ull), options(BudgetMode::Report, 512));
        ConversionReport r;
        report_budget(p, budget_of(~0ull, ~0ull), "mpl_arena_a", r);
        bool capped = p.textures.size() == 3;
        for (const TextureStep& t : p.textures) capped &= t.user_cap && t.to_dim == 512 && t.key.second != 5;
        bool f7 = r.entries().size() == 3;
        for (const ConversionEntry& e : r.entries()) f7 &= e.family == "F7" && e.rule == "QS.BUDGET.TEXTURE_CAP";
        check(capped && f7, "S6: the user's 512 px cap applies to the 3 larger textures, each with an F7 entry; the sized one stays");
    }

    // S7: determinism: shuffled input and a second run give the same report bytes.
    {
        BudgetInput tied = heavy;   // mesh 14 ties mesh 11: the key breaks the tie, not the input order
        tied.meshes.push_back(mesh(14, 200000));
        tied.meshes.push_back(mesh(15, 200000));
        BudgetInput shuffled = tied;
        std::mt19937 rng(7);
        std::ranges::shuffle(shuffled.textures, rng);
        std::ranges::shuffle(shuffled.meshes, rng);
        if (g_mutant == "unordered")   // the mutant's input differs in one stepped mesh: the check must see it
            for (BudgetMesh& m : shuffled.meshes) m.triangles += m.key.second == 10 ? 2 : 0;
        std::string json[3];
        const BudgetInput* inputs[3] = {&tied, &tied, &shuffled};
        for (int i = 0; i < 3; ++i) {
            ConversionReport r;
            report_budget(plan_budget(*inputs[i], budget, options(BudgetMode::Fit)), budget, "mpl_arena_a", r);
            json[i] = r.json();
        }
        check(json[0] == json[1] && json[0] == json[2], "S7: the report does not depend on input order (" + std::to_string(json[0].size()) + " bytes)");
    }

    // S8: meshopt_simplify reaches the ratio on a 64x64 grid, deterministically, with valid indices.
    {
        constexpr u32      n = 64;
        std::vector<float> pos;
        std::vector<u32>   idx;
        for (u32 y = 0; y <= n; ++y)
            for (u32 x = 0; x <= n; ++x) pos.insert(pos.end(), {float(x), 0.1f * std::sin(x * 0.3f) * std::cos(y * 0.2f), float(y)});
        for (u32 y = 0; y < n; ++y)
            for (u32 x = 0; x < n; ++x) {
                const u32 a = y * (n + 1) + x, b = a + 1, c = a + n + 1, d = c + 1;
                idx.insert(idx.end(), {a, c, b, b, c, d});
            }
        const std::vector<u32> half = simplify_triangle_list(pos, idx, 0.5f);
        const std::vector<u32> again = simplify_triangle_list(pos, idx, 0.5f);
        bool valid = half.size() % 3 == 0 && !half.empty();
        for (u32 i : half) valid &= i < pos.size() / 3;
        check(valid && half == again && half.size() <= idx.size() / 2 + 3,
              "S8: meshopt_simplify 0.5 gives " + std::to_string(half.size() / 3) + " of " + std::to_string(idx.size() / 3) + " triangles, deterministic");
    }
}

// Baked glow is planned at the size stock Quest gives it and may shrink; the light maps, arrays of the same format, may not.
void test_baked_glow() {
    std::vector<u8> header(248, 0);
    const auto put = [&](std::size_t at, u32 v) { std::memcpy(header.data() + at, &v, 4); };
    put(196, 1024), put(200, 1024), put(204, 1), put(208, 1), put(216, 95);   // width, height, levels, slices, BC6H
    const std::optional<BudgetTexture> glow = planned_texture(header, std::nullopt);
    check(glow && glow->level_bytes.front() == 128 * 128 * 16 && glow->footprint == Footprint{8, 8} && glow->role != TextureRole::Hdr,
          "T2: a baked glow picture is planned at 8x8 and may shrink");
    put(208, 2);
    const std::optional<BudgetTexture> light = planned_texture(header, std::nullopt);
    check(light && light->level_bytes.front() == 1024 * 1024 * 4 * 2 && light->role == TextureRole::Hdr, "T2: a light map keeps its full range");
}

// QUEST-PARITY §3.8: the columns no step reduces, and probe sets weighed with textures.
// Leaving a texture out loses it on Quest: only one whose every use is known to stay behind on PC may go.
class NoRows final : public RowSource {
public:
    platform::Platform platform() const noexcept override { return platform::Platform::Win10; }
    bool has(u64, u64) const noexcept override { return false; }
    Result<std::vector<u8>> read(u64, u64) const override {
        return std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_ROW", "no stock rows", "", std::nullopt}};
    }
    std::vector<u64> names_of(u64) const override { return {}; }
};

void test_texture_use() {
    const auto type_of = [](std::string_view name) { return emit::win10_type(name); };
    const auto id_bytes = [](std::initializer_list<u64> ids) {
        std::vector<u8> out(8 * ids.size());
        std::memcpy(out.data(), std::data(ids), out.size());
        return out;
    };
    enum : u64 { kBound = 0x5111111111111111, kScripted, kLight, kOcclusion, kShaderOnly, kNobody, kMaterial };
    const u64 texture = type_of("cgtextureresource");
    codecs::MaterialResource material;
    material.flags = 0x200;
    material.texture_bindings = {{0x77, kBound}};
    codecs::LightMapResource lights;
    lights.pages = {{kLight, kOcclusion, codecs::kLightMapNoTexture, codecs::kLightMapNoTexture, codecs::kLightMapNoTexture}};
    std::vector<emit::Unit> units{
        {.family = Family::F7, .rows = {{texture, kBound, {}}, {texture, kScripted, {}}, {texture, kLight, {}}, {texture, kOcclusion, {}},
                                        {texture, kShaderOnly, {}}, {texture, kNobody, {}}}},
        {.family = Family::F6, .rows = {{type_of("CGMaterialResource"), kMaterial, codecs::encode_material_resource(material)},
                                        {type_of("CGShaderSetResource"), 1, id_bytes({kShaderOnly})}}},
        {.family = Family::F5, .rows = {{type_of("CGInstancedModelResource"), 1, id_bytes({kMaterial})}}},
        {.family = Family::F4, .rows = {{type_of("CScriptResource"), 1, id_bytes({kScripted})}}},
        {.family = Family::F8, .rows = {{type_of("CGLightMapResource"), 1, codecs::encode_light_map_resource(lights)}}}};
    const NoRows nothing;
    const std::unordered_map<u64, std::unordered_set<u64>> shadersets;
    const emit::TextureUses uses = emit::read_texture_uses({units, {}, nothing, nothing, shadersets, {}});
    bool kept = true;
    for (const u64 shown : {kBound, kScripted, kLight, kNobody}) kept &= uses.used.contains(shown);
    check(kept, "T1: a texture the Quest map shows, or whose use is not known, is kept");
    check(uses.unused == std::unordered_set<u64>{kOcclusion, kShaderOnly}, "T1: a texture only the PC map reads is left out, and no other");
}

void test_columns() {
    QuestBudget budget = budget_of(1u << 20, 100000);
    budget.live_lights = 12;
    budget.probe_bytes = 1u << 20;
    {
        // P1: over the light reference only. One HEAVY names the lights; no bytes or triangles change (R4).
        BudgetInput in;
        in.textures = {texture(1, 256)};
        in.meshes = {mesh(10, 1000)};
        in.live_lights = g_mutant == "budget-draws-off" ? 0 : 14;
        const BudgetPlan p = plan_budget(in, budget, options(BudgetMode::Report));
        ConversionReport r;
        report_budget(p, budget, "mpl_arena_a", r);
        const auto lights = std::ranges::find_if(r.entries(), [](const ConversionEntry& e) { return e.original.find("runtime lights") != std::string::npos; });
        check(lights != r.entries().end() && lights->rule == "QS.BUDGET.HEAVY" && count_rule(r, "QS.BUDGET.HEAVY") == 1 &&
                  p.texture_bytes == p.texture_bytes_before && p.triangles == p.triangles_before && p.textures.empty(),
              "P1: over the light reference gets one HEAVY naming the lights, bytes unchanged" +
                  (lights != r.entries().end() ? " (" + render_entry(*lights) + ")" : std::string()));
    }
    {
        // P2: textures alone fit; a raw probe estimate puts texture memory over. The SUGGEST names texture memory.
        BudgetInput in;
        in.textures = {texture(1, 512)};
        in.probe_bytes = g_mutant == "budget-probes-off" ? 0 : 6u << 20;
        const BudgetPlan p = plan_budget(in, budget, options(BudgetMode::Report));
        ConversionReport r;
        report_budget(p, budget, "mpl_arena_a", r);
        const auto memory = std::ranges::find_if(r.entries(), [](const ConversionEntry& e) { return e.original.find("textures and models") != std::string::npos; });
        check(texture_bytes(in) <= budget.texture_bytes && memory != r.entries().end() && memory->rule == "QS.BUDGET.SUGGEST" && p.textures.empty(),
              "P2: a raw probe estimate goes over the texture reference and gets SUGGEST naming texture memory" +
                  (memory != r.entries().end() ? " (" + render_entry(*memory) + ")" : std::string()));
    }
    {
        // P3: a column whose reference was never measured (0) suggests nothing.
        BudgetInput in;
        in.textures = {texture(1, 256)};
        in.audio_bytes = 1u << 30;
        ConversionReport r;
        report_budget(plan_budget(in, budget, options(BudgetMode::Report)), budget, "mpl_arena_a", r);
        check(count_rule(r, "QS.BUDGET.HEAVY") == 0, "P3: an unmeasured reference (0) gives no HEAVY");
    }
    {
        // P4 (QUEST-AUDIT-R2 Q4-1): the project side. An emitted unit's model, scene and bank rows go into the columns:
        // the model's draws (one per submesh), the scene's runtime lights (not its baked one), the bank's bytes.
        model::MeshBody body;
        body.positions = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {1, 1, 0}};
        body.normals.assign(4, {0, 0, 1});
        body.tangents.assign(4, {1, 0, 0, 1});
        body.uv0 = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
        body.uv1_lightmap = body.uv0;
        body.colors_rgba8.assign(4, 0xFFFFFFFFu);
        body.indices = {0, 1, 2, 2, 1, 3, 0, 2, 1, 2, 3, 1};
        body.submeshes = {{0, 6, {}}, {6, 6, {}}};
        const std::vector<u64> materials{0x5eed5eed5eed5eedull, 0x0dd0dd0dd0dd0dd0ull};
        const std::vector<u32> material_of{0, 1};
        Result<codecs::MeshImage> image = codecs::mesh_image_from_body(body, materials, material_of);
        Result<codecs::MeshBlobPair> model_files = image.has_value() ? codecs::author_mesh_resource(image.value())
                                                                     : Result<codecs::MeshBlobPair>(std::vector<Diagnostic>(image.diagnostics().begin(), image.diagnostics().end()));

        codecs::SceneResource scene;   // the carried sections hold their serialized empty forms, or the row would not decode
        scene.irradiance_volumes = codecs::encode_irradiance_volumes(codecs::IrradianceVolumesData{}).value();
        scene.shape_lists.assign(6 * (2 * 8 + 4), 0);   // 6 shape kinds: 2 hull tables + word, then a zero count
        scene.sound_volumes.assign(4, 0);
        scene.sound_portal_groups.assign(4, 0);
        scene.lights.resize(2);
        scene.lights[0].usage = 7;   // bit 0 set: the runtime adds it
        scene.lights[1].usage = 6;   // baked only
        const std::size_t runtime_lights = std::ranges::count_if(scene.lights, [](const codecs::SceneLight& l) { return (l.usage & model::kLightUsageRuntime) != 0; });
        Result<std::vector<u8>> scene_file = codecs::encode_scene_resource(scene);
        if (scene_file.has_value()) {
            Result<codecs::SceneResource> back = codecs::decode_scene_resource(scene_file.value());
            check(back.has_value() && back.value().lights.size() == 2,
                  "P4: the fixture's scene row decodes with its 2 lights" + (back.diagnostics().empty() ? std::string() : " (" + back.diagnostics().front().code + ")"));
        }

        const std::vector<u8> bank(12345, 0xAB);
        if (!model_files.has_value() || !scene_file.has_value()) {
            const std::span<const Diagnostic> d = model_files.has_value() ? scene_file.diagnostics() : model_files.diagnostics();
            check(false, "P4: the fixture's model and scene rows encode (" + (d.empty() ? std::string() : d.front().code + " " + d.front().message) + ")");
        } else {
            const std::vector<BudgetRow> rows{{kModel, &model_files.value().header},
                                              {static_cast<u64>(rad_hash("CGSceneResourceWin10")), &scene_file.value()},
                                              {static_cast<u64>(rad_hash("CWWiseSoundBankResourceWin10")), &bank}};
            budget_rows_miss_models_for_tests().store(g_mutant == "count-misses-models");
            BudgetInput in;
            count_budget_rows(in, rows);
            budget_rows_miss_models_for_tests().store(false);
            check(in.draws == body.submeshes.size() && in.live_lights == runtime_lights && in.audio_bytes == bank.size(),
                  "P4: count_budget_rows counts a unit's draws, runtime lights and bank bytes (draws " + std::to_string(in.draws) + " want " +
                      std::to_string(body.submeshes.size()) + ", lights " + std::to_string(in.live_lights) + " want " + std::to_string(runtime_lights) +
                      ", bank bytes " + std::to_string(in.audio_bytes) + " want " + std::to_string(bank.size()) + ")");
        }
    }
}

std::string env_or(const std::string& value, const char* name) {
    if (!value.empty()) return value;
    char*       env = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&env, &size, name) != 0 || env == nullptr) return "";
    std::string out(env);
    std::free(env);
    return out;
}

std::string first_refusal(std::span<const Diagnostic> d) { return d.empty() ? "" : d.front().code + " " + d.front().message; }

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

void test_corpus(const fs::path& quest_extract, const fs::path& pc_extract) {
    auto              t0 = std::chrono::steady_clock::now();
    Result<QuestBudget> derived = derive_quest_budget(quest_extract);
    if (!derived.has_value()) {
        check(false, "C1: the budget derives from the Quest extract (" + first_refusal(derived.diagnostics()) + ")");
        return;
    }
    const double derive_s = seconds_since(t0);
    QuestBudget  budget = derived.value();
    u32          undecoded = 0, assets = 0;
    for (const LevelLoad& l : budget.levels) {
        std::printf("     %-34s %9.1f MB %9llu tris  %5u textures %5u meshes %3u undecoded (%u meshes)\n", l.level.c_str(), l.texture_bytes / 1048576.0,
                    static_cast<unsigned long long>(l.triangles), l.textures, l.meshes, l.undecoded, l.undecoded_meshes);
        undecoded += l.undecoded;
        assets += l.textures + l.meshes + l.undecoded;
    }
    std::printf("     budget: %.1f MB (%s), %llu triangles (%s); derived in %.2f s\n", budget.texture_bytes / 1048576.0, budget.texture_level.c_str(),
                static_cast<unsigned long long>(budget.triangles), budget.triangle_level.c_str(), derive_s);
    check(budget.levels.size() >= 2 && budget.texture_bytes > 0 && budget.triangles > 0,
          "C1: " + std::to_string(budget.levels.size()) + " stock _lowspec levels measured, both maxima non-zero");
    check(undecoded * 100 <= assets, "C1: at most 1% of walked assets undecoded (" + std::to_string(undecoded) + " of " + std::to_string(assets) + ")");
    {
        // C4 (QUEST-PARITY §3.8): each fixed column is the maximum over the levels; texture memory is one level's sum.
        u64 draws = 0, instances = 0, lights = 0, audio = 0, memory = 0;
        for (const LevelLoad& l : budget.levels) {
            std::printf("     %-34s %6llu draws %6llu instances %4llu runtime lights %7.1f MB banks %7.1f MB probe sets\n", l.level.c_str(),
                        static_cast<unsigned long long>(l.draws), static_cast<unsigned long long>(l.instances), static_cast<unsigned long long>(l.live_lights),
                        l.audio_bytes / 1048576.0, l.probe_bytes / 1048576.0);
            draws = std::max(draws, l.draws), instances = std::max(instances, l.instances), lights = std::max(lights, l.live_lights);
            audio = std::max(audio, l.audio_bytes), memory = std::max(memory, l.memory());
        }
        check(budget.draws == draws && budget.instances == instances && budget.live_lights == lights && budget.audio_bytes == audio &&
                  budget.memory_limit() == memory && draws > 0 && instances > 0 && audio > 0 && budget.probe_bytes > 0,
              "C4: the budget holds each column's maximum, probe sets included, all non-zero (" + std::to_string(draws) + " draws, " +
                  std::to_string(instances) + " instances, " + std::to_string(lights) + " runtime lights)");
    }

    Result<std::unique_ptr<AssetGraph>> graph = AssetGraph::load(quest_extract, platform::Platform::Android);
    if (!graph.has_value()) {
        check(false, "C2: the Quest graph loads");
        return;
    }
    QuestBudget judged = budget;
    if (g_mutant == "budget-half") judged.texture_bytes /= 2, judged.triangles /= 2;
    QuestBudget half = budget;
    half.texture_bytes /= 2;
    half.triangles /= 2;
    std::size_t steps = 0, half_steps = 0, half_unreported = 0, of_parents = 0;
    bool        parent_left_out = true;
    std::string stepped;
    for (const auto& manifest : fs::directory_iterator(quest_extract)) {
        const fs::path lists = manifest.path() / "carchiveresourceAndroid";
        if (!fs::is_directory(lists)) continue;
        for (const auto& file : fs::directory_iterator(lists)) {
            const std::string stem = path_utf8(file.path().stem());
            if (!stem.ends_with("_lowspec")) continue;
            Result<std::vector<AssetKey>> entries = read_load_list(file.path(), platform::Platform::Android);
            Result<BudgetInput>           in = entries.has_value() ? measure_level_input(*graph.value(), entries.value(), platform::Platform::Android, nullptr, &budget.parent_assets)
                                                                   : Result<BudgetInput>(std::vector<Diagnostic>(entries.diagnostics().begin(), entries.diagnostics().end()));
            if (!in.has_value()) continue;
            const auto                of_parent = [&](const BudgetTexture& t) { return budget.parent_assets.contains(t.key); };
            const Result<BudgetInput> all = measure_level_input(*graph.value(), entries.value(), platform::Platform::Android);
            const auto                shared = all.has_value() ? std::ranges::count_if(all.value().textures, of_parent) : 0;
            of_parents += static_cast<std::size_t>(shared);
            parent_left_out &= all.has_value() && in.value().textures.size() + shared == all.value().textures.size() && std::ranges::none_of(in.value().textures, of_parent);
            const BudgetPlan p = plan_budget(in.value(), judged, BudgetOptions{BudgetMode::Fit, std::nullopt});
            if (!p.textures.empty() || !p.meshes.empty()) stepped += " " + stem;
            steps += p.textures.size() + p.meshes.size();
            const BudgetPlan h = plan_budget(in.value(), half, BudgetOptions{BudgetMode::Fit, std::nullopt});
            ConversionReport r;
            report_budget(h, half, stem, r);
            half_steps += h.textures.size() + h.meshes.size();
            half_unreported += h.textures.size() + h.meshes.size() - (count_rule(r, "QS.BUDGET.TEXTURE_CAP") + count_rule(r, "QS.BUDGET.MESH_LOD"));
        }
    }
    // The game holds the parent level's files anyway, so no map pays for them.
    if (budget.parent_assets.empty()) std::printf("SKIP C2 parent: this extract has no parent level\n");
    else check(parent_left_out && of_parents > 0, "C2: levels are measured without the pictures their parent level holds (" + std::to_string(of_parents) + ")");
    check(steps == 0, "C2: the stock lowspec levels need no reduction (" + std::to_string(steps) + " steps on" + (stepped.empty() ? " none" : stepped) + ")");
    check(half_steps > 0 && half_unreported == 0, "C2: budget/2 reduces the heaviest levels (" + std::to_string(half_steps) + " steps, each with its entry)");

    if (pc_extract.empty()) {
        std::printf("SKIP C3: the PC arena needs --corpus or ECHO_CORPUS\n");
        return;
    }
    // C3: the PC arena's own list, textures estimated at ASTC 4x4. The edited-arena CONVERT itself is Q9's.
    // ECHO_CORPUS names either the extract root or its main manifest folder (run_tests' default).
    const fs::path pc_root = fs::is_directory(pc_extract / "carchiveresourceWin10") ? pc_extract.parent_path() : pc_extract;
    Result<std::unique_ptr<AssetGraph>> pc_graph = AssetGraph::load(pc_root, platform::Platform::Win10);
    Result<std::vector<AssetKey>> arena = read_load_list(pc_root / "48037dc70b0ecab2" / "carchiveresourceWin10" / "mpl_arena_a.bin", platform::Platform::Win10);
    if (!pc_graph.has_value() || !arena.has_value()) {
        check(false, "C3: the PC graph and the arena list load (" + first_refusal(arena.diagnostics()) + ")");
        return;
    }
    LevelLoad           load;
    Result<BudgetInput> in = measure_level_input(*pc_graph.value(), arena.value(), platform::Platform::Win10, &load);
    if (!in.has_value()) {
        check(false, "C3: the PC arena measures");
        return;
    }
    std::printf("     PC mpl_arena_a at ASTC 4x4: %.1f MB, %llu tris, %u textures, %u meshes, %u undecoded\n", load.texture_bytes / 1048576.0,
                static_cast<unsigned long long>(load.triangles), load.textures, load.meshes, load.undecoded);
    for (const BudgetMode mode : {BudgetMode::Report, BudgetMode::Fit}) {
        const BudgetPlan p = plan_budget(in.value(), budget, BudgetOptions{mode, std::nullopt});
        ConversionReport r, again;
        const Status     s = report_budget(p, budget, "mpl_arena_a", r);
        report_budget(plan_budget(in.value(), budget, BudgetOptions{mode, std::nullopt}), budget, "mpl_arena_a", again);
        const bool        over = p.over_memory(budget);
        // The texture and triangle residual; the fixed columns (draws, instances, ...) get their own SUGGEST (C4).
        const std::string_view residual_rule = mode == BudgetMode::Report ? "QS.BUDGET.SUGGEST" : "QS.BUDGET.OVER";
        const std::size_t      residual = static_cast<std::size_t>(std::ranges::count_if(r.entries(), [&](const ConversionEntry& e) {
            if (e.original.find("triangles") != std::string::npos && e.rule == "QS.BUDGET.HEAVY") return true;
            return e.rule == residual_rule && (e.original.find("textur") != std::string::npos || e.original.find("triangles") != std::string::npos);
        }));
        const std::size_t steps_reported = count_rule(r, "QS.BUDGET.TEXTURE_CAP") + count_rule(r, "QS.BUDGET.MESH_LOD");
        const char*       name = mode == BudgetMode::Report ? "Report" : "Fit";
        std::printf("     %s: %zu steps, %.1f MB, %llu tris, %s\n", name, p.textures.size() + p.meshes.size(), p.texture_bytes / 1048576.0,
                    static_cast<unsigned long long>(p.triangles), over ? "over" : "fits");
        for (const ConversionEntry& e : r.entries())
            if (e.rule != "QS.BUDGET.TEXTURE_CAP" && e.rule != "QS.BUDGET.MESH_LOD") std::printf("       %s\n", render_entry(e).c_str());
        check(all_added(s) && (over ? residual >= 1 : residual == 0) && steps_reported == p.textures.size() + p.meshes.size() && r.json() == again.json(),
              std::string("C3: ") + name + ": the PC arena fits or reports the residual, every reduction has an entry, deterministic");
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string quest_extract, pc_extract;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const auto        value = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--mutant") g_mutant = value();
        else if (a == "--quest") quest_extract = value();
        else if (a == "--corpus") pc_extract = value();
    }
    test_synthetic();
    test_texture_use();
    test_baked_glow();
    test_columns();
    quest_extract = env_or(quest_extract, "ECHO_QUEST_CORPUS");
    pc_extract = env_or(pc_extract, "ECHO_CORPUS");
    if (quest_extract.empty()) std::printf("SKIP Quest corpus: needs --quest or ECHO_QUEST_CORPUS\n");
    else test_corpus(path_from_utf8(quest_extract), pc_extract.empty() ? fs::path() : path_from_utf8(pc_extract));
    std::printf("%s: %d failure(s)\n", g_failures == 0 ? "quest_budget_tests PASS" : "quest_budget_tests FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
