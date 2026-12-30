// quest_preflight_tests: the Quest "Before export" predictor (QUEST-PARITY §3.5, packet Q5).
//   quest_preflight_tests [--mutant preflight-no-sound-id|preflight-hex-names]
#include <echo/codecs/emitters.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/combat_port.hpp>
#include <echo/quest/emit_quest.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/quest_preflight.hpp>
#include <echo/quest/rules.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "../src/quest/emit_detail.hpp"

using namespace echo;
using namespace echo::quest;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) ++g_failures;
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
}

using Lines = std::vector<QuestPreflightLine>;
std::string dump(const Lines& lines);

// On a failure the lines the check read are printed, so the log shows what the predictor said.
void check_lines(bool ok, const Lines& lines, const std::string& what) {
    check(ok, what);
    if (!ok) std::printf("%s", dump(lines).c_str());
}

std::size_t count_code(const Lines& lines, std::string_view code) {
    return static_cast<std::size_t>(std::ranges::count_if(lines, [&](const QuestPreflightLine& l) { return l.code == code; }));
}
const QuestPreflightLine* find_code(const Lines& lines, std::string_view code) {
    const auto it = std::ranges::find_if(lines, [&](const QuestPreflightLine& l) { return l.code == code; });
    return it == lines.end() ? nullptr : &*it;
}
bool contains(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::string dump(const Lines& lines) {
    std::string text;
    for (const QuestPreflightLine& l : lines) text += l.code + "|" + l.message + "|" + l.hint + "\n";
    return text;
}

// The first CPU type of a family the default (empty) graphics policy does not drop.
u64 first_family_type(Family f) {
    const GraphicsPolicy policy;
    for (const FamilyType& t : quest_family_types())
        if (t.family == f && !t.sidecar && predict_component(t.win10, policy) != Predicted::Dropped) return t.win10;
    return 0;
}

// A component table the default (empty) graphics policy predicts dropped while it has a Quest family, other than a
// type the stock export leaves out (QS.F2.PC_ONLY, QS.F3.NEEDS_NEVR, QS.TYPE.PC_ONLY): a type the export still stops
// on. Since Q9c there is none, so QP7 uses a type with no Quest export rule.
u64 dropped_named_type(const GraphicsPolicy& policy) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        const u64 type = static_cast<u64>(e.type);
        if (quest_family_of(type) && predict_component(type, policy) == Predicted::Dropped && !emit::left_out_of_quest(type, persist::QuestRuntime::Stock)) return type;
    }
    return 0;
}

std::string family_name(u64 type) {
    for (const FamilyType& t : quest_family_types())
        if (t.win10 == type) return std::string(t.name);
    return {};
}

class TestPort final : public CombatPortProvider {
public:
    explicit TestPort(u64 type) : type_(type) {}
    std::string_view name() const noexcept override { return "test port"; }
    std::span<const u64> win10_types() const noexcept override { return {&type_, 1}; }
    std::optional<Result<EmitGroup>> port(const EmitGroup&, const EmitContext&) const override { return std::nullopt; }

private:
    u64 type_;
};

struct Fixture {
    QuestExportContext          ctx;
    std::vector<TypeUse>        types;
    std::vector<PreflightSound> sounds;
    std::vector<u32>            quest_ids{100, 200, 300};
    QuestPreflightInput input() const {
        QuestPreflightInput in;
        in.quest_target = true;
        in.quest_data = true;
        in.ctx = &ctx;
        in.quest_ids = quest_ids;
        in.types = types;
        in.sounds = sounds;
        return in;
    }
};

TypeUse use(u64 type, u32 count) {
    TypeUse u{type, count, {}};
    for (u32 i = 0; i < count && i < 8; ++i) u.nodeids.push_back(1000 + i);
    return u;
}

