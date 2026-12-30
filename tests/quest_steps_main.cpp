// QUEST-QS1: the step rules for F2, F3, F5s, F6 (b, c), F13 and F14 (QUEST_PLAN rev 3 §4.3).
//
// Fixture checks (no corpus): each family's (a), (b) and (c), and both step orderings through an order spy:
// a group whose (a) holds never reaches convert, and a group whose (b) finds a candidate never reaches drop.
// Corpus checks (PC bucket via --corpus, Quest bucket beside it or via --quest; both read-only):
//   M1 identity: a material is (a) with no entry exactly when every row it draws with ships on Quest.
//   M2 held-out: each shared shaderset a material twin draws with is removed from the capability; the (b) pick
//      must keep the stock pass, blend and baked-lighting class on >= 90% of the twins; misses are FALLBACK.
//   M6 a stand-in shows no picture that is not the PC material's own or neutral.
//   M3 totality: every PC stock material resolves to (a) or (b); 0 unresolved, 0 (c).
//   S1 every PC static-instance table is (a) with its bytes unchanged.
// Mutants (each must FAIL its check): ignore-capability (M1), random-row (M2), skip-a and skip-b (the order checks).
// QUEST-PARITY Q1: PB* the project's own banks under F13 (Android record, per-sound entries, the Quest id stop naming
// Regenerate sound ids, bus reroutes); QI* the Quest id memo, with the cold read timed on --quest-packages (or
// ECHO_QUEST_PACKAGES). Mutants: project-bank-not-exempt (PB1), skip-quest-ids (PB2).
#include <echo/bakes/gi_fit.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_coverage.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/codecs/wwise_bank_write.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/quest_wwise_ids.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_carry.hpp>
#include <echo/quest/steps_material.hpp>
#include <echo/quest/steps_texture.hpp>
#include <echo/quest/texture_quest_import.hpp>
#include "test_paths.hpp"
#include "../src/quest/emit_detail.hpp"
#include "../src/quest/material_look.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <numbers>
#include <random>
#include <set>
#include <string>
#include <vector>

using namespace echo;
using namespace echo::quest;
using codecs::DrawVertexLayout;
using codecs::ShadersetRowKey;
namespace fs = std::filesystem;

