#include <lucide_icons.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include <echo/foundation/keys.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/persistence/minted_name.hpp>
#include <ui/own_script_copy.hpp>
#include <ui/scripts_by_others.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/stock_scripts.hpp>

#include <ui/views.hpp>
#include <ui/object_names.hpp>

#include "alloc_counter.hpp"
#include "commands.hpp"
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "editors/script_component_editor.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

struct Workspace {
    int         replace_with{};   // index into the graph store's names
    std::string flash;
    std::set<u64> open_presses;   // "Open as graph" pressed by a selftest, by asset
    u64         open_asset{};     // the script whose card is open; 0 for none
};

Workspace& ws() {
    static Workspace w;
    return w;
}

// Every string a script's row and card draw, made when the model is rebuilt so a steady frame allocates nothing.
struct EntryText {
    std::string              title;   // the script's name, "(switched off)" when no row runs it
    std::string              category;
    std::string              size;          // empty when the census gives no node count
    std::string              functions;     // empty when the lift recovered none
    std::string              not_editable;
    std::string              switch_off_warning;
    std::string              not_openable;
    std::vector<std::string> hosts;   // one line per row: its object, and "(off)"
};

// Rebuilt only when what it reads moves: the document, the graph store, the finished lifts, the map's
// export name (the authored assets are keyed by it) and the object labels the host lines show.
struct ModelCache {
    bool                      built{};
    std::size_t               side_edits{};
    u64                       generation{}, content{}, label_revision{}, lift_generation{}, graphs_revision{};
    const script::GraphStore* store{};
    std::string               map_name, level_name;
    std::vector<std::string>  graphs;
    ui::StockScriptsModel     model;
    std::vector<EntryText>    text;
    std::string               count_line;
};

ModelCache& cache() {
    static ModelCache c;
    return c;
}

struct Probe {
    bool                 counting{};
    bool                 uncached{};
    StockScriptsCounters counters;
};

Probe& probe() {
    static Probe p;
    return p;
}

void dim_text(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(tok::text_dim));
    kit::TextWrapped(kit::format("%s", text));
    ImGui::PopStyleColor();
}

// A stock graph opens under its script's title; a title the level already uses gets "(2)", "(3)", ...
std::string free_graph_name(const script::GraphStore& graphs, const std::string& title) {
    std::string name = title;
    for (int n = 2; graphs.get(name) != nullptr; ++n) name = title + " (" + std::to_string(n) + ")";
    return name;
}

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string owner_label(Shell& s, ActorId id) {
    const auto& actors = s.controller.document().actors;
    const model::Actor* a = model::find_actor(s.controller.document(), id);
    if (a == nullptr) return "(missing object)";
    const auto index = static_cast<std::size_t>(a - actors.data());
    if (index < s.outline.size()) return s.outline[static_cast<u32>(index)].label;
    return ui::shown_object_name(*a);
}

void apply(Shell& s, Result<persist::AuthoredCommand> made) {
    Workspace& w = ws();
    if (!made.has_value()) {
        w.flash = made.diagnostics().front().message;
        return;
    }
    s.controller.submit_command(std::move(made.value()), "Stock script edit");
    w.flash.clear();
}

std::vector<u64> authored_assets(Shell& s, const std::vector<std::string>& graphs) {
    std::vector<u64> out;
    for (const std::string& g : graphs) {
        if (Result<keys::MapScopedKey> key = keys::map_scoped(s.session().export_map_name(), g); key.has_value()) {
            out.push_back(static_cast<u64>(key.value().hash));
        }
    }
    return out;
}

EntryText entry_text(Shell& s, const ui::StockScriptEntry& e) {
    EntryText t;
    t.title = e.title + (e.on() ? "" : "  (switched off)");
    t.category = "Category: " + std::string(ui::category_label(e.category));
    if (e.nodes != 0) {
        char buf[96];
        std::snprintf(buf, sizeof buf, "Size: %u nodes; %.1f per-object values per row", e.nodes, e.values_per_row);
        t.size = buf;
    }
    if (!e.functions.empty()) {
        t.functions = "What it does: ";
        for (std::size_t i = 0; i < e.functions.size(); ++i) t.functions += (i ? ", " : "") + e.functions[i];
    }
    if (!e.editable_as_graph) t.not_editable = "Logic not yet editable as a graph: " + e.not_editable;
    t.switch_off_warning = ui::switch_off_warning(e);
    t.not_openable = "Not openable yet: " + e.not_openable;
    t.hosts.reserve(e.rows.size());
    for (const persist::ScriptRow& row : e.rows) t.hosts.push_back(owner_label(s, row.actor) + (row.on ? "" : "  (off)"));
    return t;
}

