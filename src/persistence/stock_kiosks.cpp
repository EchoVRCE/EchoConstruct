#include <echo/persistence/stock_kiosks.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/minted_name.hpp>

#include <echo/codecs/cr_ownership.hpp>
#include <echo/codecs/emitters.hpp>
#include <echo/codecs/placement_model.hpp>
#include <echo/codecs/tables.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/gameplay_hosts.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/persistence/kit_closure.hpp>
#include <echo/persistence/kit_insert.hpp>

#include <algorithm>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace echo::persist {
namespace {

std::vector<Diagnostic> refusal(const char* code, std::string message) {
    return {Diagnostic{Severity::Blocking, code, std::move(message), {}, {}}};
}

std::string actor_called(u64 nodeid) { return foundation::id_name(nodeid, foundation::IdKind::Actor); }
std::string script_called(u64 asset) { return foundation::id_name(asset, foundation::IdKind::Script); }

std::optional<u64> held_u64(const model::FieldValue& value) {
    if (const auto* sym = std::get_if<Symbol64>(&value.v)) return static_cast<u64>(*sym);
    if (const auto* raw = std::get_if<u64>(&value.v)) return *raw;
    return std::nullopt;
}

std::vector<std::string> split_tabs(const std::string& line) {
    std::vector<std::string> cells;
    std::string cell;
    std::istringstream in(line);
    while (std::getline(in, cell, '\t')) cells.push_back(cell);
    return cells;
}

const codecs::CrEmitter* emitter_named(std::string_view type_name) {
    for (const codecs::CrEmitter& e : codecs::cr_emitters()) {
        if (e.type_name == type_name) return &e;
    }
    return nullptr;
}

// the wiring names a level by hash when the dump had no name for it, else by name
u64 wiring_level(const std::string& cell) {
    return cell.starts_with("0x") ? std::strtoull(cell.c_str(), nullptr, 16) : static_cast<u64>(rad_hash(cell));
}

}  // namespace

Result<std::vector<StockKiosk>> read_stock_kiosks(const std::filesystem::path& wiring, std::span<const std::string> level_names) {
    std::ifstream in(wiring);
    if (!in) return refusal("KIOSK.LIST_UNREAD", "Cannot read the kiosk list " + echo::path_utf8(wiring) + ".");
    std::unordered_map<u64, const std::string*> level_of;
    for (const std::string& name : level_names) level_of.emplace(static_cast<u64>(rad_hash(name)), &name);

    std::vector<StockKiosk> kiosks;
    std::map<std::pair<u64, u64>, std::size_t> index;   // (level hash, actor) -> kiosks
    std::vector<std::unordered_set<u64>> buttons;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (header) {
            header = false;
            continue;
        }
        const std::vector<std::string> cells = split_tabs(line);
        if (cells.size() < 8) return refusal("KIOSK.LIST_ROW", "The kiosk list has a short row: " + line);
        if (cells[7].find("CCanvasUICR") == std::string::npos) continue;
        const u64 level = wiring_level(cells[0]);
        const auto name = level_of.find(level);
        if (name == level_of.end()) continue;
        const u64 actor = std::strtoull(cells[1].c_str(), nullptr, 16);
        const auto [at, added] = index.emplace(std::pair{level, actor}, kiosks.size());
        if (added) {
            kiosks.push_back({*name->second, actor, 0, {}});
            buttons.emplace_back();
        }
        buttons[at->second].insert(std::strtoull(cells[2].c_str(), nullptr, 16));
    }
    for (std::size_t i = 0; i < kiosks.size(); ++i) kiosks[i].buttons = buttons[i].size();
    std::stable_sort(kiosks.begin(), kiosks.end(), [](const StockKiosk& a, const StockKiosk& b) { return a.level < b.level; });
    std::size_t number = 0;
    for (std::size_t i = 0; i < kiosks.size(); ++i) {
        number = (i > 0 && kiosks[i - 1].level == kiosks[i].level) ? number + 1 : 1;
        kiosks[i].title = "Kiosk " + std::to_string(number) + " (" + std::to_string(kiosks[i].buttons)
                        + (kiosks[i].buttons == 1 ? " button)" : " buttons)");
    }
    return kiosks;
}