void test_codes() {
    // An F2 type the export carries, else any F2 type. Ruling X-1: the export carries every F2 type (the Quest game
    // registers them with the PC data layout), so the predictor must find one.
    std::size_t f2_types = 0, f2_carried = 0;
    u64 f2_any = 0;
    for (const FamilyType& t : quest_family_types()) {
        if (t.family != Family::F2 || t.sidecar) continue;
        ++f2_types;
        if (platform::retype(t.win10, platform::Platform::Android)) ++f2_carried;
        if (f2_any == 0) f2_any = t.win10;
    }
    std::printf("     F2 CPU types: %zu, with a Quest type swap: %zu\n", f2_types, f2_carried);
    const u64 f2_reachable = first_family_type(Family::F2), f3 = first_family_type(Family::F3);
    const u64 f2 = f2_reachable != 0 ? f2_reachable : f2_any;
    Fixture fx;
    // A named dropped table when this build has one; else a ruleless type, which the export would stop on.
    const u64 named_dropped = dropped_named_type(fx.ctx.graphics);
    const u64 dropped = named_dropped != 0 ? named_dropped : 0x5eedull;
    const std::string dropped_text = named_dropped != 0 ? family_name(dropped) : "has no Quest export rule";
    check(f2 != 0 && f3 != 0, "QP0: the census has an F2 and an F3 type");
    fx.types = {use(f2, 3), use(f3, 12), use(dropped, 1)};
    fx.sounds = {PreflightSound{"boom", {11, 12, 200, 14, 15, 16}, 4096}, PreflightSound{"clean", {21, 22, 23, 24, 25, 26}, 2048}};

    QuestPreflightInput off = fx.input();
    off.quest_target = false;
    check(quest_preflight(off).empty(), "QP1: no Quest target gives no lines");

    QuestPreflightInput no_data = fx.input();
    no_data.quest_data = false;
    no_data.ctx = nullptr;
    const Lines nd = quest_preflight(no_data);
    check(!nd.empty() && nd.front().code == "QP.NO_QUEST_DATA" && nd.front().severity == Severity::Warning,
          "QP2: no Quest data gives QP.NO_QUEST_DATA (Warning) first");

    QuestPreflightInput loading = fx.input();
    loading.ctx = nullptr;
    const Lines ld = quest_preflight(loading);
    const QuestPreflightLine* l0 = find_code(ld, "QP.NO_QUEST_DATA");
    check(l0 != nullptr && l0->severity == Severity::Info && count_code(ld, "QP.NO_QUEST_DATA") == 1 && count_code(ld, "QP.F2") == 0 &&
              count_code(ld, "QP.OVER_BUDGET") == 0 && count_code(ld, "QP.SOUNDS") == 1,
          "QP2b: Quest data loading gives one Info line and no context lines; the sounds line stays");

    const std::vector<PcOnlyLine> own = {{"Your rules 'First to 15' work on PC only for now.", {7}}, {"Your script 'Bell' works on PC only for now.", {}}};
    QuestPreflightInput scripts = fx.input();
    scripts.pc_only = own;
    const Lines script_lines = quest_preflight(scripts);
    const QuestPreflightLine* first = find_code(script_lines, "QP.PC_ONLY_SCRIPT");
    check_lines(first != nullptr && first->severity == Severity::Warning && first->message == own[0].message && first->nodeids == own[0].nodeids &&
              count_code(script_lines, "QP.PC_ONLY_SCRIPT") == 2 && count_code(quest_preflight(fx.input()), "QP.PC_ONLY_SCRIPT") == 0,
          script_lines, "QP3: one QP.PC_ONLY_SCRIPT line for each of the user's own scripts, in the words it was given");

    fx.ctx.quest_ports = {{1, {"value"}}};
    const std::vector<PcOnlyLine> stepped = {{"Your script 'Bell' has no step '{step}'", {}, {{1, "Wait"}, {2, "Ring"}}}, {"Your script 'Door'", {}, {{1, "Wait"}}}};
    QuestPreflightInput           with_steps = fx.input();
    with_steps.pc_only = stepped;
    const Lines               step_lines = quest_preflight(with_steps);
    const QuestPreflightLine* ring = find_code(step_lines, "QP.PC_ONLY_SCRIPT");
    check_lines(ring != nullptr && ring->message == "Your script 'Bell' has no step 'Ring'" && ring->hint == kMissingStepHint && count_code(step_lines, "QP.PC_ONLY_SCRIPT") == 1,
                step_lines, "QP3b: a script is named with the step the Quest game lacks; one whose steps it has gives no line");
    fx.ctx.quest_ports.clear();

    const Lines stock = quest_preflight(fx.input());
    {
        const QuestPreflightLine* e2 = find_code(stock, "QP.F2");
        const bool derived = f2_carried == 0;
        check_lines(f2_reachable != 0 && e2 != nullptr && e2->severity == Severity::Info && contains(e2->message, family_name(f2)) &&
                        contains(e2->message, "3 in the map") && e2->nodeids.size() == 3 &&
                        (!derived || contains(e2->message, "carried; not yet verified on the headset")) &&
                        std::ranges::none_of(stock, [&](const QuestPreflightLine& l) { return l.code == "QP.DROPPED" && contains(l.message, family_name(f2)); }),
                    stock, "QP4: an F2 type is carried (X-1): QP.F2 (Info) with its name, count, nodeids and \"carried; not yet verified on the headset\", no QP.DROPPED for it");
    }

    const QuestPreflightLine* c_stock = find_code(stock, "QP.F3");
    QuestPreflightInput nevr = fx.input();
    nevr.runtime = persist::QuestRuntime::Nevr;
    const Lines nevr_lines = quest_preflight(nevr);
    const QuestPreflightLine* c_nevr = find_code(nevr_lines, "QP.F3");
    combat_ports().add(std::make_unique<TestPort>(f3));
    const Lines port_stock = quest_preflight(fx.input());
    const QuestPreflightLine* c_port_stock = find_code(port_stock, "QP.F3");
    const Lines ported = quest_preflight(nevr);
    const QuestPreflightLine* c_port = find_code(ported, "QP.F3");
    check_lines(c_stock != nullptr && contains(c_stock->message, "carried") && contains(c_stock->hint, "Quest runtime With Echo Combat") && c_stock->nodeids.size() == 8 &&
              c_nevr != nullptr && contains(c_nevr->message, "carried") && !contains(c_nevr->hint, "Quest runtime With Echo Combat") &&
              c_port_stock != nullptr && contains(c_port_stock->message, "carried") && c_port != nullptr && contains(c_port->message, "ported") &&
              contains(c_port->message, "test port"),
          ported, "QP5: QP.F3 is PORT only with a proven provider and runtime nevr; otherwise CARRY with the runtime hint");

    // Q9b (never refuse a Quest export): a combat type no Quest file names. Stock leaves it out with an amber line
    // naming the runtime setting; nevr carries it, saying its Quest type is derived.
    u64 f3_unnamed = 0;
    for (const FamilyType& t : quest_family_types())
        if (f3_unnamed == 0 && t.family == Family::F3 && !t.sidecar && !platform::retype(t.win10, platform::Platform::Android)) f3_unnamed = t.win10;
    Fixture combat;
    combat.types = {use(f3_unnamed, 2)};
    QuestPreflightInput combat_nevr = combat.input();
    combat_nevr.runtime = persist::QuestRuntime::Nevr;
    const Lines combat_stock_lines = quest_preflight(combat.input());
    const Lines combat_nevr_lines = quest_preflight(combat_nevr);
    const QuestPreflightLine* left_out = find_code(combat_stock_lines, "QP.DROPPED");
    const QuestPreflightLine* carried = find_code(combat_nevr_lines, "QP.F3");
    check_lines(f3_unnamed != 0 && left_out != nullptr && left_out->severity == Severity::Warning && contains(left_out->message, family_name(f3_unnamed)) &&
                    contains(left_out->message, "Echo Combat") && contains(left_out->hint, "Quest runtime With Echo Combat") &&
                    find_code(combat_stock_lines, "QP.F3") == nullptr,
                combat_stock_lines, "QP5b: under stock, a combat type with no Quest type gives an amber QP.DROPPED naming it and the runtime setting");
    check_lines(carried != nullptr && carried->severity == Severity::Info && contains(carried->message, "carried") && contains(carried->message, "derived") &&
                    find_code(combat_nevr_lines, "QP.DROPPED") == nullptr,
                combat_nevr_lines, "QP5b: under nevr, a combat type with no Quest type is carried (QP.F3, Info) with its derived Quest type");

    const Lines ids = quest_preflight(fx.input());
    const QuestPreflightLine* clash = find_code(ids, "QP.SOUND_ID");
    QuestPreflightInput unknown_ids = fx.input();
    unknown_ids.quest_ids = {};
    check(clash != nullptr && clash->severity == Severity::Blocking && count_code(ids, "QP.SOUND_ID") == 1 &&
              clash->message == "'boom' clashes with a Quest game sound id; use Regenerate sound ids" && contains(clash->hint, "event") &&
              count_code(quest_preflight(unknown_ids), "QP.SOUND_ID") == 0,
          "QP6: a sound id in the Quest ids gives one Blocking QP.SOUND_ID naming the sound; unknown Quest ids give none");

    const bool stop_line = std::ranges::any_of(stock, [&](const QuestPreflightLine& l) {
        return l.code == "QP.DROPPED" && l.severity == Severity::Blocking && contains(l.message, dropped_text) && contains(l.message, "stops");
    });
    check_lines(stop_line, stock, "QP7: a component table with no Quest type gives a red QP.DROPPED naming it: the export stops at the retype");

    // A graphics table the policy drops: the export removes it before the retype, so the line is amber.
    Fixture policy;
    policy.ctx.graphics.features.resize(graphics_features().size());
    u64 graphics_type = 0;
    for (const GraphicsFeatureInfo& info : graphics_features())
        if (info.source == FeatureSource::ComponentTable && graphics_type == 0) {
            policy.ctx.graphics.features[static_cast<std::size_t>(info.feature)].step.step = Step::Dropped;
            graphics_type = graphics_type_hash(info, platform::Platform::Win10);
        }
    policy.types = {use(graphics_type, 2)};
    const Lines graphics_lines = quest_preflight(policy.input());
    const QuestPreflightLine* gdrop = find_code(graphics_lines, "QP.DROPPED");
    check_lines(graphics_type != 0 && gdrop != nullptr && gdrop->severity == Severity::Warning && contains(gdrop->message, "graphics policy") &&
                    !contains(gdrop->message, "a component type this build has no name for"),
                graphics_lines, "QP7b: a graphics table the Quest policy drops gives an amber QP.DROPPED with its name");

    // Q9c: a table of any family with no Quest type is left out, as the export leaves it (the same
    // emit::left_out_of_quest call): amber with the export's reason, never red, even when the policy keeps the feature.
    Fixture keep_all;
    keep_all.ctx.graphics.features.resize(graphics_features().size());
    u64 decal = 0;
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar && t.name == "CDecalCR") decal = t.win10;
    keep_all.types = {use(decal, 4)};
    const Lines decal_lines = quest_preflight(keep_all.input());
    const QuestPreflightLine* decal_line = find_code(decal_lines, "QP.DROPPED");
    check_lines(decal != 0 && decal_line != nullptr && decal_line->severity == Severity::Warning && contains(decal_line->message, "CDecalCR") &&
                    contains(decal_line->message, "Decals are PC-only on Quest") && contains(decal_line->message, emit::left_out_reason(decal)),
                decal_lines, "QP7c: decals (no Quest type) give an amber QP.DROPPED reading \"Decals are PC-only on Quest\", as the export leaves them out");
    keep_all.types.clear();
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar && !emit::android_type(t.win10)) keep_all.types.push_back(use(t.win10, 1));
    const Lines typeless_lines = quest_preflight(keep_all.input());
    check_lines(!keep_all.types.empty() && std::ranges::none_of(typeless_lines, [](const QuestPreflightLine& l) { return l.severity == Severity::Blocking; }),
                typeless_lines, "QP7d: no census type with no Quest type gives a red line under stock: the export leaves each one out");

    Fixture over;
    over.types = fx.types;
    over.sounds = fx.sounds;
    over.ctx.budget.live_lights = 100;
    over.ctx.budget.texture_bytes = 10u << 20;
    over.ctx.budget.texture_level = "mpl_lobby_b_lowspec";
    over.ctx.budget.audio_bytes = 0;   // unmeasured: never a line
    QuestPreflightInput heavy = over.input();
    heavy.load.live_lights = 200;
    heavy.load.audio_bytes = 5000;
    heavy.load.memory_bytes = 12u << 20;
    const Lines budget = quest_preflight(heavy);
    const bool names_lights = std::ranges::any_of(budget, [](const QuestPreflightLine& l) {
        return contains(l.message, "lights");
    });
    const bool names_texture = std::ranges::any_of(budget, [](const QuestPreflightLine& l) {
        return l.code == "QP.OVER_BUDGET" && contains(l.message, "of memory") && contains(l.message, "mpl_lobby_b") &&
               contains(l.hint, "Keep full size pictures");
    });
    QuestPreflightInput light = over.input();
    light.load.live_lights = 100;
    light.load.memory_bytes = 10u << 20;
    check(count_code(budget, "QP.OVER_BUDGET") == 1 && !names_lights && names_texture && count_code(quest_preflight(light), "QP.OVER_BUDGET") == 0,
          "QP8: QP.OVER_BUDGET for memory over its measured reference with the setting that helps; none for lights, which the export brings down");

    const QuestPreflightLine* snd = find_code(stock, "QP.SOUNDS");
    check(snd != nullptr && snd->severity == Severity::Info && contains(snd->message, "2 project sounds"), "QP8b: project sounds give one QP.SOUNDS (Info)");

    // Every line of every case above, read as the panel and the agent read it.
    std::string all;
    for (const Lines* l : {&nd, &ld, &stock, &nevr_lines, &ported, &ids, &budget, &graphics_lines}) all += dump(*l);
    check(!contains(all, "0x") && contains(all, family_name(f2)), "QP9: real type names, never \"0x\", in any line");
}