// True when the model was rebuilt because something it reads moved.
bool refresh_model(Shell& s, const ui::StockScriptCatalog& catalog) {
    ModelCache& c = cache();
    const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
    // Read before the results: a lift that finishes in between moves it again, so the next frame rebuilds.
    const u64  lift_generation = ui::stock_lift_generation();
    const u64  graphs_revision = store ? store->revision() : 0;
    const bool current = c.built && c.generation == s.controller.document_generation() && c.content == s.controller.content_revision() && c.side_edits == s.controller.counters().side_edits &&
                         c.label_revision == s.controller.label_revision() && c.lift_generation == lift_generation &&
                         c.store == store.get() && c.graphs_revision == graphs_revision && c.map_name == s.session().map_name() &&
                         c.level_name == s.session().settings().level_name;
    if (current && !probe().uncached) return false;
    c.built = true;
    c.generation = s.controller.document_generation();
    c.content = s.controller.content_revision();
    c.side_edits = s.controller.counters().side_edits;
    c.label_revision = s.controller.label_revision();
    c.lift_generation = lift_generation;
    c.store = store.get();
    c.graphs_revision = graphs_revision;
    c.map_name = s.session().map_name();
    c.level_name = s.session().settings().level_name;
    c.graphs = store ? store->names() : std::vector<std::string>{};
    const std::vector<u64> authored = authored_assets(s, c.graphs);
    const ui::StockLifts   lifts = ui::stock_lift_results();
    c.model = ui::stock_scripts_model(s.controller.document(), catalog, authored, &lifts);
    c.count_line = c.model.count_line();
    c.text.clear();
    c.text.reserve(c.model.scripts.size());
    for (const ui::StockScriptEntry& e : c.model.scripts) {
        if (e.lifting) ui::request_stock_lift(e.asset);
        c.text.push_back(entry_text(s, e));
    }
    return !current;
}

