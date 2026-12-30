#include <lucide_icons.h>
#include "script_component_editor.hpp"
#include "editor_kit.hpp"
#include <ui/event_xref.hpp>
#include <ui/stock_scripts.hpp>
#include <ui/session.hpp>
#include <ui/symbol_choices.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>

#include <imgui.h>
#include "../kit_imgui.hpp"

namespace echo::ui {
namespace {

namespace kit = editor_kit::kit;

bool contains_folded(std::string_view text, std::string_view needle) {
    if (needle.empty()) return true;
    const auto it = std::search(text.begin(), text.end(), needle.begin(), needle.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    });
    return it != text.end();
}

std::string kinds_of(const script::EventRef& e) {
    u32 seen = 0;
    std::string out;
    for (const script::EventSource& s : e.sources) {
        if (seen & script::event_kind_bit(s.kind)) continue;
        seen |= script::event_kind_bit(s.kind);
        if (!out.empty()) out += ", ";
        out += script::event_kind_label(s.kind);
    }
    return out.empty() ? std::string("no known sender") : out;
}

// Search finds an event by its plain name and by the game's own.
bool sought(const script::EventRef& e, std::string_view words);

}  // namespace

const std::string& event_label(const script::EventRef& e) {
    static const std::string kUnnamed = "Unnamed event";
    if (const SymbolChoice* choice = symbol_choices().find(SymbolKind::Event, e.hash)) return choice->plain;
    return e.name.empty() || e.name.starts_with("0x") ? kUnnamed : e.name;
}

namespace {

bool sought(const script::EventRef& e, std::string_view words) {
    return contains_folded(event_label(e), words) || contains_folded(e.name, words);
}

}  // namespace

void event_symbols(const inspect::Scope&, u32 filter, std::vector<inspect::SymbolItem>& out) {
    out.clear();
    const script::EventRegistry& registry = editor_event_registry();
    std::vector<const script::EventRef*> listed = registry.filtered_mask(filter);
    // A minted event has no sender until a field references it and the host rebuilds; New... must still find it.
    for (const script::EventRef& e : registry.all()) {
        if (e.map_scoped && e.sources.empty()) listed.push_back(&e);
    }
    for (const script::EventRef* e : listed) {
        const std::string raw = e->name == event_label(*e) || shows_raw_hash(e->name) ? std::string() : e->name + " | ";
        out.push_back({e->hash, event_label(*e),
                       raw + kinds_of(*e) + " | " + std::to_string(e->sources.size()) + " senders, " +
                           std::to_string(e->listeners.size()) + " listeners"});
    }
    std::sort(out.begin(), out.end(), [](const inspect::SymbolItem& a, const inspect::SymbolItem& b) { return a.label < b.label; });
}

namespace {
EditorSession*  g_mint_session = nullptr;
EventMintMutant g_mint_mutant = EventMintMutant::None;
}  // namespace

void bind_event_mints(EditorSession* session) { g_mint_session = session; }
void set_event_mint_mutant(EventMintMutant mutant) { g_mint_mutant = mutant; }

std::string free_event_name(std::string_view base) {
    if (g_mint_mutant == EventMintMutant::FixedDefault) return std::string(base);
    const script::EventRegistry& registry = editor_event_registry();
    return registry.free_local_name(g_mint_session != nullptr ? event_mint_map(*g_mint_session, registry) : std::string(registry.map()), base);
}

std::string event_mint_map(const EditorSession& session, const script::EventRegistry& registry) {
    if (g_mint_mutant == EventMintMutant::RegistryMap) return std::string(registry.map());
    return session.export_map_name();
}

u64 mint_event(const inspect::Scope&, std::string_view name, std::string& refusal) {
    if (g_mint_session == nullptr) {
        refusal = "no open project to keep the new event";
        return 0;
    }
    return mint_project_event(*g_mint_session, editor_event_registry(), name, refusal);
}

u64 mint_project_event(EditorSession& session, script::EventRegistry& registry, std::string_view name, std::string& refusal) {
    refusal.clear();
    if (!session.is_open()) {
        refusal = "no open project to keep the new event";
        return 0;
    }
    const u64 hash = registry.mint(event_mint_map(session, registry), name);
    if (hash == 0) {
        refusal = registry.last_refusal();
        return 0;
    }
    const std::string& full_name = registry.find(hash)->name;
    if (g_mint_mutant != EventMintMutant::DropFromProject && !session.add_project_event(full_name, hash)) {
        refusal = "the project cannot keep \"" + full_name + "\": " + session.project_events().last_refusal();
        return 0;
    }
    return hash;
}

