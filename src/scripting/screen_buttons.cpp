#include <echo/scripting/screen_buttons.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/codecs/ui_canvas_add.hpp>
#include <echo/document-model/nested_access.hpp>
#include <echo/document-model/ui_canvas_edits.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/scripting/data_edges.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/lift.hpp>
#include <echo/scripting/script_rekey.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <utility>

namespace echo::script {
namespace {

Diagnostic blocking(std::string code, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), {}, {}};
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool is_button_state(u64 state) { return !button_state_name(state).empty(); }

// Calls visit(dll offset of the 8 immediate bytes, value) for every imm64 of every distinct shouldexecute gate.
template <class Visit>
void for_each_gate_immediate(const ScriptModule& module, const FlowFacts& flow, Visit&& visit) {
    const std::span<const u8> dll = module.dll();
    std::vector<u64> gates;
    for (const FlowListener& l : flow.listeners) {
        if (l.gate == "shouldexecute") gates.push_back(l.gate_node.value_or(l.node));
    }
    std::sort(gates.begin(), gates.end());
    gates.erase(std::unique(gates.begin(), gates.end()), gates.end());
    for (const u64 gate : gates) {
        char name[64];
        std::snprintf(name, sizeof name, "expression_%llx_shouldexecute", static_cast<unsigned long long>(gate));
        const Result<std::span<const u8>> body = module.function_body(name);
        if (!body.has_value()) continue;
        const std::span<const u8> b = body.value();
        if (b.data() < dll.data() || b.data() + b.size() > dll.data() + dll.size()) continue;
        const std::size_t base = static_cast<std::size_t>(b.data() - dll.data());
        for (std::size_t i = 0; i + 10 <= b.size(); ++i) {
            const bool rex_w = b[i] == 0x48 || b[i] == 0x49;
            if (!rex_w || b[i + 1] < 0xB8 || b[i + 1] > 0xBF) continue;
            u64 v = 0;
            std::memcpy(&v, b.data() + i + 2, 8);
            visit(base + i + 2, v);
            i += 9;
        }
    }
}

}  // namespace

std::string_view button_state_name(u64 state) noexcept {
    switch (state) {
    case kButtonIdle: return "idle";
    case kButtonHover: return "hovered";
    case kButtonPress: return "pressed";
    case kButtonClicked: return "clicked";
    default: return {};
    }
}

std::vector<u64> gate_element_names(const ScriptModule& module, u64 gate) {
    char name[64];
    std::snprintf(name, sizeof name, "expression_%llx_shouldexecute", static_cast<unsigned long long>(gate));
    std::vector<u64> names;
    const Result<std::span<const u8>> body = module.function_body(name);
    if (!body.has_value()) return names;
    const std::span<const u8> b = body.value();
    for (std::size_t i = 0; i + 10 <= b.size(); ++i) {
        const bool rex_w = b[i] == 0x48 || b[i] == 0x49;
        if (!rex_w || b[i + 1] < 0xB8 || b[i + 1] > 0xBF) continue;
        u64 v = 0;
        std::memcpy(&v, b.data() + i + 2, 8);
        names.push_back(v);
        i += 9;
    }
    return names;
}

std::vector<ButtonBranch> button_branches(const ScriptModule& module, const FlowFacts& flow, u64 element) {
    std::vector<ButtonBranch> out;
    for (const FlowListener& l : flow.listeners) {
        if (l.gate != "shouldexecute" || !is_button_state(l.event)) continue;
        const u64 gate = l.gate_node.value_or(l.node);
        const std::vector<u64> names = gate_element_names(module, gate);
        if (std::find(names.begin(), names.end(), element) == names.end()) continue;
        out.push_back({0, l.node, gate, l.event});
    }
    return out;
}