namespace {

int         g_failures = 0;
std::string g_mutant;
fs::path    g_scratch;

struct MapRows final : RowSource {
    std::map<AssetKey, std::vector<u8>> rows;
    platform::Platform platform() const noexcept override { return platform::Platform::Win10; }
    bool has(u64 type, u64 name) const noexcept override { return rows.contains({type, name}); }
    Result<std::vector<u8>> read(u64 type, u64 name) const override {
        const auto at = rows.find({type, name});
        return at != rows.end() ? Result<std::vector<u8>>(at->second) : Result<std::vector<u8>>(std::vector<Diagnostic>{{Severity::Blocking, "TEST.NO_ROW", "no such row", "", std::nullopt}});
    }
    std::vector<u64> names_of(u64) const override { return {}; }
};

void check(bool ok, const std::string& id, const std::string& what) {
    std::printf("%s %s: %s\n", ok ? "PASS" : "FAIL", id.c_str(), what.c_str());
    if (!ok) ++g_failures;
}

const EmitContext& no_context() {   // the QS1 rules never read the context
    alignas(EmitContext) static unsigned char storage[sizeof(EmitContext)]{};
    return *reinterpret_cast<const EmitContext*>(storage);
}

u64 type_of(std::string_view name, bool sidecar = false) {
    for (const FamilyType& t : quest_family_types())
        if (t.sidecar == sidecar && t.name == name) return t.win10;
    std::printf("FAIL setup: no census type %.*s\n", static_cast<int>(name.size()), name.data());
    std::exit(1);
}

std::vector<u8> read_file(const fs::path& path) {
    std::error_code ec;
    const auto      size = fs::file_size(path, ec);
    std::vector<u8> bytes(ec ? 0 : static_cast<std::size_t>(size));
    std::ifstream   in(path, std::ios::binary);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return bytes;
}

fs::path named(const fs::path& corpus, const char* type, u64 name) {
    char stem[32];
    std::snprintf(stem, sizeof stem, "0x%016llX.bin", static_cast<unsigned long long>(name));
    return corpus / type / stem;
}

u64 file_key(const fs::path& file) {
    const std::string stem = file.stem().string();
    return stem.rfind("0x", 0) == 0 ? std::strtoull(stem.c_str(), nullptr, 16) : static_cast<u64>(rad_hash(stem));
}

std::size_t count_rule(const ConversionReport& report, std::string_view rule) {
    return static_cast<std::size_t>(std::ranges::count_if(report.entries(), [&](const ConversionEntry& e) { return e.rule == rule; }));
}

// ── The order spy: T/F same() result, A apply_same, B convert with a candidate, b convert without, C drop.
class OrderSpy final : public StepRule {
public:
    OrderSpy(const StepRule& inner, std::string& log) : inner_(inner), log_(log) {}
    Family family() const noexcept override { return inner_.family(); }
    bool same(const EmitRow& r, const EmitContext& c) const override {
        const bool s = inner_.same(r, c);
        log_ += s ? 'T' : 'F';
        return s;
    }
    Status apply_same(EmitGroup& g, const EmitContext& c) const override {
        log_ += 'A';
        return inner_.apply_same(g, c);
    }
    std::optional<Status> convert(EmitGroup& g, const EmitContext& c, ConversionReport& r) const override {
        std::optional<Status> s = inner_.convert(g, c, r);
        log_ += s ? 'B' : 'b';
        return s;
    }
    Status drop(EmitGroup& g, const EmitContext& c, ConversionReport& r) const override {
        log_ += 'C';
        return inner_.drop(g, c, r);
    }

private:
    const StepRule& inner_;
    std::string&    log_;
};

// run_steps, or under a skip mutant a runner that breaks one ordering, so the order checks can be shown to fail.
Status run_ordered(const StepRule& rule, EmitGroup& group, ConversionReport& report) {
    if (g_mutant == "skip-a") {
        if (std::optional<Status> s = rule.convert(group, no_context(), report)) return *s;
        return rule.drop(group, no_context(), report);
    }
    if (g_mutant == "skip-b") {
        if (std::ranges::all_of(group, [&](const EmitRow& r) { return rule.same(r, no_context()); })) return rule.apply_same(group, no_context());
        return rule.drop(group, no_context(), report);
    }
    return run_steps(rule, group, no_context(), report);
}

// A valid trace: every same() true then A only; or a false same(), then B; or a false same(), then b then C.
bool order_ok(const std::string& log) {
    const std::size_t steps = log.find_first_not_of("TF");
    if (steps == std::string::npos) return false;
    const std::string head = log.substr(0, steps), tail = log.substr(steps);
    if (head.find('F') == std::string::npos) return tail == "A";
    return tail == "B" || tail == "bC";
}

struct OrderRun {
    std::string      log;
    ConversionReport report;
    Status           status;
};

OrderRun run_spied(const StepRule& rule, EmitGroup& group) {
    OrderRun out;
    const OrderSpy spy(rule, out.log);
    out.status = run_ordered(spy, group, out.report);
    return out;
}

std::string trace(const OrderRun& r) { return "trace " + r.log + ", " + std::to_string(r.report.entries().size()) + " entries"; }

// ── Wwise bank fixtures: BKHD, then HIRC with one event (type 4) item per id and one sound (type 2) item.
std::vector<u8> fake_bank(std::initializer_list<u32> events) {
    std::vector<u8> b(16, 0);
    auto put32 = [&](u32 v) { b.insert(b.end(), reinterpret_cast<const u8*>(&v), reinterpret_cast<const u8*>(&v) + 4); };
    b.insert(b.end(), {'B', 'K', 'H', 'D'});
    put32(8);
    put32(134);
    put32(0);
    b.insert(b.end(), {'H', 'I', 'R', 'C'});
    put32(static_cast<u32>(4 + (events.size() + 1) * 13));
    put32(static_cast<u32>(events.size() + 1));
    b.push_back(2);
    put32(8);
    put32(0x5150D000u);
    put32(0);
    for (const u32 e : events) {
        b.push_back(4);
        put32(8);
        put32(e);
        put32(0);
    }
    return b;
}

// The light a wall gets on Quest from a PC picture, first texel of the written one. `value` is what each slice holds.
std::optional<float> exported_light(u32 slices, bool volume, const std::function<float(u32 slice)>& value, std::optional<u32> sets,
                                    std::array<std::int8_t, 3> facing = {}, u32 width = 8) {
    constexpr u32 kHeight = 8, kRgba16f = 10;
    const u64     name = 0x11647;
    std::vector<u16> texels;
    for (u32 slice = 0; slice < slices; ++slice) texels.insert(texels.end(), std::size_t{width} * kHeight * 4, codecs::float_to_half(value(slice)));
    const std::span<const u8> bytes(reinterpret_cast<const u8*>(texels.data()), texels.size() * 2);
    const Result<codecs::TextureResource> pc = volume ? codecs::texture_volume_resource(kRgba16f, width, kHeight, slices, bytes)
                                                      : codecs::texture_array_resource(kRgba16f, width, kHeight, slices, 1, bytes);
    std::vector<u8> resource, gpu;
    std::string     error;
    if (!pc.ok() || !codecs::author_texture(pc.value(), resource, gpu, error)) return std::nullopt;
    const std::unordered_map<u64, u32> lightmap_sets{{name, sets.value_or(0)}};
    TextureStepInputs                  in;
    if (sets) in.lightmap_sets = &lightmap_sets;
    const std::unordered_map<u64, LightMapFacing> facings{{name, {width, kHeight, std::vector(std::size_t{width} * kHeight * sets.value_or(0), facing)}}};
    in.light_map_facing = &facings;
    std::vector<EmitGroup>     groups{{{type_of("cgtextureresource"), name, resource}, {type_of("cgtextureresource", true), name, gpu}}};
    std::vector<BudgetTexture> budget;
    ConversionReport           report;
    if (!run_texture_steps(groups, no_context(), report, in, budget).ok() || groups[0].size() < 2) return std::nullopt;
    const auto header = parse_quest_texture_header(groups[0][0].bytes);
    if (!header.ok() || header.value().quest_format != kQuestRawRgba16F || header.value().width != width || groups[0][1].bytes.size() < 8) return std::nullopt;
    u16 green;
    std::memcpy(&green, groups[0][1].bytes.data() + 2, 2);
    return codecs::half_to_float(green);
}

// A copy of a depth fail material showed the arena's shield only where something covered it: the pass, the mix and the sides come from the PC material.
void draw_state_checks() {
    const DrawState hidden_symbol{3, 7}, adding{2, 1}, solid{1, 0}, cutout{10, 15};
    check(stand_in_state({2, 7}, hidden_symbol, false) == DrawState{2, 7}, "DS1", "a shield copied from a depth fail material is no depth fail material");
    check(stand_in_state({3, 1}, adding, false) == DrawState{3, 1} && stand_in_state({11, 7}, hidden_symbol, true) == DrawState{2, 7}, "DS2",
          "a pass Quest draws stays; one it lacks becomes the plain see-through pass");
    check(stand_in_state({2, 12}, hidden_symbol, true) == DrawState{2, 7} && stand_in_state({2, 12}, hidden_symbol, false) == DrawState{2, 8} &&
              stand_in_state({2, 7}, adding, true) == DrawState{2, 1}, "DS3", "the mix is the nearest one the shader writes the alpha for");
    check(stand_in_state({12, 0}, {1, 0}, false) == DrawState{2, 1}, "DS5", "heat haze becomes a faint glow, never a solid plate");
    check(stand_in_state({2, 1}, solid, false) == DrawState{2, 1} && stand_in_state({1, 0}, cutout, true) == solid && stand_in_state({10, 15}, hidden_symbol, true) == DrawState{2, 7},
          "DS4", "a glow on a solid shader still adds, a solid wall gets no holes, and a cut-out decal keeps its outline");
}

void fixture_checks() {
    const u64 bank_t = type_of("CWWiseSoundBankResource"), anim_t = type_of("canimsetresource");
    const u64 trigger_t = type_of("CR15TriggerCR"), gun_t = type_of("CR15NetGunCR"), static_t = type_of("CGStaticInstanceResource");

    QuestStockTwins twins;
    twins.add_bank(0x100, fake_bank({1, 2, 3}));
    twins.add_bank(0x200, fake_bank({7, 8}));
    twins.add_animset(0x300, {9, 9, 9});
    check(wwise_bank_events(twins.banks.at(0x100)) == std::vector<u32>{1, 2, 3}, "W1", "the bank parser reads the HIRC event items and skips the sound item");

    CarryInputs in;
    in.twins = &twins;
    const std::unique_ptr<StepRule> audio = make_carry_rule(Family::F13, in, "fixture");

    {   // a twin holding every event: (a), the Quest bytes, no entry, convert never ran
        EmitGroup g{{bank_t, 0x100, fake_bank({1, 2})}};
        OrderRun r = run_spied(*audio, g);
        check(r.status.ok() && order_ok(r.log) && r.log.back() == 'A' && r.report.entries().empty() && g[0].bytes == twins.banks.at(0x100),
              "O1", "F13 twin bank holding every event is (a): swapped, no entry, no (b) (" + trace(r) + ")");
    }
    {   // a PC-only bank whose events all exist in one Quest bank: (b) to that bank, drop never ran
        EmitGroup g{{bank_t, 0x999, fake_bank({7, 8})}};
        OrderRun r = run_spied(*audio, g);
        check(r.status.ok() && order_ok(r.log) && r.log.back() == 'B' && count_rule(r.report, "QS.AUDIO.NEAREST_BANK") == 1 &&
                  r.report.entries().size() == 1 && g.size() == 1 && g[0].bytes == twins.banks.at(0x200),
              "O2", "F13 PC-only bank covered by a Quest bank is (b) NEAREST_BANK, no (c) (" + trace(r) + ")");
    }
    {   // one event no Quest bank holds: (c), the bank left out, the entry names the event
        EmitGroup g{{bank_t, 0x998, fake_bank({1, 2, 42})}};
        OrderRun r = run_spied(*audio, g);
        const bool names = r.report.entries().size() == 1 && r.report.entries()[0].rule == "QS.AUDIO.SILENT" &&
                           render_entry(r.report.entries()[0]).find("event 0x0000002A") != std::string::npos;
        check(r.status.ok() && order_ok(r.log) && r.log.ends_with("bC") && names && g.empty(), "O3",
              "F13 missing event is (c): bank dropped, one SILENT entry naming event 0x0000002A (" + trace(r) + ")");
    }
    {   // a twin missing an event the level plays falls to (b)/(c), never a silent swap
        EmitGroup g{{bank_t, 0x100, fake_bank({1, 2, 3})}};
        CarryInputs plays = in;
        plays.referenced_events = [](u64) { return std::vector<u32>{1, 8}; };
        const std::unique_ptr<StepRule> rule = make_carry_rule(Family::F13, plays, "fixture");
        OrderRun r = run_spied(*rule, g);
        check(r.status.ok() && order_ok(r.log) && count_rule(r.report, "QS.AUDIO.SILENT") == 1 && g.empty(), "O3b",
              "F13 twin lacking a referenced event is not (a); event 8 is in another bank, so one event is named silent (" + trace(r) + ")");
    }

    const std::unique_ptr<StepRule> anim = make_carry_rule(Family::F14, in, "fixture");
    {
        EmitGroup g{{anim_t, 0x300, {1, 2}}};
        OrderRun r = run_spied(*anim, g);
        check(r.status.ok() && order_ok(r.log) && r.log.back() == 'A' && r.report.entries().empty() && g[0].bytes == std::vector<u8>{9, 9, 9},
              "O4", "F14 animset with a twin is (a): swapped, no entry (" + trace(r) + ")");
    }
    {
        EmitGroup g{{anim_t, 0x301, {1, 2}}};
        OrderRun r = run_spied(*anim, g);
        const bool entry = r.report.entries().size() == 1 && r.report.entries()[0].rule == "QS.ANIM.CARRY_PC" && r.report.entries()[0].unverified;
        check(r.status.ok() && order_ok(r.log) && r.log.back() == 'B' && entry && g[0].bytes == std::vector<u8>{1, 2}, "O5",
              "F14 PC-only animset keeps its PC bytes with one unverified CARRY_PC entry, no (c) (" + trace(r) + ")");
    }

    {   // X-1: the Quest game registers the F2 types with the PC data layout, so an F2 row is carried unchanged with one unverified
        // entry; a type libr15_check marks absent is dropped
        EmitGroup g{{trigger_t, 0x10, {1}}};
        ConversionReport report;
        const Status s = run_carry_steps(g, no_context(), report, in, "fixture");
        check(s.ok() && g.size() == 1 && g[0].bytes == std::vector<u8>{1} && report.entries().size() == 1 &&
                  report.entries()[0].rule == "QS.F2.ENGINE_CARRY" && report.entries()[0].unverified &&
                  report.entries()[0].reason.find("PC data layout") != std::string::npos,
              "F2a", "F2 row the Quest game registers with the PC data layout is carried unchanged with one unverified QS.F2.ENGINE_CARRY entry");
        CarryInputs absent = in;
        absent.engine_absent.insert(trigger_t);
        const std::unique_ptr<StepRule> rule = make_carry_rule(Family::F2, absent, "fixture");
        EmitGroup g2{{trigger_t, 0x10, {1}}};
        OrderRun r = run_spied(*rule, g2);
        check(r.status.ok() && order_ok(r.log) && r.log.ends_with("bC") && g2.empty() && count_rule(r.report, "QS.F2.ENGINE_ABSENT") == 1,
              "O6", "F2 engine-absent type is (c) only after (b) found nothing, one ENGINE_ABSENT entry (" + trace(r) + ")");
    }
    {   // Q9b: the stock runtime leaves a combat type with no Quest type out; the nevr runtime carries it
        const EmitGroup guns{{gun_t, 0x11, {1}}, {gun_t, 0x12, {2}}};
        EmitGroup stock = guns;
        ConversionReport stock_report;
        const Status stock_status = run_carry_steps(stock, no_context(), stock_report, in, "fixture");
        const bool needs_nevr = stock_report.entries().size() == 2 && std::ranges::all_of(stock_report.entries(), [](const ConversionEntry& e) {
                                    return e.rule == "QS.F3.NEEDS_NEVR" && !e.unverified;
                                });
        check(stock_status.ok() && stock.empty() && needs_nevr, "F3a", "stock runtime: F3 combat rows with no Quest type left out, one QS.F3.NEEDS_NEVR entry each");

        CarryInputs nevr = in;
        nevr.runtime = TargetRuntime::Nevr;
        EmitGroup carried = guns;
        ConversionReport report;
        const Status s = run_carry_steps(carried, no_context(), report, nevr, "fixture");
        const bool qc = report.entries().size() == 2 && std::ranges::all_of(report.entries(), [](const ConversionEntry& e) {
                            return e.rule == "QS.F3.COMBAT_CARRY" && e.unverified && render_entry(e).find("(QC)") != std::string::npos;
                        });
        check(s.ok() && carried.size() == 2 && carried[0].bytes == std::vector<u8>{1} && carried[1].bytes == std::vector<u8>{2} && qc, "F3a",
              "nevr runtime: F3 combat rows carried as-is, each listed unverified until the combat port (QC)");
    }

    {   // L1: a PC light map loses the PC shader's division by pi once; one that is Quest's already, and a light volume, keep their values
        struct Row { const char* what; u32 slices; bool volume; std::optional<u32> sets; float want; float light = 4.f; u32 width = 8; };
        constexpr float kLight = 4.f, kFlat = 2.16494f;   // kFlat: what the PC shader makes of five slices of 1
        for (const Row& r : {Row{"five slices a set", 10, false, 2, kLight * kFlat / std::numbers::pi_v<float>},
                             Row{"four slices a set, no surface", 8, false, 2, kLight / std::numbers::pi_v<float>},
                             Row{"Quest's one slice a set", 2, false, 2, kLight},
                             Row{"a light volume", 8, true, std::nullopt, kLight},
                             Row{"a dim light volume 6 wide, neither compressed nor widened", 8, true, std::nullopt, .25f, .25f, 6}}) {
            const std::optional<float> got = exported_light(r.slices, r.volume, [&](u32) { return r.light; }, r.sets, {}, r.width);
            check(got && std::abs(*got - r.want) < 0.03f * r.want, "L1", std::string(r.what) + ": light " + std::to_string(got.value_or(-1.f)) + ", want " + std::to_string(r.want));
        }
    }

    {   // L2: four slices are the average light and its direction, along +y here: a surface gets what PC's shader gives it for the way it faces
        const auto slice = [](u32 n) { return std::array{1.f, .75f, .5f, .5f}[n % 4]; };
        for (const auto& [what, facing] : {std::pair{"towards the light", std::array<std::int8_t, 3>{0, 127, 0}}, std::pair{"across it", std::array<std::int8_t, 3>{127, 0, 0}},
                                           std::pair{"away from it", std::array<std::int8_t, 3>{0, -127, 0}}}) {
            const float want = bakes::gi4_evaluate(1.f, {0, .5f, 0}, {facing[0] / 127.f, facing[1] / 127.f, facing[2] / 127.f}) / std::numbers::pi_v<float>;
            const std::optional<float> got = exported_light(8, false, slice, 2, facing);
            check(got && std::abs(*got - want) < 0.01f, "L2", std::string("a surface facing ") + what + ": light " + std::to_string(got.value_or(-1.f)) + ", want " + std::to_string(want));
        }
    }

    {   // C1: a copied picture ships no row under a name of the Quest game, where it would replace the game's own bytes
        constexpr u64 kPicture = 0x7E570001, kMaterial = 0x7E570002, kModel = 0x7E570003, kLevel = 0x7E570004;
        const auto bytes_of = [](std::initializer_list<u64> ids) {
            std::vector<u8> out(ids.size() * 8);
            std::memcpy(out.data(), ids.begin(), out.size());
            return out;
        };
        std::vector<u8> header(256);
        const auto put = [&header](std::size_t at, u32 v) { std::memcpy(header.data() + at, &v, 4); };
        std::fill_n(header.begin(), 128, u8{0xFF});   // no streamed levels but the first
        std::memcpy(header.data(), &kLevel, 8);
        for (const auto& [at, v] : {std::pair{128, ~0u}, {196, 2048u}, {200, 2048u}, {204, 1u}, {232, 2048u}, {236, 2048u}, {240, 1u}, {244, 16u}}) put(at, v);
        const u64 texture = type_of("cgtextureresource"), material = type_of("CGMaterialResource"), model = type_of("CGInstancedModelResource"), level = type_of("RawTexturePackfile");
        const std::vector<std::pair<AssetKey, std::vector<u8>>> stock{{{texture, kPicture}, header}, {{type_of("cgtextureresource", true), kPicture}, {1}},
                                                                      {{material, kMaterial}, bytes_of({kPicture})}, {{level, kLevel}, {1}}};
        MapRows pc, quest;
        for (const auto& [key, bytes] : stock) {
            pc.rows[key] = bytes;
            quest.rows[{emit::android_type(key.first).value_or(0), key.second}] = bytes;
        }
        std::vector<emit::Unit> units(1);
        units[0].family = Family::F5;
        units[0].rows.push_back({model, kModel, bytes_of({kMaterial})});
        const std::vector<CarryItem> outside{{{texture, kPicture}, Family::F7, CarryOutcome::Reference, {}, false}, {{material, kMaterial}, Family::F6, CarryOutcome::Reference, {}, false}};
        std::vector<emit::Unit> shared = units;   // the model is in another level of the map too, which draws the game's material
        const Result<emit::PictureCopies> kept = emit::copy_large_pictures(shared, outside, pc, quest, {}, {}, {kModel});
        check(kept.ok() && shared.size() == 1 && shared[0].rows[0].bytes == units[0].rows[0].bytes, "C1", "a model two levels of the map ship keeps its material");
        const Result<emit::PictureCopies> made = emit::copy_large_pictures(units, outside, pc, quest, {});
        std::size_t pictures = 0, taken = 0;
        for (const emit::Unit& u : units) {
            for (const EmitRow& r : u.quest_rows) taken += quest.has(r.type, r.name);
            for (const EmitRow& r : u.rows) {
                taken += quest.has(emit::android_type(r.type).value_or(0), r.name);
                if (r.type != texture) continue;
                ++pictures;
                for (const u64 name : emit::streamed_levels_of(r.bytes)) taken += quest.has(emit::android_type(level).value_or(0), name);
            }
        }
        check(made.ok() && pictures == 1 && taken == 0, "C1", "one copied picture and no row under a name of the Quest game (got " + std::to_string(pictures) + " and " + std::to_string(taken) + ")");
    }

    {   // F5s: a table the codec round-trips is (a); with the layout unproven every prop goes AS_DYNAMIC
        codecs::StaticInstanceResource table;
        table.assets.push_back({0xA11, 0, 1, codecs::kNoLightmapPage});
        table.instances.push_back({0xAC7, 0, 0, 0, 0, 0});
        table.shadersets.push_back({0x5E7, 0});
        table.actor_set.push_back(0xAC7);
        Result<std::vector<u8>> bytes = codecs::encode_static_instance_resource(table);
        check(bytes.ok(), "S0", "fixture static table with one prop encodes");
        if (bytes.ok()) {
            const u64 sidecar_t = type_of("CGStaticInstanceResource", true);
            std::vector<DynamicPlacement> placements;
            CarryInputs st = in;
            st.static_model_of = [](u64 actor, u32 slot) -> std::optional<u64> { return actor == 0xAC7 && slot == 0 ? std::optional<u64>(0xA11) : std::nullopt; };
            st.placements = &placements;
            const std::unique_ptr<StepRule> proven = make_carry_rule(Family::F5s, st, "fixture");
            EmitGroup g{{static_t, 0x20, bytes.value()}, {sidecar_t, 0x20, {0, 0, 0, 0}}};
            OrderRun r = run_spied(*proven, g);
            check(r.status.ok() && order_ok(r.log) && r.log.back() == 'A' && r.report.entries().empty() && g.size() == 2 && g[0].bytes == bytes.value(),
                  "O7", "F5s proven layout (QUEST_QT1) is (a): bytes unchanged, no entry (" + trace(r) + ")");
            st.static_layout_proven = false;
            const std::unique_ptr<StepRule> unproven = make_carry_rule(Family::F5s, st, "fixture");
            EmitGroup g2{{static_t, 0x20, bytes.value()}, {sidecar_t, 0x20, {0, 0, 0, 0}}};
            OrderRun r2 = run_spied(*unproven, g2);
            check(r2.status.ok() && order_ok(r2.log) && r2.log.back() == 'B' && g2.empty() && count_rule(r2.report, "QS.STATIC.AS_DYNAMIC") == 1 &&
                      r2.report.entries().size() == 1 && placements == std::vector<DynamicPlacement>{{0xAC7, 0xA11}},
                  "O8", "F5s AS_DYNAMIC: the prop becomes CModelCR + CTransformCR on actor 0xAC7 with model 0xA11, one (b) entry (" + trace(r2) + ")");
        }
    }
}

// ── The corpus: every material's draws, each with the row it draws with (the static tables' run rows for an
//    instanced model, the scene's +2888 record for a mesh list).
codecs::MeshVertexElement mesh_element(const codecs::MeshListVertexElement& e) {
    return {e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step};
}

struct Corpus {
    std::map<u64, std::vector<u8>>                    materials;
    std::map<u64, std::vector<DrawVertexLayout>>      draws;
    std::set<u64>                                     pc_shadersets;
};

Corpus load_pc(const fs::path& pc) {
    Corpus c;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(pc / "CGMaterialResourceWin10", ec)) c.materials[file_key(e.path())] = read_file(e.path());
    for (const auto& e : fs::directory_iterator(pc / "CGShaderSetResourceWin10", ec)) c.pc_shadersets.insert(file_key(e.path()));

