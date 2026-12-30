// S3 P4: the Node Library panel. Every game node by category with the F9 families first, a search over
// precomputed words, the palette badge, and a detail pane with ports and proven forms. Click Add (or double-click)
// to put a node on the open graph, or drag a row onto the canvas.
#include "node_library_panel.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cfloat>
#include <cstdio>
#include <future>
#include <map>
#include <filesystem>
#include <optional>
#include <utility>
#include <string>
#include <vector>
#include <imgui.h>
#include <echo/foundation/keys.hpp>
#include <ui/app_jobs.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_scripts.hpp>
#include "editors/script_component_editor.hpp"
#include "agent/row_source.hpp"
#include "graph_panel.hpp"
#include "panels.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "kit_imgui.hpp"
#include "ui_test_hooks.hpp"

namespace echo::shell {
namespace {

using script::NodePalette;
using script::PaletteEntry;
using script::Proof;

// One parameter's widget value in the Insert pattern dialog.
struct PatternInput {
    int   number{};      // int, and team (0 blue, 1 orange)
    float real{};
    char  event[64]{};   // an event name or 0x<hash>
    char  text[128]{};   // text, and a screen as actor:<nodeid>[|<component>|<element>]
};

// A run of Library rows in one category ("Parent/Child" or "Parent"; the F9 families are one group of their own).
struct RowGroup {
    std::string_view category;   // into the palette's entries
    u32              begin{}, end{};
};

constexpr std::string_view kEssentials = "Gamemode essentials";
constexpr std::string_view kUnusable = "Not usable in new scripts";   // always the last group

struct Library {
    const script::Starter*                       form{};     // the pattern the Insert dialog is for
    bool                                         open_form{};
    std::vector<PatternInput>                    inputs;
    std::string                                  refusal;    // why the last Insert was refused (a screen that does not resolve)
    std::map<std::string, script::PatternStatus> statuses;   // by pattern key, with default parameters
    const script::ProofLedger*                   statuses_ledger{};   // the ledger they were judged by
    char             search[96]{};
    bool             proven_only{};
    bool             show_unavailable{true};   // never hide a node: unchecking it is the user's filter
    int              kind{};
    std::string      last_search{"\x01"};   // never a typed query: the first frame searches
    bool             last_proven{}, last_unavailable{};
    int              last_kind{-1};
    std::vector<u32> rows;
    std::vector<RowGroup> groups;           // `rows` by category, in order; drawn as a tree while the search is empty
    const PaletteEntry* selected{};
    std::vector<std::string> forms;         // proven_forms of `selected`, made when it changes
    u64              badged{};              // the ledger generation `rows` and `forms` were made under
    bool             press_add{};           // a selftest pressed "Add to graph"
};

bool                     g_counting = false;
library_probe::Counters  g_counters;

Library& lib() {
    static Library l;
    return l;
}

const char* kind_label(int k) {
    static constexpr const char* labels[] = {"All", "Steps", "Values", "Flow"};
    return labels[k];
}

// proof_reason's texts are string literals, so their data() ends in a NUL.
const char* badge_sentence(Proof p) { return script::proof_reason(p).data(); }

void refresh_rows(const NodePalette& p) {
    Library& l = lib();
    if (l.last_search == l.search && l.last_proven == l.proven_only && l.last_unavailable == l.show_unavailable &&
        l.last_kind == l.kind) {
        return;
    }
    l.last_search = l.search;
    l.last_proven = l.proven_only;
    l.last_unavailable = l.show_unavailable;
    l.last_kind = l.kind;
    p.search(script::node_list_query(l.search, {.proven_only = l.proven_only, .show_unavailable = l.show_unavailable,
                                                .kind = static_cast<script::PaletteKind>(l.kind)}),
             l.rows);
    l.groups.clear();
    const auto entries = p.entries();
    std::ranges::stable_partition(l.rows, [&](u32 row) { return entries[row].badge != Proof::Unavailable; });
    for (u32 r = 0; r < l.rows.size(); ++r) {
        const PaletteEntry& e = entries[l.rows[r]];
        const std::string_view category = e.badge == Proof::Unavailable ? kUnusable
                                          : e.family.empty()            ? std::string_view(e.category)
                                                                        : kEssentials;
        if (l.groups.empty() || l.groups.back().category != category) l.groups.push_back({category, r, r});
        l.groups.back().end = r + 1;
    }
}

void select(const PaletteEntry* e) {
    Library& l = lib();
    if (l.selected == e) return;
    l.selected = e;
    l.forms = e ? script::proven_forms(*e->info, editor_palette_ledger()) : std::vector<std::string>{};
}

void draw_detail(const PaletteEntry& e) {
    const Library& l = lib();
    draw_proof_badge(e.badge);
    ImGui::SameLine();
    kit::TextUnformatted(kit::text(e.info->friendly.c_str()));
    kit::TextDisabled(kit::format("%s  |  %s%s%s", e.info->name.c_str(), e.category.c_str(), e.family.empty() ? "" : "  |  essentials: ",
                        e.family.c_str()));
    const std::string_view note = script::entry_note(e);
    if (note.empty()) kit::TextWrapped("No written doc for this node yet.");
    else kit::TextWrapped(kit::format("%.*s", static_cast<int>(note.size()), note.data()));
    if (!e.doc->use.empty()) kit::TextWrapped(kit::format("Typical use: %s", e.doc->use.c_str()));
    kit::TextWrapped(kit::format("%s", badge_sentence(e.badge)));
    if (!e.info->unsupported.empty()) {
        kit::BeginBanner(kit::Tone::Warn, ui::shown_text(script::kUncompilableNote.data()));
        kit::TextWrapped(kit::format("%s", e.info->unsupported.c_str()));
        kit::EndBanner();
        library_probe::note_warning();
    }
    if (e.stock_uses > 0) kit::TextDisabled(kit::format("Used by %u stock gamemode scripts.", e.stock_uses));
    if (!e.info->ports.empty() && ImGui::BeginTable("##ports", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        for (const script::CatalogPort& port : e.info->ports) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(port.output ? "out" : "in"));
            ImGui::TableNextColumn();
            kit::TextUnformatted(kit::text(port.name.c_str()));
            ImGui::TableNextColumn();
            const std::string_view type = script::pin_type_name(port.type);
            kit::TextUnformatted(kit::text(type.data(), type.data() + type.size()));
            ImGui::TableNextColumn();
            if (const script::PinDoc* pin = e.doc->pin(port.name)) kit::TextWrapped(kit::format("%s", pin->text.c_str()));
        }
        ImGui::EndTable();
    }
    if (!e.info->exits.empty()) kit::TextDisabled(kit::format("%zu exit(s): what runs next.", e.info->exits.size()));
    if (!e.doc->exit_note.empty()) kit::TextDisabled(kit::format("%s", e.doc->exit_note.c_str()));
    if (!e.doc->examples.empty()) {
        std::string list;
        for (const u64 asset : e.doc->examples) {
            list += (list.empty() ? "" : ", ") + ui::script_display_name(asset);
        }
        kit::TextWrapped(kit::format("The game uses it in (Library > Scripts): %s", list.c_str()));
    }
    if (!l.forms.empty()) {
        kit::TextUnformatted("Proven forms:");
        for (const std::string& f : l.forms) kit::BulletText(kit::format("%s", f.c_str()));
    }
    if (kit::Button(ICON_LC_PLUS " Add to graph") || std::exchange(lib().press_add, false)) graph_panel_add_type(e.info->name);
}

const script::PatternStatus& pattern_status_of(const script::Starter& p, const script::NodeCatalog& catalog) {
    Library& l = lib();
    if (l.statuses_ledger != &editor_palette_ledger()) {
        l.statuses.clear();
        l.statuses_ledger = &editor_palette_ledger();
    }
    auto it = l.statuses.find(p.key);
    if (it == lib().statuses.end()) it = lib().statuses.emplace(p.key, script::pattern_status(p, catalog, editor_palette_ledger())).first;
    return it->second;
}

void open_pattern_form(const script::Starter& p) {
    Library& l = lib();
    l.form = &p;
    l.open_form = true;
    l.refusal.clear();
    l.inputs.assign(p.params.size(), {});
    for (std::size_t i = 0; i < p.params.size(); ++i) {
        const script::StarterParam& param = p.params[i];
        if (!param.fallback) continue;
        if (param.type == script::PinType::Real) l.inputs[i].real = std::bit_cast<float>(static_cast<u32>(param.fallback->bits));
        else l.inputs[i].number = static_cast<int>(static_cast<i64>(param.fallback->bits));
    }
}

// The dialog's values as insert_pattern arguments; an empty event is left out, so a required one is refused with its reason.
std::vector<script::StarterArg> pattern_args(const script::Starter& p, const std::vector<PatternInput>& inputs,
                                             const model::Document& doc, std::string& refusal) {
    using script::PinType;
    std::vector<script::StarterArg> args;
    for (std::size_t i = 0; i < p.params.size(); ++i) {
        const script::StarterParam& param = p.params[i];
        const PatternInput&         in    = inputs[i];
        if (param.team || param.type == PinType::Int) {
            args.push_back({param.name, {PinType::Int, static_cast<u64>(static_cast<i64>(in.number)), {}}});
        } else if (param.type == PinType::Real) {
            args.push_back({param.name, {PinType::Real, std::bit_cast<u32>(in.real), {}}});
        } else if (param.type == PinType::Symbol && in.event[0] != 0) {
            const std::string_view text = in.event;
            u64 hash = 0;
            const bool hex = text.starts_with("0x") &&
                             std::from_chars(text.data() + 2, text.data() + text.size(), hash, 16).ptr == text.data() + text.size();
            args.push_back({param.name, {PinType::Symbol, hex ? hash : static_cast<u64>(echo::rad_hash(text)), {}}});
        } else if (param.type == PinType::Actor && !param.screen && in.text[0] != 0) {
            const std::optional<ActorId> actor = agent::actor_of_handle(doc, in.text);
            if (!actor) {
                refusal = param.name + ": " + in.text + " names no object in the open level";
                return {};
            }
            args.push_back({param.name, {PinType::Actor, static_cast<u32>(*actor), {}}});
        } else if (param.screen && in.text[0] != 0) {
            Result<script::ScreenBinding> screen = ui::gamemode::resolve_screen_arg(doc, in.text);
            if (!screen.has_value()) {
                refusal = param.name + ": " + screen.diagnostics().front().message;
                return {};
            }
            args.push_back({param.name, {}, std::move(screen.value())});
        } else if (param.type == PinType::FixedText && in.text[0] != 0) {
            args.push_back({param.name, {PinType::FixedText, 0, in.text}});
        }
    }
    return args;
}

void draw_pattern_dialog(const model::Document& doc) {
    Library& l = lib();
    if (l.open_form) {
        ImGui::OpenPopup("Insert pattern");
        l.open_form = false;
    }
    const script::NodeCatalog* catalog = ui::script_catalog();
    ECHO_TEST_OPEN("Insert pattern");
    if (l.form == nullptr || catalog == nullptr || !kit::BeginPopupModal(kit::label("Insert pattern"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    const script::Starter&       p  = *l.form;
    const script::PatternStatus& st = pattern_status_of(p, *catalog);
    kit::TextUnformatted(kit::text(p.title.c_str()));
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    kit::TextUnformatted(kit::text(p.sentence.c_str()));
    draw_proof_badge(st.tier, false);
    ImGui::SameLine();
    kit::TextUnformatted(kit::text(st.tier == Proof::Proven ? "Proven with default parameters: every part matches the game's own compiled scripts. "
                                                      "Other values can change that; Insert reports the placed pattern."
                                                    : ("With default parameters: " + st.sentence).c_str()));
    ImGui::PopTextWrapPos();
    for (std::size_t i = 0; i < p.params.size(); ++i) {
        const script::StarterParam& param = p.params[i];
        PatternInput&               in    = l.inputs[i];
        ImGui::PushID(static_cast<int>(i));
        if (param.team || param.player) {
            kit::TextUnformatted(kit::text(param.name.c_str()));
            ImGui::SameLine();
            kit::RadioButton(ui::shown_text(param.player ? "Local" : "Blue"), &in.number, 0);
            ImGui::SameLine();
            kit::RadioButton(ui::shown_text(param.player ? "Host" : "Orange"), &in.number, 1);
        } else if (param.type == script::PinType::Int) {
            kit::InputInt(kit::label(param.name.c_str()), &in.number);
        } else if (param.type == script::PinType::Real) {
            kit::InputFloat(kit::label(param.name.c_str()), &in.real, 0.0f, 0.0f, kit::opt_text(param.name == "seconds" ? "%.1f s" : "%.2f"));
        } else if (param.type == script::PinType::Symbol) {
            kit::InputTextWithHint(kit::label(param.name.c_str()), kit::opt_text(param.item ? "item id (rwd_...) or 0x<hash>" : "event name or 0x<hash>"), in.event, sizeof in.event);
        } else if (param.type == script::PinType::Actor && !param.screen) {
            kit::InputTextWithHint(kit::label(param.name.c_str()), "object handle, as Inspector and MCP name it", in.text, sizeof in.text);
        } else if (param.screen) {
            kit::InputTextWithHint(kit::label(param.name.c_str()), "actor:<nodeid>[|component|element]", in.text, sizeof in.text);
        } else if (param.type == script::PinType::FixedText) {
            kit::InputText(kit::label(param.name.c_str()), in.text, sizeof in.text);
        } else {
            kit::TextDisabled(kit::format("%s: set it on the graph after inserting", param.name.c_str()));
        }
        ImGui::PopID();
    }
    if (!l.refusal.empty()) kit::TextColored(to_vec4(tok::error), kit::format("%s", l.refusal.c_str()));
    if (kit::Button(ICON_LC_PLUS " Insert")) {
        l.refusal.clear();
        std::vector<script::StarterArg> args = pattern_args(p, l.inputs, doc, l.refusal);
        if (l.refusal.empty()) {
            graph_panel_insert_pattern(p.key, std::move(args));
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::SameLine();
    if (kit::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// S3 P8: the patterns this level's gametype can run, each with its proof badge; the others say why not.
void draw_patterns(Shell& s) {
    if (!kit::CollapsingHeader("Gamemode patterns")) return;
    std::string why;
    const script::StarterLibrary* library = graph_starter_library(&why);
    const script::NodeCatalog*    catalog = ui::script_catalog();
    if (library == nullptr || catalog == nullptr) {
        kit::TextWrapped(kit::format("The patterns did not load: %s", why.empty() ? "the node catalogue is missing" : why.c_str()));
        return;
    }
    for (const script::StarterOffer& offer : ui::evidence::gated_offers(true, script::patterns_for(*library, graph_panel_gametype(s)))) {
        const script::Starter& p = *offer.starter;
        ImGui::PushID(p.key.c_str());
        const script::PatternStatus& st = pattern_status_of(p, *catalog);
        draw_proof_badge(st.tier, false);
        if (ImGui::IsItemHovered()) {
            kit::SetTooltip(kit::format("With default parameters: %s",
                              st.tier == Proof::Proven ? "every part matches the game's own compiled scripts." : st.sentence.c_str()));
        }
        ImGui::SameLine();
        if (!offer.available) kit::BeginDisabled(true, "why.graph.pattern_unavailable");
        if (kit::Selectable(kit::label(p.title.c_str()))) open_pattern_form(p);
        if (!offer.available) kit::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip(kit::format("%s", offer.sentence.c_str()));
        if (const ui::evidence::TemplateGate gate = ui::evidence::template_gate(true, p.key); offer.available && !gate.note.empty()) {
            ImGui::Indent();
            kit::TextDisabled(kit::format("%s", gate.note.data()));
            ImGui::Unindent();
        }
        ImGui::PopID();
    }
    draw_pattern_dialog(s.controller.document());
}

// A row's badge and name: click selects, double-click adds, drag drops it onto the graph.
void draw_row_name(const PaletteEntry& e, kit::SelectableFlags flags) {
    Library& l = lib();
    draw_proof_badge(e.badge);
    ImGui::SameLine();
    if (kit::Selectable(kit::label(e.info->friendly.c_str()), l.selected == &e, flags | kit::SelectableFlags(ImGuiSelectableFlags_AllowDoubleClick))) {
        select(&e);
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) graph_panel_add_type(e.info->name);
    }
    if (ImGui::BeginDragDropSource()) {
        ImGui::SetDragDropPayload(kNodeTypePayload, e.info->name.data(), e.info->name.size());
        kit::Text(kit::format("Add %s", e.info->friendly.c_str()));
        ImGui::EndDragDropSource();
    } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
        ImGui::BeginTooltip();
        palette_entry_tooltip(e);
        ImGui::EndTooltip();
    }
}

void draw_group_rows(std::span<const PaletteEntry> entries, const RowGroup& g) {
    const Library& l = lib();
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(g.end - g.begin));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const u32 r = g.begin + static_cast<u32>(i);
            const PaletteEntry& e = entries[l.rows[r]];
            ImGui::PushID(static_cast<int>(r));
            draw_row_name(e, ImGuiSelectableFlags_None);
            if (e.stock_uses > 0) {
                ImGui::SameLine();
                kit::TextDisabled(kit::format("%u", e.stock_uses));
            }
            ImGui::PopID();
        }
    }
}

// The rows by category: a collapsible parent with its count, its own rows, then each "Parent/Child" sub-category.
void draw_tree(std::span<const PaletteEntry> entries) {
    const std::vector<RowGroup>& groups = lib().groups;
    char label[160];
    for (std::size_t g = 0; g < groups.size();) {
        const std::string_view parent = script::category_parent(groups[g].category);
        std::size_t last = g;
        u32         count = 0;
        for (; last < groups.size() && script::category_parent(groups[last].category) == parent; ++last) {
            count += groups[last].end - groups[last].begin;
        }
        std::snprintf(label, sizeof label, "%.*s (%u)###%.*s", static_cast<int>(parent.size()), parent.data(), count,
                      static_cast<int>(parent.size()), parent.data());
        if (kit::TreeNodeEx(kit::gated_label(label), ImGuiTreeNodeFlags_SpanAvailWidth)) {
            for (std::size_t k = g; k < last; ++k) {
                const RowGroup& sub = groups[k];
                if (sub.category.size() == parent.size()) {
                    draw_group_rows(entries, sub);
                    continue;
                }
                const std::string_view child = sub.category.substr(parent.size() + 1);
                std::snprintf(label, sizeof label, "%.*s (%u)###%.*s", static_cast<int>(child.size()), child.data(),
                              sub.end - sub.begin, static_cast<int>(sub.category.size()), sub.category.data());
                if (kit::TreeNodeEx(kit::gated_label(label), ImGuiTreeNodeFlags_SpanAvailWidth)) {
                    draw_group_rows(entries, sub);
                    ImGui::TreePop();
                }
            }
            ImGui::TreePop();
        }
        g = last;
    }
}

// GUX-01: the types placed last, above the tree.
void draw_recents(const NodePalette& palette) {
    const std::span<const std::string> recent = node_recents();
    if (recent.empty()) return;
    char label[64];
    std::snprintf(label, sizeof label, "Recent (%zu)###recent", recent.size());
    if (!kit::TreeNodeEx(kit::gated_label(label), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen)) return;
    int at = 0;
    for (const std::string& type : recent) {
        const PaletteEntry* e = palette.find(type);
        if (e == nullptr) continue;
        ImGui::PushID(at++);
        draw_row_name(*e, ImGuiSelectableFlags_None);
        ImGui::PopID();
    }
    ImGui::TreePop();
}

void draw_node_library(Shell& s) {
    draw_patterns(s);
    const NodePalette* palette = editor_palette();
    if (palette == nullptr) {
        if (editor_palette_reading()) return kit::TextDisabled("Reading the list of nodes...");
        std::string why;
        ui::script_catalog(&why);
        kit::TextWrapped(kit::format("The node catalogue did not load: %s", why.c_str()));
        return;
    }
    Library& l = lib();
    if (l.badged != palette->badged_generation()) {
        l.badged = palette->badged_generation();
        l.last_search = "\x01";
        const PaletteEntry* const shown = l.selected;
        l.selected = nullptr;
        select(shown);
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    kit::InputTextWithHint(kit::label("##search"), "search names, categories, pin types (in:real, out:actor)", l.search, sizeof l.search);
    kit::Checkbox(kit::label("Proven forms only"), &l.proven_only);
    ImGui::SameLine();
    kit::Checkbox(kit::label("Show unavailable"), &l.show_unavailable);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(px(90));
    if (kit::BeginCombo(kit::label("##kind"), kit::opt_text(kind_label(l.kind)))) {
        for (int k = 0; k < 4; ++k) {
            if (kit::Selectable(kit::label(kind_label(k)), k == l.kind)) l.kind = k;
        }
        ImGui::EndCombo();
    }
    refresh_rows(*palette);
    kit::TextDisabled(kit::format("%zu of %zu nodes. Gamemode essentials first; drag a row onto the graph.", l.rows.size(),
                        palette->entries().size()));

    const float detail_h = l.selected ? px(220) : 0.0f;
    const auto entries = palette->entries();
    if (l.search[0] == 0) {
        ImGui::BeginChild("##tree", {0, -detail_h});
        draw_recents(*palette);
        draw_tree(entries);
        ImGui::EndChild();
    } else if (l.rows.empty()) {
        kit::EmptyState(ICON_LC_SEARCH, "No node matches", "Try another word or kind, or tick Show unavailable.");
    } else if (ImGui::BeginTable("##nodes", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp,
                          {0, -detail_h})) {
        ImGui::TableSetupScrollFreeze(0, 1);
        kit::TableSetupColumn(kit::label("Node"), ImGuiTableColumnFlags_WidthStretch, 3);
        kit::TableSetupColumn(kit::label("Group"), ImGuiTableColumnFlags_WidthStretch, 2);
        kit::TableSetupColumn(kit::label("Uses"), ImGuiTableColumnFlags_WidthFixed, px(40));
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(l.rows.size()));
        while (clipper.Step()) {
            for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                const PaletteEntry& e = entries[l.rows[static_cast<std::size_t>(r)]];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushID(r);
                draw_row_name(e, ImGuiSelectableFlags_SpanAllColumns);
                ImGui::PopID();
                ImGui::TableNextColumn();
                if (e.family.empty()) kit::TextDisabled(kit::format("%s", e.category.c_str()));
                else kit::Text(kit::format(ICON_LC_STAR " %s", e.family.c_str()));
                ImGui::TableNextColumn();
                if (e.stock_uses > 0) kit::TextDisabled(kit::format("%u", e.stock_uses));
            }
        }
        ImGui::EndTable();
    }
    if (l.selected != nullptr) {
        ImGui::BeginChild("##detail", {0, 0}, ImGuiChildFlags_Borders);
        draw_detail(*l.selected);
        ImGui::EndChild();
    }
}

const PanelRegistration kNodeLibraryPanel{{
    .id = "node_library",
    .title = "Node Library",
    .icon = ICON_LC_LIBRARY,
    .slot = DockSlot::Left,
    .order = 9,
    .body = draw_node_library,
}};

}  // namespace

const script::ProofLedger& editor_palette_ledger() { return ui::script_proof_ledger(); }

namespace library_probe {
void count(bool on) {
    if (on) g_counters = {};
    g_counting = on;
}
const Counters& counters() { return g_counters; }
void note_warning() {
    if (g_counting) ++g_counters.warnings;
}
std::size_t listed() { return lib().rows.size(); }
}  // namespace library_probe

namespace {
struct EditorPalette {
    std::future<std::optional<NodePalette>> reading;
    std::optional<NodePalette>              palette;
};

EditorPalette& read_editor_palette() {
    static EditorPalette p{ui::app_async([]() -> std::optional<NodePalette> {
        const script::NodeCatalog* catalog = ui::script_catalog();
        if (catalog == nullptr) return std::nullopt;
        const std::optional<std::filesystem::path> scripts = ui::find_stock_script_data();
        return NodePalette::build(*catalog, editor_palette_ledger(), scripts.value_or(std::filesystem::path()), {},
                                  ui::script_node_docs());
    }), std::nullopt};
    if (p.reading.valid() && p.reading.wait_for(std::chrono::seconds(0)) == std::future_status::ready) p.palette = p.reading.get();
    return p;
}
}  // namespace

bool editor_palette_reading() { return read_editor_palette().reading.valid(); }

const script::NodePalette* editor_palette() {
    EditorPalette& p = read_editor_palette();
    if (!p.palette) return nullptr;
    p.palette->follow(editor_palette_ledger());
    return &*p.palette;
}

void draw_proof_badge(Proof p, bool tooltip) {
    if (new_layout() && p != Proof::Unavailable) return ImGui::Dummy({0.f, ImGui::GetTextLineHeight()});
    const float r = ImGui::GetTextLineHeight() * 0.3f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::Dummy({r * 2.0f + px(2), ImGui::GetTextLineHeight()});
    if (p == Proof::Unchecked && !ui::script_proof_known()) return;
    const ImVec2 c{at.x + r + px(1), at.y + ImGui::GetTextLineHeight() * 0.5f};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    switch (p) {
    case Proof::Proven: dl->AddCircleFilled(c, r, tok::ok); break;
    case Proof::Unchecked:
        dl->AddCircle(c, r, tok::warn, 0, 1.5f);
        dl->PathArcTo(c, r, 1.5707964f, 4.712389f);   // the left half, filled
        dl->PathFillConvex(tok::warn);
        break;
    case Proof::EngineRead: dl->AddCircle(c, r, tok::info, 0, 2.5f); break;
    case Proof::Unavailable: dl->AddCircle(c, r, tok::text_disabled, 0, 1.0f); break;
    }
    if (tooltip && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", badge_sentence(p)));
}

void draw_node_facts(const PaletteEntry& e) {
    select(&e);
    draw_detail(e);
}

void palette_entry_tooltip(const PaletteEntry& e) {
    kit::TextUnformatted(kit::text(e.info->friendly.c_str()));
    kit::TextDisabled(kit::format("%s  |  %s", e.info->name.c_str(), e.category.c_str()));
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
    if (!e.summary.empty()) kit::TextUnformatted(kit::text(e.summary.c_str()));
    for (const script::CatalogPort& port : e.info->ports) {
        const std::string_view type = script::pin_type_name(port.type);
        const script::PinDoc* pin = e.doc->pin(port.name);
        kit::BulletText(kit::format("%s %s: %.*s%s%s", port.output ? "out" : "in", port.name.c_str(), static_cast<int>(type.size()), type.data(),
                          pin ? ", " : "", pin ? pin->text.c_str() : ""));
    }
    if (!e.doc->exit_note.empty()) kit::TextDisabled(kit::format("%s", e.doc->exit_note.c_str()));
    if (e.stock_uses > 0) kit::TextDisabled(kit::format("Used in %u of the game's game mode scripts.", e.stock_uses));
    else if (e.summary.empty()) kit::TextDisabled(kit::format("%s", script::kUnusedNote.data()));
    if (!new_layout() || e.badge == Proof::Unavailable) kit::TextDisabled(kit::format("%s", badge_sentence(e.badge)));
    if (!e.info->unsupported.empty()) kit::Text(kit::format("%s %s", e.info->unsupported.c_str(), script::kUncompilableNote.data()));
    ImGui::PopTextWrapPos();
}

}  // namespace echo::shell
