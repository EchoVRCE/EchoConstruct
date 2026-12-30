#include "cost_meter.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <echo/document-model/scene_lights.hpp>
#include <ui/busiest_spot.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_rekey.hpp>
#include <imgui.h>
#include <ui/game_names.hpp>
#include <ui/headset_export.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/app_jobs.hpp>
#include <ui/map_copy.hpp>
#include <ui/map_cost.hpp>
#include <ui/quest_pc_only.hpp>
#include <ui/quest_script_promote.hpp>
#include <ui/quest_value_reach.hpp>
#include <ui/map_cost_window.hpp>

#include "agent/script_graphs.hpp"
#include "gamemode_page.hpp"
#include "prefs_hooks.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

std::string      g_level;   // the level the meter measures; another one clears the old numbers
ui::CostRevision g_revision;

const char* const kMiddleDot = "\xC2\xB7";

ImU32 share_colour(u32 percent) { return percent >= 100 ? tok::error : percent >= 90 ? tok::warn : tok::text_dim; }

void format_bytes(char (&out)[24], u64 bytes) {
    if (bytes < (1ull << 20)) std::snprintf(out, sizeof out, "%.0f KB", static_cast<double>(bytes) / 1024.0);
    else std::snprintf(out, sizeof out, "%.1f MB", static_cast<double>(bytes) / 1048576.0);
}