Result<std::vector<LibraryKiosk>> read_library_kiosks(const std::filesystem::path& table, std::span<const std::string> level_names) {
    std::ifstream in(table);
    if (!in) return refusal("KIOSK.LIST_UNREAD", "Cannot read the kiosk list " + echo::path_utf8(table) + ".");
    std::vector<LibraryKiosk> kiosks;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (header) {
            header = false;
            continue;
        }
        std::vector<std::string> cells = split_tabs(line);
        if (cells.size() != 5) return refusal("KIOSK.LIST_ROW", "The kiosk list has a damaged row: " + line);
        if (std::find(level_names.begin(), level_names.end(), cells[0]) == level_names.end()) continue;
        LibraryKiosk kiosk;
        kiosk.kiosk.level = std::move(cells[0]);
        kiosk.kiosk.actor = std::strtoull(cells[1].c_str(), nullptr, 16);
        kiosk.picture = cells[2] == "picture";
        kiosk.kiosk.title = std::move(cells[3]);
        kiosk.note = std::move(cells[4]);
        kiosks.push_back(std::move(kiosk));
    }
    return kiosks;
}

Result<std::vector<StockKiosk>> read_stock_button_templates(const std::filesystem::path& wiring,
                                                            std::span<const std::string> level_names) {
    // kiosk_wiring.tsv's `button` column for CR15ButtonInteractCRWin10
    constexpr u64 kButtonSystem = 0xF5574A730BBB0428ull;
    std::ifstream in(wiring);
    if (!in) return refusal("KIOSK.LIST_UNREAD", "Cannot read the kiosk list " + echo::path_utf8(wiring) + ".");
    std::unordered_map<u64, const std::string*> level_of;
    for (const std::string& name : level_names) level_of.emplace(static_cast<u64>(rad_hash(name)), &name);

    struct Row {
        const std::string* level;
        u64                actor;
        std::string        shape;
    };
    std::vector<Row> rows;
    std::map<std::string, std::size_t> shape_count;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        if (header) {
            header = false;
            continue;
        }
        const std::vector<std::string> cells = split_tabs(line);
        if (cells.size() < 8) return refusal("KIOSK.LIST_ROW", "The kiosk list has a short row: " + line);
        if (std::strtoull(cells[2].c_str(), nullptr, 16) != kButtonSystem) continue;
        const auto name = level_of.find(wiring_level(cells[0]));
        if (name == level_of.end()) continue;
        rows.push_back({name->second, std::strtoull(cells[1].c_str(), nullptr, 16), cells[7]});
        ++shape_count[cells[7]];
    }
    if (rows.empty()) return refusal("BUTTON.NO_TEMPLATE", "The kiosk list names no stock button on the levels this install has.");

    const std::string& common = std::max_element(shape_count.begin(), shape_count.end(), [](const auto& a, const auto& b) {
        return a.second < b.second;
    })->first;
    std::vector<StockKiosk> buttons;
    std::set<std::pair<const std::string*, u64>> seen;
    for (const Row& row : rows) {
        if (row.shape != common || !seen.emplace(row.level, row.actor).second) continue;
        buttons.push_back({*row.level, row.actor, 1, "Button", row.shape});
    }
    return buttons;
}