    std::map<u64, std::vector<ShadersetRowKey>> model_rows;
    for (const auto& e : fs::directory_iterator(pc / "CGStaticInstanceResourceWin10", ec)) {
        Result<codecs::StaticInstanceResource> si = codecs::decode_static_instance_resource(read_file(e.path()));
        if (!si.ok()) continue;
        for (const codecs::StaticInstanceAsset& a : si.value().assets) {
            std::vector<ShadersetRowKey>& rows = model_rows[a.model];
            if (!rows.empty()) continue;
            for (u32 r = 0; r < a.shaderset_row_count && a.first_shaderset + r < si.value().shadersets.size(); ++r) {
                const codecs::KeyValue64& row = si.value().shadersets[a.first_shaderset + r];
                rows.push_back({row.key, static_cast<u32>(row.value & 0xFFFFFFFFu)});
            }
        }
    }
    for (const auto& e : fs::directory_iterator(pc / "CGInstancedModelResourceWin10", ec)) {
        const u64 model = file_key(e.path());
        const auto rows = model_rows.find(model);
        if (rows == model_rows.end()) continue;
        const std::vector<u8> header = read_file(e.path());
        Result<codecs::MeshImage> image = codecs::decode_mesh_image(header, read_file(pc / "0xE7A8AB5CEAEF49CB" / e.path().filename()));
        Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
        if (!image.ok() || !facts.ok()) continue;
        const auto& res = image.value().resource;
        const codecs::ModelLoadFacts& f = facts.value();
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= f.shaderset_materials.size() || s >= rows->second.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                c.draws[f.materials[f.shaderset_materials[s]]].push_back({model, d, res.vertex_buffers[mesh.vertex_buffer].elements, rows->second[s]});
            }
        }
    }
    for (const auto& e : fs::directory_iterator(pc / "CGSceneResourceWin10", ec)) {
        Result<codecs::SceneResource> scene = codecs::decode_scene_resource(read_file(e.path()));
        codecs::MeshListReader list;
        std::string error;
        if (!scene.ok() || !list.decode(read_file(pc / "CGMeshListResourceWin10" / e.path().filename()),
                                        read_file(pc / "0xE642BFB1ABCF76DF" / e.path().filename()), error))
            continue;
        const codecs::SceneResource& sc = scene.value();
        const auto& res = list.resource();
        for (const auto& mesh : res.meshes) {
            for (u32 d = mesh.draw_first; d < mesh.draw_first + mesh.draw_count && d < res.draws.size(); ++d) {
                const u32 s = res.draws[d].shaderset_index;
                if (s >= sc.table_2888.size() || mesh.vertex_buffer >= res.vertex_buffers.size()) continue;
                const u8* record = sc.table_2888[s].data();
                u64 shaderset = 0;
                u32 element = 0, material_row = 0;
                std::memcpy(&shaderset, record, 8);
                std::memcpy(&element, record + 16, 4);
                std::memcpy(&material_row, record + 20, 4);
                if (shaderset == 0 || material_row >= sc.symbols_2832.size() || !c.pc_shadersets.contains(shaderset)) continue;
                DrawVertexLayout layout{file_key(e.path()), d, {}, {shaderset, element}};
                for (const auto& v : res.vertex_buffers[mesh.vertex_buffer].elements) layout.elements.push_back(mesh_element(v));
                c.draws[sc.symbols_2832[material_row]].push_back(std::move(layout));
            }
        }
    }
    return c;
}