// What one measurement reads of the open map, gathered a few milliseconds a frame: at once it is a visible hitch.
class RequestInSteps {
public:
    // Nothing until all is gathered: ask again in the next frame. Another revision or map starts over.
    std::optional<ui::CostRequest> next(Shell& s, u64 revision, const ui::CostSettings& settings) {
        using Clock = std::chrono::steady_clock;
        const u64 map = s.controller.document_generation();
        if (map != map_ || revision != revision_) {
            restart();
            map_ = map;
            revision_ = revision;
        }
        const ui::EditorSession& session = s.session();
        if (doc_ == nullptr) {
            doc_ = copy_.next(s.controller, revision);
            if (doc_ != nullptr) ids_ = ui::app_async([doc = doc_] { return ui::document_ids(*doc); });
            return std::nullopt;
        }
        if (ids_.valid()) {
            if (ids_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return std::nullopt;
            naming_.emplace(ids_.get());
        }
        if (names_ == nullptr) {
            names_ = naming_->next(session.document(), session.names(), Clock::now() + ui::MapCopy::kStep);
            return std::nullopt;
        }
        ui::CostRequest r = request(s, settings);
        restart();
        return r;
    }

private:
    void restart() {
        doc_.reset();
        ids_ = {};
        naming_.reset();
        names_.reset();
    }

    ui::CostRequest request(Shell& s, const ui::CostSettings& settings) const {
        const ui::EditorSession& session = s.session();
        ui::CostRequest          r;
        r.doc = doc_;
        r.revision = revision_;
        r.level = session.settings().level_name;
        r.parent = session.settings().parent_level_name.value_or("");
        r.copied_levels = ui::stock_levels_beside_map(session.settings(), *doc_);
        r.pc_corpus = session.corpus();
        r.quest_data = s.settings.quest_packages;
        r.names = {names_, ui::game_name_source(session.names_shared())};
        r.quest_target = settings.quest_target;
        r.quest_runtime = settings.runtime;
        r.sounds = ui::preflight_sounds(session.custom_sounds());
        r.sounds_dir = session.custom_sounds().project_dir;
        const std::string map = agent::script_map_name(s.controller);
        for (const ui::PcOnlyThing& thing : ui::pc_only_things({*doc_, session.graphs().get(), &session.project_events(), session.mode_spec(), map}))
            r.pc_only.push_back({ui::pc_only_sentence(thing), thing.nodeids, thing.steps});
        return r;
    }

    u64                                              map_{}, revision_{};
    ui::MapCopy                                      copy_{ui::MapCopy::After::Kept};
    std::shared_ptr<const model::Document>           doc_;
    std::future<std::vector<u64>>                    ids_;
    std::optional<ui::IdNameSteps>                   naming_;
    std::shared_ptr<const foundation::IdNameSource>  names_;
};

void tick_meter(Shell& s) {
    ui::EditorSession& session = s.session();
    ui::MapCostMeter&  meter = ui::map_cost_meter();
    static u64 document = ~0ull;   // two maps can have the same name
    if (session.settings().level_name != g_level || s.controller.document_generation() != document) {
        g_level = session.settings().level_name;
        document = s.controller.document_generation();
        meter.clear();
    }
    if (!ui::script_compiler_known()) return;   // pc_only_things would wait for it
    const persist::QuestExportSettings quest_export = session.quest_export();
    const std::string                  quest_data = path_utf8(s.settings.quest_packages);
    ui::set_quest_value_data(s.settings.quest_packages);
    ui::CostSettings                   settings;
    settings.quest_target = session.export_targets().quest;
    settings.runtime = quest_export.runtime;
    settings.sounds = &session.custom_sounds();
    settings.quest_data = quest_data;
    settings.graph_revision = session.graphs() != nullptr ? session.graphs()->revision() : 0;
    const std::string mode_answer = game_mode_answer(s);
    settings.mode_answer = mode_answer;
    const std::vector<model::SceneLight>& lights = session.document().lights;
    settings.lights = static_cast<u32>(lights.size());
    settings.runtime_lights = static_cast<u32>(
        std::ranges::count_if(lights, [](const model::SceneLight& l) { return model::use_of(l) != model::LightUse::BakedOnly; }));
    const u64 revision = g_revision(s.controller.looks_revision(), s.controller.scene_revision(), settings);   // a move costs nothing
    static RequestInSteps request;
    meter.tick(revision, ui::MapCostMeter::Clock::now(), [&] { return request.next(s, revision, settings); });
}

// Moving things changes the busiest spot, so it is measured on its own once edits pause as long as for the meter.
void tick_busiest_spot(Shell& s) {
    using Clock = ui::MapCostMeter::Clock;
    static ui::BusiestSpot   busiest;
    static u64               document = ~0ull, edits = ~0ull;
    static Clock::time_point edited;
    const Clock::time_point  now = Clock::now();
    if (document != s.controller.document_generation()) {
        document = s.controller.document_generation();
        ui::set_busiest_quest_spot(std::nullopt);
    }
    if (edits != s.controller.edit_revision()) {
        edits = s.controller.edit_revision();
        edited = now;
    }
    const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot();
    if (cost == nullptr || !cost->quest.measured || now - edited < ui::MapCostMeter::kSettle) return;
    ui::set_busiest_quest_spot(busiest.triangles(s.controller, cost, now));
}

void draw_column_rows(const char* platform, const ui::CostColumn& c) {
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    kit::TextUnformatted(kit::text(platform));
    ImGui::TableNextColumn();
    if (!c.measured) {
        kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", c.missing.c_str()));
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        return;
    }
    char tex[24];
    const u64 bytes = c.ref_memory_bytes != 0 ? c.memory_bytes : c.texture_bytes, limit = c.ref_memory_bytes != 0 ? c.ref_memory_bytes : c.ref_texture_bytes;
    format_bytes(tex, bytes);
    const u32 tri_share = static_cast<u32>(c.ref_triangles == 0 ? 0 : (c.triangles * 100 + c.ref_triangles / 2) / c.ref_triangles);
    const u32 tex_share = static_cast<u32>(limit == 0 ? 0 : (bytes * 100 + limit / 2) / limit);
    kit::TextColored(to_vec4(share_colour(tri_share)), kit::format("%llu (%u%%)", static_cast<unsigned long long>(c.triangles), tri_share));
    kit::SetItemTooltip([&] { return kit::format("Heaviest stock level: %s", c.ref_triangle_level.c_str()); });
    ImGui::TableNextColumn();
    kit::TextColored(to_vec4(share_colour(tex_share)), kit::format("%s (%u%%)", tex, tex_share));
    kit::SetItemTooltip([&] { return kit::format("Heaviest stock level: %s", c.ref_texture_level.c_str()); });
    ImGui::TableNextColumn();
    kit::TextUnformatted(kit::text(c.ref_triangle_level.c_str()));
}

}  // namespace