namespace {

// The first of the button's press events that is set, or nullptr.
const char* wired_event(const model::Actor& button, const codecs::CrEmitter& interact) {
    for (const model::ComponentInstance& c : button.components) {
        if (c.system != interact.system) continue;
        for (const char* name : {"pressedevent", "pressstartedevent", "releasedevent", "fullydepressedevent"}) {
            const std::optional<FieldId> id = codecs::record_field_id(interact.system, name);
            const auto held = !id ? c.fields.end()
                                  : std::find_if(c.fields.begin(), c.fields.end(), [&](const auto& f) { return f.first == *id; });
            const std::optional<u64> event = held == c.fields.end() ? std::nullopt : held_u64(held->second);
            if (event && *event != ~u64{0}) return name;
        }
    }
    return nullptr;
}

bool hosts_script(const model::Actor& actor, CsNameHash script_system) {
    return std::any_of(actor.components.begin(), actor.components.end(),
                       [&](const model::ComponentInstance& c) { return c.system == script_system; });
}

// The script assets of the CScriptCR rows the actor hosts itself; false when a row's asset does not read.
bool hosted_scripts(const model::Actor& actor, const codecs::CrEmitter& script, std::vector<u64>& assets) {
    const std::optional<FieldId> asset_field = codecs::record_field_id(script.system, "scriptasset");
    for (const model::ComponentInstance& c : actor.components) {
        if (c.system != script.system) continue;
        const auto held = !asset_field ? c.fields.end()
                                       : std::find_if(c.fields.begin(), c.fields.end(), [&](const auto& f) { return f.first == *asset_field; });
        const std::optional<u64> asset = held == c.fields.end() ? std::nullopt : held_u64(held->second);
        if (!asset) return false;
        assets.push_back(*asset);
    }
    return true;
}

// The actors the button's own scripts name in their actordata, other than the button itself.
std::vector<u64> script_targets_beyond(const model::Document& source, u64 button, std::span<const u64> scripts) {
    std::vector<u64> beyond;
    for (const u64 asset : scripts)
        for (const u64 target : script_actordata_targets(source, button, asset))
            if (target != button) beyond.push_back(target);
    return beyond;
}

}  // namespace

Result<StockButtonPick> pick_stock_button(std::span<const StockKiosk> templates,
                                          const std::function<const model::Document*(const std::string&)>& level_of) {
    const codecs::CrEmitter* interact = emitter_named("CR15ButtonInteractCRWin10");
    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    if (interact == nullptr || script == nullptr) return refusal("BUTTON.NO_SPEC", "The registry has no CR15ButtonInteractCRWin10 or CScriptCRWin10 shape.");

    struct Candidate {
        const StockKiosk* button;
        bool              unwired;          // sends no press event to a kiosk script
        bool              self_contained;   // its own scripts name no actor but itself
        bool              scripted;
    };
    std::map<std::vector<u64>, std::vector<Candidate>> groups;
    std::size_t surveyed = 0;
    for (const StockKiosk& t : templates) {
        const model::Document* level = level_of(t.level);
        const model::Actor* actor = level ? model::find_actor_by_nodeid(*level, static_cast<ActorNameHash>(t.actor)) : nullptr;
        if (actor == nullptr) continue;
        std::vector<u64> types;
        for (const model::ComponentInstance& c : actor->components) types.push_back(static_cast<u64>(c.system));
        std::sort(types.begin(), types.end());
        std::vector<u64> scripts;
        const bool readable = hosted_scripts(*actor, *script, scripts);
        const bool self_contained = readable && script_targets_beyond(*level, t.actor, scripts).empty();
        groups[std::move(types)].push_back(
            {&t, wired_event(*actor, *interact) == nullptr, self_contained, hosts_script(*actor, script->system)});
        ++surveyed;
    }
    if (groups.empty()) return refusal("BUTTON.NO_TEMPLATE", "No stock button template is on a level this install can read.");

    // Ties go to the group seen first, so the pick follows file order.
    const std::vector<Candidate>* commonest = nullptr;
    for (const StockKiosk& t : templates) {
        for (const auto& [types, members] : groups) {
            if (members.front().button != &t) continue;
            if (commonest == nullptr || members.size() > commonest->size()) commonest = &members;
        }
    }
    const auto best = std::find_if(commonest->begin(), commonest->end(), [](const Candidate& c) { return c.unwired && c.self_contained; });
    const auto unwired = std::find_if(commonest->begin(), commonest->end(), [](const Candidate& c) { return c.unwired; });
    const Candidate& pick = best != commonest->end() ? *best : unwired != commonest->end() ? *unwired : commonest->front();
    return StockButtonPick{*pick.button, commonest->size(), surveyed, pick.scripted};
}