void test_order() {
    Fixture fx;
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar) fx.types.push_back(use(t.win10, 2));
    fx.sounds = {PreflightSound{"a", {200}, 1}};
    QuestPreflightInput in = fx.input();
    const std::vector<PcOnlyLine> own = {{"Your script 'Bell' works on PC only for now.", {}}};
    in.pc_only = own;
    in.load.triangles = 2;
    fx.ctx.budget.triangles = 1;
    const Lines sorted = quest_preflight(in);
    std::ranges::shuffle(fx.types, std::mt19937(7));
    in.types = fx.types;
    const Lines shuffled = quest_preflight(in);
    std::size_t rank = 0;
    bool in_code_order = true;
    for (const QuestPreflightLine& l : sorted) {
        const auto at = std::ranges::find(kPreflightCodes, std::string_view(l.code));
        if (at == kPreflightCodes.end()) in_code_order = false;
        const std::size_t r = static_cast<std::size_t>(at - kPreflightCodes.begin());
        if (r < rank) in_code_order = false;
        rank = std::max(rank, r);
    }
    check(dump(sorted) == dump(shuffled) && in_code_order && sorted.size() > 4,
          "QP10: lines follow kPreflightCodes, then type, whatever the input order (" + std::to_string(sorted.size()) + " lines)");
}

