// vis_build (VISZONES 5.3-5.6, 5.8, 5.9, 6.1): the planner and the encoder.
//   T-SEES   each 5.4 row decides one pair, M5 rank order included.
//   T-DEC    every 5.5 row and every 5.6 branch on a hand-built two-room PVS.
//   T-SHADOW non-Baked cells' shadow strings == CasterUnion | non-Baked casters; Baked cells keep the remap.
//   T-SELF   C1-C5 each tripped; caps refused by encode_plan; the built PVS carries the catch-all and cat 3 all ones.
//   T-DET    identical bytes on rerun and on shuffled input.
//   T-ENC    encoded bits == decide_row for random seeded plans.
//   T-AUTO   automatic culling: walls hide the next room, doors do not, the user's choice wins, off changes no byte.
//   S8       synthetic timing at max_bytes; roster: identity rebuild == stock bytes, production plan + encode times.
// Usage: vis_build_tests [--corpus <pc corpus>] [--synthetic] [--inject <BuildFaults lever>]
#include <echo/codecs/visibility_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/project.hpp>
#include <echo/visbuild/vis_build.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>
#include "test_paths.hpp"

namespace {
using namespace echo;
using namespace echo::visbuild;
namespace fs = std::filesystem;
using codecs::VisibilityBox;
using codecs::VisibilityResource;

int g_checks = 0, g_failures = 0;

bool check(bool ok, const std::string& what) {
    ++g_checks;
    if (!ok) ++g_failures;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    return ok;
}

constexpr VisZoneId kA = kVisStockZoneBit | 0, kB = kVisStockZoneBit | 1, kC = kVisStockZoneBit | 2;
constexpr VisZoneId kU1 = 101, kU2 = 102, kU3 = 103, kU4 = 104;

// Rows of the two-room fixture (carried layout): cat 0 m0 m1 | cat 1 L0 L1 | cat 2 V0 | cat 3 R0 | cat 4 a0-a3 | cat 6 i0 i1.
enum Bit : u32 { m0, m1, L0, L1, V0, R0, a0, a1, a2, a3, i0, i1 };

u32 bits_of(std::initializer_list<u32> rows) {
    u32 w = 0;
    for (u32 r : rows) w |= 1u << r;
    return w;
}

// Rooms A (2 cells) and B touch at x = 5; C is far away. Carried cells: A0, A1, B, C.
VisibilityResource two_rooms() {
    VisibilityResource v;
    v.volumes = {{{0, 0, 0}, {}, {5, 5, 5}}, {{10, 0, 0}, {}, {5, 5, 5}}, {{100, 0, 0}, {}, {5, 5, 5}}};
    v.grids = {{2, 1, 1}, {1, 1, 1}, {1, 1, 1}};
    v.regions = {{{0, 0, 0}, {}, {50, 50, 50}}};
    const u32 counts[7] = {2, 2, 1, 1, 4, 0, 2};
    u32 next = 0;
    for (int k = 0; k < 7; ++k) {
        v.categories[k] = {next, counts[k]};
        next += counts[k];
    }
    v.string_words = 1;
    v.shadow_lights = 2;
    v.bits = {bits_of({m0, L0, V0, R0, a0, a3}), bits_of({m0, L0, L1, R0, a0}), bits_of({L0, L1, V0, R0, a0, a1, a2}), bits_of({m1})};
    v.shadow_bits = {bits_of({a0}), bits_of({m0}), bits_of({a0}), 0, bits_of({a1}), 0, bits_of({m1}), 0};
    return v;
}

Obb at(f32 x, f32 y, f32 z, f32 h) { return {{x, y, z}, {}, {h, h, h}}; }

std::vector<BuildObject> fixture_objects() {
    const auto o = [](u8 k, u32 i, u64 actor, Obb b, ObjectOrigin origin, bool dynamic = false) {
        BuildObject x;
        x.category = k;
        x.index = i;
        x.actor = ActorNameHash{actor};
        x.bounds = b;
        x.origin = origin;
        x.dynamic = dynamic;
        if (origin == ObjectOrigin::Stock) x.stock_index = i;
        return x;
    };
    return {o(0, 0, 0, at(-2.5f, 0, 0, 1), ObjectOrigin::Stock),   o(0, 1, 0, at(100, 0, 0, 1), ObjectOrigin::Stock),
            o(4, 0, 11, at(2.5f, 0, 0, 1), ObjectOrigin::Stock),   o(4, 1, 12, at(11, 0, 0, 1), ObjectOrigin::Stock),
            o(4, 2, 13, at(12, 0, 0, 1), ObjectOrigin::Added),     o(4, 3, 14, at(-2, 0, 0, 0.2f), ObjectOrigin::Stock, true),
            o(6, 0, 15, at(1000, 0, 0, 1), ObjectOrigin::Stock),   o(6, 1, 16, at(3, 0, 0, 1), ObjectOrigin::Named)};
}

struct Fixture {
    VisibilityResource         stock = two_rooms();
    VisZoneModel               model;
    std::vector<VisObjectRule> rules;
    std::vector<BuildObject>   objects = fixture_objects();
    codecs::VisibilityRemap    remap = identity_remap(two_rooms());
    codecs::ExportedCounts     counts;
    bool                       foreign_world = false;
    BuildOptions               opt;