void draw_card(Shell& s, const ui::StockScriptEntry& e, const EntryText& t, const std::vector<std::string>& graphs) {
    Workspace&    w = ws();
    kit::CardOpts opts;
    opts.icon = e.on() ? ICON_LC_POWER : ICON_LC_POWER_OFF;
    opts.collapsible = false;
    if (kit::BeginCard("stock_script_open", ui::shown_text(t.title.c_str()), opts)) {
        kit::TextUnformatted(kit::text(t.category.c_str()));
        if (!t.size.empty()) kit::TextUnformatted(kit::text(t.size.c_str()));
        if (!t.functions.empty()) {
            kit::TextWrapped(kit::format("%s", t.functions.c_str()));
        } else {
            dim_text("What it does: the lift recovered no function names for this script.");
        }
        if (e.editable_as_graph) {
            kit::TextWrapped("Editable as a graph (read whole from your game files; its rebuild was verified against the game's script).");
        } else {
            kit::BeginBanner(kit::Tone::Warn, ui::shown_text(t.not_editable.c_str()));
            kit::EndBanner();
        }
        if (kit::Button(ICON_LC_MOUSE_POINTER_CLICK " Select hosts")) {
            const std::vector<ActorId> hosts = ui::script_card::script_hosts(s.controller.document(), e.asset);
            if (hosts.empty()) {
                w.flash = "No object on this level runs this script.";
            } else {
                s.controller.select(hosts, ui::SelectMode::Replace);
                w.flash.clear();
            }
        }
        kit::SetItemTooltip("Select every object that runs this script. Its values are on each object, under Script in Details.");
        dim_text("Its values are edited on each object, under Script in Details.");
        for (const std::string& host : t.hosts) kit::BulletText(kit::format("%s", host.c_str()));

        if (e.on()) {
            if (kit::Button(ICON_LC_POWER_OFF " Switch off for this map", kit::Kind::Danger)) {
                apply(s, persist::author_set_stock_script(s.controller.document(), e.asset, false));
            }
            if (!t.switch_off_warning.empty()) copyable_wrapped("##warning", t.switch_off_warning, tok::warn);
            if (graphs.empty()) {
                kit::Button("Replace with graph", kit::Kind::Secondary, kit::Size::Md, nullptr,
                            "Make a script in Library > Scripts first. It will run in place of this one.");
                kit::DisabledReason("Make a script in Library > Scripts first. It will run in place of this one.");
            } else {
                w.replace_with = std::min(w.replace_with, static_cast<int>(graphs.size()) - 1);
                ImGui::SetNextItemWidth(px(160));
                if (kit::BeginCombo(kit::label("##graph"), kit::opt_text(graphs[static_cast<std::size_t>(w.replace_with)].c_str()))) {
                    for (std::size_t i = 0; i < graphs.size(); ++i) {
                        if (kit::Selectable(kit::label(graphs[i].c_str()), static_cast<int>(i) == w.replace_with)) w.replace_with = static_cast<int>(i);
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (kit::Button("Replace with graph")) {
                    apply(s, ui::replace_stock_script(s.controller.document(), e.asset, s.session().export_map_name(),
                                                      graphs[static_cast<std::size_t>(w.replace_with)]));
                }
            }
        } else if (kit::Button(ICON_LC_POWER " Switch back on", kit::Kind::Primary)) {
            apply(s, persist::author_set_stock_script(s.controller.document(), e.asset, true));
        }
        if (kit::Button("Open graph")) graph_panel_open_stock(e.asset);
        kit::SetItemTooltip("Shows the game's own script on the Script page. Bypass, Disable branch, Delete and rewiring "
                              "work on the scripts the patcher can rebuild.");
        ImGui::SameLine();
        const char* lifting_line = ui::stock_lift_verifying(e.asset) ? "Verifying against your game's script..."
                                                                     : "Reading this script from your game files...";
        const char* closed_reason = e.openable ? nullptr : e.lifting ? lifting_line : t.not_openable.c_str();
        const bool  open_clicked = kit::Button("Open as graph", kit::Kind::Primary, kit::Size::Md, nullptr, ui::shown_text(closed_reason));
        if ((open_clicked || (e.openable && w.open_presses.erase(e.asset) > 0)) && e.openable) {
            const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
            const std::string name = store ? free_graph_name(*store, ui::script_card::script_title(e.asset)) : std::string();
            apply(s, ui::open_stock_graph_text(s.controller.document(), store, e.asset, s.session().export_map_name(), name, e.lifted->graph));
        }
        if (e.openable) {
            ImGui::SameLine();
            dim_text("Runs the same logic as an editable graph in its place, keeping each object's values.");
        } else if (e.lifting) {
            dim_text(lifting_line);
        } else {
            copyable_wrapped("##not_openable", t.not_openable, tok::warn);
            if (e.lifted && ui::stock_lift_needs_compiler(*e.lifted) && kit::Button("Set up the script compiler")) open_first_run_at_toolchain();
        }
    }
    kit::EndCard();
}

int draw_list(const ModelCache& c) {
    Workspace&        w = ws();
    int               drawn = 0;
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(c.model.scripts.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const ui::StockScriptEntry& e = c.model.scripts[static_cast<std::size_t>(i)];
            const EntryText&            t = c.text[static_cast<std::size_t>(i)];
            kit::ListRowOpts            opts;
            opts.dot = true;
            opts.dot_tone = e.editable_as_graph ? kit::Tone::Ok : kit::Tone::Neutral;
            opts.trailing = e.on() ? ICON_LC_POWER : ICON_LC_POWER_OFF;
            opts.selected = e.asset == w.open_asset;
            ImGui::PushID(i);
            if (kit::ListRow("##script", ui::shown_text(t.title.c_str()), opts)) w.open_asset = opts.selected ? 0 : e.asset;
            if (ImGui::BeginPopupContextItem("##script_menu")) {
                copy_menu_item(ICON_LC_COPY "  Copy name", ClipboardData(e.title));
                copy_menu_item((ICON_LC_COPY "  Copy asset id of " + e.title).c_str(), ClipboardData(hex16(e.asset)));
                ImGui::EndPopup();
            }
            ImGui::PopID();
            ++drawn;
        }
    }
    return drawn;
}

void draw_body(Shell& s, bool& rebuilt, int& rows) {
    if (!s.session().is_open()) {
        dim_text("Open a level to see the scripts it runs.");
        return;
    }
    const ui::StockScriptCatalog* catalog = ui::shared_stock_script_catalog();
    if (catalog == nullptr) {
        dim_text("The stock script tables (script/scripts beside the editor) were not found, so the scripts cannot be described.");
        return;
    }
    rebuilt = refresh_model(s, *catalog);
    const ModelCache& c = cache();
    Workspace&        w = ws();
    for (const u64 pressed : w.open_presses) {
        if (std::ranges::any_of(c.model.scripts, [&](const ui::StockScriptEntry& e) { return e.asset == pressed; })) {
            w.open_asset = pressed;
            break;
        }
    }

    kit::TextUnformatted(kit::text(c.count_line.c_str()));
    dim_text("The rest are the game's own compiled scripts, carried unchanged. You can switch one off for this map or "
             "replace it with a graph of your own.");
    if (!w.flash.empty()) copyable_wrapped("##flash", w.flash, tok::error);
    if (c.model.scripts.empty()) kit::EmptyState(ICON_LC_LIST, "No game scripts", "This level carries none of the game's own compiled scripts.");
    for (std::size_t i = 0; i < c.model.scripts.size(); ++i) {
        if (c.model.scripts[i].asset == w.open_asset) draw_card(s, c.model.scripts[i], c.text[i], c.graphs);
    }
    ImGui::Separator();
    rows = draw_list(c);
}

void draw_stock_scripts(Shell& s) {
    Probe&     p = probe();
    const bool counting = p.counting;
    if (counting) alloc_count_begin();
    bool rebuilt = false;
    int  rows = 0;
    draw_body(s, rebuilt, rows);
    if (!counting) return;
    const std::uint64_t allocations = alloc_count_end();
    ++p.counters.frames;
    p.counters.rows += rows;
    if (!rebuilt) {
        ++p.counters.steady_frames;
        p.counters.steady_allocations += allocations;
    }
}

const PanelRegistration kStockScriptsPanel{{
    .id = "stock_scripts",
    .title = "Level scripts",
    .icon = ICON_LC_FILE_CODE,
    .slot = DockSlot::RightLower,
    .order = 7,
    .body = draw_stock_scripts,
}};

}  // namespace