void test_missing_scripts() {
    constexpr u64 kMatchRules = 0x6FA8CC9CD721A563ull, kRifle = 0xA9DB89899292A98Full, kCatapult = 0xE917A1381816C183ull, kOnBoth = 0x08317E89CC3AE611ull, kOwn = 0x1234ull;
    constexpr u64 kPcScript = 0x06EACE9F64204FD0ull;
    const std::vector<dist::StockKeySize> pc{{kPcScript, kMatchRules, 1}, {kPcScript, kRifle, 1}, {kPcScript, kCatapult, 1}, {kPcScript, kOnBoth, 1}};
    const std::vector<dist::StockKeySize> quest{{*platform::retype(kPcScript, platform::Platform::Android), kOnBoth, 1}};
    Fixture fx;
    auto pc_index = dist::StockIndex::from_keys(platform::Platform::Win10, pc), quest_index = dist::StockIndex::from_keys(platform::Platform::Android, quest);
    check(pc_index.has_value() && quest_index.has_value(), "QP15: the two script lists load");
    if (!pc_index.has_value() || !quest_index.has_value()) return;
    fx.ctx.pc_stock = std::make_shared<const dist::StockIndex>(std::move(pc_index.value()));
    fx.ctx.quest_stock = std::make_shared<const dist::StockIndex>(std::move(quest_index.value()));
    const std::vector<u64> scripts{kOnBoth, kOwn, kCatapult, kRifle, kMatchRules};
    QuestPreflightInput    in = fx.input();
    in.script_assets = scripts;
    const Lines combat = quest_preflight(in);
    check_lines(combat.front().code == "QP.COMBAT_WALK_ONLY" && combat.front().severity == Severity::Warning && count_code(combat, "QP.SCRIPT_MISSING") == 3 &&
                    std::ranges::any_of(combat, [](const QuestPreflightLine& l) { return contains(l.message, "stay still: 1 (launch catapult)"); }),
                combat, "QP15: a combat map says first that they are not finished on Quest, then one line per effect; the user's own script is not among them");
    const std::vector<u64> doors{kCatapult};
    in.script_assets = doors;
    const Lines still = quest_preflight(in);
    check(find_code(still, "QP.SCRIPT_MISSING") != nullptr && contains(find_code(still, "QP.SCRIPT_MISSING")->hint, "the PC version keeps it"),
          "QP15c: a script only PC has is said to stay on PC, with no tool to install for it");
    in.script_assets = scripts;
    in.ctx = nullptr;
    check(quest_preflight(in).front().code == "QP.COMBAT_WALK_ONLY", "QP15b: that line does not wait for the Quest data");
}