Result<std::vector<ButtonBranch>> stock_button_branches(const std::filesystem::path& corpus, std::span<const u64> assets,
                                                        u64 element) {
    std::vector<ButtonBranch> out;
    for (const u64 asset : assets) {
        const std::filesystem::path path = data_file(corpus, "StreamingScriptWin10", {}, asset);
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) continue;
        Result<std::vector<u8>> container = fs_bytes::read_all_bytes(path);
        if (!container.has_value()) return std::vector<Diagnostic>(container.diagnostics().begin(), container.diagnostics().end());
        Result<ScriptModule> module = ScriptModule::open(std::move(container.value()), hex16(asset));
        if (!module.has_value()) return std::vector<Diagnostic>(module.diagnostics().begin(), module.diagnostics().end());
        Result<LevelHashScan> scan = scan_level_hash(module.value().dll(), element, hex16(asset));
        if (!scan.has_value() || scan.value().immediates.empty()) continue;
        for (ButtonBranch b : button_branches(module.value(), lift_flow_facts(module.value()), element)) {
            b.asset = asset;
            out.push_back(b);
        }
    }
    return out;
}

Result<std::vector<u8>> retarget_button_element(std::vector<u8> dll, u64 from, u64 to) {
    Result<LevelHashScan> scan = scan_level_hash(dll, from, hex16(from));
    if (!scan.has_value()) return std::vector<Diagnostic>(scan.diagnostics().begin(), scan.diagnostics().end());
    if (scan.value().immediates.empty())
        return std::vector{blocking("SCR.BUTTON.NO_NAME", "No instruction of the script names the button " + codecs::canvas_element_shown(from) +
                                                              ", so a copy of it cannot answer another button.")};
    if (!scan.value().elsewhere.empty())
        return std::vector{blocking("SCR.BUTTON.UNPLACED", "The script also holds the button name " + codecs::canvas_element_shown(from) +
                                                               " outside an instruction, where a copy cannot rename it.")};
    std::size_t env = 0;   // ECHO_BUTTON_RETARGET_FIRST_ONLY=1: canvas_bind_retarget_first_only must-fail
    const bool first_only = getenv_s(&env, nullptr, 0, "ECHO_BUTTON_RETARGET_FIRST_ONLY") == 0 && env != 0;
    for (const std::size_t at : scan.value().immediates) {
        std::memcpy(dll.data() + at, &to, 8);
        if (first_only) break;
    }
    return dll;
}

std::string muted_event_name(std::size_t index) { return "muted_event_" + std::to_string(index); }

const char* find_muted_event(u64 event) {
    static const std::unordered_map<u64, std::string> names = [] {
        std::unordered_map<u64, std::string> out;
        for (std::size_t i = 0; i < 256; ++i) out.emplace(static_cast<u64>(rad_hash(muted_event_name(i))), muted_event_name(i));
        return out;
    }();
    const auto at = names.find(event);
    return at == names.end() ? nullptr : at->second.c_str();
}