Result<StockButtonPick> pick_stock_screen(std::span<const std::string> levels,
                                          const std::function<const model::Document*(const std::string&)>& level_of,
                                          const std::function<bool(u64 canvas)>& addable,
                                          std::span<const kits::FrameRow> frames) {
    const codecs::CrEmitter* interact = emitter_named("CR15ButtonInteractCRWin10");
    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    const CsNameHash canvas = codecs::system_of_type("CCanvasUICRWin10");
    if (interact == nullptr || script == nullptr || canvas == CsNameHash{}) {
        return refusal("SCREEN.NO_SPEC", "The registry has no CCanvasUICRWin10, CR15ButtonInteractCRWin10 or CScriptCRWin10 shape.");
    }
    struct Candidate {
        StockKiosk screen;
        bool       addable;
        bool       scripted;
    };
    std::map<std::vector<u64>, std::vector<Candidate>> groups;
    std::vector<const std::vector<Candidate>*> first_seen;
    std::size_t surveyed = 0;
    for (const std::string& name : levels) {
        const model::Document* level = level_of(name);
        if (level == nullptr) continue;
        std::unordered_map<u32, std::vector<const model::Actor*>> children;
        for (const model::Actor& a : level->actors) {
            if (a.parent) children[static_cast<u32>(*a.parent)].push_back(&a);
        }
        for (const model::Actor& a : level->actors) {
            const auto shown = std::find_if(a.components.begin(), a.components.end(),
                                            [&](const model::ComponentInstance& c) { return c.system == canvas; });
            if (shown == a.components.end()) continue;
            // A screen drawn on its object's model has no pointer interface, so a button added to its copy is never
            // pressed (PRJ.CANVAS_EDIT.NOT_PRESSABLE).
            if (!codecs::actor_takes_button_presses(a)) continue;
            // The screen alone: nothing in its subtree is a physical button; a script there is a fallback (scripted).
            std::vector<u64> types;
            bool button = false, scripted = false;
            std::vector<const model::Actor*> walk{&a};
            for (std::size_t i = 0; i < walk.size() && !button; ++i) {
                for (const model::ComponentInstance& c : walk[i]->components) {
                    button = button || c.system == interact->system;
                    scripted = scripted || c.system == script->system;
                    types.push_back(static_cast<u64>(c.system));
                }
                if (const auto kids = children.find(static_cast<u32>(walk[i]->id)); kids != children.end()) {
                    walk.insert(walk.end(), kids->second.begin(), kids->second.end());
                }
            }
            if (button) continue;
            std::sort(types.begin(), types.end());
            u64 asset = 0;
            for (const auto& [field, value] : shown->fields) {
                if (const std::optional<u64> held = held_u64(value); held && field == FieldId{21}) asset = *held;
            }
            if (asset == 0 || asset == ~u64{0}) continue;
            std::vector<Candidate>& group = groups[std::move(types)];
            if (group.empty()) first_seen.push_back(&group);
            group.push_back({StockKiosk{name, static_cast<u64>(a.nodeid), 0, "Screen " + persistence::shown_actor_name(a.name), {}}, addable(asset), scripted});
            ++surveyed;
        }
    }
    if (groups.empty()) {
        return refusal("SCREEN.NONE", "No stock screen that takes button presses (a CR15PointerInterfaceCR on its canvas actor) and "
                                      "holds no physical button is on a level this install can read.");
    }
    // The pick rule: rank the groups script-free first, then by size, largest first (stable, so ties go to the group
    // seen first and the pick follows level and file order). A group's members share their script systems, so its
    // first member says. A member is insertable when its kit builds; stock_kiosk_kit refuses a screen that a script
    // outside it names. The pick is the first ranked group with at least one insertable member, and in it the first
    // insertable member whose layout is decoded (addable), else its first insertable member. A group with no
    // insertable member is skipped whatever its size.
    std::stable_sort(first_seen.begin(), first_seen.end(), [](const std::vector<Candidate>* a, const std::vector<Candidate>* b) {
        if (a->front().scripted != b->front().scripted) return !a->front().scripted;
        return a->size() > b->size();
    });
    std::string group_reason;
    const auto insertable = [&](const Candidate& c) {
        const model::Document* level = level_of(c.screen.level);
        if (level == nullptr) return false;
        Result<kits::Kit> kit = stock_kiosk_kit(*level, c.screen);
        std::vector<const model::Actor*> members;
        if (kit.has_value()) {
            for (const kits::Member& m : kit.value().members) {
                if (const model::Actor* a = model::find_actor_by_nodeid(*level, static_cast<ActorNameHash>(m.nodeid))) members.push_back(a);
            }
        }
        Status moved = kit.has_value() ? kit_frames_known(members, frames) : Status{};
        const auto& why = kit.has_value() ? moved.diagnostics() : kit.diagnostics();
        if (group_reason.empty() && !why.empty()) group_reason = c.screen.title + " on " + c.screen.level + ": " + why.front().message;
        return kit.has_value() && moved.ok();
    };
    std::size_t skipped_groups = 0;
    std::string reasons;
    for (const std::vector<Candidate>* group : first_seen) {
        group_reason.clear();
        const Candidate* pick = nullptr;
        for (const bool want_addable : {true, false}) {
            for (const Candidate& c : *group) {
                if (c.addable == want_addable && insertable(c)) {
                    pick = &c;
                    break;
                }
            }
            if (pick != nullptr) break;
        }
        if (pick != nullptr) return StockButtonPick{pick->screen, group->size(), surveyed, pick->scripted};
        ++skipped_groups;
        reasons += " (" + std::to_string(skipped_groups) + ") " + group_reason;
    }
    return refusal("SCREEN.NONE_INSERTABLE", "None of the " + std::to_string(surveyed) + " stock screens in "
                   + std::to_string(skipped_groups) + " groups can be copied (a script outside it names its pieces, or a "
                   "position in it cannot be moved). Each group's first:" + reasons);
}