void test_panel_and_runtime() {
    Lines nine;
    for (int i = 0; i < 7; ++i) nine.push_back({Severity::Info, "QP.F2", "info " + std::to_string(i), "", {}});
    nine.push_back({Severity::Warning, "QP.DROPPED", "warning", "", {}});
    nine.push_back({Severity::Blocking, "QP.SOUND_ID", "blocking", "", {}});
    const PreflightPanelList list = preflight_panel_lines(nine);
    check(list.shown.size() == 8 && list.more == 1 && preflight_more_text(list.more) == "and 1 more (see quest_report preflight)" &&
              list.shown[0]->message == "blocking" && list.shown[1]->message == "warning" && list.shown[7]->message == "info 5",
          "QP11: nine lines show eight (Blocking, Warning, then Info) and \"and 1 more (see quest_report preflight)\"");
    const PreflightPanelList few = preflight_panel_lines(std::span(nine).first(3));
    check(few.shown.size() == 3 && few.more == 0, "QP11b: three lines show all three and no \"more\"");

    bool round_trip = true;
    for (const persist::QuestRuntime r : {persist::QuestRuntime::Stock, persist::QuestRuntime::Nevr})
        round_trip = round_trip && parse_quest_runtime(quest_runtime_name(r)) == r;
    check(round_trip && quest_runtime_name(persist::QuestRuntime::Nevr) == "nevr" && !parse_quest_runtime("quest"),
          "QP12: the runtime names \"stock\" and \"nevr\" round-trip; another name is refused");
}

