// VZ1 (VISZONES_DESIGN §5.2, §6.4): the zone model's commands, undo, journal and snapshot round trip (T-RT), and
// the refusals the design lists. No corpus: the level carries no PVS, so stock-zone edits must refuse here.
#include <echo/document-model/command_stack.hpp>
#include <echo/document-model/document.hpp>
#include <echo/persistence/project.hpp>
#include <echo/persistence/vis_zones.hpp>
#include "../src/persistence/snapshot.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

using namespace echo;
using model::VisObjectRule;
using model::VisRuleKind;
using model::VisSees;
using model::VisSeesOverride;
using model::VisUserZone;
using model::VisZoneId;
using model::VisZoneMode;
using model::VisZoneModel;

namespace {

int g_pass = 0, g_fail = 0;

void check(bool ok, const std::string& what) {
    (ok ? g_pass : g_fail)++;
    std::printf("  %s %s\n", ok ? "PASS" : "FAIL", what.c_str());
}

int finish() {
    std::printf("vis_zones_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

Obb box(f32 x, f32 half) { return Obb{{x, 1.f, 2.f}, {0.f, 0.f, 0.f, 1.f}, {half, half, half}}; }

VisUserZone zone(std::string name, Obb b = box(0.f, 4.f), VisZoneMode mode = VisZoneMode::Rules) {
    return VisUserZone{0, std::move(name), b, mode};
}

persist::VisIdSource sequence(std::vector<u64> ids) {
    return [ids = std::move(ids), at = std::size_t{0}]() mutable { return at < ids.size() ? ids[at++] : 0; };
}

bool apply(model::CommandStack& stack, Result<persist::AuthoredCommand> authored) {
    if (!authored.ok()) return false;
    stack.apply(std::move(authored.value().command));
    return true;
}

bool refused(const Result<persist::AuthoredCommand>& r, std::string_view code) {
    if (r.ok()) return false;
    for (const Diagnostic& d : r.diagnostics()) {
        if (d.severity == Severity::Blocking && d.code == code) return true;
    }
    return false;
}

std::optional<VisObjectRule> rule_of(const model::Document& doc, ActorNameHash actor) {
    for (const VisObjectRule& r : doc.vis_rules) {
        if (r.actor == actor) return r;
    }
    return std::nullopt;
}

bool rebinds(const persist::JournaledCommand& entry) {
    const Result<persist::AuthoredCommand> again = persist::rebind(entry);
    return again.ok() && again.value().entry.kind == entry.kind && again.value().entry.payload == entry.payload;
}

constexpr ActorNameHash kTied{0x1000};
constexpr ActorNameHash kAlways{0x2000};

}  // namespace

int main(int argc, char** argv) {
    const bool drop_section = argc > 2 && std::strcmp(argv[1], "--mutate") == 0 && std::strcmp(argv[2], "drop-section") == 0;
    model::Document     doc;
    model::CommandStack stack(doc);
    stack.editor().set_level_name("vz1_zones");
    persist::ProjectSettings settings;
    settings.level_name = "vz1_zones";
    const Result<std::vector<u8>> pristine = persist::write_snapshot(doc, settings);
    check(pristine.ok(), "RT0 the project without zones saves");
    if (!pristine.ok()) return finish();

    // Zones and their undo steps.
    Obb signed_zero = box(-0.f, 4.f);
    check(apply(stack, persist::author_add_vis_zone(doc, zone("Annex", signed_zero), "Add zone", sequence({5}))),
          "Z1 a user zone is added");
    check(doc.vis_zones.user.size() == 1 && doc.vis_zones.user[0].id == 5 && doc.vis_zones.user[0].name == "Annex",
          "Z2 it takes the id source's id");
    stack.undo();
    check(doc.vis_zones.empty(), "Z3 one undo removes it");
    stack.redo();
    check(doc.vis_zones.user.size() == 1, "Z4 redo restores it");
    check(apply(stack, persist::author_add_vis_zone(doc, zone("Hall", box(10.f, 2.f), VisZoneMode::AllVisible), "Add zone",
                                                    sequence({5, 0, 1ull << 62, 77}))),
          "Z5 a second zone is added");
    check(doc.vis_zones.user.size() == 2 && doc.vis_zones.user[1].id == 77,
          "Z6 a live id, 0 and an id past 2^62-1 are drawn again");

    VisZoneModel with_sees = doc.vis_zones;
    with_sees.sees.push_back(VisSeesOverride{77, 5, VisSees::Hide});
    with_sees.sees.push_back(VisSeesOverride{5, 77, VisSees::See});
    check(apply(stack, persist::author_set_vis_zones(doc, with_sees, "Sees")), "Z7 sees overrides are set");
    check(doc.vis_zones.sees.size() == 2 && doc.vis_zones.sees[0].from == 5,
          "Z8 the overrides are stored sorted by (from, to)");

    // Rules: one step for a whole change.
    const std::vector<persist::VisRuleChange> ties{
        {kTied, VisObjectRule{kTied, VisRuleKind::Zones, {77, 5, 77}}},
        {kAlways, VisObjectRule{kAlways, VisRuleKind::Always, {}}}};
    check(apply(stack, persist::author_set_vis_rules(doc, ties, "Tie")), "R1 a tie and an Always rule are set");
    const std::optional<VisObjectRule> tied = rule_of(doc, kTied);
    check(tied && tied->zones == std::vector<VisZoneId>{5, 77} && rule_of(doc, kAlways) && doc.vis_rules.size() == 2,
          "R2 the tie's zones are sorted and unique");
    stack.undo();
    check(doc.vis_rules.empty(), "R3 one undo removes both rules");
    stack.redo();
    check(doc.vis_rules.size() == 2, "R4 redo restores both");
    const std::vector<persist::VisRuleChange> to_auto{{kAlways, std::nullopt}};
    check(apply(stack, persist::author_set_vis_rules(doc, to_auto, "Auto")) && !rule_of(doc, kAlways) && rule_of(doc, kTied),
          "R5 Auto removes a rule and leaves the others");
    stack.undo();
    check(rule_of(doc, kAlways).has_value(), "R6 undoing Auto restores the rule");

    // T-RT: snapshot and journal.
    const Result<persist::AuthoredCommand> add_entry =
        persist::author_add_vis_zone(doc, zone("Probe"), "Add zone", sequence({900}));
    check(add_entry.ok() && rebinds(add_entry.value().entry), "RT1 an authored SetVisZones entry rebinds byte for byte");
    const Result<persist::AuthoredCommand> rule_entry = persist::author_set_vis_rules(doc, ties, "Tie");
    check(rule_entry.ok() && rebinds(rule_entry.value().entry), "RT2 an authored SetVisRules entry rebinds byte for byte");
    for (const char* kind : {"SetVisZones", "SetVisRules"}) {
        const Result<persist::AuthoredCommand> sample = persist::sample_of_kind(kind);
        check(sample.ok() && rebinds(sample.value().entry), std::string("RT3 ") + kind + " is a registered journal kind");
    }
    const Result<std::vector<u8>> saved = persist::write_snapshot(doc, settings);
    std::vector<u8> bytes = saved.ok() ? saved.value() : std::vector<u8>{};
    if (drop_section && bytes.size() > pristine.value().size() + 8) bytes.resize(bytes.size() - 8);
    const Result<persist::Snapshot> reloaded = persist::read_snapshot(bytes);
    check(reloaded.ok() && reloaded.value().doc.vis_zones == doc.vis_zones && reloaded.value().doc.vis_rules == doc.vis_rules,
          "RT4 save and reload keep the zones, overrides and rules");
    // The snapshot layer never handles a LevelToken: the caller re-mints identity from the name.
    model::Document rehosted = reloaded.ok() ? reloaded.value().doc : model::Document{};
    rehosted.identity = doc.identity;
    check(reloaded.ok() && model::field_equal(rehosted, doc), "RT4b the reloaded document is field_equal once re-identified");
    check(reloaded.ok() && !reloaded.value().doc.vis_zones.user.empty() &&
              std::signbit(reloaded.value().doc.vis_zones.user[0].box.pos.x),
          "RT5 a -0.0 box coordinate survives the round trip");
    model::Document other_zones = doc, other_rules = doc;
    other_zones.vis_zones.user[0].box.pos.x = 0.f;
    other_rules.vis_rules.pop_back();
    check(!model::field_equal(doc, other_zones) && !model::field_equal(doc, other_rules),
          "RT6 field_equal tells documents apart by zone bits and by rules");

    model::Document broken;
    broken.vis_zones.user.push_back(VisUserZone{0, "bad id", box(0.f, 1.f), VisZoneMode::Rules});
    broken.vis_rules = doc.vis_rules;
    const Result<std::vector<u8>> broken_bytes = persist::write_snapshot(broken, settings);
    const Result<persist::Snapshot> broken_load =
        broken_bytes.ok() ? persist::read_snapshot(broken_bytes.value()) : Result<persist::Snapshot>{};
    bool warned = false;
    for (const Diagnostic& d : broken_load.diagnostics()) warned = warned || d.code == "PRJ.VIS.REFUSED";
    check(broken_load.ok() && broken_load.value().doc.vis_zones.empty() && broken_load.value().doc.vis_rules == doc.vis_rules && warned,
          "RT7 an invalid zone section loads as no zones with a warning and keeps the rules");

    // Compound delete.
    const model::Document before_delete = doc;
    check(apply(stack, persist::author_delete_vis_zone(doc, 77, "Delete zone")), "D1 a user zone is deleted");
    check(doc.vis_zones.user.size() == 1 && doc.vis_zones.sees.empty() && rule_of(doc, kTied) &&
              rule_of(doc, kTied)->zones == std::vector<VisZoneId>{5},
          "D2 its overrides go and the tie drops it");
    check(apply(stack, persist::author_delete_vis_zone(doc, 5, "Delete zone")) && doc.vis_zones.empty() &&
              rule_of(doc, kTied) && rule_of(doc, kTied)->kind == VisRuleKind::Always && rule_of(doc, kTied)->zones.empty(),
          "D3 deleting the tie's last zone makes it Always");
    stack.undo();
    check(rule_of(doc, kTied) && rule_of(doc, kTied)->zones == std::vector<VisZoneId>{5} && doc.vis_zones.user.size() == 1,
          "D4 one undo restores the zone and the tie together");
    stack.undo();
    check(doc.vis_zones == before_delete.vis_zones && doc.vis_rules == before_delete.vis_rules, "D5 a compound delete undoes exactly");

    // Random ids.
    model::Document     fresh;
    model::CommandStack fresh_stack(fresh);
    bool ids_ok = true;
    for (int i = 0; i < 16; ++i) ids_ok = apply(fresh_stack, persist::author_add_vis_zone(fresh, zone("R"), "Add zone")) && ids_ok;
    for (std::size_t i = 0; i < fresh.vis_zones.user.size(); ++i) {
        const VisZoneId id = fresh.vis_zones.user[i].id;
        ids_ok = ids_ok && id >= 1 && id <= persist::kVisUserIdMask && (i == 0 || fresh.vis_zones.user[i - 1].id < id);
    }
    check(ids_ok && fresh.vis_zones.user.size() == 16, "ID1 16 default ids are distinct and within 1 .. 2^62-1");
    check(fresh.vis_zones.user.front().id > (1ull << 32), "ID2 default ids are not a small counter");

    // Refusals.
    const VisZoneId kStock3 = model::kVisStockZoneBit | 3;
    check(refused(persist::author_add_vis_zone(doc, zone("B", box(0.f, 4.f), VisZoneMode::Baked), "x"), "VIS.MODEL.INVALID"),
          "X1 a Baked user zone is refused");
    Obb nan_box = box(std::numeric_limits<f32>::quiet_NaN(), 4.f);
    check(refused(persist::author_add_vis_zone(doc, zone("N", nan_box), "x"), "VIS.MODEL.INVALID"), "X2 a non-finite box is refused");
    check(refused(persist::author_add_vis_zone(doc, zone("S", box(0.f, 0.01f)), "x"), "VIS.MODEL.INVALID"),
          "X3 a half under 0.05 m is refused");
    check(refused(persist::author_add_vis_zone(doc, zone("L", box(0.f, 6e4f)), "x"), "VIS.MODEL.INVALID"),
          "X4 a half over 5e4 m is refused");
    Obb flat = box(0.f, 4.f);
    flat.rot = {0.f, 0.f, 0.f, 0.f};
    check(refused(persist::author_add_vis_zone(doc, zone("Q", flat), "x"), "VIS.MODEL.INVALID"),
          "X5 a box with a zero rotation is refused");
    check(refused(persist::author_add_vis_zone(doc, zone("C"), "x", sequence({5, 5, 5})), "VIS.MODEL.NO_ID"),
          "X6 an id source that only repeats a live id is refused");
    VisZoneModel self_sees = doc.vis_zones;
    self_sees.sees = {VisSeesOverride{5, 5, VisSees::Hide}};
    check(refused(persist::author_set_vis_zones(doc, self_sees, "x"), "VIS.MODEL.INVALID"), "X7 a self override is refused");
    VisZoneModel dangling = doc.vis_zones;
    dangling.sees = {VisSeesOverride{5, 999, VisSees::Hide}};
    check(refused(persist::author_set_vis_zones(doc, dangling, "x"), "VIS.MODEL.INVALID"), "X8 an override to a missing zone is refused");
    VisZoneModel duplicate = doc.vis_zones;
    duplicate.user.push_back(duplicate.user[0]);
    check(refused(persist::author_set_vis_zones(doc, duplicate, "x"), "VIS.MODEL.INVALID"), "X9 a duplicate zone id is refused");
    VisZoneModel stock_edit;
    stock_edit.stock.push_back(model::VisStockZoneEdit{3, false, std::nullopt, VisZoneMode::Rules, ""});
    check(refused(persist::author_set_vis_zones(doc, stock_edit, "x"), "VIS.MODEL.NO_VOLUME"),
          "X10 a stock edit on a level with no carried PVS is refused");
    check(refused(persist::author_delete_vis_zone(doc, kStock3, "x"), "VIS.MODEL.MISSING_ZONE") &&
              refused(persist::author_delete_vis_zone(doc, 999, "x"), "VIS.MODEL.MISSING_ZONE"),
          "X11 deleting a zone that does not exist is refused");

    VisZoneModel full;
    for (u64 id = 1; id <= 256; ++id) full.user.push_back(VisUserZone{id, "z", box(0.f, 1.f), VisZoneMode::Rules});
    model::Document     capped;
    model::CommandStack capped_stack(capped);
    check(apply(capped_stack, persist::author_set_vis_zones(capped, full, "x")), "X12 256 user zones are accepted");
    check(refused(persist::author_add_vis_zone(capped, zone("257"), "x"), "VIS.MODEL.INVALID"), "X13 a 257th user zone is refused");
    VisZoneModel many_sees = full;
    for (u64 from = 1; from <= 65 && many_sees.sees.size() <= persist::kVisMaxSeesOverrides; ++from)
        for (u64 to = 1; to <= 65 && many_sees.sees.size() <= persist::kVisMaxSeesOverrides; ++to)
            if (from != to) many_sees.sees.push_back(VisSeesOverride{from, to, VisSees::See});
    check(refused(persist::author_set_vis_zones(capped, many_sees, "x"), "VIS.MODEL.INVALID"), "X14 4097 overrides are refused");
    many_sees.sees.pop_back();
    check(persist::author_set_vis_zones(capped, many_sees, "x").ok(), "X15 4096 overrides are accepted");

    const std::vector<persist::VisRuleChange> empty_tie{{kTied, VisObjectRule{kTied, VisRuleKind::Zones, {}}}};
    check(refused(persist::author_set_vis_rules(doc, empty_tie, "x"), "VIS.RULE.INVALID"), "X16 an empty Zones set is refused");
    const std::vector<persist::VisRuleChange> missing{{kTied, VisObjectRule{kTied, VisRuleKind::Zones, {5, 999}}}};
    check(refused(persist::author_set_vis_rules(doc, missing, "x"), "VIS.RULE.MISSING_ZONE"), "X17 a tie to a missing zone is refused");
    const std::vector<persist::VisRuleChange> stock_tie{{kTied, VisObjectRule{kTied, VisRuleKind::Zones, {kStock3}}}};
    check(refused(persist::author_set_vis_rules(doc, stock_tie, "x"), "VIS.RULE.MISSING_ZONE"),
          "X18 a tie to a stock zone the level lacks is refused");
    const std::vector<persist::VisRuleChange> twice{{kTied, std::nullopt}, {kTied, VisObjectRule{kTied, VisRuleKind::Always, {}}}};
    check(refused(persist::author_set_vis_rules(doc, twice, "x"), "VIS.RULE.INVALID"), "X19 one actor named twice is refused");
    const std::vector<persist::VisRuleChange> mismatch{{kTied, VisObjectRule{kAlways, VisRuleKind::Always, {}}}};
    check(refused(persist::author_set_vis_rules(doc, mismatch, "x"), "VIS.RULE.INVALID"), "X20 a rule for another actor is refused");
    const std::vector<persist::VisRuleChange> always_zones{{kTied, VisObjectRule{kTied, VisRuleKind::Always, {5}}}};
    check(refused(persist::author_set_vis_rules(doc, always_zones, "x"), "VIS.RULE.INVALID"), "X21 an Always rule naming zones is refused");
    return finish();
}