// A user's button is a complete copy of a stock button. The kiosk's script, and the events it listens for, stay
// with the kiosk: a template whose events are wired is refused, so a copy presses nothing until the user picks its
// press event, and inbound references (the kiosk script naming the original) are not copied. The script the
// button hosts itself is the game's generic button script (press sound, highlight, pulse, label): its CScriptCR
// row is copied, a reference to the stock CScriptResource every install has.
Result<kits::Kit> stock_button_kit(const model::Document& source, const StockKiosk& button) {
    const model::Actor* root = model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(button.actor));
    if (root == nullptr) return refusal("BUTTON.NOT_IN_LEVEL", button.level + " has no actor " + actor_called(button.actor) + ".");

    const codecs::CrEmitter* interact = emitter_named("CR15ButtonInteractCRWin10");
    if (interact == nullptr) return refusal("BUTTON.NO_SPEC", "The registry has no CR15ButtonInteractCRWin10 shape.");
    if (const char* name = wired_event(*root, *interact)) {
        return refusal("BUTTON.WIRED", "Button " + actor_called(button.actor) + " on " + button.level + " sends " + name
                       + " to its kiosk's script; a copy would press the kiosk.");
    }

    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    if (script == nullptr) return refusal("BUTTON.NO_SPEC", "The registry has no CScriptCRWin10 shape.");
    std::vector<u64> own_scripts;
    if (!hosted_scripts(*root, *script, own_scripts)) {
        return refusal("BUTTON.SCRIPT", "Button " + actor_called(button.actor) + " on " + button.level + " hosts a script whose asset does not read.");
    }
    // kit_insert carries only the listed scripts of a listed host: the button's own, never another piece's.
    kits::ClosureOptions options;
    for (const u64 asset : own_scripts) options.scripts.emplace_back(asset, button.actor);
    const kits::ClosureRoot roots[] = {{button.actor, kits::Role::Spawn, true}};
    Result<kits::Closure> closure = kit_closure(source, roots, options);
    if (!closure.has_value()) return std::vector<Diagnostic>(closure.diagnostics().begin(), closure.diagnostics().end());
    const kits::Closure& c = closure.value();
    if (!c.carried_rows.empty()) {
        return refusal("BUTTON.CARRIED_ROW", "Button piece " + actor_called(c.carried_rows.front().owner) + " owns a "
                       + c.carried_rows.front().table + " row, which the editor cannot write verbatim yet.");
    }
    for (const auto& carried : c.scripts) {
        if (carried.host != button.actor || std::find(own_scripts.begin(), own_scripts.end(), carried.asset) == own_scripts.end()) {
            return refusal("BUTTON.SCRIPT", "Button " + actor_called(button.actor) + " on " + button.level + " would carry script "
                           + script_called(carried.asset) + " on piece " + actor_called(carried.host) + "; a button copy carries only the button's own script.");
        }
    }
    if (c.scripts.size() != own_scripts.size()) {
        return refusal("BUTTON.SCRIPT", "Button " + actor_called(button.actor) + " on " + button.level
                       + " would lose its own script, which plays its press sound and highlight.");
    }
    for (const u64 target : script_targets_beyond(source, button.actor, own_scripts)) {
        const bool member = std::any_of(c.members.begin(), c.members.end(), [&](const kits::ClosureMember& m) { return m.nodeid == target; });
        if (!member) {
            return refusal("BUTTON.OUTSIDE_REF", "Button " + actor_called(button.actor) + "'s own script names " + actor_called(target)
                           + ", which is not part of the button.");
        }
    }
    for (const kits::UnclassifiedRef& ref : c.unclassified) {
        const bool from_member = std::any_of(c.members.begin(), c.members.end(), [&](const kits::ClosureMember& m) { return m.nodeid == ref.from; });
        if (from_member) {
            return refusal("BUTTON.OUTSIDE_REF", "Button piece " + actor_called(ref.from) + " (" + ref.field + ") names "
                           + actor_called(ref.target) + ", which is not part of the button.");
        }
    }

    kits::Kit kit;
    kit.key = persistence::kit_identity({persistence::KitKey::Stock::Button, button.actor, {}});
    kit.title = "Button";
    kit.description = "Stock button from " + button.level + " with the components every copy of it carries and its own "
                      "stock button script; it presses nothing until its press event is set.";
    kit.source = button.level;
    for (const kits::ClosureMember& m : c.members) kit.members.push_back({m.nodeid, m.naming, m.pose, m.why, m.identity});
    kit.aliases = c.aliases;
    kit.drops = c.drops;
    kit.scene_rows = c.scene_rows;
    kit.root_shapes = c.root_shapes;
    kit.balance_owners = c.balance_owners;
    kit.scripts = c.scripts;
    kit.anchor = Trs{};
    kit.anchor.pos = root->transform.pos;
    return kit;
}