Result<ButtonScriptCopy> button_script_copy(const ScriptModule& module, u64 from, u64 to) {
    const std::span<const u8> stock = module.dll();
    Result<std::vector<u8>> renamed = retarget_button_element(std::vector<u8>(stock.begin(), stock.end()), from, to);
    if (!renamed.has_value()) return std::vector<Diagnostic>(renamed.diagnostics().begin(), renamed.diagnostics().end());
    ButtonScriptCopy out{std::move(renamed.value())};
    const FlowFacts flow = lift_flow_facts(module);
    for_each_gate_immediate(module, flow, [&](std::size_t at, u64 name) {
        if (name == from) return;
        std::memcpy(out.dll.data() + at, &kMutedButton, 8);
        ++out.muted;
    });
    const bool any_ungated =
        std::any_of(flow.listeners.begin(), flow.listeners.end(), [](const FlowListener& l) { return l.gate.empty(); });
    if (!any_ungated) return out;
    LiftFacts exits;
    exits.asset = module.asset();
    if (const Result<LiftStats> lifted = lift_next_node(module, exits); !lifted.has_value())
        return std::vector{blocking("SCR.BUTTON.UNGATED_UNREAD",
                                    "The script runs listeners no button gate holds back, and its next_node cannot be read "
                                    "to show that a copy running them beside the donor changes nothing.")};
    std::set<u64> gated_events;
    for (const FlowListener& l : flow.listeners) {
        if (!l.gate.empty()) gated_events.insert(l.event);
    }
    std::set<u64> removed;
    for (const FlowListener& l : flow.listeners) {
        if (!l.gate.empty() || removed.contains(l.event)) continue;
        const std::string effect = ungated_listener_effect(flow.nodes, exits.exit_table, l.node);
        if (effect.empty()) continue;
        if (gated_events.contains(l.event))
            return std::vector{blocking("SCR.BUTTON.UNGATED_EFFECT",
                                        "The script's listener for event " + foundation::id_name(l.event, foundation::IdKind::Event) + " runs " + effect +
                                            " with no button gate, and button branches hear the same event, so a copy "
                                            "can neither run it a second time nor drop it.")};
        Result<LevelHashScan> scan = scan_level_hash(out.dll, l.event, hex16(l.event));
        if (!scan.has_value()) return std::vector<Diagnostic>(scan.diagnostics().begin(), scan.diagnostics().end());
        if (scan.value().immediates.empty() || !scan.value().elsewhere.empty())
            return std::vector{blocking("SCR.BUTTON.UNGATED_EFFECT",
                                        "The script's listener for event " + foundation::id_name(l.event, foundation::IdKind::Event) + " runs " + effect +
                                            " with no button gate, and the event's name is not held only in "
                                            "instructions, so a copy cannot stop hearing it.")};
        const u64 unheard = static_cast<u64>(rad_hash(muted_event_name(removed.size())));
        for (const std::size_t at : scan.value().immediates) std::memcpy(out.dll.data() + at, &unheard, 8);
        removed.insert(l.event);
        out.removed_events.push_back({l.event, effect});
    }
    for (const FlowListener& l : flow.listeners) {
        if (l.gate.empty() && !removed.contains(l.event)) out.ungated_events.push_back(l.event);
    }
    return out;
}

std::string ungated_listener_effect(const FlowNodes& nodes, std::span<const LiftedExitEntry> exits, u64 start) {
    static constexpr std::string_view kQuietKinds[] = {"COND_VAR", "COND_EXPR", "VARWRITE", "STUB"};
    static constexpr std::string_view kQuietClasses[] = {"SHOWUINODE", "ENABLEUIBEHAVIORNODE", "REFRESHTEXTANCHORNODE",
                                                         "R15MENUTOOLTIPCLEARTIPNODE"};
    std::unordered_map<std::string_view, const FlowNodeRow*> by_fn;
    for (const FlowNodeRow& row : nodes.nodes) by_fn.emplace(row.fn, &row);
    std::unordered_map<u64, std::vector<u64>> next;
    for (const LiftedExitEntry& e : exits) next[e.from].push_back(e.to);

    std::vector<u64> pending{start};
    std::set<u64> seen{start};
    while (!pending.empty()) {
        const u64 node = pending.back();
        pending.pop_back();
        char fn[40];
        std::snprintf(fn, sizeof fn, "execute_node_%llx", static_cast<unsigned long long>(node));
        const auto row = by_fn.find(fn);
        if (row == by_fn.end()) return std::string("an unread node ") + fn;
        const FlowNodeRow& r = *row->second;
        const auto cls = r.fields.find("cls");
        const bool quiet = std::find(std::begin(kQuietKinds), std::end(kQuietKinds), r.kind) != std::end(kQuietKinds) ||
                           (r.kind == "BIND_INLINED" && cls != r.fields.end() &&
                            std::find(std::begin(kQuietClasses), std::end(kQuietClasses), cls->second.text()) != std::end(kQuietClasses));
        if (!quiet) return cls != r.fields.end() ? cls->second.text() : r.kind + " node " + fn;
        if (const auto it = next.find(node); it != next.end()) {
            for (const u64 to : it->second) {
                if (to >> 32 == 0 && seen.insert(to).second) pending.push_back(to);
            }
        }
    }
    return {};
}