class VsCache {
public:
    explicit VsCache(fs::path pc) : pc_(std::move(pc)) {}
    Result<std::vector<codecs::VertexInputElement>> operator()(const ShadersetRowKey& row) {
        const auto key = std::make_pair(row.shaderset, row.element);
        if (auto it = signatures_.find(key); it != signatures_.end()) return it->second;
        auto bytes = files_.find(row.shaderset);
        if (bytes == files_.end()) bytes = files_.emplace(row.shaderset, read_file(named(pc_, "CGShaderSetResourceWin10", row.shaderset))).first;
        return signatures_.emplace(key, codecs::vs_input_signature(bytes->second, row.element)).first->second;
    }

private:
    fs::path                                                                       pc_;
    std::map<u64, std::vector<u8>>                                                 files_;
    std::map<std::pair<u64, u32>, Result<std::vector<codecs::VertexInputElement>>> signatures_;
};

fs::path shaderset_gpu_dir(const fs::path& bucket) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(bucket / "CGShaderSetResourceAndroid", ec)) {
        for (const auto& d : fs::directory_iterator(bucket, ec))
            if (d.is_directory() && d.path().filename().string().rfind("0x", 0) == 0 && fs::exists(d.path() / e.path().filename())) return d.path();
        break;
    }
    return {};
}

namespace ww = codecs::wwise;
constexpr u32 kSpatialSubBus = 0x1433EF17u;   // SND-P2's kSfxSpatialSoundBus
constexpr u32 kTwoDSubBus = 0x00DBD33Bu;      // SND-P2's kSfx2dSoundBus

std::vector<u8> bare_bank(u32 bank_id, std::vector<ww::HircObject> objects) {
    std::vector<u8> b;
    const auto put32 = [&](u32 v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<u8>(v >> (8 * i))); };
    b.insert(b.end(), {'B', 'K', 'H', 'D'});
    put32(20), put32(134), put32(bank_id), put32(0), put32(0), put32(0);
    const std::vector<u8> hirc = ww::encode_hirc(objects);
    b.insert(b.end(), {'H', 'I', 'R', 'C'});
    put32(static_cast<u32>(hirc.size()));
    b.insert(b.end(), hirc.begin(), hirc.end());
    return b;
}

// A Quest Init bank holding these Bus objects, in its Android record.
std::vector<u8> quest_init_bank(std::initializer_list<u32> buses) {
    std::vector<ww::HircObject> objects;
    for (const u32 id : buses) objects.push_back({8, id, {}});
    return ww::wrap_resource_android(bare_bank(ww::wwise_id("init"), std::move(objects)));
}

struct ProjectFixture {
    ww::BankSpec    spec;
    std::vector<u8> bank;
    ProjectBank     project;
};