void test_timing() {
    Fixture fx;
    std::mt19937_64 rng(11);
    for (const FamilyType& t : quest_family_types())
        if (!t.sidecar && fx.types.size() < 2000) fx.types.push_back(use(t.win10, 9));
    while (fx.types.size() < 2000) fx.types.push_back(use(rng() | 1, 9));   // unnamed and ruleless: the slowest name path
    for (u32 i = 0; i < 64; ++i) {
        PreflightSound s{"sound" + std::to_string(i), {}, 1u << 20};
        for (u32& id : s.ids) id = static_cast<u32>(rng());
        fx.sounds.push_back(std::move(s));
    }
    fx.quest_ids.clear();
    for (u32 i = 0; i < 30000; ++i) fx.quest_ids.push_back(static_cast<u32>(rng()));
    std::ranges::sort(fx.quest_ids);
    fx.ctx.budget.live_lights = 1;
    QuestPreflightInput in = fx.input();
    in.load.live_lights = 2;
    std::vector<double> ms;
    std::size_t lines = 0;
    for (int run = 0; run < 7; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        lines = quest_preflight(in).size();
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::ranges::sort(ms);
#ifdef NDEBUG
    const char* config = "Release";
#else
    const char* config = "Debug";
#endif
    std::printf("     preflight: median %.3f ms, min %.3f ms over 7 runs (%s; 2000 types, 64 sounds, 30000 ids, %zu lines)\n", ms[3], ms[0], config, lines);
    check(ms[3] <= 6.0, "QP13: the predictor runs in " + std::to_string(ms[3]) + " ms (budget 2 ms, 3x slack for a loaded machine)");

    // The panel rebuilds its list once per new cost snapshot, not per frame; it must still fit well inside a frame.
    const Lines all = quest_preflight(in);
    std::vector<double> us;
    std::size_t shown = 0;
    for (int run = 0; run < 7; ++run) {
        const auto t0 = std::chrono::steady_clock::now();
        const PreflightPanelList list = preflight_panel_lines(all);
        us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
        shown += list.shown.size();
    }
    std::ranges::sort(us);
    std::printf("     panel list: median %.1f us over 7 runs (%zu lines, %zu shown)\n", us[3], all.size(), shown / 7);
    check(us[3] <= 300.0, "QP14: the panel list builds in " + std::to_string(us[3]) + " us on " + std::to_string(all.size()) +
                              " lines (UI budget 0.1 ms a frame, 3x slack; built once per snapshot)");
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i + 1 < argc; ++i)
        if (std::string_view(argv[i]) == "--mutant") perf::set_mutants(argv[i + 1]);
    test_codes();
    test_order();
    test_missing_scripts();
    test_panel_and_runtime();
    test_timing();
    std::printf("%s: %d failure(s)\n", g_failures == 0 ? "quest_preflight_tests PASS" : "quest_preflight_tests FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