void draw_event_xref(const script::EventRegistry& registry, EventXrefState& state,
                     const std::function<void(const inspect::NavTarget&)>& go_to) {
    ImGui::SetNextItemWidth(-1.f);
    ::echo::shell::kit::InputTextWithHint(::echo::shell::kit::label("##event_search"), "Search events", state.search, sizeof state.search);

    if (ImGui::BeginChild("##event_list", ImVec2(0.f, ImGui::GetContentRegionAvail().y * 0.45f), true)) {
        const std::span<const script::EventRef> all = registry.all();
        state.rows.clear();
        for (u32 i = 0; i < all.size(); ++i) {
            if (sought(all[i], state.search)) state.rows.push_back(i);
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(state.rows.size()));
        while (clipper.Step()) {
            for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                const script::EventRef& e = all[state.rows[static_cast<std::size_t>(r)]];
                ImGui::PushID(static_cast<int>(e.hash ^ (e.hash >> 32)));
                if (kit::ListRow("##event", ui::shown_text(event_label(e).c_str()), {.selected = state.selected == e.hash})) state.selected = e.hash;
                if (ImGui::IsItemHovered()) ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", kinds_of(e).c_str()));
                ImGui::PopID();
            }
        }
        if (state.rows.empty()) {
            if (all.empty()) kit::EmptyState(ICON_LC_ZAP, "No events in this map", nullptr);
            else kit::EmptyState(ICON_LC_SEARCH, "No event matches", "Try another word.");
        }
    }
    ImGui::EndChild();

    const script::EventRef* e = registry.find(state.selected);
    if (e == nullptr) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ::echo::shell::kit::TextWrapped("Select an event to see who sends it and who listens.");
        ImGui::PopStyleColor();
        return;
    }
    ::echo::shell::kit::TextWrapped(ui::shown_text(event_label(*e)));
    ::echo::shell::kit::TextDisabled(::echo::shell::kit::format("%s", kinds_of(*e).c_str()));

    kit::SubHeading("Senders");
    if (e->sources.empty()) ::echo::shell::kit::TextDisabled("None on this level.");
    for (size_t i = 0; i < e->sources.size(); ++i) {
        const script::EventSource& s = e->sources[i];
        ImGui::PushID(static_cast<int>(i));
        const std::string_view kind = script::event_kind_label(s.kind);
        ::echo::shell::kit::Text(::echo::shell::kit::format("%.*s: %s", static_cast<int>(kind.size()), kind.data(), s.label.c_str()));
        if (s.actor != ActorId{}) {
            ImGui::SameLine();
            if (kit::Button("Go to", kit::Kind::Tertiary, kit::Size::Sm)) go_to({inspect::NavTarget::Kind::Actor, static_cast<u64>(s.actor)});
        } else if (s.asset != 0) {
            ImGui::SameLine();
            if (kit::Button("Open", kit::Kind::Tertiary, kit::Size::Sm)) go_to({inspect::NavTarget::Kind::GraphNode, s.asset, s.node});
        }
        ImGui::PopID();
    }

    kit::SubHeading("Listeners");
    if (e->listeners.empty()) ::echo::shell::kit::TextDisabled("None known.");
    for (size_t i = 0; i < e->listeners.size(); ++i) {
        const script::EventListener& l = e->listeners[i];
        ImGui::PushID(static_cast<int>(1000000 + i));
        ::echo::shell::kit::TextUnformatted(::echo::shell::kit::text(script_card::script_title(l.asset).c_str()));
        if (ImGui::IsItemHovered() && g_mint_session != nullptr && l.host != ActorId{})
            ::echo::shell::kit::SetTooltip(::echo::shell::kit::format("%s", script_name_on(g_mint_session->document(), l.host, l.asset).c_str()));
        ImGui::SameLine();
        if (kit::Button("Open", kit::Kind::Tertiary, kit::Size::Sm)) go_to({inspect::NavTarget::Kind::ScriptAsset, l.asset, l.node});
        if (l.host != ActorId{}) {
            ImGui::SameLine();
            if (kit::Button("Go to host", kit::Kind::Tertiary, kit::Size::Sm)) go_to({inspect::NavTarget::Kind::Actor, static_cast<u64>(l.host)});
        }
        ImGui::PopID();
    }
    if (e->name != event_label(*e) && !shows_raw_hash(e->name) && ::echo::shell::kit::TreeNodeEx(::echo::shell::kit::label("Advanced"))) {
        ::echo::shell::kit::TextWrapped(::echo::shell::kit::format("The game calls it %s", e->name.c_str()));
        ImGui::TreePop();
    }
}

}  // namespace echo::ui