ProjectFixture project_fixture(u32 output_bus) {
    ProjectFixture f;
    f.spec.bank_id = ww::wwise_id("q1_arena_sounds");
    f.spec.output_bus_id = output_bus;
    f.project.name = 0x51A2B3C4D5E6F701ull;
    f.project.label = "q1_arena_sounds";
    f.project.owners.emplace_back(f.spec.bank_id, "");
    for (const char* name : {"horn", "door"}) {
        ww::SoundSpec s;
        s.name = name;
        s.sound_id = ww::fnv1a32(std::string("q1|") + name + "|sound");
        s.media_id = ww::fnv1a32(std::string("q1|") + name + "|media");
        s.event_id = ww::fnv1a32(std::string("q1|") + name + "|event");
        s.action_id = ww::fnv1a32(std::string("q1|") + name + "|action");
        s.pcm = ww::Pcm{48000, 1, std::vector<i16>(480, 1000)};
        for (const u32 id : {s.sound_id, s.media_id, s.event_id, s.action_id}) f.project.owners.emplace_back(id, name);
        f.project.sounds.push_back(name);
        f.spec.sounds.push_back(std::move(s));
    }
    f.bank = ww::build_bank(f.spec).value();
    return f;
}

bool entries_have_hex(const ConversionReport& report) {
    return std::ranges::any_of(report.entries(), [](const ConversionEntry& e) {
        return (e.subject + e.original + e.replacement + e.reason).find("0x") != std::string::npos;
    });
}

const ConversionEntry* entry_of(const ConversionReport& report, std::string_view rule) {
    const auto it = std::ranges::find_if(report.entries(), [&](const ConversionEntry& e) { return e.rule == rule; });
    return it == report.entries().end() ? nullptr : &*it;
}

void project_bank_checks() {
    const u64 bank_t = type_of("CWWiseSoundBankResource");
    const ProjectFixture f = project_fixture(kSpatialSubBus);
    const std::vector<u8> pc_row = ww::wrap_resource(f.bank);
    const ProjectBank* projects = g_mutant == "project-bank-not-exempt" ? nullptr : &f.project;

    QuestStockTwins all_buses;
    all_buses.add_bank(0x100, fake_bank({1, 2}));
    all_buses.add_bank(0x101, quest_init_bank({ww::kMasterAudioBus, ww::kSfxSpatialBus, ww::kSfx2dBus, kSpatialSubBus, kTwoDSubBus}));
    const std::vector<u32> stock_ids = quest_stock_wwise_ids(all_buses);

    const auto run = [&](const QuestStockTwins& twins, std::span<const u32> quest_ids, const std::vector<u8>& row) {
        CarryInputs in;
        in.twins = &twins;
        in.project_banks = std::span<const ProjectBank>(projects, projects != nullptr ? 1 : 0);
        in.quest_wwise_ids = quest_ids;
        const std::unique_ptr<StepRule> audio = make_carry_rule(Family::F13, in, "fixture");
        EmitGroup g{{bank_t, f.project.name, row}};
        OrderRun r = run_spied(*audio, g);
        return std::pair(std::move(r), std::move(g));
    };

    {
        auto [r, g] = run(all_buses, stock_ids, pc_row);
        const std::span<const u8> carried = g.size() == 1 ? ww::bank_in_any_resource(g[0].bytes) : std::span<const u8>();
        const bool per_sound = count_rule(r.report, "QS.AUDIO.PROJECT_SOUND") == 2 && r.report.entries().size() == 2 &&
                               r.report.entries()[0].subject == "horn" && r.report.entries()[1].subject == "door";
        check(r.status.ok() && order_ok(r.log) && r.log.back() == 'B' && per_sound && g.size() == 1 && g[0].bytes == ww::wrap_resource_android(f.bank) &&
                  g[0].bytes.size() == f.bank.size() + 264 && carried.size() == f.bank.size() && !entries_have_hex(r.report),
              "PB1", "a project bank is (b): one QS.AUDIO.PROJECT_SOUND per sound (horn, door), the PC bank in the 256-byte Android record, "
                     "no bus entry when the Quest banks hold its bus (" + trace(r) + ")");
    }
    {
        std::vector<u32> clash = stock_ids;
        clash.push_back(f.spec.sounds[0].event_id);
        std::ranges::sort(clash);
        const std::span<const u32> quest_ids = g_mutant == "skip-quest-ids" ? std::span<const u32>() : std::span<const u32>(clash);
        auto [r, g] = run(all_buses, quest_ids, pc_row);
        const auto d = r.status.diagnostics();
        check(!r.status.ok() && d.size() == 1 && d[0].code == "QUEST.EMIT.SOUND_ID" && d[0].subject == "horn" &&
                  d[0].message.find("Regenerate sound ids") != std::string::npos && d[0].message.find("'horn'") != std::string::npos,
              "PB2", "a project sound owning a Quest stock id stops the export with QUEST.EMIT.SOUND_ID naming the sound and Regenerate sound ids (" +
                         std::to_string(d.size()) + " diagnostics" + (d.empty() ? std::string() : ", first " + d[0].code + " on " + d[0].subject) + ")");
    }
    {
        const std::vector<u32> clash{f.spec.bank_id};
        auto [r, g] = run(all_buses, clash, pc_row);
        const auto d = r.status.diagnostics();
        check(!r.status.ok() && d.size() == 1 && d[0].code == "QUEST.EMIT.SOUND_ID" && d[0].subject == "q1_arena_sounds" &&
                  d[0].message.find("The project's sound bank") != std::string::npos,
              "PB3", "the bank's own id clashing stops with the bank as the subject and 'the project's sound bank' in the text");
    }
    {
        QuestStockTwins no_sub;
        no_sub.add_bank(0x101, quest_init_bank({ww::kMasterAudioBus, ww::kSfxSpatialBus, ww::kSfx2dBus}));
        ww::BankSpec direct = f.spec;
        direct.output_bus_id = ww::kSfxSpatialBus;
        auto [r, g] = run(no_sub, {}, pc_row);
        const ConversionEntry* bus = entry_of(r.report, "QS.AUDIO.PROJECT_BUS");
        const std::span<const u8> carried = g.size() == 1 ? ww::bank_in_any_resource(g[0].bytes) : std::span<const u8>();
        const std::vector<u8> expected = ww::build_bank(direct).value();
        check(r.status.ok() && count_rule(r.report, "QS.AUDIO.PROJECT_BUS") == 1 && bus != nullptr && bus->original == "sfx_spatial sub-bus" &&
                  bus->replacement == "sfx_spatial" && !entries_have_hex(r.report) && std::ranges::equal(carried, expected),
              "PB4", "a sub-bus the Quest banks lack reroutes to its parent sfx_spatial: one QS.AUDIO.PROJECT_BUS by name, the carried bank "
                     "byte-identical to one written on sfx_spatial (" + trace(r) + ")");
    }
    {
        QuestStockTwins master_only;
        master_only.add_bank(0x101, quest_init_bank({ww::kMasterAudioBus}));
        auto [r, g] = run(master_only, {}, pc_row);
        const ConversionEntry* bus = entry_of(r.report, "QS.AUDIO.PROJECT_BUS");
        check(r.status.ok() && count_rule(r.report, "QS.AUDIO.PROJECT_BUS") == 1 && bus != nullptr && bus->replacement == "Master Audio Bus" &&
                  !entries_have_hex(r.report),
              "PB5", "with neither the sub-bus nor its parent on Quest, the sounds route to Master Audio Bus");
    }

    // QI: the Quest id memo.
    const std::vector<u32> init_ids = ww::ids_in_bank(ww::bank_in_any_resource(all_buses.banks.at(0x101)));
    check(std::ranges::is_sorted(stock_ids) && std::adjacent_find(stock_ids.begin(), stock_ids.end()) == stock_ids.end() &&
              std::ranges::includes(stock_ids, init_ids) && !init_ids.empty(),
          "QI1", "quest_stock_wwise_ids lists every id the Quest stock banks own, sorted and unique (" + std::to_string(stock_ids.size()) + ")");
    const fs::path missing = g_scratch / "q1_no_quest_data";
    const QuestExportPaths published{missing / "pub", {}, g_scratch / "q1_cache"};
    const auto ids = std::make_shared<const std::vector<u32>>(stock_ids);
    publish_quest_wwise_ids(published, ids);
    QuestExportPaths respelled = published;
    std::wstring upper = (missing / "PUB/").wstring();
    std::ranges::replace(upper, L'\\', L'/');
    respelled.quest_data = upper;
    check(quest_wwise_ids_ready(published) == ids && quest_wwise_ids(respelled) == ids, "QI2",
          "after publish, the memo answers for the same folder however it is spelled, without reading it");
    std::string why;
    const QuestExportPaths absent{missing / "absent", {}, g_scratch / "q1_cache"};
    check(quest_wwise_ids_ready(absent) == nullptr && quest_wwise_ids(absent, &why) == nullptr && !why.empty(), "QI3",
          "a Quest data folder that cannot be read gives no ids and says why (" + why + ")");
}