namespace {

Result<kits::Kit> kit_of_closure(const kits::Closure& c, const StockKiosk& kiosk, const model::Actor& root) {
    if (!c.carried_rows.empty()) {
        return refusal("KIOSK.CARRIED_ROW", "Kiosk piece " + actor_called(c.carried_rows.front().owner) + " owns a "
                       + c.carried_rows.front().table + " row, which the editor cannot write verbatim yet.");
    }
    if (!c.unclassified.empty()) {
        const kits::UnclassifiedRef& ref = c.unclassified.front();
        const bool from_member = std::any_of(c.members.begin(), c.members.end(), [&](const kits::ClosureMember& m) { return m.nodeid == ref.from; });
        if (!from_member) {
            return refusal("KIOSK.SHARED_SCRIPT", "Actor " + actor_called(ref.from) + " outside the kiosk names kiosk piece " + actor_called(ref.target)
                           + " (" + ref.field + "); its script also drives other kiosks, so a copy would be inert.");
        }
        return refusal("KIOSK.OUTSIDE_REF", "Kiosk piece " + actor_called(ref.from) + " (" + ref.field + ") names "
                       + actor_called(ref.target) + ", which is not part of the kiosk.");
    }

    kits::Kit kit;
    kit.key = persistence::kit_identity({persistence::KitKey::Stock::Kiosk, kiosk.actor, {}});
    kit.title = kiosk.level + ": " + kiosk.title;
    kit.description = "Stock kiosk from " + kiosk.level + ", inserted verbatim: canvas, buttons and script.";
    kit.source = kiosk.level;
    for (const kits::ClosureMember& m : c.members) kit.members.push_back({m.nodeid, m.naming, m.pose, m.why, m.identity});
    kit.aliases = c.aliases;
    kit.scripts = c.scripts;
    kit.drops = c.drops;
    kit.scene_rows = c.scene_rows;
    kit.root_shapes = c.root_shapes;
    kit.balance_owners = c.balance_owners;
    kit.anchor = Trs{};
    kit.anchor.pos = root.transform.pos;
    return kit;
}

}  // namespace