namespace {

std::string submit(Shell& s, Result<persist::AuthoredCommand> made, std::string label) {
    if (!made.has_value()) return made.diagnostics().front().message;
    const Status done = s.controller.submit_command(std::move(made.value()), std::move(label));
    return done.ok() ? std::string() : done.diagnostics().empty() ? std::string("That didn't work.") : done.diagnostics().front().message;
}

}  // namespace

const ui::StockScriptEntry* stock_script_entry(Shell& s, u64 asset) {
    const ui::StockScriptCatalog* catalog = s.session().is_open() ? ui::shared_stock_script_catalog() : nullptr;
    if (catalog == nullptr) return nullptr;
    refresh_model(s, *catalog);
    const std::vector<ui::StockScriptEntry>& all = cache().model.scripts;
    const auto it = std::ranges::find(all, asset, &ui::StockScriptEntry::asset);
    return it == all.end() ? nullptr : &*it;
}

std::string own_copy_of_stock(Shell& s, u64 asset, std::string& why) {
    const ui::StockScriptEntry*                e = stock_script_entry(s, asset);
    const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
    if (e == nullptr || store == nullptr || !e->openable) {
        why = e != nullptr && !e->not_openable.empty() ? e->not_openable : "This script can't be opened as a full graph.";
        return {};
    }
    const std::string name = free_graph_name(*store, ui::script_card::script_title(asset));
    why = submit(s, ui::own_copy_of_stock_script(s.controller.document(), store, asset, s.session().export_map_name(), name, e->lifted->graph),
                 "Make my own copy of " + name);
    if (!why.empty()) return {};
    ui::mark_own_copy(*store, asset, name);
    script_page_tidy_first(name);
    return name;
}

std::string switch_stock_script(Shell& s, u64 asset, bool on) {
    return submit(s, persist::author_set_stock_script(s.controller.document(), asset, on), on ? "Switch script on" : "Switch script off");
}

std::string replace_stock_with(Shell& s, u64 asset, const std::string& script) {
    return submit(s, ui::replace_stock_script(s.controller.document(), asset, s.session().export_map_name(), script), "Replace script with " + script);
}

}  // namespace echo::shell