void quest_id_timing(const fs::path& packages) {
    if (packages.empty() || !fs::is_directory(packages)) {
        std::printf("SKIP QI4: the cold Quest id read needs --quest-packages or ECHO_QUEST_PACKAGES\n");
        return;
    }
    const QuestExportPaths paths{packages, {}, g_scratch / "q1_cache"};
    std::string why;
    const auto t0 = std::chrono::steady_clock::now();
    const auto cold = quest_wwise_ids(paths, &why);
    const auto t1 = std::chrono::steady_clock::now();
    const auto warm = quest_wwise_ids(paths);
    const auto t2 = std::chrono::steady_clock::now();
    const auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    std::printf("INFO QI4 cold quest_wwise_ids: %zu ids in %.0f ms (budget 2000 ms; over it, the disk cache follow-up); warm hit %.3f ms\n",
                cold ? cold->size() : 0, ms(t0, t1), ms(t1, t2));
    check(cold != nullptr && !cold->empty() && warm == cold, "QI4", "the cold read of the real Quest packages gives the stock ids, then the memo hit" +
                                                                      (cold ? std::string() : " (" + why + ")"));
}

void corpus_checks(const fs::path& pc, const fs::path& quest) {
    const Corpus c = load_pc(pc);
    std::unordered_set<u64> quest_shadersets;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(quest / "CGShaderSetResourceAndroid", ec)) quest_shadersets.insert(file_key(e.path()));
    std::set<u64> quest_materials;
    for (const auto& e : fs::directory_iterator(quest / "CGMaterialResourceAndroid", ec)) quest_materials.insert(file_key(e.path()));
    const std::size_t shared = static_cast<std::size_t>(std::ranges::count_if(c.pc_shadersets, [&](u64 s) { return quest_shadersets.contains(s); }));
    std::size_t drawn = 0;
    for (const auto& [m, d] : c.draws) drawn += c.materials.contains(m) && !d.empty();
    std::printf("corpus: %zu PC materials (%zu drawn), %zu PC shadersets, %zu Quest shadersets, %zu shared, %zu Quest materials\n",
                c.materials.size(), drawn, c.pc_shadersets.size(), quest_shadersets.size(), shared, quest_materials.size());

    Result<QuestMaterialLayouts> layouts = load_quest_material_layouts(shaderset_gpu_dir(quest));
    check(layouts.ok() && !layouts.value().layouts.empty(), "M0", "the Quest shaderset reflection loads (" +
          std::to_string(layouts.ok() ? layouts.value().layouts.size() : 0) + " layouts)");
    if (!layouts.ok()) return;

    std::vector<StockMaterialUse> uses;
    for (const auto& [key, bytes] : c.materials) {
        const auto it = c.draws.find(key);
        uses.push_back({key, bytes, it == c.draws.end() ? std::span<const DrawVertexLayout>{} : std::span<const DrawVertexLayout>(it->second)});
    }
    const QuestMaterialCapability real_capability(quest_shadersets, uses);
    std::unordered_set<u64> capability_set = quest_shadersets;
    if (g_mutant == "ignore-capability") capability_set.insert(c.pc_shadersets.begin(), c.pc_shadersets.end());
    const QuestMaterialCapability capability(capability_set, uses);
    std::printf("capability: %zu Quest-capable stock materials, fallback %s\n", real_capability.candidates().size(),
                real_capability.fallback() ? "present" : "none");
    VsCache vs(pc);
    MaterialStepInputs in;
    in.capability = &capability;
    in.layouts = &layouts.value();
    in.vs_inputs = [&vs](const ShadersetRowKey& row) { return vs(row); };
    in.draws_of = [&c](u64 material) -> std::span<const DrawVertexLayout> {
        const auto it = c.draws.find(material);
        return it == c.draws.end() ? std::span<const DrawVertexLayout>{} : std::span<const DrawVertexLayout>(it->second);
    };
    std::vector<MaterialDecision> decisions;
    in.decisions = &decisions;
    const u64 material_t = type_of("CGMaterialResource");

    {   // G1: a material Quest lacks that glows by a number in its PC shader glows as strongly there
        const u64 key = static_cast<u64>(rad_hash("ui_construct_tetrahedrons_mp_dyson"));
        const auto pc_material = c.materials.find(key);
        float tint = 0;
        if (pc_material != c.materials.end()) {
            DrawVertexLayout wall;
            wall.row = {0x40e0c1dce4b10bdbull, 0};
            MaterialStepInputs glow_in = in;
            glow_in.draws_of = [&](u64) { return std::span<const DrawVertexLayout>(&wall, 1); };
            glow_in.decisions = nullptr;
            const Result<MaterialDecision> d = decide_material(key, pc_material->second, glow_in);
            const Result<std::vector<u8>> made = d.ok() ? quest_material_bytes(pc_material->second, d.value(), glow_in) : Result<std::vector<u8>>(std::vector<Diagnostic>{});
            codecs::MaterialReader reader;
            std::string            error;
            const u64 glow = static_cast<u64>(rad_hash("layer0_emissive_map")), white = static_cast<u64>(rad_hash("common_white"));
            if (made.ok() && reader.decode(made.value(), error) && std::ranges::count(reader.resource().texture_bindings, std::pair{glow, white}) == 1)
                for (const auto& [name, handle] : reader.resource().prop_handles)
                    if (name == static_cast<u64>(rad_hash("layer0.emissive.tint"))) tint = std::bit_cast<float>(reader.resource().properties[handle.offset / 4]);
        }
        check(std::abs(tint - .659f) < .001f, "G1", "dyson's tetrahedrons glow red at 0.659 as on PC (got " + std::to_string(tint) + ")");
    }

    {   // G2: the arena's walls name a white glow that their PC shader never reads; on Quest they must not shine white
        const u64 key = static_cast<u64>(rad_hash("mpl_arena_plastic_matte_grid_grey_dark")), glow = static_cast<u64>(rad_hash("layer0_emissive_map"));
        const auto wall = c.materials.find(key);
        const auto glows = [&](bool read) {
            MaterialStepInputs wall_in = in;
            wall_in.decisions = nullptr;
            wall_in.reads_picture = [&](const ShadersetRowKey&, u64 input) { return read || input != glow; };
            const Result<MaterialDecision> d = decide_material(key, wall->second, wall_in);
            return d.ok() && std::ranges::any_of(d.value().pictures, [&](const ShownPicture& p) { return p.input == glow && p.pc_input != 0; });
        };
        check(wall != c.materials.end() && glows(true) && !glows(false), "G2", "the arena's walls glow only by a picture their PC shader reads");
    }

    {   // G3: glass that filters on PC covers on Quest, where it must not turn into a solid plate
        const auto glass = c.materials.find(static_cast<u64>(rad_hash("mpl_arena_glass_patterned_a")));
        MaterialStepInputs glass_in = in;
        glass_in.decisions = nullptr;
        glass_in.mean_colour = [](u64) { return std::optional(std::array<f32, 3>{.7f, .7f, .7f}); };
        const Result<MaterialDecision> d = glass != c.materials.end() ? decide_material(glass->first, glass->second, glass_in) : Result<MaterialDecision>(std::vector<Diagnostic>{});
        const bool covers = d.ok() && d.value().blend_mode == 7;
        check(d.ok() && d.value().blend_mode != 0 && (!covers || std::abs(d.value().opacity - .3f) < .001f), "G3", "the arena's glass stays see-through (blend "
              + std::to_string(d.ok() ? d.value().blend_mode : 0) + ", opacity " + std::to_string(d.ok() ? d.value().opacity : 0.f) + ")");
    }

    std::size_t same = 0, nearest = 0, fallback = 0, unresolved = 0, dropped = 0, identity_bad = 0, entry_bad = 0;
    std::string first_bad;
    // One material in ten, and the only one of the game that needs the fallback: all of them take minutes.
    constexpr u64 kNeedsFallback = 0x9AFB592E486AC7B5ull;
    std::size_t   seen = 0, checked = 0;
    for (const auto& [key, bytes] : c.materials) {
        if (seen++ % 10 != 0 && key != kNeedsFallback) continue;
        ++checked;
        EmitGroup group{{material_t, key, bytes}};
        ConversionReport report;
        const std::size_t before = decisions.size();
        const Status s = run_material_steps(group, no_context(), report, in, "corpus");
        if (!s.ok() || decisions.size() != before + 1 || group.size() != 1) {
            ++unresolved;
            if (first_bad.empty()) first_bad = "unresolved " + std::to_string(key) + (s.diagnostics().empty() ? "" : " " + s.diagnostics()[0].code);
            continue;
        }
        const MaterialDecision& d = decisions.back();
        dropped += static_cast<std::size_t>(std::ranges::count_if(report.entries(), [](const ConversionEntry& e) { return e.step == Step::Dropped; }));
        const auto draws = in.draws_of(key);
        const bool on_quest = std::ranges::all_of(draws, [&](const DrawVertexLayout& dr) { return quest_shadersets.contains(dr.row.shaderset); });
        if (d.outcome == MaterialOutcome::Same) {
            ++same;
            if (!report.entries().empty() || (!draws.empty() && !on_quest) || (!draws.empty() && !(d.target == draws.front().row))) ++identity_bad;
        } else {
            (d.outcome == MaterialOutcome::Nearest ? nearest : fallback)++;
            if (!draws.empty() && on_quest) ++identity_bad;
            if (report.entries().size() != 1 || report.entries()[0].step != Step::Converted) ++entry_bad;
        }
    }
    std::printf("materials: (a) %zu, (b) nearest %zu, (b) fallback %zu, unresolved %zu%s\n", same, nearest, fallback, unresolved,
                first_bad.empty() ? "" : (" first " + first_bad).c_str());
    check(identity_bad == 0 && same > 0, "M1", "identity: (a) with its own row and no entry exactly when every draw row ships on Quest (" +
          std::to_string(identity_bad) + " wrong of " + std::to_string(checked) + ")");
    check(entry_bad == 0, "M1b", "every (b) material has exactly one Converted entry (" + std::to_string(entry_bad) + " wrong)");
    check(unresolved == 0 && dropped == 0 && same + nearest + fallback == checked && fallback == 1, "M3",
          "totality: all " + std::to_string(checked) + " PC stock materials resolve to (a) or (b); " + std::to_string(unresolved) +
              " unresolved, " + std::to_string(dropped) + " (c)");

    // M5 (GOALFLASH-V3 §17.3): an object a script flashes whose material falls back is named as left out of the flash.
    {
        if (g_mutant == "quest-flash-objects-kept") echo::perf::set_mutants(g_mutant);
        const auto fell_back = std::ranges::find(decisions, MaterialOutcome::Fallback, &MaterialDecision::outcome);
        const auto kept = std::ranges::find(decisions, MaterialOutcome::Same, &MaterialDecision::outcome);
        bool named = false, other_named = false;
        if (fell_back != decisions.end() && kept != decisions.end()) {
            const std::vector<ScriptObjectRow> flashed{{fell_back->material, "Flash fixture neon"}, {kept->material, "Flash fixture kept"}};
            MaterialStepInputs fin = in;
            fin.script_objects = flashed;
            fin.decisions = nullptr;
            for (const u64 key : {fell_back->material, kept->material}) {
                const auto m = std::ranges::find_if(c.materials, [&](const auto& kv) { return kv.first == key; });
                EmitGroup group{{material_t, key, m->second}};
                ConversionReport report;
                if (!run_material_steps(group, no_context(), report, fin, "corpus").ok()) continue;
                for (const ConversionEntry& e : report.entries()) {
                    named |= key == fell_back->material && e.reason.find("left out of the goal flash on Quest") != std::string::npos &&
                             e.reason.find("Flash fixture neon") != std::string::npos;
                    other_named |= e.reason.find("Flash fixture kept") != std::string::npos;
                }
            }
        }
        check(named && !other_named, "M5", "a flashed object on a fallback material is named as left out of the goal flash; one on an (a) "
                                           "material is not (" + std::string(fell_back == decisions.end() ? "no fallback material" : "fallback found") + ")");
    }

    // M2: hold out one in ten of the shared shadersets a twin draws with.
    std::map<u64, std::vector<u64>> twins_by_shaderset;
    for (const auto& [key, draws] : c.draws) {
        if (!c.materials.contains(key) || !quest_materials.contains(key)) continue;
        std::set<u64> rows;
        for (const DrawVertexLayout& d : draws)
            if (quest_shadersets.contains(d.row.shaderset)) rows.insert(d.row.shaderset);
        for (const u64 s : rows) twins_by_shaderset[s].push_back(key);
    }
    std::mt19937_64 rng(7);
    std::size_t trials = 0, hits = 0, misses_fallback = 0, misses_other = 0, lost_named = 0, lost_expected = 0, foreign_pictures = 0, wrong_states = 0;
    const std::array neutral_pictures = {static_cast<u64>(rad_hash("common_black")), static_cast<u64>(rad_hash("common_white")),
                                         static_cast<u64>(rad_hash("common_nml")), static_cast<u64>(rad_hash("common_flw"))};
    std::size_t held_seen = 0;
    for (const auto& [held, materials] : twins_by_shaderset) {
        if (held_seen++ % 10 != 0) continue;
        const QuestMaterialCapability held_out = real_capability.without(held);
        MaterialStepInputs hin = in;
        hin.capability = &held_out;
        hin.decisions = nullptr;
        for (const u64 key : materials) {
            Result<MaterialDecision> decided = decide_material(key, c.materials.at(key), hin);
            ++trials;
            if (!decided.ok()) {
                ++misses_other;
                continue;
            }
            MaterialDecision d = decided.value();
            if (g_mutant == "random-row" && !held_out.candidates().empty()) {
                const QuestMaterialCandidate& pick = held_out.candidates()[rng() % held_out.candidates().size()];
                d.target = pick.row;
                d.template_material = pick.material;
            }
            codecs::MaterialReader reader;
            std::string error;
            reader.decode(c.materials.at(key), error);
            const Surface surface = surface_of({reader.resource().material_type, reader.resource().blend_mode});   // the pass is the PC one whatever the template
            const auto draws = hin.draws_of(key);
            const auto tmpl = std::ranges::find(held_out.candidates(), d.template_material, &QuestMaterialCandidate::material);
            bool same_family = d.outcome != MaterialOutcome::Fallback && tmpl != held_out.candidates().end() && surface_of({tmpl->material_type, tmpl->blend_mode}) == surface &&
                               !std::ranges::binary_search(tmpl->shadersets, held) && held_out.has_shaderset(d.target.shaderset);
            if (same_family) {
                const Result<std::vector<codecs::VertexInputElement>> reads = vs(d.target);
                same_family = reads.ok() && std::ranges::none_of(draws, [&](const DrawVertexLayout& dr) {
                                  return codecs::first_missing_input(reads.value(), dr.elements).has_value();
                              });
            }
            if (same_family) ++hits;
            else (d.outcome == MaterialOutcome::Fallback ? misses_fallback : misses_other)++;
            if (tmpl != held_out.candidates().end()) {
                std::set<u64> pc_pictures;
                for (const auto& b : reader.resource().texture_bindings) {
                    const codecs::InputRole role = codecs::shader_input_role(b.first);
                    const bool bumps = role == codecs::InputRole::Normal || role == codecs::InputRole::Surface;
                    lost_expected += !bumps && std::ranges::find(d.pictures, b.first, &ShownPicture::pc_input) == d.pictures.end();
                    pc_pictures.insert(b.second);
                }
                // A glow that is a number in the PC shader is named too, though the material binds no picture for it.
                lost_expected += std::ranges::none_of(reader.resource().texture_bindings, [](const auto& b) { return codecs::shader_input_role(b.first) == codecs::InputRole::Emissive; }) &&
                                 std::ranges::any_of(d.lost_slots, [](const std::string& slot) { return slot.starts_with("glow map"); });
                lost_named += d.lost_slots.size();
                const Result<std::vector<u8>> bytes = quest_material_bytes(c.materials.at(key), d, hin);
                codecs::MaterialReader made;
                if (d.outcome == MaterialOutcome::Same) continue;
                if (!bytes.ok() || !made.decode(bytes.value(), error)) {
                    ++foreign_pictures;
                    continue;
                }
                const auto depth_fail = [](const codecs::MaterialReader& m) { return m.resource().material_type == 3; };
                wrong_states += depth_fail(made) != depth_fail(reader) || ((made.resource().flags ^ reader.resource().flags) & 1) != 0;
                for (const auto& [input, texture] : made.resource().texture_bindings)
                    foreign_pictures += !pc_pictures.contains(texture) && std::ranges::find(neutral_pictures, texture) == neutral_pictures.end();
            }
        }
    }
    const double rate = trials == 0 ? 0.0 : static_cast<double>(hits) / static_cast<double>(trials);
    char line[256];
    std::snprintf(line, sizeof line, "held-out: %zu shadersets, %zu twin trials, same family %zu (%.1f%%), fallback %zu, other misses %zu",
                  (twins_by_shaderset.size() + 9) / 10, trials, hits, rate * 100.0, misses_fallback, misses_other);
    std::printf("%s\n", line);
    check(trials > 0 && rate >= 0.90 && misses_other == 0 && lost_named == lost_expected, "M2",
          std::string(line) + "; bar 90%, misses must be FALLBACK, " + std::to_string(lost_named) + "/" + std::to_string(lost_expected) + " lost slots named");

    check(trials > 0 && foreign_pictures == 0, "M6",
          "a stand-in shows only the PC material's own pictures or a neutral one: " + std::to_string(foreign_pictures) + " others in " + std::to_string(trials) + " stand-ins");

    check(trials > 0 && wrong_states == 0, "M7", "a stand-in is depth fail and two-sided exactly when its PC material is (" + std::to_string(wrong_states) + " wrong)");

    // S1: every PC static-instance table is (a) and unchanged.
    CarryInputs carry;
    const std::unique_ptr<StepRule> statics = make_carry_rule(Family::F5s, carry, "corpus");
    const u64 static_t = type_of("CGStaticInstanceResource");
    std::size_t tables = 0, kept = 0;
    for (const auto& e : fs::directory_iterator(pc / "CGStaticInstanceResourceWin10", ec)) {
        const std::vector<u8> bytes = read_file(e.path());
        EmitGroup g{{static_t, file_key(e.path()), bytes}};
        ConversionReport report;
        ++tables;
        if (run_steps(*statics, g, no_context(), report).ok() && report.entries().empty() && g.size() == 1 && g[0].bytes == bytes) ++kept;
    }
    check(tables > 0 && kept == tables, "S1", "F5s: " + std::to_string(kept) + "/" + std::to_string(tables) + " PC static tables are (a), bytes unchanged, no entry");

    // B1/A1: the stock F13 and F14 outcomes against the Quest twins.
    QuestStockTwins twins;
    for (const auto& e : fs::directory_iterator(quest / "CWWiseSoundBankResourceAndroid", ec)) twins.add_bank(file_key(e.path()), read_file(e.path()));
    for (const auto& e : fs::directory_iterator(quest / "canimsetresourceAndroid", ec)) twins.add_animset(file_key(e.path()), read_file(e.path()));
    carry.twins = &twins;

    // QB1 (Q1): every Quest stock bank record has the 256-byte head bank_in_any_resource reads (R8), so the Quest id set
    // misses no bank; and the measurement of SND-P2's two sub-buses against the real Quest banks.
    const std::size_t unwrapped = static_cast<std::size_t>(
        std::ranges::count_if(twins.banks, [](const auto& b) { return !codecs::wwise::bank_in_any_resource(b.second).empty(); }));
    const std::vector<u32> quest_ids = quest_stock_wwise_ids(twins);
    std::string measured;
    for (const auto& [bus, name] : {std::pair{kSpatialSubBus, "sfx_spatial sub-bus"}, std::pair{kTwoDSubBus, "sfx_2d sub-bus"}}) {
        const ProjectFixture f = project_fixture(bus);
        CarryInputs project_in;
        project_in.twins = &twins;
        project_in.project_banks = std::span<const ProjectBank>(&f.project, 1);
        project_in.quest_wwise_ids = quest_ids;
        EmitGroup g{{type_of("CWWiseSoundBankResource"), f.project.name, codecs::wwise::wrap_resource(f.bank)}};
        ConversionReport report;
        const Status s = run_carry_steps(g, no_context(), report, project_in, "corpus");
        measured += std::string(" ") + name + (!s.ok() ? " error" : count_rule(report, "QS.AUDIO.PROJECT_BUS") == 0 ? " present" : " absent");
    }
    check(!twins.banks.empty() && unwrapped == twins.banks.size() && !quest_ids.empty(), "QB1",
          std::to_string(unwrapped) + " of " + std::to_string(twins.banks.size()) + " Quest stock bank records unwrap; " +
              std::to_string(quest_ids.size()) + " Quest stock ids; measured on Quest:" + measured);

    std::size_t banks = 0, banks_with_events = 0, twin_named = 0, silent_events = 0;
    std::map<std::string, std::size_t> bank_steps;
    const u64 bank_t = type_of("CWWiseSoundBankResource");
    for (const auto& e : fs::directory_iterator(pc / "CWWiseSoundBankResourceWin10", ec)) {
        EmitGroup g{{bank_t, file_key(e.path()), read_file(e.path())}};
        banks_with_events += !wwise_bank_events(g[0].bytes).empty();
        twin_named += twins.banks.contains(g[0].name);
        ConversionReport report;
        const Status s = run_carry_steps(g, no_context(), report, carry, "corpus");
        ++banks;
        silent_events += count_rule(report, "QS.AUDIO.SILENT");
        bank_steps[!s.ok() ? "error" : report.entries().empty() ? "(a)" : std::string(step_name(report.entries()[0].step))]++;
    }
    std::string bank_line;
    for (const auto& [k, v] : bank_steps) bank_line += " " + k + " " + std::to_string(v);
    check(banks > 0 && !bank_steps.contains("error") && bank_steps["(a)"] == twin_named, "B1",
          "F13 on the " + std::to_string(banks) + " PC banks (" + std::to_string(banks_with_events) + " define events, " + std::to_string(twin_named) +
              " have a Quest twin):" + bank_line + "; " + std::to_string(silent_events) + " silent-event entries");
    std::size_t animsets = 0, swapped = 0, carried = 0;
    const u64 anim_t = type_of("canimsetresource");
    for (const auto& e : fs::directory_iterator(pc / "canimsetresourceWin10", ec)) {
        EmitGroup g{{anim_t, file_key(e.path()), read_file(e.path())}};
        ConversionReport report;
        const Status s = run_carry_steps(g, no_context(), report, carry, "corpus");
        ++animsets;
        const auto twin = twins.animsets.find(g[0].name);
        if (s.ok() && report.entries().empty() && twin != twins.animsets.end() && g[0].bytes == twin->second) ++swapped;
        else if (s.ok() && count_rule(report, "QS.ANIM.CARRY_PC") == 1) ++carried;
    }
    check(animsets > 0 && swapped + carried == animsets, "A1",
          "F14 on the " + std::to_string(animsets) + " PC animsets: " + std::to_string(swapped) + " swapped for twins (a), " + std::to_string(carried) +
              " carried unverified (b)");
}

}  // namespace