Result<kits::Kit> working_kiosk_kit(const model::Document& source, const StockKiosk& kiosk) {
    const model::Actor* named = model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(kiosk.actor));
    if (named == nullptr) return refusal("KIOSK.NOT_IN_LEVEL", kiosk.level + " has no actor " + actor_called(kiosk.actor) + ".");
    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    if (script == nullptr) return refusal("KIOSK.NO_SPEC", "The registry has no CScriptCRWin10 shape.");

    std::unordered_map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : source.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    const auto parent_of = [&](const model::Actor& a) -> const model::Actor* {
        const auto parent = a.parent ? by_id.find(static_cast<u32>(*a.parent)) : by_id.end();
        return parent == by_id.end() ? nullptr : parent->second;
    };
    const auto under = [&](const model::Actor* at, const model::Actor* top) {
        for (std::size_t depth = 0; at != nullptr && depth < source.actors.size(); ++depth, at = parent_of(*at)) {
            if (at == top) return true;
        }
        return false;
    };
    // The topmost object above a piece whose script drives it or what hangs under it. A script above that names none of
    // them has other work: Combat's moves the one loadout podium about between the spawn rooms.
    const auto whole = [&](const model::Actor& piece) {
        const model::Actor* top = &piece;
        const model::Actor* at = parent_of(piece);
        for (std::size_t depth = 0; at != nullptr && depth < source.actors.size(); ++depth, at = parent_of(*at)) {
            std::vector<u64> scripts;
            hosted_scripts(*at, *script, scripts);
            const std::vector<u64> driven = script_targets_beyond(source, static_cast<u64>(at->nodeid), scripts);
            if (std::ranges::any_of(driven, [&](u64 t) { return under(model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(t)), top); })) top = at;
        }
        return top;
    };

    const model::Actor* root = whole(*named);
    std::vector<kits::ClosureRoot> roots{{static_cast<u64>(root->nodeid), kits::Role::ScriptHost, true, true}};
    std::unordered_set<u64> rooted{roots.front().nodeid};
    for (;;) {
        Result<kits::Closure> closure = kit_closure(source, roots, {});
        if (!closure.has_value()) return std::vector<Diagnostic>(closure.diagnostics().begin(), closure.diagnostics().end());
        std::unordered_set<u64> members;
        for (const kits::ClosureMember& m : closure.value().members) members.insert(m.nodeid);
        const std::size_t before = roots.size();
        for (const kits::UnclassifiedRef& ref : closure.value().unclassified) {
            const model::Actor* driver = members.contains(ref.from) ? nullptr : model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(ref.from));
            if (driver == nullptr) continue;
            const u64 host = static_cast<u64>(whole(*driver)->nodeid);
            if (rooted.insert(host).second) roots.push_back({host, kits::Role::ScriptHost, true, true});
        }
        if (roots.size() > before) continue;
        Result<kits::Kit> kit = kit_of_closure(closure.value(), kiosk, *root);
        // The scripts reach the pieces through their rows, which follow a new name; a kept name would allow one copy only.
        if (kit.has_value()) {
            for (kits::Member& m : kit.value().members) {
                if (!m.identity) m.naming = kits::Naming::Mint;
            }
        }
        return kit;
    }
}

Result<kits::Kit> kiosk_picture_kit(const model::Document& source, const StockKiosk& kiosk) {
    const model::Actor* root = model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(kiosk.actor));
    if (root == nullptr) return refusal("KIOSK.NOT_IN_LEVEL", kiosk.level + " has no actor " + actor_called(kiosk.actor) + ".");
    kits::ClosureOptions options;
    for (const model::Actor& a : source.actors) options.scripts.emplace_back(u64{0}, static_cast<u64>(a.nodeid));
    const kits::ClosureRoot roots[] = {{kiosk.actor, kits::Role::ScriptHost, true, true}};
    Result<kits::Closure> closure = kit_closure(source, roots, options);
    if (!closure.has_value()) return std::vector<Diagnostic>(closure.diagnostics().begin(), closure.diagnostics().end());
    kits::Closure& c = closure.value();
    std::erase_if(c.unclassified, [&](const kits::UnclassifiedRef& ref) {
        return std::ranges::none_of(c.members, [&](const kits::ClosureMember& m) { return m.nodeid == ref.from; });
    });
    Result<kits::Kit> kit = kit_of_closure(c, kiosk, *root);
    if (!kit.has_value()) return kit;
    kit.value().aliases.clear();   // the names the game's own scripts call it by
    for (kits::Member& m : kit.value().members) {
        if (!m.identity) m.naming = kits::Naming::Mint;
        // a host listed with no real script brings none of its own
        kit.value().scripts.push_back(kits::Script{0, m.nodeid, false});
    }
    return kit;
}