Result<std::vector<u8>> mute_button(const ScriptModule& module, u64 element) {
    const std::span<const u8> stock = module.dll();
    std::vector<u8> dll(stock.begin(), stock.end());
    std::size_t muted = 0;
    for_each_gate_immediate(module, lift_flow_facts(module), [&](std::size_t at, u64 name) {
        if (name != element) return;
        std::memcpy(dll.data() + at, &kMutedButton, 8);
        ++muted;
    });
    if (muted == 0)
        return std::vector{blocking("SCR.BUTTON.NO_NAME", "No gate of the script compares against the button " + codecs::canvas_element_shown(element) +
                                                              ", so there is nothing of it to switch off.")};
    return dll;
}

namespace {

Result<std::vector<u8>> corpus_file(const std::filesystem::path& corpus, std::string_view bucket, u64 asset) {
    return fs_bytes::read_all_bytes(data_file(corpus, bucket, {}, asset));
}


template <class R>
std::vector<Diagnostic> diagnostics(const R& r) {
    return std::vector<Diagnostic>(r.diagnostics().begin(), r.diagnostics().end());
}

}  // namespace

namespace {

// Every rename is in place, so the bytes `changed` differs from `stock` by land on the script the export already
// ships for `source` (re-keyed, constant-edited or graph-patched) at the same offsets.
std::vector<u8> onto_shipped(std::span<const ShippedScript> shipped, u64 source, std::span<const u8> stock, std::vector<u8> changed) {
    const auto patched = std::find_if(shipped.begin(), shipped.end(), [&](const ShippedScript& s) { return s.source_asset == source; });
    if (patched == shipped.end() || patched->dll.size() < changed.size()) return changed;   // rewired steps make it larger, at the end
    std::vector<u8> merged = patched->dll;
    for (std::size_t i = 0; i < changed.size(); ++i)
        if (changed[i] != stock[i]) merged[i] = changed[i];
    return merged;
}

Result<ScriptModule> stock_module(const std::filesystem::path& corpus, u64 asset) {
    Result<std::vector<u8>> container = corpus_file(corpus, "StreamingScriptWin10", asset);
    if (!container.has_value()) return diagnostics(container);
    return ScriptModule::open(std::move(container.value()), hex16(asset));
}

// The level's scripts answering `element`, each once, in the order their branches were found.
Result<std::vector<u64>> scripts_answering(const std::filesystem::path& corpus, std::span<const u64> assets, u64 element) {
    Result<std::vector<ButtonBranch>> branches = stock_button_branches(corpus, assets, element);
    if (!branches.has_value()) return diagnostics(branches);
    std::vector<u64> sources;
    for (const ButtonBranch& b : branches.value()) sources.push_back(b.asset);
    sources.erase(std::unique(sources.begin(), sources.end()), sources.end());
    return sources;
}

// For each script answering `donor`, a copy answering `element` instead (button_script_copy), with `rename` (from, to)
// applied to the copy's immediates when given.
Result<std::vector<ButtonCopyScript>> copies_answering(const std::filesystem::path& corpus, std::span<const u64> assets,
                                                       std::string_view map_name, std::span<const ShippedScript> shipped,
                                                       u64 donor, u64 element, std::optional<std::pair<u64, u64>> rename) {
    Result<std::vector<u64>> sources = scripts_answering(corpus, assets, donor);
    if (!sources.has_value()) return diagnostics(sources);
    std::vector<ButtonCopyScript> out;
    for (const u64 source : sources.value()) {
        Result<ScriptModule> module = stock_module(corpus, source);
        if (!module.has_value()) return diagnostics(module);
        Result<ButtonScriptCopy> made = button_script_copy(module.value(), donor, element);
        if (!made.has_value()) return diagnostics(made);
        if (rename) {
            Result<LevelHashScan> scan = scan_level_hash(made.value().dll, rename->first, hex16(rename->first));
            if (!scan.has_value()) return diagnostics(scan);
            if (scan.value().immediates.empty() || !scan.value().elsewhere.empty())
                return std::vector{blocking("SCR.BUTTON.REDIRECT", "The script " + foundation::id_name(source, foundation::IdKind::Script) +
                                                                       " does not hold the event " +
                                                                       foundation::id_name(rename->first, foundation::IdKind::Event) +
                                                                       " only in instructions, so the button "
                                                                       "cannot be pointed away from it.")};
            for (const std::size_t at : scan.value().immediates) std::memcpy(made.value().dll.data() + at, &rename->second, 8);
        }
        std::vector<u8> dll = onto_shipped(shipped, source, module.value().dll(), std::move(made.value().dll));
        std::size_t env = 0;   // ECHO_BUTTON_COPY_SKIP=1: canvas_bind_button_copy_missing must-fail
        if (getenv_s(&env, nullptr, 0, "ECHO_BUTTON_COPY_SKIP") == 0 && env != 0) continue;
        Result<keys::MapScopedKey> key = keys::map_scoped(map_name, "button/" + hex16(element) + "/" + hex16(source));
        if (!key.has_value()) return diagnostics(key);
        out.push_back({element, donor, source, static_cast<u64>(key.value().hash), std::move(dll), std::move(made.value().ungated_events)});
    }
    return out;
}

// The name a kUniqueButtonPath edit gives `element` on the screen `asset`; nullopt when that screen shares the stock
// element. A broken record is the canvas stage's to refuse.
std::optional<u64> unique_name(const model::Document& doc, u64 asset, u64 element) {
    const model::CanvasFieldEdit* e = model::find_canvas_edit(doc, asset, element, codecs::kUniqueButtonPath);
    std::size_t ignored = 0;   // ECHO_BUTTON_UNIQUE_IGNORED=1: canvas_bind_button_unique_ignored must-fail
    if (getenv_s(&ignored, nullptr, 0, "ECHO_BUTTON_UNIQUE_IGNORED") == 0 && ignored != 0) return std::nullopt;
    if (e == nullptr) return std::nullopt;
    Result<u64> name = codecs::decode_unique_name(e->value);
    return name.has_value() ? std::optional<u64>(name.value()) : std::nullopt;
}

}  // namespace