    BuildInputs inputs() const {
        BuildInputs in;
        in.stock = &stock;
        in.counts = counts;
        in.remap = remap;
        in.foreign_world = foreign_world;
        in.objects = objects;
        in.zones = &model;
        in.rules = rules;
        in.reachable = {{-10, -10, -10}, {110, 10, 10}};
        return in;
    }
    VisPlan plan() const {
        Result<VisPlan> p = plan_visibility(inputs(), opt);
        if (!p.ok()) {
            check(false, "fixture plans: " + (p.diagnostics().empty() ? std::string("?") : p.diagnostics()[0].message));
            std::exit(1);
        }
        return std::move(p.value());
    }
    void add_user(VisZoneId id, Vec3 c, VisZoneMode mode = VisZoneMode::Rules) {
        model.user.push_back({id, "U" + std::to_string(id), {c, {}, {5, 5, 5}}, mode});
    }
};

u32 zone(const VisPlan& p, VisZoneId id) {
    for (u32 i = 0; i < p.rule_zones; ++i) {
        if (p.zones[i].id == id) return i;
    }
    std::printf("no zone %llu\n", static_cast<unsigned long long>(id));
    std::exit(1);
}
u32 first_fill(const VisPlan& p) {
    for (u32 i = 0; i < p.zones.size(); ++i) {
        if (p.zones[i].kind == ZoneKind::Fill) return i;
    }
    std::printf("no fill zone\n");
    std::exit(1);
}

// Plan object of a carried row (a0 -> cat 4 index 0, ...).
u32 obj(const VisPlan& p, Bit b) {
    const std::size_t k = b <= m1 ? 0 : b <= a3 ? 4 : 6;
    const u32 index = b <= m1 ? b - m0 : b <= a3 ? b - a0 : b - i0;
    for (u32 i = 0; i < p.objects.size(); ++i) {
        if (p.objects[i].obj.category == k && p.objects[i].obj.index == index) return i;
    }
    std::exit(1);
}

bool sees(const VisPlan& p, VisZoneId from, VisZoneId to, SeesSource source) {
    const std::size_t i = std::size_t(zone(p, from)) * p.rule_zones + zone(p, to);
    return p.sees[i] != 0 && p.sees_source[i] == source;
}
bool hides(const VisPlan& p, VisZoneId from, VisZoneId to, SeesSource source) {
    const std::size_t i = std::size_t(zone(p, from)) * p.rule_zones + zone(p, to);
    return p.sees[i] == 0 && p.sees_source[i] == source;
}
bool has_finding(const VisPlan& p, const std::string& code) {
    return std::any_of(p.findings.begin(), p.findings.end(), [&](const Finding& f) { return f.code == code; });
}

void t_sees() {
    std::printf("== T-SEES ==\n");
    Fixture f;
    f.add_user(kU1, {0, 30, 0});
    f.add_user(kU2, {0, 40, 0});
    f.add_user(kU3, {0, 200, 0});
    const VisPlan p = f.plan();
    check(sees(p, kA, kA, SeesSource::Self), "T-SEES row 1: A sees itself (Self)");
    check(hides(p, kA, kB, SeesSource::StockBits), "T-SEES row 3: A->B touch, yet no carried A cell lists B's stock object, so StockBits hides (M5 rank)");
    check(sees(p, kB, kA, SeesSource::StockBits), "T-SEES row 3: B's carried cell lists A's object, so B sees A (StockBits)");
    check(hides(p, kA, kC, SeesSource::StockBits), "T-SEES row 3: A->C hidden by StockBits");
    check(sees(p, kU1, kU2, SeesSource::Adjacent), "T-SEES row 4: touching user zones see each other (Adjacent)");
    check(sees(p, kU3, kU1, SeesSource::Default), "T-SEES row 5: a far user zone sees by Default");
    check(sees(p, kA, kU3, SeesSource::Default), "T-SEES row 5: a stock zone sees a far user zone by Default");

    Fixture o = f;
    o.model.sees = {{kA, kB, VisSees::See}, {kU1, kU2, VisSees::Hide}};
    const VisPlan po = o.plan();
    check(sees(po, kA, kB, SeesSource::Override), "T-SEES row 2: a See override beats StockBits");
    check(hides(po, kU1, kU2, SeesSource::Override), "T-SEES row 2: a Hide override beats Adjacent");

    Fixture w = f;
    w.foreign_world = true;
    const VisPlan pw = w.plan();
    check(sees(pw, kA, kB, SeesSource::Adjacent) && sees(pw, kA, kC, SeesSource::Default),
          "T-SEES: foreign_world turns StockBits off (A->B Adjacent, A->C Default)");
}

void t_dec() {
    std::printf("== T-DEC ==\n");
    Fixture f;
    f.add_user(kU1, {0, 30, 0});
    f.add_user(kU4, {0, 60, 0}, VisZoneMode::AllVisible);
    const VisPlan p = f.plan();
    const u32 A = zone(p, kA), B = zone(p, kB), C = zone(p, kC), U1 = zone(p, kU1), U4 = zone(p, kU4);
    const u32 fill = first_fill(p);

    check(p.objects[obj(p, a0)].rule == Resolved::Baked && decide(p, A, 0, obj(p, a0)) && !decide(p, A, 0, obj(p, a1)) && decide(p, B, 0, obj(p, a1)),
          "T-DEC proven stock -> Baked; a Baked cell reads the remapped carried bit (1 and 0)");
    check(p.objects[obj(p, i1)].rule == Resolved::Always && decide(p, C, 0, obj(p, i1)), "T-DEC named (moved) -> Always: 1 where the carried bit is 0");
    check(p.objects[obj(p, a2)].rule == Resolved::Always && decide(p, C, 0, obj(p, a2)), "T-DEC added -> Always: 1 where the carried bit is 0");
    check(p.objects[obj(p, a3)].rule == Resolved::Always && decide(p, C, 0, obj(p, a3)), "T-DEC dynamic (the disc) -> Always: 1 where the carried bit is 0");
    {
        Fixture d = f;
        d.opt.dynamic_auto_baked = true;
        const VisPlan pd = d.plan();
        check(pd.objects[obj(pd, a3)].rule == Resolved::Baked && !decide(pd, C, 0, obj(pd, a3)), "T-DEC S2 option dynamic_auto_baked: the disc reads its carried bit");
    }
    {
        Fixture o = f;
        o.objects[3].open = true;
        o.rules = {{ActorNameHash{12}, VisRuleKind::Zones, {kB}}};
        const VisPlan po = o.plan();
        check(po.objects[obj(po, a1)].rule == Resolved::Always && decide(po, A, 0, obj(po, a1)) && has_finding(po, "VIS.RULE_IGNORED"),
              "T-DEC open object -> Always, its Zones rule ignored (VIS.RULE_IGNORED)");
    }
    {
        Fixture t = f;
        t.rules = {{ActorNameHash{11}, VisRuleKind::Zones, {kC}}};
        const VisPlan pt = t.plan();
        const u32 x = obj(pt, a0);
        check(pt.objects[x].rule == Resolved::Zones && !decide(pt, A, 0, x) && !decide(pt, B, 0, x),
              "T-DEC Zones(T): a prop tied to C reads 0 from A and B (neither sees C)");
        check(decide(pt, C, 0, x) && decide(pt, fill, 0, x), "T-DEC Zones(T): the tied prop reads 1 from C and from fill");
        check(decide(p, A, 0, obj(p, a0)), "T-DEC untied, the same prop reads 1 from A");
    }
    {
        Fixture t = f;
        t.rules = {{ActorNameHash{11}, VisRuleKind::Zones, {777}}};
        const VisPlan pt = t.plan();
        check(pt.objects[obj(pt, a0)].rule == Resolved::Always && decide(pt, C, 0, obj(pt, a0)) && has_finding(pt, "VIS.TIE_DANGLING"),
              "T-DEC a tie naming only a gone zone -> Always (VIS.TIE_DANGLING)");
    }
    {
        Fixture h = f;
        h.stock.bits[1] |= 1u << a1;   // A1 now lists B's prop, so A sees B by StockBits
        const VisPlan base = h.plan();
        h.model.sees = {{kA, kB, VisSees::Hide}};
        const VisPlan ph = h.plan();
        check(decide(base, A, 1, obj(base, a1)) && !decide(ph, A, 1, obj(ph, a1)),
              "T-DEC Baked hide branch: Hide(A->B) clears a carried 1 for an object centred in B");
        h.model.sees = {{kA, kC, VisSees::See}};
        const VisPlan ps = h.plan();
        check(!decide(base, A, 0, obj(base, m1)) && decide(ps, A, 0, obj(ps, m1)), "T-DEC Baked see branch: See(A->C) opens a carried 0 for an object centred in C");

        h.model.sees = {{kA, kB, VisSees::Hide}};
        h.model.stock = {{0, false, Obb{{-1, 0, 0}, {}, {5, 5, 5}}, VisZoneMode::Baked, ""}};
        const VisPlan pe = h.plan();
        const u32 Ae = zone(pe, kA);
        check(!pe.zones[Ae].geometry_as_carried && pe.zones[Ae].dims.x == 1 && decide(pe, Ae, 0, obj(pe, a1)),
              "T-DEC edited Baked zone: U_Z keeps what A's carried cells drew (a1), though RuleBit is 0");
        check(decide(pe, Ae, 0, obj(pe, m1)), "T-DEC edited Baked zone: RuleBit opens an object no carried A cell drew, located in C (seen by Default)");
    }
    {
        Fixture r = f;
        r.model.stock = {{0, false, std::nullopt, VisZoneMode::Rules, ""}};
        const VisPlan pr = r.plan();
        const u32 Ar = zone(pr, kA);
        check(decide(pr, Ar, 0, obj(pr, i0)), "T-DEC Rules: an object in no zone (L empty) reads 1");
        check(decide(pr, Ar, 0, obj(pr, a0)) && !decide(pr, Ar, 0, obj(pr, m1)), "T-DEC Rules: located in a seen zone -> 1; located only in an unseen zone -> 0");
        r.model.sees = {{kA, kB, VisSees::Hide}};
        r.stock.bits[2] = bits_of({L0, a1});
        const VisPlan pr2 = r.plan();
        check(!decide(pr2, zone(pr2, kA), 0, obj(pr2, a1)), "T-DEC Rules: Hide(A->B) hides B's prop from a Rules A");
    }
    check(decide(p, U4, 0, obj(p, a1)) && decide(p, fill, 0, obj(p, a1)), "T-DEC AllVisible user zone and fill read 1");
    check(decide(p, U1, 0, obj(p, a0)), "T-DEC user Rules zone: an object located in A, which U1 sees by Default, reads 1");
    check(!decide_row(p, A, 0, 1, 1) && decide_row(p, A, 1, 1, 1), "T-DEC light rule: a Baked cell reads the carried light bit");
    check(decide_row(p, U1, 0, 1, 1) && decide_row(p, U1, 0, 2, 0), "T-DEC light rule: lights read 1 outside Baked cells");
    check(decide_row(p, C, 0, 3, 0), "T-DEC regions: category 3 reads 1 in a cell whose carried region bit is 0");
    {
        Fixture s = f;
        s.opt.regions = RegionPolicy::Stock;
        s.opt.coverage = false;
        const VisPlan ps = s.plan();
        check(!decide_row(ps, zone(ps, kC), 0, 3, 0), "T-DEC regions: RegionPolicy::Stock keeps the carried 0");
    }
    {
        Fixture w = f;
        w.foreign_world = true;
        const VisPlan pw = w.plan();
        check(pw.zones[zone(pw, kA)].mode == VisZoneMode::Rules && pw.objects[obj(pw, m0)].rule == Resolved::Always
                  && pw.objects[obj(pw, a1)].rule == Resolved::Baked,
              "T-DEC foreign_world: stock zones Rules, category-0 rows Always, other stock rows Baked under Rules semantics");
    }
    {
        Fixture e = f;
        e.remap.open_every_cell = true;
        const VisPlan pe = e.plan();
        check(pe.objects[obj(pe, a0)].rule == Resolved::Always && pe.vacated_cells.size() == 4, "T-DEC OpenEveryCell: no positive proof, stock rows Always, every cell opened");
    }
}

std::vector<u32> row_bits(const VisPlan& p, std::initializer_list<Bit> rows) {
    std::vector<u32> w(p.string_words, 0u);
    for (Bit b : rows) {
        const u32 bit = p.categories[p.objects[obj(p, b)].obj.category].offset + p.objects[obj(p, b)].obj.index;
        w[bit / 32] |= 1u << (bit % 32);
    }
    return w;
}

void t_shadow() {
    std::printf("== T-SHADOW ==\n");
    Fixture f;
    f.add_user(kU1, {0, 30, 0});
    const VisPlan p = f.plan();
    const Result<VisibilityResource> r = encode_plan(p, f.opt);
    if (!check(r.ok(), "T-SHADOW: the fixture encodes")) return;
    const VisibilityResource& v = r.value();
    const u32 W = v.string_words;
    // Light 0's carried casters: a0, a1, m1; light 1's: m0. Non-Baked casters (Always): a2, a3, i1.
    const std::vector<u32> l0 = row_bits(p, {a0, a1, m1, a2, a3, i1}), l1 = row_bits(p, {m0, a2, a3, i1});
    int bad = 0, nonbaked = 0;
    for (u32 zi = 0; zi < p.zones.size(); ++zi) {
        const PlanZone& z = p.zones[zi];
        if (z.kind == ZoneKind::Stock && z.mode == VisZoneMode::Baked) continue;
        ++nonbaked;
        const u32* s = &v.shadow_bits[std::size_t(z.first_cell * 2 * W)];
        bad += !std::equal(l0.begin(), l0.end(), s) || !std::equal(l1.begin(), l1.end(), s + W);
    }
    check(nonbaked > 1 && bad == 0, "T-SHADOW: every non-Baked cell's strings == CasterUnion | non-Baked casters (" + std::to_string(bad) + " of "
                                        + std::to_string(nonbaked) + " differ)");
    const u32 A = zone(p, kA);
    const std::vector<u32> a0_l0 = row_bits(p, {a0}), a0_l1 = row_bits(p, {m0});
    const u32* s = &v.shadow_bits[std::size_t(p.zones[A].first_cell * 2 * W)];
    check(std::equal(a0_l0.begin(), a0_l0.end(), s) && std::equal(a0_l1.begin(), a0_l1.end(), s + W), "T-SHADOW: a Baked cell keeps its remapped strings");
}

bool region_bits_all_ones(const VisibilityResource& v) {
    const auto c = v.categories[codecs::kRegionCategory];
    for (u64 cell = 0; cell < v.cell_count(); ++cell) {
        for (u32 i = 0; i < c.count; ++i) {
            if (!codecs::visibility_bit(v, cell, codecs::kRegionCategory, i)) return false;
        }
    }
    return true;
}

bool starts(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

BuildFaults g_cli_faults;

void t_self() {
    std::printf("== T-SELF ==\n");
    Fixture f;
    f.add_user(kU1, {0, 30, 0});
    const VisPlan p = f.plan();
    const Result<VisibilityResource> r = encode_plan(p, f.opt);
    const bool built = r.ok();
    check(built && !codecs::visibility_regions_at(r.value(), {500, 500, 500}).empty() && region_bits_all_ones(r.value()),
          "T-SELF built: encode passes; a point outside every stock region still has a region (catch-all); category 3 all ones");
    if (!built) return;
    const VisibilityResource& good = r.value();
    check(self_check(p, f.opt, good).empty(), "T-SELF: the built PVS passes C1-C5");

    VisibilityResource bad = good;
    bad.categories[codecs::kActorCategory].offset += 1;
    check(starts(self_check(p, f.opt, bad), "C1"), "T-SELF C1 tripped: a category offset off the cumulative layout");
    bad = good;
    bad.volumes[0].half.x = std::nanf("");
    check(starts(self_check(p, f.opt, bad), "C2"), "T-SELF C2 tripped: a non-finite volume");
    bad = good;
    for (u32 i = 0; i < p.zones.size(); ++i) {
        if (p.zones[i].kind == ZoneKind::Fill || p.zones[i].kind == ZoneKind::Slab) bad.volumes[i].half = {0.06f, 0.06f, 0.06f};
    }
    check(starts(self_check(p, f.opt, bad), "C3"), "T-SELF C3 tripped: fill and slabs shrunk leave points in no cell");
    bad = good;
    const u32 always_bit = p.categories[codecs::kActorCategory].offset + 2;   // a2, added -> Always
    bad.bits[0] &= ~(1u << always_bit);
    check(starts(self_check(p, f.opt, bad), "C4"), "T-SELF C4 tripped: an always-visible object cleared in one cell");
    bad = good;
    bad.regions.pop_back();
    check(starts(self_check(p, f.opt, bad), "C4"), "T-SELF C4 tripped: the catch-all region missing");
    {
        BuildFaults dropped = g_cli_faults;
        dropped.no_catchall_region = true;
        set_build_faults(dropped);
        const Result<VisibilityResource> rd = encode_plan(f.plan(), f.opt);
        set_build_faults(g_cli_faults);
        check(!rd.ok() && !rd.diagnostics().empty() && rd.diagnostics()[0].message.find("C4: the catch-all region is missing") != std::string::npos,
              "T-SELF C4 refuses a plan that dropped the catch-all although category 3 did not grow");
    }
    bad = good;
    bad.cascade_rows.push_back({1, 1, 1});
    check(starts(self_check(p, f.opt, bad), "C5"), "T-SELF C5 tripped: a table the decoder cannot close");

    BuildOptions tight = f.opt;
    tight.max_cells = 2;
    const Result<VisibilityResource> rc = encode_plan(p, tight);
    check(!rc.ok() && !rc.diagnostics().empty() && rc.diagnostics()[0].code == "VIS.ALL_VISIBLE" && rc.diagnostics()[0].message.find("C2") != std::string::npos,
          "T-SELF encode refuses past max_cells (VIS.ALL_VISIBLE naming C2)");
    tight = f.opt;
    tight.max_regions = 1;
    check(!encode_plan(p, tight).ok(), "T-SELF encode refuses past max_regions (1 carried region + the catch-all > 1)");
    {
        Fixture huge = f;
        huge.objects[2].index = 1u << 30;
        check(!plan_visibility(huge.inputs(), huge.opt).ok(), "T-SELF plan refuses an object row index no string could hold (C2)");
    }
    tight = f.opt;
    tight.max_bytes = 256;
    check(!encode_plan(p, tight).ok(), "T-SELF encode refuses past max_bytes before allocating");
}

std::vector<u8> build_bytes(const BuildInputs& in, const BuildOptions& opt) {
    const Result<VisPlan> p = plan_visibility(in, opt);
    if (!p.ok()) return {};
    const Result<VisibilityResource> r = encode_plan(p.value(), opt);
    return r.ok() ? codecs::encode_visibility_resource(r.value()) : std::vector<u8>{};
}

void t_det() {
    std::printf("== T-DET ==\n");
    Fixture f;
    f.add_user(kU1, {0, 30, 0});
    f.add_user(kU2, {0, 40, 0});
    f.add_user(kU3, {0, 200, 0}, VisZoneMode::AllVisible);
    f.model.stock = {{0, false, std::nullopt, VisZoneMode::Baked, "Arena"}, {2, false, std::nullopt, VisZoneMode::Rules, ""}};
    f.model.sees = {{kA, kC, VisSees::See}, {kU1, kU2, VisSees::Hide}, {kU2, kB, VisSees::Hide}};
    f.rules = {{ActorNameHash{11}, VisRuleKind::Zones, {kB, kU1}}, {ActorNameHash{12}, VisRuleKind::Always, {}}};
    const std::vector<u8> first = build_bytes(f.inputs(), f.opt);
    const std::vector<u8> again = build_bytes(f.inputs(), f.opt);
    Fixture s = f;
    std::mt19937 rng(7);
    std::shuffle(s.objects.begin(), s.objects.end(), rng);
    std::shuffle(s.rules.begin(), s.rules.end(), rng);
    std::reverse(s.model.user.begin(), s.model.user.end());
    std::reverse(s.model.stock.begin(), s.model.stock.end());
    std::reverse(s.model.sees.begin(), s.model.sees.end());
    const std::vector<u8> shuffled = build_bytes(s.inputs(), s.opt);
    check(!first.empty() && first == again, "T-DET: identical bytes on rerun (" + std::to_string(first.size()) + " bytes)");
    check(!first.empty() && first == shuffled, "T-DET: identical bytes with objects, rules, zones, edits and overrides shuffled");
}

// A random plan: carried PVS, edits, user zones, overrides, objects (with duplicates) and rules.
struct RandomCase {
    VisibilityResource         stock;
    VisZoneModel               model;
    std::vector<VisObjectRule> rules;
    BuildInputs                in;
};

RandomCase random_case(u32 seed) {
    std::mt19937 rng(seed);
    const auto pick = [&](u32 n) { return n == 0 ? 0u : u32(rng() % n); };
    const auto real = [&](double lo, double hi) { return f32(lo + (hi - lo) * (double(rng()) / 4294967296.0)); };
    const auto chance = [&](u32 percent) { return pick(100) < percent; };
    const auto about_z = [&](double degrees) {
        const double h = degrees * 3.14159265358979323846 / 360.0;
        return Quat{0.f, 0.f, f32(std::sin(h)), f32(std::cos(h))};
    };
    RandomCase c;
    VisibilityResource& v = c.stock;
    const u32 volumes = 1 + pick(4);
    for (u32 i = 0; i < volumes; ++i) {
        v.volumes.push_back({{real(-50, 50), real(-10, 10), real(-50, 50)}, chance(30) ? about_z(real(0, 90)) : Quat{}, {real(2, 10), real(2, 6), real(2, 10)}});
        v.grids.push_back({1 + pick(3), 1 + pick(2), 1 + pick(3)});
    }
    const u32 counts[7] = {pick(6), pick(4), pick(3), pick(3), pick(21), pick(3), pick(11)};
    u32 next = 0;
    for (int k = 0; k < 7; ++k) {
        v.categories[k] = {next, counts[k]};
        next += counts[k];
    }
    for (u32 i = 0; i < counts[3]; ++i) v.regions.push_back({{real(-50, 50), 0, real(-50, 50)}, {}, {real(5, 40), 20, real(5, 40)}});
    v.string_words = (next + 31) / 32 + pick(2);
    if (v.string_words == 0) v.string_words = 1;
    v.shadow_lights = pick(3);
    const u64 cells = v.cell_count();
    for (u64 i = 0; i < cells * v.string_words; ++i) v.bits.push_back(rng() & rng());
    for (u64 i = 0; i < cells * v.shadow_lights * v.string_words; ++i) v.shadow_bits.push_back(rng() & rng() & rng());

    c.in.remap = identity_remap(v);
    if (chance(20)) c.in.remap.appended_actors = 1 + pick(2);
    for (u32 n = pick(3); n > 0; --n) {
        const std::size_t k = std::array<std::size_t, 3>{0, 4, 6}[pick(3)];
        if (v.categories[k].count) c.in.remap.vacated.push_back({k, pick(v.categories[k].count)});
    }
    c.in.remap.open_every_cell = chance(8);
    if (chance(40)) c.in.counts.actors = counts[4] + c.in.remap.appended_actors + pick(3);
    if (chance(40)) c.in.counts.light_rows = counts[1] + pick(3);
    if (chance(40)) c.in.counts.static_instances = counts[6] + pick(3);
    if (chance(20)) c.in.counts.mesh_rows = counts[0] + pick(2);
    c.in.foreign_world = chance(15);

    std::vector<VisZoneId> ids;
    for (u32 i = 0; i < volumes; ++i) {
        const u32 roll = pick(10);
        if (roll < 6) {
            ids.push_back(kVisStockZoneBit | i);
            continue;
        }
        VisStockZoneEdit e{i, roll == 6, std::nullopt, VisZoneMode(pick(3)), ""};
        if (roll == 7) e.box = Obb{{v.volumes[i].centre.x + real(-3, 3), v.volumes[i].centre.y, v.volumes[i].centre.z}, v.volumes[i].rotation, v.volumes[i].half};
        c.model.stock.push_back(e);
        if (!e.deleted) ids.push_back(kVisStockZoneBit | i);
    }
    for (u32 n = pick(4); n > 0; --n) {
        const VisZoneId id = 1000 + rng() % 100000;
        if (std::find(ids.begin(), ids.end(), id) != ids.end()) continue;
        ids.push_back(id);
        c.model.user.push_back({id, "u", {{real(-60, 60), real(-10, 10), real(-60, 60)}, chance(30) ? about_z(real(0, 90)) : Quat{}, {real(1, 15), real(1, 6), real(1, 15)}},
                                chance(25) ? VisZoneMode::AllVisible : VisZoneMode::Rules});
    }
    for (u32 n = pick(6); n > 0 && ids.size() > 1; --n) {
        const VisZoneId from = ids[pick(u32(ids.size()))], to = ids[pick(u32(ids.size()))];
        if (from != to) c.model.sees.push_back({from, to, chance(50) ? VisSees::See : VisSees::Hide});
    }
    u64 actor = 1;
    for (std::size_t k : {std::size_t(0), std::size_t(4), std::size_t(6)}) {
        const u32 rows = counts[k] + (k == 4 ? c.in.remap.appended_actors : 0) + pick(2);
        for (u32 i = 0; i < rows; ++i) {
            for (u32 copies = chance(10) ? 2 : 1; copies > 0; --copies) {
                if (chance(15)) continue;
                BuildObject o;
                o.category = u8(k);
                o.index = i;
                o.actor = chance(80) ? ActorNameHash{actor++} : ActorNameHash{};
                const VisibilityBox& near = v.volumes[pick(volumes)];
                o.bounds = chance(10) ? Obb{{900, 0, 900}, {}, {1, 1, 1}}
                                      : Obb{{near.centre.x + real(-8, 8), near.centre.y + real(-3, 3), near.centre.z + real(-8, 8)}, {}, {real(0.2f, 3), real(0.2f, 3), real(0.2f, 3)}};
                const u32 roll = pick(10);
                o.origin = roll < 7 ? ObjectOrigin::Stock : roll < 9 ? ObjectOrigin::Named : ObjectOrigin::Added;
                if (o.origin == ObjectOrigin::Stock) o.stock_index = i;
                o.dynamic = chance(10);
                o.open = chance(5);
                c.in.objects.push_back(o);
                if (o.actor != ActorNameHash{} && chance(25)) {
                    VisObjectRule r{o.actor, chance(30) ? VisRuleKind::Always : VisRuleKind::Zones, {}};
                    if (r.kind == VisRuleKind::Zones) {
                        for (u32 t = 1 + pick(2); t > 0; --t) r.zones.push_back(chance(85) && !ids.empty() ? ids[pick(u32(ids.size()))] : 424242);
                        std::sort(r.zones.begin(), r.zones.end());
                        r.zones.erase(std::unique(r.zones.begin(), r.zones.end()), r.zones.end());
                    }
                    c.rules.push_back(r);
                }
            }
        }
    }
    std::sort(c.rules.begin(), c.rules.end(), [](const auto& a, const auto& b) { return a.actor < b.actor; });
    c.in.reachable = {{-70, -20, -70}, {70, 20, 70}};
    return c;
}

void t_enc() {
    std::printf("== T-ENC ==\n");
    int plans = 0, refused = 0, bit_mismatches = 0;
    u64 bits_compared = 0;
    std::string first_bad;
    for (u32 seed = 1; seed <= 60; ++seed) {
        RandomCase c = random_case(seed);
        c.in.stock = &c.stock;
        c.in.zones = &c.model;
        c.in.rules = c.rules;
        for (BuildObject& o : c.in.objects) o.still = (o.index + seed) % 2 == 0;
        const BuildOptions opt;
        const Result<VisPlan> p = plan_visibility(c.in, opt);
        if (!p.ok()) {
            ++refused;
            if (first_bad.empty()) first_bad = "seed " + std::to_string(seed) + " plan: " + (p.diagnostics().empty() ? "?" : p.diagnostics()[0].message);
            continue;
        }
        const Result<VisibilityResource> r = encode_plan(p.value(), opt);
        if (!r.ok()) {
            ++refused;
            if (first_bad.empty()) first_bad = "seed " + std::to_string(seed) + " encode: " + (r.diagnostics().empty() ? "?" : r.diagnostics()[0].message);
            continue;
        }
        ++plans;
        const VisPlan& plan = p.value();
        const VisibilityResource& v = r.value();
        for (u32 zi = 0; zi < plan.zones.size(); ++zi) {
            const u64 n = plan.zones[zi].cells;
            for (u64 cell = 0; cell < n; ++cell) {
                for (std::size_t k = 0; k < codecs::kVisibilityCategories; ++k) {
                    for (u32 i = 0; i < v.categories[k].count; ++i) {
                        ++bits_compared;
                        if (codecs::visibility_bit(v, plan.zones[zi].first_cell + cell, k, i) == decide_row(plan, zi, cell, k, i)) continue;
                        if (++bit_mismatches == 1) {
                            first_bad = "seed " + std::to_string(seed) + " zone " + std::to_string(zi) + " cell " + std::to_string(cell) + " cat "
                                        + std::to_string(k) + " row " + std::to_string(i);
                        }
                    }
                }
            }
        }
    }
    check(refused == 0, "T-ENC: 60 random plans plan and encode (self-check passes) [" + std::to_string(refused) + " refused] " + first_bad);
    check(plans > 0 && bit_mismatches == 0, "T-ENC: encoded bits == decide_row over " + std::to_string(bits_compared) + " bits of " + std::to_string(plans)
                                                + " plans (" + std::to_string(bit_mismatches) + " differ) " + first_bad);
}

double ms_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// Every row of categories 0/4/6 as a stock object with bounds near a volume centre, 5% of them added.
std::vector<BuildObject> placed_objects(const VisibilityResource& v) {
    std::vector<BuildObject> out;
    std::mt19937 rng(99);
    for (std::size_t k : {std::size_t(0), std::size_t(4), std::size_t(6)}) {
        for (u32 i = 0; i < v.categories[k].count; ++i) {
            BuildObject o;
            o.category = u8(k);
            o.index = i;
            o.actor = ActorNameHash{(u64(k) << 32) | (i + 1)};
            const VisibilityBox near = v.volumes.empty() ? VisibilityBox{} : v.volumes[rng() % v.volumes.size()];
            o.bounds = {{near.centre.x + f32(int(rng() % 9) - 4), near.centre.y, near.centre.z + f32(int(rng() % 9) - 4)}, {}, {1, 1, 1}};
            o.origin = rng() % 20 == 0 ? ObjectOrigin::Added : ObjectOrigin::Stock;
            if (o.origin == ObjectOrigin::Stock) o.stock_index = i;
            out.push_back(o);
        }
    }
    return out;
}

Aabb volumes_aabb(const VisibilityResource& v) {
    if (v.volumes.empty()) return {};
    Aabb b{{1e30f, 1e30f, 1e30f}, {-1e30f, -1e30f, -1e30f}};
    for (const VisibilityBox& x : v.volumes) {
        // World half extents of the OBB: each axis of the rotation matrix weighted by the half extents.
        const double qx = x.rotation.x, qy = x.rotation.y, qz = x.rotation.z, qw = x.rotation.w;
        const double m[3][3] = {{1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy - qz * qw), 2 * (qx * qz + qy * qw)},
                                {2 * (qx * qy + qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz - qx * qw)},
                                {2 * (qx * qz - qy * qw), 2 * (qy * qz + qx * qw), 1 - 2 * (qx * qx + qy * qy)}};
        f32 e[3];
        for (int r = 0; r < 3; ++r) e[r] = f32(std::fabs(m[r][0]) * x.half.x + std::fabs(m[r][1]) * x.half.y + std::fabs(m[r][2]) * x.half.z);
        b.lo = {std::min(b.lo.x, x.centre.x - e[0]), std::min(b.lo.y, x.centre.y - e[1]), std::min(b.lo.z, x.centre.z - e[2])};
        b.hi = {std::max(b.hi.x, x.centre.x + e[0]), std::max(b.hi.y, x.centre.y + e[1]), std::max(b.hi.z, x.centre.z + e[2])};
    }
    return b;
}

struct Timed {
    bool   ok{};
    double plan_ms{}, encode_ms{};
    double pair_ms{}, pair_cover_ms{};   // plan and encode, and the coverage run right after them, of the quietest run
    u64    bytes{};
    std::string why;
};

// Best of three of plan and of encode, production options.
Timed time_build(const VisibilityResource& stock, const std::vector<BuildObject>& objects, const BuildOptions& opt) {
    VisZoneModel model;
    BuildInputs in;
    in.stock = &stock;
    in.remap = identity_remap(stock);
    in.objects = objects;
    in.zones = &model;
    in.reachable = volumes_aabb(stock);
    Timed t{.ok = true, .plan_ms = 1e30, .encode_ms = 1e30, .pair_ms = 1e30, .pair_cover_ms = 1e30};
    for (int run = 0; run < 3; ++run) {
        auto start = std::chrono::steady_clock::now();
        const Result<VisPlan> p = plan_visibility(in, opt);
        const double plan_ms = ms_since(start);
        if (!p.ok()) return {.why = p.diagnostics().empty() ? "plan" : p.diagnostics()[0].message};
        start = std::chrono::steady_clock::now();
        const Result<VisibilityResource> r = encode_plan(p.value(), opt);
        const double encode_ms = ms_since(start);
        if (!r.ok()) return {.why = r.diagnostics().empty() ? "encode" : r.diagnostics()[0].message};
        start = std::chrono::steady_clock::now();
        (void)build_coverage(stock.volumes, volumes_aabb(stock), CoverageSettings{});
        const double cover_ms = ms_since(start);
        t.plan_ms = std::min(t.plan_ms, plan_ms);
        t.encode_ms = std::min(t.encode_ms, encode_ms);
        if (plan_ms + encode_ms + cover_ms < t.pair_ms + t.pair_cover_ms) {
            t.pair_ms = plan_ms + encode_ms;
            t.pair_cover_ms = cover_ms;
        }
        t.bytes = codecs::encode_visibility_resource(r.value()).size();
    }
    return t;
}

void s8_synthetic() {
    std::printf("== S8 synthetic: a plan at max_bytes ==\n");
    // 62 volumes of 4x4x4 cells (3968, leaving max_cells room for fill), 8188 objects (256 words), 6 shadow lights: about 29 MB of strings.
    VisibilityResource v;
    std::mt19937 rng(5);
    for (int i = 0; i < 62; ++i) {
        v.volumes.push_back({{f32(i % 8) * 40.f, 0, f32(i / 8) * 40.f}, {}, {20, 10, 20}});
        v.grids.push_back({4, 4, 4});
    }
    const u32 counts[7] = {2000, 60, 20, 8, 2900, 0, 3200};
    u32 next = 0;
    for (int k = 0; k < 7; ++k) {
        v.categories[k] = {next, counts[k]};
        next += counts[k];
    }
    for (int i = 0; i < 8; ++i) v.regions.push_back({{f32(i) * 40.f, 0, 140}, {}, {20, 10, 160}});
    v.string_words = (next + 31) / 32 + 1;
    v.shadow_lights = 6;
    for (u64 i = 0; i < v.cell_count() * v.string_words; ++i) v.bits.push_back(rng() & rng());
    for (u64 i = 0; i < v.cell_count() * v.shadow_lights * v.string_words; ++i) v.shadow_bits.push_back(rng() & rng() & rng());
    const Timed t = time_build(v, placed_objects(v), BuildOptions{});
    char line[200];
    std::snprintf(line, sizeof line, "S8 synthetic at the cap: plan %.1f ms + encode %.1f ms, %.1f MB (bound 2000 ms, 32 MB) %s", t.plan_ms, t.encode_ms,
                  double(t.bytes) / (1 << 20), t.why.c_str());
    check(t.ok && t.plan_ms + t.encode_ms <= 2000.0 && t.bytes <= (32u << 20), line);
}

std::string hex(u64 v) {
    char buffer[24];
    std::snprintf(buffer, sizeof buffer, "0x%016llX", static_cast<unsigned long long>(v));
    return buffer;
}

std::vector<u8> stock_pvs(const fs::path& corpus, const std::string& level) {
    const fs::path dir = corpus / "CGVisibilityResourceWin10";
    fs::path file = dir / (level + ".bin");
    if (!fs::exists(file)) file = dir / (hex(static_cast<u64>(rad_hash(level))) + ".bin");
    if (!fs::exists(file)) return {};
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    return bytes.has_value() ? bytes.value() : std::vector<u8>{};
}

void roster(const fs::path& corpus) {
    std::printf("== S8 roster: identity rebuild and production build times ==\n");
    const auto entries = persist::read_level_roster(fs::path(ECHO_SOURCE_DIR) / "registry" / "level_roster.tsv");
    if (!check(entries.has_value(), "R: the level roster reads")) return;
    std::printf("| level | cells | words | shadow lights | objects | plan ms | of which coverage ms | encode ms | output KB |\n|---|---:|---:|---:|---:|---:|---:|---:|---:|\n");
    int levels = 0, identical = 0, built = 0;
    double arena = -1, arena_cover = -1, dyson = -1, largest_ms = -1;
    u64 largest_bytes = 0;
    std::string largest, failures;
    for (const persist::RosterEntry& e : entries.value()) {
        const std::vector<u8> bytes = stock_pvs(corpus, e.name);
        const Result<VisibilityResource> pvs = codecs::decode_visibility_resource(bytes);
        if (!pvs.has_value()) continue;
        ++levels;
        const VisibilityResource& stock = pvs.value();

        VisZoneModel model;
        BuildInputs in;
        in.stock = &stock;
        in.remap = identity_remap(stock);
        in.zones = &model;
        BuildOptions s2;
        s2.dynamic_auto_baked = s2.open_as_baked = true;
        s2.coverage = false;
        s2.regions = RegionPolicy::Stock;
        if (build_bytes(in, s2) == bytes) ++identical;
        else failures += " identity:" + e.name;

        const std::vector<BuildObject> objects = placed_objects(stock);
        const Timed t = time_build(stock, objects, BuildOptions{});
        if (!t.ok) {
            failures += " build:" + e.name + "(" + t.why + ")";
            std::printf("| %s | %llu | %u | %u | %zu | refused: %s |\n", e.name.c_str(), (unsigned long long)stock.cell_count(), stock.string_words,
                        stock.shadow_lights, objects.size(), t.why.c_str());
            continue;
        }
        ++built;
        const double ms = t.plan_ms + t.encode_ms;
        std::printf("| %s | %llu | %u | %u | %zu | %.1f | %.1f | %.1f | %.0f |\n", e.name.c_str(), (unsigned long long)stock.cell_count(), stock.string_words,
                    stock.shadow_lights, objects.size(), t.plan_ms, t.pair_cover_ms, t.encode_ms, double(t.bytes) / 1024);
        if (e.name == "mpl_arena_a") {
            arena = t.pair_ms;
            arena_cover = t.pair_cover_ms;
        }
        if (e.name == "mpl_combat_dyson") dyson = ms;
        if (t.bytes > largest_bytes) {
            largest_bytes = t.bytes;
            largest = e.name;
            largest_ms = ms;
        }
    }
    check(levels > 0 && identical == levels, "R identity: plan + encode with the identity remap and S2 options == stock bytes on " + std::to_string(identical) + "/"
                                                 + std::to_string(levels) + failures);
    check(built == levels, "R build: the production build passes the self-check on " + std::to_string(built) + "/" + std::to_string(levels));
    char line[160];
    // S8's 50 ms for arena is mostly coverage (VZ2F); this packet's share is the plan beyond coverage plus the encode.
    std::snprintf(line, sizeof line, "R time S8: mpl_arena_a %.1f ms = coverage %.1f + planner/encoder %.1f (share bound 15 ms)", arena, arena_cover, arena - arena_cover);
    check(arena >= 0 && arena - arena_cover <= 15.0, line);
    std::snprintf(line, sizeof line, "R time S8: mpl_combat_dyson %.1f ms (budget 200 ms)", dyson);
    check(dyson >= 0 && dyson <= 200.0, line);
    std::snprintf(line, sizeof line, "R time: largest output %s (%.0f KB) %.1f ms (bound 2000 ms)", largest.c_str(), double(largest_bytes) / 1024, largest_ms);
    check(largest_ms >= 0 && largest_ms <= 2000.0, line);
}

// Two or more 6 x 4 x 6 m rooms in a row along x, closed on every side, with 0.2 m walls between them.
struct Rooms {
    VisZoneModel             model;
    std::vector<OracleTriangle> walls;
    std::vector<BuildObject> objects;
    int                      count;