Result<kits::Kit> stock_kiosk_kit(const model::Document& source, const StockKiosk& kiosk) {
    const model::Actor* root = model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(kiosk.actor));
    if (root == nullptr) return refusal("KIOSK.NOT_IN_LEVEL", kiosk.level + " has no actor " + actor_called(kiosk.actor) + ".");

    std::unordered_map<u32, const model::Actor*> by_id;
    for (const model::Actor& a : source.actors) by_id.emplace(static_cast<u32>(a.id), &a);
    const auto in_kiosk = [&](const model::Actor& a) {
        const model::Actor* at = &a;
        for (std::size_t depth = 0; at != nullptr && depth < source.actors.size(); ++depth) {
            if (at->id == root->id) return true;
            if (!at->parent) return false;
            const auto parent = by_id.find(static_cast<u32>(*at->parent));
            at = parent == by_id.end() ? nullptr : parent->second;
        }
        return false;
    };

    std::vector<kits::ClosureRoot> roots{{kiosk.actor, kits::Role::ScriptHost, true}};
    std::unordered_set<u64> rooted{kiosk.actor};
    kits::ClosureOptions options;
    const codecs::CrEmitter* script = emitter_named("CScriptCRWin10");
    const std::optional<FieldId> asset_field = script ? codecs::record_field_id(script->system, "scriptasset") : std::nullopt;
    for (const model::Actor& host : source.actors) {
        for (const model::ComponentInstance& c : host.components) {
            if (script == nullptr || !asset_field || codecs::cr_emitter_for_system(c.system) != script) continue;
            const auto held = std::find_if(c.fields.begin(), c.fields.end(), [&](const auto& f) { return f.first == *asset_field; });
            const std::optional<u64> asset = held == c.fields.end() ? std::nullopt : held_u64(held->second);
            if (!asset) continue;
            const u64 host_nodeid = static_cast<u64>(host.nodeid);
            bool ours = in_kiosk(host);
            if (!ours) {
                const std::vector<u64> targets = script_actordata_targets(source, host_nodeid, *asset);
                ours = !targets.empty() && std::all_of(targets.begin(), targets.end(), [&](u64 t) {
                    const model::Actor* target = model::find_actor_by_nodeid(source, static_cast<ActorNameHash>(t));
                    return target != nullptr && in_kiosk(*target);
                });
                if (ours && rooted.insert(host_nodeid).second) roots.push_back({host_nodeid, kits::Role::ScriptHost, true});
            }
            if (ours) options.scripts.emplace_back(*asset, host_nodeid);
        }
    }

    Result<kits::Closure> closure = kit_closure(source, roots, options);
    if (!closure.has_value()) return std::vector<Diagnostic>(closure.diagnostics().begin(), closure.diagnostics().end());
    return kit_of_closure(closure.value(), kiosk, *root);
}

Result<ButtonDonorPick> pick_canvas_button_donor(const ScreenSurvey& survey, const std::function<bool(u64 element)>& answered) {
    const u64 pointer = rad_hash_seeded(~0ull, "R15PointerInteractBehavior");
    for (const auto& [id, canvas] : survey.canvases) {
        for (const codecs::UiBehaviour& b : canvas.behaviours) {
            if (b.type != pointer || b.prim >= canvas.prims.size()) continue;
            const u64 element = canvas.prims[b.prim].name;
            if (answered && answered(element)) continue;
            return ButtonDonorPick{id, b.prim, element};
        }
    }
    return refusal("KIOSK.BUTTON_DONOR", "No stock screen in your install has a button that no script of this level answers.");
}

}  // namespace echo::persist
