// EV1 in the main window: the Events panel, the one rebuild of the editor's EventRegistry when the document changes, and
// where a card's or the panel's go-to lands.
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "panels.hpp"
#include "shell.hpp"

#include <ui/audio_parts.hpp>
#include <ui/event_xref.hpp>
#include <ui/symbol_choices.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/controller.hpp>
#include <lucide_icons.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

// What the published symbol choices were made from, beside the events.
struct ChoicesKey {
    std::shared_ptr<const ui::SoundEventCatalog> sounds;
    std::shared_ptr<const ui::NameTable>         names;
    const script::GraphStore*                    graphs{};
    u64                                          graphs_revision{}, document{};
    bool operator==(const ChoicesKey&) const = default;
};

struct EventsState {
    ui::EventXrefState                 xref;
    u64                                built_at = ~u64{0};
    std::string                        built_map;
    std::optional<script::EventTables> tables;
    std::string                        tables_error;
    bool                               tables_tried = false;
    ChoicesKey                         symbols_for;
    bool                               symbols_built = false;
};
bool g_document_map_mutant = false;
EventsState& events_state() {
    static EventsState state;
    return state;
}

void load_tables_once() {
    EventsState& st = events_state();
    if (st.tables_tried) return;
    st.tables_tried = true;
    const std::optional<std::filesystem::path> scripts = ui::find_stock_script_data();
    if (!scripts) {
        st.tables_error = "The event tables (script data beside the editor) were not found, so stock events are not named.";
        return;
    }
    Result<script::EventTables> loaded = script::load_event_tables(scripts->parent_path());
    if (loaded.has_value()) st.tables = std::move(loaded.value());
    else st.tables_error = loaded.diagnostics().empty() ? "The event tables could not be read." : loaded.diagnostics().front().message;
}

void draw_events_panel(Shell& s) {
    if (!s.session().is_open()) {
        kit::TextDisabled("Open a level to see the events its scripts send and listen for.");
        return;
    }
    refresh_event_registry(s);
    const EventsState& st = events_state();
    if (!st.tables_error.empty()) kit::TextDisabled(kit::format("%s", st.tables_error.c_str()));
    ui::draw_event_xref(ui::editor_event_registry(), events_state().xref,
                        [&](const ui::inspect::NavTarget& target) { follow_navigation(s, target); });
}

const PanelRegistration kEventsPanel{{
    .id = "event_xref",
    .title = "Event links",
    .icon = ICON_LC_ZAP,
    .slot = DockSlot::RightLower,
    .order = 8,
    .body = draw_events_panel,
}};

}  // namespace

void set_event_registry_document_map_mutant(bool on) { g_document_map_mutant = on; }

void refresh_event_registry(Shell& s) {
    EventsState& st = events_state();
    const u64 content = s.controller.content_revision();
    // Keyed like attaches, mints and Find references: the Document's own map name is empty on a fresh stock level.
    const std::string map = g_document_map_mutant ? s.session().map_name() : s.session().export_map_name();
    std::shared_ptr<const ui::SoundEventCatalog> sounds = ui::sound_events();
    const bool registry_current = st.built_at == content && st.built_map == map;
    if (registry_current && st.symbols_built && sounds == st.symbols_for.sounds) return;
    script::EventRegistry& registry = ui::editor_event_registry();
    bool events_changed = false;
    if (!registry_current) {
        load_tables_once();
        static const script::EventTables kNoTables;
        const std::vector<script::EventRef> before(registry.all().begin(), registry.all().end());
        registry.rebuild(s.controller.document(), s.session().graphs().get(), map, st.tables ? *st.tables : kNoTables);
        for (const script::EventRef& e : s.session().project_events().all()) registry.restore(e.name, e.hash);
        events_changed = !std::ranges::equal(before, registry.all());
        st.built_at = content;
        st.built_map = map;
    }
    const script::GraphStore* const graphs = s.session().graphs().get();
    const ChoicesKey                key{sounds, s.session().names_shared(), graphs, graphs != nullptr ? graphs->revision() : 0, s.controller.document_generation()};
    if (st.symbols_built && !events_changed && st.symbols_for == key) return;
    st.symbols_for = key;
    st.symbols_built = true;
    ui::publish_symbol_choices({&registry, std::move(sounds), graphs, &s.session().names()});
}

void follow_navigation(Shell& s, const ui::inspect::NavTarget& target) {
    using Kind = ui::inspect::NavTarget::Kind;
    switch (target.kind) {
    case Kind::Actor: {
        const ActorId id = static_cast<ActorId>(target.id);
        s.controller.select(std::span<const ActorId>(&id, 1), ui::SelectMode::Replace);
        break;
    }
    case Kind::ScriptAsset:
    case Kind::GraphNode:
        graph_panel_open_stock(target.id);
        break;
    case Kind::Event:
        events_state().xref.selected = target.id;
        break;
    }
}

void draw_events_list(Shell& s) { draw_events_panel(s); }

}  // namespace echo::shell