Result<std::vector<ButtonCopyScript>> button_copy_scripts(const model::Document& doc, const std::filesystem::path& corpus,
                                                          std::string_view map_name, std::span<const ShippedScript> shipped) {
    std::vector<ButtonCopyScript> out;
    const std::vector<u64> assets = script_assets(doc);
    for (const model::CanvasFieldEdit& e : doc.canvas_edits) {
        if (e.path != codecs::kCanvasAddPath) continue;
        Result<codecs::CanvasElementAdd> add = codecs::decode_element_add(e.value);
        if (!add.has_value() || !add.value().button) continue;   // a broken record refuses in the canvas stage
        const u64 copy = e.element;
        const auto no_donor = [&] {
            return std::vector{blocking("SCR.BUTTON.DONOR", "The game files hold no prim " + std::to_string(add.value().donor_prim) +
                                                                " on canvas " + foundation::id_name(add.value().donor_canvas, foundation::IdKind::Asset) + ", which the button " +
                                                                codecs::canvas_element_shown(e.element) + " copies, so its action cannot be copied.")};
        };
        Result<std::vector<u8>> canvas_bytes = corpus_file(corpus, "CUICanvasResourceWin10", add.value().donor_canvas);
        if (!canvas_bytes.has_value()) return no_donor();
        Result<codecs::UiCanvas> canvas = codecs::decode_ui_canvas(canvas_bytes.value());
        if (!canvas.has_value() || add.value().donor_prim >= canvas.value().prims.size()) return no_donor();
        const u64 donor = canvas.value().prims[add.value().donor_prim].name;
        // No stock script answers an added button, so its panel action and Make unique act on the copy itself: Disable
        // ships none, Redirect renames in the copy, Replace copies the other element's scripts instead of the donor's.
        const u64 answered = unique_name(doc, e.asset, e.element).value_or(copy);
        std::optional<codecs::ButtonAction> action;
        if (const model::CanvasFieldEdit* a = model::find_canvas_edit(doc, e.asset, e.element, codecs::kButtonActionPath)) {
            Result<codecs::ButtonAction> decoded = codecs::decode_button_action(a->value);
            if (!decoded.has_value()) return diagnostics(decoded);
            action = decoded.value();
        }
        if (action && action->kind == codecs::ButtonActionKind::Disable) continue;
        const bool replace = action && action->kind == codecs::ButtonActionKind::Replace;
        const std::optional<std::pair<u64, u64>> rename =
            action && action->kind == codecs::ButtonActionKind::Redirect ? std::optional(std::pair{action->from, action->to}) : std::nullopt;
        Result<std::vector<ButtonCopyScript>> made =
            copies_answering(corpus, assets, map_name, shipped, replace ? action->from : donor, answered, rename);
        if (!made.has_value()) return diagnostics(made);
        if (replace && made.value().empty())
            return std::vector{blocking("SCR.BUTTON.REPLACE", "No script of the level answers " + codecs::canvas_element_shown(action->from) + ", so the button " +
                                                                  codecs::canvas_element_shown(e.element) + " has no action to take from it.")};
        // Screens sharing the canvas through copies carry the same add; one script per name answers them all.
        for (ButtonCopyScript& c : made.value()) {
            const auto same = std::ranges::find_if(out, [&](const ButtonCopyScript& o) { return o.asset == c.asset; });
            if (same != out.end()) {
                same->screen_canvases.push_back(e.asset);
                continue;
            }
            c.donor_canvas = add.value().donor_canvas;
            c.screen_canvases = {e.asset};
            out.push_back(std::move(c));
        }
    }
    // A stock button made unique answers its new name through copies; one with an action ships what apply_button_actions makes.
    for (const model::CanvasFieldEdit& e : doc.canvas_edits) {
        if (e.path != codecs::kUniqueButtonPath || model::find_canvas_edit(doc, e.asset, e.element, codecs::kButtonActionPath) ||
            model::find_canvas_edit(doc, e.asset, e.element, codecs::kCanvasAddPath))
            continue;
        const std::optional<u64> unique = unique_name(doc, e.asset, e.element);
        if (!unique) continue;
        Result<std::vector<ButtonCopyScript>> made = copies_answering(corpus, assets, map_name, shipped, e.element, *unique, std::nullopt);
        if (!made.has_value()) return diagnostics(made);
        for (ButtonCopyScript& c : made.value()) {
            c.donor_canvas = model::canvas_source(doc, e.asset);
            c.screen_canvases = {e.asset};
            out.push_back(std::move(c));
        }
    }
    return out;
}