    void box(Vec3 lo, Vec3 hi) {
        const f32 e[2][3] = {{lo.x, lo.y, lo.z}, {hi.x, hi.y, hi.z}};
        for (int axis = 0; axis < 3; ++axis) {
            for (int side = 0; side < 2; ++side) {
                const auto corner = [&](int u, int v) {
                    f32 p[3];
                    p[axis] = e[side][axis];
                    p[(axis + 1) % 3] = e[u][(axis + 1) % 3];
                    p[(axis + 2) % 3] = e[v][(axis + 2) % 3];
                    return OraclePoint{p[0], p[1], p[2]};
                };
                const OraclePoint a = corner(0, 0), b = corner(1, 0), c = corner(1, 1), d = corner(0, 1);
                walls.push_back(side ? OracleTriangle{a, b, c, false, true} : OracleTriangle{a, c, b, false, true});
                walls.push_back(side ? OracleTriangle{a, c, d, false, true} : OracleTriangle{a, d, c, false, true});
            }
        }
    }
    // door: width and height of the opening in every inner wall, 0 for none. Odd walls have it at the other end.
    Rooms(int n, f32 width, f32 height) : count(n) {
        model.automatic = true;
        const f32 end = 6.f * n;
        box({-0.2f, -0.2f, -0.2f}, {end + 0.2f, 0, 6.2f});
        box({-0.2f, 4, -0.2f}, {end + 0.2f, 4.2f, 6.2f});
        box({-0.2f, 0, -0.2f}, {0, 4, 6.2f});
        box({end, 0, -0.2f}, {end + 0.2f, 4, 6.2f});
        box({0, 0, -0.2f}, {end, 4, 0});
        box({0, 0, 6}, {end, 4, 6.2f});
        for (int i = 1; i < n; ++i) {
            const f32 x = 6.f * i;
            const f32 z0 = i % 2 ? 0.5f : 5.5f - width, z1 = z0 + width;
            if (width == 0) {
                box({x - 0.1f, 0, 0}, {x + 0.1f, 4, 6});
                continue;
            }
            box({x - 0.1f, 0, 0}, {x + 0.1f, 4, z0});
            box({x - 0.1f, 0, z1}, {x + 0.1f, 4, 6});
            box({x - 0.1f, height, z0}, {x + 0.1f, 4, z1});
        }
        for (int i = 0; i < n; ++i) {
            BuildObject o;
            o.category = 6;
            o.index = static_cast<u32>(i);
            o.actor = ActorNameHash{100u + i};
            o.bounds = at(6.f * i + 3, 1, 3, 0.5f);
            o.origin = ObjectOrigin::Added;
            o.still = true;
            objects.push_back(o);
        }
    }
    void draw_zones() {
        for (int i = 0; i < count; ++i)
            model.user.push_back({VisZoneId(kU1 + i), "Room " + std::to_string(i + 1), {{6.f * i + 3, 2, 3}, {}, {3, 2, 3}}, VisZoneMode::Rules});
    }
    BuildInputs inputs() const {
        BuildInputs in;
        in.objects = objects;
        in.zones = &model;
        in.walls = walls;
        in.automatic = model.automatic.value_or(false);
        in.reachable = {{0, 0, 0}, {6.f * count, 4, 6}};
        return in;
    }
    // Whether the shipped file draws the object in room `object` for a player standing in room `player`.
    bool drawn(int player, int object) const {
        Result<VisPlan> p = plan_visibility(inputs(), {});
        if (!p.ok()) return false;
        Result<VisibilityResource> r = encode_plan(p.value(), {});
        if (!check(r.ok(), "T-AUTO encodes")) return false;
        bool any = false;
        for (u32 z : zones_at(p.value(), {6.f * player + 1.5f, 1.7f, 4.5f})) any |= decide_row(p.value(), z, 0, 6, static_cast<u32>(object));
        return any;
    }
};

bool drawn_at(const VisibilityResource& r, Vec3 eye, u8 category, u32 index) {
    return std::ranges::any_of(codecs::visibility_cells_at(r, eye), [&](u64 cell) { return codecs::visibility_bit(r, cell, category, index); });
}

// Zones a user draws in a stock level: a Hall that hides the Room with a1 in it, the two overlapping from x = 7 to 8.
void t_cells() {
    Fixture f;
    f.objects[3].still = true;
    f.model.user = {{kU1, "Hall", {{4, 0, 0}, {}, {4, 5, 5}}, VisZoneMode::Rules},
                    {kU2, "Room", {{10, 0, 0}, {}, {3, 2, 2}}, VisZoneMode::Rules},
                    {kU3, "Window", {{7, 3, 0}, {}, {1, 1, 1}}, VisZoneMode::Rules}};
    f.model.sees = {{kU1, kU2, VisSees::Hide}, {kU3, kU2, VisSees::See}};
    const auto shipped = [&] {
        BuildInputs in = f.inputs();
        in.reach_as_stock = true;
        Result<VisPlan> p = plan_visibility(in, f.opt);
        return encode_plan(p.value(), f.opt);
    };
    const Result<VisibilityResource> cut = shipped();
    if (!check(cut.ok(), "T-CELLS overlapping rooms encode")) return;
    check(!drawn_at(cut.value(), {7, -3, 0}, 4, 1), "T-CELLS a hidden room's object is gone from the zone around it");
    check(drawn_at(cut.value(), {7.5f, 0, 0}, 4, 1), "T-CELLS the room the player stands in is never hidden");
    check(drawn_at(cut.value(), {7, 3, 0}, 4, 1), "T-CELLS See wins over the surrounding zone's Hide");

    int other = 0;
    for (int i = 0; i < 400; ++i) {
        const Vec3 eye{(i % 2 ? -4.9f : 8.1f) + (i % 2 ? 4.8f : 6.8f) * (i % 20) / 19, -4.9f + 9.8f * (i / 20) / 19, 1};
        for (u32 a = 0; a < 2; ++a) other += drawn_at(cut.value(), eye, 4, a) != drawn_at(f.stock, eye, 4, a);
    }
    check(other == 0, "T-CELLS outside the rooms the stock cells draw what they did (" + std::to_string(other) + " differ)");
    check(cut.value().cell_count() < 40, "T-CELLS only the cells at the rooms are cut: " + std::to_string(cut.value().cell_count()) + " cells");
}

void t_imported() {
    Rooms r(2, 0, 0);
    r.model.automatic = std::nullopt;
    r.draw_zones();
    r.model.sees.push_back({kU1, kU1 + 1, VisSees::Hide});
    r.objects[1].bounds = at(9, 1, 3, 1.5f);   // a 2 m crate on the floor, with the margin the gather adds
    r.objects[1].bounds_margin = 0.5f;
    check(!r.drawn(0, 1) && r.drawn(1, 1), "T-IMPORT an imported object on the hidden room's floor is hidden");
    r.objects[1].bounds.pos.y = 0.5f;
    check(r.drawn(0, 1), "T-IMPORT one that sticks out of the room stays visible");
}

// The Room's zone reaches 0.2 m into the wall it shares with the Hall.
void t_shared_wall() {
    for (const f32 gap : {0.f, 1.f}) {
        Rooms r(2, 0, 0);
        r.model.automatic = std::nullopt;
        r.draw_zones();
        r.model.user[0].box = {{(5.9f - gap) / 2, 2, 3}, {}, {(5.9f - gap) / 2, 2, 3}};
        r.model.user[1].box = {{8.95f, 2, 3}, {}, {3.05f, 2, 3}};
        r.model.sees.push_back({kU1, kU1 + 1, VisSees::Hide});
        BuildObject wall = r.objects[1];
        wall.index = 2;
        wall.actor = ActorNameHash{102};
        wall.bounds = {{6, 2, 3}, {}, {0.6f, 2.4f, 3.4f}};
        wall.bounds_margin = 0.5f;
        r.objects.push_back(wall);
        r.objects[1].bounds = at(9, 1, 3, 1.5f);
        r.objects[1].bounds_margin = 0.5f;
        check(r.drawn(0, 2) && !r.drawn(0, 1), "T-WALL the wall between two rooms stays, the crate behind it goes, zone ending " + std::to_string(int(gap)) + " m from the wall");
    }
}

// Only zones were drawn: far from them the level's own cells ship as they are, movers and regions included.
void t_stock_kept() {
    Fixture f;
    f.add_user(kU1, {0, 100, 0});
    f.add_user(kU2, {20, 100, 0});
    f.model.sees = {{kU1, kU2, VisSees::Hide}, {kU2, kU1, VisSees::Hide}};
    for (BuildObject& o : f.objects) o.origin = ObjectOrigin::Stock;
    BuildInputs in = f.inputs();
    in.reach_as_stock = in.regions_as_stock = true;
    const Result<VisibilityResource> far_away = encode_plan(plan_visibility(in, f.opt).value(), f.opt);
    check(far_away.ok() && far_away.value().string_words == f.stock.string_words && std::ranges::equal(f.stock.bits, std::span(far_away.value().bits).first(f.stock.bits.size())),
          "T-STOCKCELLS rooms drawn elsewhere leave every stock cell as it is");

    // Stock zone B hides the Room over a floor that reaches into B, a mover and a crate.
    Fixture h;
    h.model.user = {{kU1, "Room", {{0, 0, 0}, {}, {4, 4, 4}}, VisZoneMode::Rules}};
    h.model.sees = {{kB, kU1, VisSees::Hide}};
    h.stock.bits[2] = bits_of({m0, a0, a1, a3});
    for (BuildObject& o : h.objects) o.still = o.category == 4 && !o.dynamic;
    h.objects[2].bounds = {{0, 0, 0}, {}, {0.5f, 0.5f, 0.5f}};
    h.objects[3].bounds = {{0, -3, 0}, {}, {8, 0.1f, 1}};
    BuildInputs room = h.inputs();
    room.reach_as_stock = room.regions_as_stock = true;
    const Result<VisibilityResource> kept = encode_plan(plan_visibility(room, h.opt).value(), h.opt);
    const auto drawn = [&](u32 row) { return kept.ok() && drawn_at(kept.value(), {12, 0, 0}, 4, row); };
    check(!drawn(0) && drawn(1) && drawn(3), "T-STOCKCELLS a stock zone that hides a room drops its crate, not the floor reaching out nor what moves");
}

void t_auto() {
    for (const bool draw : {false, true}) {
        const std::string how = draw ? "drawn zones: " : "no zones drawn: ";
        const auto rooms = [&](int n, f32 w, f32 h) {
            Rooms r(n, w, h);
            if (draw) r.draw_zones();
            return r;
        };
        const Rooms closed = rooms(2, 0, 0);
        check(!closed.drawn(0, 1) && !closed.drawn(1, 0) && closed.drawn(0, 0) && closed.drawn(1, 1), "T-AUTO " + how + "a wall hides the next room, both ways");
        for (const auto& [w, h] : {std::pair{1.f, 2.f}, std::pair{2.f, 3.f}}) {
            const Rooms door = rooms(2, w, h);
            check(door.drawn(0, 1) && door.drawn(1, 0), "T-AUTO " + how + "a " + std::to_string(int(w)) + " x " + std::to_string(int(h)) + " m door keeps the next room visible");
        }
        const Rooms chain = rooms(4, 1, 2);
        check(chain.drawn(0, 1) && chain.drawn(1, 2) && chain.drawn(2, 3), "T-AUTO " + how + "neighbours in a chain of rooms see each other");
        check(!chain.drawn(0, 3), "T-AUTO " + how + "the far end of a chain with doors at opposite ends is hidden");
    }

    Rooms chosen(2, 0, 0);
    chosen.draw_zones();
    chosen.model.sees.push_back({kU1, kU1 + 1, VisSees::See});
    check(chosen.drawn(0, 1) && !chosen.drawn(1, 0), "T-AUTO the user's Sees beats a wall, for that direction only");
    Rooms hidden(2, 1, 2);
    hidden.draw_zones();
    hidden.model.sees.push_back({kU1, kU1 + 1, VisSees::Hide});
    check(!hidden.drawn(0, 1) && hidden.drawn(1, 0), "T-AUTO the user's Hidden beats an open door");

    Rooms moving(2, 0, 0);
    moving.objects[1].still = false;
    check(moving.drawn(0, 1), "T-AUTO an object that may move stays visible");
    Rooms sticking_out(2, 0, 0);
    sticking_out.objects[1].bounds.half = {500, 0.5f, 0.5f};
    check(sticking_out.drawn(0, 1), "T-AUTO an object reaching past the zones stays visible");

    // Off, the user's own Hide still takes the still objects of a drawn room away, and only those.
    Rooms by_hand(3, 0, 0);
    by_hand.model.automatic = std::nullopt;
    by_hand.draw_zones();
    check(by_hand.drawn(0, 1), "T-ROOMS nothing is hidden until the user says so, walls or not");
    by_hand.model.sees.push_back({kU1, kU1 + 1, VisSees::Hide});
    by_hand.objects.push_back(by_hand.objects[1]);
    by_hand.objects.back().index = 3;
    by_hand.objects.back().still = false;
    check(!by_hand.drawn(0, 1) && by_hand.drawn(1, 1) && by_hand.drawn(2, 1) && by_hand.drawn(0, 2) && by_hand.drawn(0, 3),
          "T-ROOMS a hidden room's still object is gone from that zone alone, a movable one stays");

    // Off: what the gather found out about walls and still objects changes nothing.
    Fixture f;
    f.add_user(kU1, {30, 0, 0});
    const auto bytes = [&](bool walls_known) {
        BuildInputs in = f.inputs();
        if (walls_known) {
            in.walls = Rooms(2, 0, 0).walls;
            for (BuildObject& o : in.objects) o.still = true;
        }
        Result<VisPlan> p = plan_visibility(in, f.opt);
        Result<VisibilityResource> r = encode_plan(p.value(), f.opt);
        return codecs::encode_visibility_resource(r.value());
    };
    check(bytes(true) == bytes(false), "T-AUTO off: the visibility bytes do not change");

    Rooms many(128, 1, 2);
    many.draw_zones();
    const auto t0 = std::chrono::steady_clock::now();
    Result<VisPlan> p = plan_visibility(many.inputs(), {});
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!p.ok()) std::printf("  %s\n", p.diagnostics()[0].message.c_str());
    check(p.ok() && p.value().rule_zones >= 128 && ms < 2000, "T-AUTO 128 rooms plan in under 2 s: " + std::to_string(int(ms)) + " ms, "
                                                                   + std::to_string(p.ok() ? p.value().rule_zones : 0) + " zones");
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    fs::path corpus = echo::test::corpus_dir();
    bool synthetic_only = false;
    BuildFaults faults;
    const std::pair<const char*, bool BuildFaults::*> levers[] = {
        {"adjacent_overrides_stockbits", &BuildFaults::adjacent_overrides_stockbits}, {"sees_default_hidden", &BuildFaults::sees_default_hidden},
        {"stockbits_inverted", &BuildFaults::stockbits_inverted},                     {"hide_override_ignored", &BuildFaults::hide_override_ignored},
        {"baked_edited_drops_union", &BuildFaults::baked_edited_drops_union},         {"rules_ignores_unlocated", &BuildFaults::rules_ignores_unlocated},
        {"light_closed_nonbaked", &BuildFaults::light_closed_nonbaked},               {"shadow_zero_nonbaked", &BuildFaults::shadow_zero_nonbaked},
        {"tie_ignored", &BuildFaults::tie_ignored},                                   {"dangling_tie_hides", &BuildFaults::dangling_tie_hides},
        {"dynamic_baked", &BuildFaults::dynamic_baked},                               {"custom_baked", &BuildFaults::custom_baked},
        {"no_catchall_region", &BuildFaults::no_catchall_region},                     {"regions_stock_bits", &BuildFaults::regions_stock_bits},
        {"skip_selfcheck", &BuildFaults::skip_selfcheck},                             {"catch_all_only_when_grown", &BuildFaults::catch_all_only_when_grown}};
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--synthetic") synthetic_only = true;
        else if (arg == "--corpus" && i + 1 < argc) corpus = argv[++i];
        else if (arg == "--inject" && i + 1 < argc) {
            const std::string name = argv[++i];
            const auto it = std::find_if(std::begin(levers), std::end(levers), [&](const auto& l) { return name == l.first; });
            if (it == std::end(levers)) {
                std::printf("unknown lever %s\n", name.c_str());
                return 2;
            }
            faults.*(it->second) = true;
        }
    }
    g_cli_faults = faults;
    set_build_faults(faults);
    t_sees();
    t_dec();
    t_shadow();
    t_self();
    t_det();
    t_enc();
    t_cells();
    t_imported();
    t_shared_wall();
    t_stock_kept();
    t_auto();
    s8_synthetic();
    if (!synthetic_only) roster(corpus);
    std::printf("%s (%d/%d checks failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures, g_checks);
    return g_failures == 0 ? 0 : 1;
}