void draw_cost_window(Shell& s) {
    static bool saved_open = ui::map_cost_window_open();
    if (ui::map_cost_window_open() != saved_open) {   // View > Map cost, the close button or the agent changed it
        saved_open = ui::map_cost_window_open();
        save_settings(s);
    }
    if (!s.session().is_open() || !ui::map_cost_window_open()) return;
    ImGui::SetNextWindowSize(ImVec2(560, 420), ImGuiCond_FirstUseEver);
    bool       open = true;
    const bool shown = kit::Begin(kit::label("Map cost"), &open);
    if (!open) ui::set_map_cost_window_open(false);
    if (!shown) {
        ImGui::End();
        return;
    }
    ui::MapCostMeter&                         meter = ui::map_cost_meter();
    const std::shared_ptr<const ui::MapCost> cost = meter.snapshot();
    if (cost == nullptr) {
        kit::TextColored(to_vec4(tok::text_dim), "Measuring the map...");
        ImGui::End();
        return;
    }
    kit::TextColored(to_vec4(tok::text_dim), kit::format("%s", ui::cost_basis_text(*cost).c_str()));
    if (ImGui::BeginTable("##cost", 4, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        kit::TableSetupColumn(kit::label(""));
        kit::TableSetupColumn(kit::label("Triangles"));
        kit::TableSetupColumn(kit::label("Texture memory"));
        kit::TableSetupColumn(kit::label("Heaviest stock level"));
        ImGui::TableHeadersRow();
        draw_column_rows("PC", cost->pc);
        draw_column_rows("Quest", cost->quest);
        ImGui::EndTable();
    }
    const u32 helpers = std::min(ui::BakeHelpers(s.session().derived_light_tags()).count(s.session().document()), cost->lights);
    kit::Text(kit::format("Objects %u   Draw calls %llu   Lights %u (%u at run time)   Scripts %u", cost->objects,
                static_cast<unsigned long long>(cost->draw_calls), cost->lights - helpers, cost->runtime_lights, cost->scripts));
    if (helpers != 0) kit::TextColored(to_vec4(tok::text_dim), kit::format("%u extra lights for baking cost the game nothing.", helpers));
    if (cost->undecoded != 0) kit::TextColored(to_vec4(tok::text_dim), kit::format("%u files did not decode and count zero.", cost->undecoded));

    if (!cost->quest.measured && cost->quest.missing == "Set the Quest data folder") {
        if (kit::Button("Set the Quest data folder")) open_preferences(s, PrefSection::Game);
    } else if (const ui::QuestFit fit = quest_fit_now(); fit.verdict == ui::QuestFit::Verdict::TooHeavy) {
        kit::TextColored(to_vec4(tok::warn), kit::format("Quest: %s", fit.text.c_str()));
        ImGui::SameLine();
        if (kit::Button("Make it fit...")) open_preferences(s, PrefSection::PlayExport);
    }
    ImGui::SameLine();
    kit::BeginDisabled(meter.busy(), "why.cost.measuring");
    if (kit::Button("Measure again")) meter.refresh();
    kit::EndDisabled();

    kit::SubHeading("Draw-heavy objects");
    const model::Document& doc = s.session().document();
    for (const ui::CostContributor& c : cost->top) {
        ImGui::PushID(static_cast<int>(c.nodeid ^ (c.nodeid >> 32)));
        char label[160];
        std::snprintf(label, sizeof label, "%s  %llu triangles, %u draws", c.name.c_str(), static_cast<unsigned long long>(c.triangles), c.draws);
        if (kit::Selectable(kit::gated_label(label))) {
            for (u32 i = 0; i < doc.actors.size(); ++i)
                if (static_cast<u64>(doc.actors[i].nodeid) == c.nodeid) select_actor(s, i);
        }
        ImGui::PopID();
    }
    ImGui::End();
}

void draw_cost_chip(Shell& s) {
    if (!s.session().is_open()) return;
    tick_meter(s);
    const CostShare   share = cost_share(true);
    const std::string text = "Cost: " + (ui::map_cost_meter().snapshot() == nullptr ? "measuring..." : share.text.empty() ? "-" : share.text);
    ImGui::SameLine();
    kit::TextColored(to_vec4(share.heavy ? tok::warn : tok::text_dim), kit::text(text.c_str()));
    if (ImGui::IsItemClicked()) ui::set_map_cost_window_open(true);
    item_tooltip("status.map_cost", [&share](std::string_view about) { return std::string(about) + share.numbers; });
    draw_cost_window(s);
}

CostShare cost_share(bool quest) {
    CostShare  share;
    const auto add = [&share](const std::string& platform, u32 percent, bool too_heavy, const std::string& about) {
        if (!share.text.empty()) share.text += std::string("  ") + kMiddleDot + "  ";
        share.text += platform + (too_heavy ? " too heavy" : " fits");
        share.numbers += "\n" + platform + " " + std::to_string(percent) + "%" + about;
        share.heavy = share.heavy || too_heavy;
    };
    const std::shared_ptr<const ui::MapCost> cost = ui::map_cost_meter().snapshot();
    if (cost == nullptr) return share;
    if (cost->pc.measured) add("PC", cost->pc.percent(), cost->pc.percent() > 100, "");
    if (!quest) return share;
    const ui::QuestFit fit = quest_fit_now();
    if (fit.verdict == ui::QuestFit::Verdict::Measuring) return share;
    add("Quest", fit.percent, fit.percent > 100 || fit.verdict == ui::QuestFit::Verdict::TooHeavy, ": " + fit.text);
    return share;
}

void tick_map_cost(Shell& s) {
    if (!s.session().is_open()) return;
    tick_meter(s);
    tick_busiest_spot(s);
}

}  // namespace echo::shell