Result<std::vector<ButtonCopyScript>> apply_button_actions(const model::Document& doc, const std::filesystem::path& corpus,
                                                           std::string_view map_name, std::vector<ShippedScript>& shipped) {
    std::vector<ButtonCopyScript> out;
    std::vector<u64> quieted;
    const std::vector<u64> assets = script_assets(doc);
    for (const model::CanvasFieldEdit& e : doc.canvas_edits) {
        if (e.path != codecs::kButtonActionPath || model::find_canvas_edit(doc, e.asset, e.element, codecs::kCanvasAddPath)) continue;
        Result<codecs::ButtonAction> action = codecs::decode_button_action(e.value);
        if (!action.has_value()) return diagnostics(action);
        const u64 element = e.element;
        const codecs::ButtonAction& a = action.value();
        // On a screen made unique the button answers its new name through copies alone, so nothing stock is muted.
        const std::optional<u64> unique = unique_name(doc, e.asset, e.element);
        const u64 answered = unique.value_or(element);
        Result<std::vector<ButtonCopyScript>> made = std::vector<ButtonCopyScript>{};
        if (a.kind == codecs::ButtonActionKind::Redirect)
            made = copies_answering(corpus, assets, map_name, shipped, element, answered, std::pair{a.from, a.to});
        else if (a.kind == codecs::ButtonActionKind::Replace)
            made = copies_answering(corpus, assets, map_name, shipped, a.from, answered, std::nullopt);
        if (!made.has_value()) return diagnostics(made);
        if (a.kind == codecs::ButtonActionKind::Replace && made.value().empty())
            return std::vector{blocking("SCR.BUTTON.REPLACE", "No script of the level answers " + codecs::canvas_element_shown(a.from) + ", so the button " +
                                                                  codecs::canvas_element_shown(e.element) + " has no action to take from it.")};
        for (ButtonCopyScript& c : made.value()) {
            c.donor_canvas = model::canvas_source(doc, e.asset);
            c.screen_canvases = {e.asset};
            out.push_back(std::move(c));
        }
        if (!unique) quieted.push_back(element);
    }
    // The copies above read the scripts before any mute, so a button replaced by one that is itself quieted still
    // takes the action that button had.
    std::size_t unmuted = 0;   // ECHO_BUTTON_ACTION_UNMUTED=1: canvas_bind_button_action_unmuted must-fail
    if (getenv_s(&unmuted, nullptr, 0, "ECHO_BUTTON_ACTION_UNMUTED") == 0 && unmuted != 0) quieted.clear();
    for (const u64 element : quieted) {
        Result<std::vector<u64>> sources = scripts_answering(corpus, assets, element);
        if (!sources.has_value()) return diagnostics(sources);
        for (const u64 source : sources.value()) {
            Result<ScriptModule> module = stock_module(corpus, source);
            if (!module.has_value()) return diagnostics(module);
            Result<std::vector<u8>> muted = mute_button(module.value(), element);
            if (!muted.has_value()) return diagnostics(muted);
            const auto ships = std::find_if(shipped.begin(), shipped.end(), [&](const ShippedScript& s) { return s.source_asset == source; });
            std::vector<u8> dll = onto_shipped(shipped, source, module.value().dll(), std::move(muted.value()));
            if (ships != shipped.end() && ships->asset != source) {
                ships->dll = std::move(dll);
                continue;
            }
            Result<keys::MapScopedKey> key = keys::map_scoped(map_name, "muted/" + hex16(source));
            if (!key.has_value()) return diagnostics(key);
            if (ships != shipped.end()) {
                ships->asset = static_cast<u64>(key.value().hash);
                ships->dll = std::move(dll);
            } else {
                shipped.push_back({source, static_cast<u64>(key.value().hash), std::move(dll), 0});
            }
        }
    }
    return out;
}