int main(int argc, char** argv) {
    std::string pc, quest, packages;
    bool require_quest = false;
    g_scratch = argc > 1 ? fs::path(argv[1]) : fs::temp_directory_path() / "quest_steps";
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--corpus" && i + 1 < argc) pc = argv[++i];
        else if (a == "--quest-packages" && i + 1 < argc) packages = argv[++i];
        else if (a == "--quest" && i + 1 < argc) quest = argv[++i];
        else if (a == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
        else if (a == "--require-quest") require_quest = true;
    }
    if (pc.empty()) pc = test::env_or_empty("ECHO_CORPUS");
    if (quest.empty()) quest = test::env_or_empty("ECHO_QUEST_CORPUS");
    if (quest.empty() && !pc.empty()) {
        const fs::path p = fs::path(pc);
        quest = (p.parent_path().parent_path() / "evr_android_extract" / p.filename()).string();
    }
    // ECHO_QUEST_CORPUS names the Quest extract root to the other suites; these checks read its manifest folder.
    if (!pc.empty() && !quest.empty() && fs::is_directory(fs::path(quest) / fs::path(pc).filename()))
        quest = (fs::path(quest) / fs::path(pc).filename()).string();

    fixture_checks();
    draw_state_checks();
    project_bank_checks();
    quest_id_timing(packages.empty() ? fs::path(test::env_or_empty("ECHO_QUEST_PACKAGES")) : fs::path(packages));
    if (pc.empty() || !fs::is_directory(pc) || !fs::is_directory(quest)) {
        std::printf("%s corpus: needs the PC and Quest extracts (pc '%s', quest '%s')\n", require_quest ? "FAIL" : "SKIP", pc.c_str(), quest.c_str());
        if (require_quest) ++g_failures;
    } else {
        std::printf("corpus: pc %s, quest %s\n", pc.c_str(), quest.c_str());
        corpus_checks(pc, quest);
    }
    std::printf("quest_steps_tests: %s (%d failed)\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