std::vector<u64> button_sent_events(const ScriptModule& module) {
    std::vector<u64> events;
    for (const ConstantRow& c : lift_data_edges(module).constants) {
        if (!c.is_rdata && c.dst_class == "R15UIPAGE2ELEMENTSENDEVENTNODE" && c.dst_port == "evt") events.push_back(c.bits);
    }
    std::sort(events.begin(), events.end());
    events.erase(std::unique(events.begin(), events.end()), events.end());
    return events;
}

std::size_t add_button_copy_rows(model::Document& doc, std::span<const ButtonCopyScript> copies, const std::unordered_map<u64, u64>& renamed,
                                 const std::function<std::vector<u64>(u64 canvas)>& screens_showing) {
    const Result<CsNameHash> system = script_component_system();
    if (!system.has_value() || copies.empty()) return 0;
    const Result<model::FieldRef> asset_field = model::FieldAccess::resolve(system.value(), "scriptasset");
    if (!asset_field.has_value()) return 0;
    const Result<model::NestedFieldRef> actor_column = model::NestedAccess::resolve(system.value(), "actordata", "actor_name");
    std::size_t unbound = 0;   // ECHO_BUTTON_COPY_UNBOUND=1: l1_maps screen_buttons must-fail (copies run beside the donor's rows)
    const bool bind = actor_column.has_value() && !(getenv_s(&unbound, nullptr, 0, "ECHO_BUTTON_COPY_UNBOUND") == 0 && unbound != 0);
    const FieldId slot = codecs::slot_field();
    u32 next_slot = 0;
    for (const model::Actor& actor : doc.actors) {
        for (const model::ComponentInstance& comp : actor.components) {
            if (comp.system != system.value()) continue;
            for (const auto& [id, value] : comp.fields) {
                if (id != slot) continue;
                if (const u32* s = std::get_if<u32>(&value.v)) next_slot = std::max(next_slot, *s + 1);
            }
        }
    }
    std::unordered_map<u64, std::size_t> actor_at;
    for (std::size_t i = 0; i < doc.actors.size(); ++i) actor_at.emplace(static_cast<u64>(doc.actors[i].nodeid), i);
    const auto actor_names = [&](const model::ComponentInstance& comp) {
        std::vector<u64> names;
        if (!actor_column.has_value()) return names;
        for (const model::FieldValue* v : model::NestedAccess::read(comp, actor_column.value()))
            if (const u64* n = std::get_if<u64>(&v->v)) names.push_back(*n);
        return names;
    };
    // Appended once the walk is over: a row hosted on another actor would move the components being walked.
    std::vector<std::pair<std::size_t, model::ComponentInstance>> added;
    for (std::size_t host = 0; host < doc.actors.size(); ++host) {
        const u64 host_id = static_cast<u64>(doc.actors[host].nodeid);
        for (const model::ComponentInstance& comp : doc.actors[host].components) {
            if (comp.system != system.value()) continue;
            const model::FieldValue* runs = model::FieldAccess::read(comp, asset_field.value());
            const u64* named = runs != nullptr ? std::get_if<u64>(&runs->v) : nullptr;
            if (named == nullptr) continue;
            const std::vector<u64> bound = actor_names(comp);
            for (const ButtonCopyScript& c : copies) {
                const auto it = renamed.find(c.source_asset);
                if (*named != (it != renamed.end() ? it->second : c.source_asset)) continue;
                std::vector<u64> targets;
                if (bind) {
                    for (const u64 canvas : c.screen_canvases)
                        for (const u64 screen : screens_showing(canvas))
                            if (actor_at.contains(screen) && std::ranges::find(targets, screen) == targets.end()) targets.push_back(screen);
                }
                const std::vector<u64> donors = targets.empty() || c.donor_canvas == 0 ? std::vector<u64>{} : screens_showing(c.donor_canvas);
                const auto is_donor = [&](u64 n) {
                    return std::ranges::find(donors, n) != donors.end() && std::ranges::find(targets, n) == targets.end();
                };
                const auto copy_row = [&](std::size_t on, std::optional<u64> screen) {
                    model::ComponentInstance row = comp;
                    std::string name = "script_button_" + hex16(c.asset) + "_" + hex16(static_cast<u64>(comp.instance_name));
                    if (screen) name += "_" + hex16(*screen);
                    row.instance_name = rad_hash(name);
                    const model::FieldValue* row_runs = model::FieldAccess::read(row, asset_field.value());
                    std::vector<const model::FieldValue*> cells;
                    if (screen) cells = model::NestedAccess::read(row, actor_column.value());
                    for (auto& [id, value] : row.fields) {
                        if (id == slot) value.v = next_slot;
                        else if (&value == row_runs) value.v = c.asset;
                        else if (std::ranges::find(cells, &value) != cells.end()) {
                            if (u64* n = std::get_if<u64>(&value.v); n != nullptr && is_donor(*n)) *n = *screen;
                        }
                    }
                    ++next_slot;
                    added.emplace_back(on, std::move(row));
                };
                const bool binds_donor = is_donor(host_id) || std::ranges::any_of(bound, is_donor);
                if (!binds_donor) {
                    copy_row(host, std::nullopt);
                    continue;
                }
                bool beside = false;
                for (const u64 screen : targets) {
                    if (screen != host_id && std::ranges::find(bound, screen) == bound.end()) copy_row(is_donor(host_id) ? actor_at.at(screen) : host, screen);
                    else if (!std::exchange(beside, true)) copy_row(host, std::nullopt);
                }
            }
        }
    }
    for (auto& [on, row] : added) doc.actors[on].components.push_back(std::move(row));
    return added.size();
}

}  // namespace echo::script
