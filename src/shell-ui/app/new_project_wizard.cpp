// Making a map: the New map form (in the Maps window, and in the old layout's New Map window) and create(), the only
// code that makes one. A map starts from a blank, a starter, a game level's room, one of the user's templates, a game
// level, or a copy of one of the user's maps.
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/level_family.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/foundation/app_data.hpp>
#include <imgui_internal.h>
#include <lucide_icons.h>
#include <ui/backdrop_choice.hpp>
#include <ui/bake_job.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gamemode_presets.hpp>
#include <ui/gamemode_view.hpp>
#include <ui/gated_insert.hpp>
#include <ui/generated_content.hpp>
#include <ui/level_layers.hpp>
#include <ui/map_builder.hpp>
#include <ui/map_templates.hpp>
#include <ui/new_map_choices.hpp>
#include <ui/new_map_finish.hpp>
#include <ui/shell_layout.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/user_templates.hpp>

#include "commands.hpp"
#include "gamemode_page.hpp"
#include "kit_imgui.hpp"
#include "level_rules_shared.hpp"
#include "map_pictures.hpp"
#include "maps_window.hpp"
#include "new_layout.hpp"
#include "panels.hpp"
#include "play_panel.hpp"
#include "publish_meta.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "ui_mode.hpp"
#include "ready_lines.hpp"
#include "validation_panel.hpp"
#include "viewport_tools.hpp"

namespace echo::shell {
namespace {

namespace fs = std::filesystem;
namespace gp = model::gameplay;

struct ParentLevel {
    const char* level;
    const char* title;
};
constexpr std::array kParents{ParentLevel{"r14_glb_global_mp", "The usual one (arena, combat, lobby)"}, ParentLevel{"mpl_combat_war_room", "Combat: War room"}};
constexpr const char* kDefaultHostSuffix = "_custom";
constexpr const char* kFirstName = "my_map";

struct BlankCard {
    const char* from;
    const char* icon;
    const char* title;
    const char* hint;
};
constexpr std::array kBlanks{
    BlankCard{"blank:true_blank_social", ICON_LC_SQUARE_DASHED, "Blank",
              "Nothing in it but a floor and spawn points: no goals, no disc, no rules, no backdrop. You can delete the floor too. It runs as a lobby until you give it a game mode."},
    BlankCard{"blank:true_blank_arena", ICON_LC_GOAL, "Arena", "Two goals, a disc, spawns and launch tubes, floating above an open floor."},
    BlankCard{"blank:true_blank_combat", ICON_LC_CROSSHAIR, "Combat", "Spawns and an open floor."},
    BlankCard{"blank:true_blank_capture_point", ICON_LC_FLAG, "Capture point", "Spawns, and a point in the middle to hold."},
    BlankCard{"blank:true_blank_payload", ICON_LC_ROUTE, "Push the cart", "Spawns, a track and the cart."},
};

// The dim line under the map name, read again only when the name or the level list changes.
struct NameNote {
    std::string for_name;
    std::size_t levels{};
    std::string text;
};

// One picture in the popup that picks a backdrop, a game level or a map.
struct Tile {
    std::string key;
    std::string title;
    std::string below;
    std::string tip;
    fs::path    picture;
    const char* icon{};
    bool        enabled{true};
    bool        chosen{};
    std::optional<float> prepared{};   // as in PictureCard
};

struct NewMapForm {
    bool                                       open{};          // the old layout's window
    int                                        drawn_frame{-2};
    std::optional<ui::GeneratedState>          generated;       // when the templates were read
    std::vector<ui::MapTemplate>               templates;
    std::vector<std::string>                   unreadable;
    std::vector<ui::UserTemplate>              mine;            // newest first
    std::string                                from;            // what create_new_map takes, or "own:<file>" for a copy of the user's map
    std::string                                filled_in_for;   // the `from` that mode, parent and name were filled in for
    std::string                                name;
    std::string                                suggested;       // the name filled in: any other was typed
    std::string                                named_for;       // the `from` it was filled in for
    std::optional<ui::BackdropChoice>          backdrop;        // unset: a blank or starter has none, a copy keeps its own
    std::vector<ui::BackdropChoice>            backdrops;       // what the open popup offers
    std::vector<Tile>                          tiles;           // the same as pictures
    int                                        mode{};          // index into gp::presets()
    int                                        intent{};        // 0: Decide later; else 1 + index into mode_intents()
    int                                        parent{};
    AfterNewMap                                after{};
    std::optional<std::vector<ui::HostChoice>> hosts;           // read once, from Shell::levels
    int                                        host{-1};        // index into hosts; -1: its own level
    int                                        replaces{};      // index into the host's sub-levels
    bool                                       replace_in_place{};   // off: the map loads inside a custom copy of the host
    std::string                                copy_checked_host;    // the host copy_refused was read for
    std::optional<std::string>                 copy_refused;         // why a custom copy of that host cannot work
    bool                                       copy_pending{};       // copy_refused says a loader lift is still running
    double                                     copy_checked_at{};    // ImGui time of the last read
    std::string                                host_suffix{kDefaultHostSuffix};
    bool                                       submode_stock_name{};   // named as the template's stock level
    bool                                       create_now{};           // a card was double-clicked
    std::string                                error;
    std::optional<ImRect>                      create_button;   // as last drawn, for the click selftest
    std::optional<ImRect>                      starter_card;    // the last ready-made start
    std::optional<ImRect>                      intro_text;
    NameNote                                   name_note;
};

NewMapForm& form() {
    static NewMapForm state;
    return state;
}

std::string_view kind_of(std::string_view from) { return from.substr(0, from.find(':')); }
std::string_view key_of(std::string_view from) { return from.find(':') == std::string_view::npos ? std::string_view() : from.substr(from.find(':') + 1); }

const ui::MapTemplate* template_of(const NewMapForm& w, std::string_view key) {
    const auto found = std::ranges::find_if(w.templates, [&](const ui::MapTemplate& t) { return t.key == key; });
    return found != w.templates.end() ? &*found : nullptr;
}

bool needs_templates(std::string_view from) {
    const std::string_view kind = kind_of(from);
    return kind == "blank" || kind == "starter" || kind == "room";
}

const ui::MapTemplate* chosen_template(const NewMapForm& w) { return needs_templates(w.from) ? template_of(w, key_of(w.from)) : nullptr; }

const ui::UserTemplate* chosen_mine(const NewMapForm& w) {
    if (kind_of(w.from) != "mine") return nullptr;
    const auto found = std::ranges::find_if(w.mine, [&](const ui::UserTemplate& t) { return t.name == key_of(w.from); });
    return found != w.mine.end() ? &*found : nullptr;
}

const ui::StockLevelEntry* chosen_level(const Shell& s, const NewMapForm& w) {
    if (kind_of(w.from) != "level") return nullptr;
    const auto found = std::ranges::find_if(s.levels, [&](const ui::StockLevelEntry& l) { return l.stem == key_of(w.from); });
    return found != s.levels.end() ? &*found : nullptr;
}

fs::path chosen_own_map(const NewMapForm& w) { return kind_of(w.from) == "own" ? echo::path_from_utf8(std::string(key_of(w.from))) : fs::path(); }

// A level that ships under a hash has its name beside the stem.
const std::string& level_name(const ui::StockLevelEntry& level) { return level.name.empty() ? level.stem : level.name; }

void read_starts(NewMapForm& w) {
    w.templates.clear();
    w.unreadable.clear();
    w.mine = ui::user_templates();
    const fs::path dir = ui::available_templates_dir();   // empty until they are made from the user's game files
    if (dir.empty()) return;
    const auto keep = [&](std::vector<Result<ui::MapTemplate>> read) {
        for (Result<ui::MapTemplate>& t : read) {
            if (t.has_value()) w.templates.push_back(std::move(t.value()));
            else w.unreadable.push_back(t.diagnostics().front().message);
        }
    };
    keep(ui::read_templates(dir));
    keep(ui::read_starter_templates(dir));
}

int preset_index(std::string_view key) {
    const auto presets = gp::presets();
    const auto found = std::ranges::find_if(presets, [&](const auto& p) { return p.key == key; });
    return found != presets.end() ? static_cast<int>(found - presets.begin()) : 0;
}

int parent_index(std::string_view level) {
    const auto found = std::ranges::find_if(kParents, [&](const ParentLevel& p) { return level == p.level; });
    return found != kParents.end() ? static_cast<int>(found - kParents.begin()) : 0;
}

std::optional<std::string> parent_of_game_level(u64 level) {
    const Result<dist::LevelFamily> family = dist::level_family(level);
    if (!family.has_value() || family.value().parent_chain.empty()) return std::nullopt;
    return dist::stock_level_name(family.value().parent_chain.front());
}

bool is_stock(const Shell& s, std::string_view name) {
    return std::ranges::any_of(s.levels, [&](const ui::StockLevelEntry& level) { return level.stem == name || level.name == name; });
}

// The name the map will get when the typed one is not a map name, and the stock-level notice, before Create.
const NameNote& name_note(const Shell& s, NewMapForm& w) {
    NameNote& note = w.name_note;
    if (note.for_name == w.name && note.levels == s.levels.size()) return note;
    note.for_name = w.name;
    note.levels = s.levels.size();
    Status            unused;
    const std::string healed = ui::heal_new_map_name(note.for_name, unused);
    note.text.clear();
    if (healed != note.for_name) note.text = "It will be called " + healed + ": a map name uses lower-case letters, digits and _ only. ";
    if (is_stock(s, healed)) note.text += "This map will replace " + healed + " when you export or play it. Export asks first and offers Save as a copy.";
    return note;
}

// The combat sub-mode the template's objective kit runs, "" for none.
std::string_view submode_of(const ui::MapTemplate* t) {
    if (t == nullptr) return {};
    for (const ui::TemplateKit& kit : t->kits) {
        if (const std::string_view submode = ui::submode_of_kit(kit.key); !submode.empty()) return submode;
    }
    return {};
}

std::string own_name_for(const ui::MapTemplate& t) {
    const std::string_view submode = submode_of(&t);
    return "my_" + (submode.empty() ? t.mode : std::string(submode));
}

std::string name_from_level(const ui::StockLevelEntry& level) {
    const std::string& name = level_name(level);
    for (const LevelTemplate& known : level_templates()) {
        if (name == known.stem) return known.suggested_name;
    }
    return "my_" + name.substr(name.rfind('_') + 1);
}

// Once for each start: a map that waits for the templates keeps the name the page showed.
void suggest_name(NewMapForm& w, std::string name) {
    if (std::exchange(w.named_for, w.from) == w.from) return;
    if (w.name == w.suggested) w.name = name;
    w.suggested = std::move(name);
}

// Each start brings its name, mode and parent level; the user can change them after. A blank picked before the templates
// were made gets its own once they are.
void fill_in(const Shell& s, NewMapForm& w) {
    if (w.filled_in_for == w.from) return;
    w.submode_stock_name = false;
    if (const ui::MapTemplate* t = chosen_template(w)) {
        w.mode = preset_index(t->mode);
        w.parent = parent_index(t->parent);
        suggest_name(w, w.from == kBlanks.front().from ? std::string(kFirstName) : own_name_for(*t));
    } else if (const ui::StockLevelEntry* level = chosen_level(s, w)) {
        const std::string& name = level_name(*level);
        w.mode = preset_index(name.find("combat") != std::string::npos ? "combat" : name.find("arena") != std::string::npos ? "arena" : "social");
        w.parent = parent_index(parent_of_game_level(level->hash).value_or(""));
        suggest_name(w, name_from_level(*level));
    } else if (const ui::UserTemplate* mine = chosen_mine(w)) {
        suggest_name(w, mine->level_name.empty() ? kFirstName : mine->level_name);
    } else if (const fs::path source = chosen_own_map(w); !source.empty()) {
        suggest_name(w, echo::path_utf8(source.stem()) + "_copy");
    } else {
        suggest_name(w, kFirstName);
        return;
    }
    w.filled_in_for = w.from;
}

// Read when the form comes up and when the templates have been made, not every frame.
void refresh(const Shell& s, NewMapForm& w) {
    const int                frame = ImGui::GetFrameCount();
    const ui::GeneratedState state = ui::generated_content_status().state;
    const bool               came_up = std::exchange(w.drawn_frame, frame) < frame - 1;
    if (came_up || w.generated != state) {
        w.generated = state;
        read_starts(w);
    }
    fill_in(s, w);
}

void pick(const Shell& s, NewMapForm& w, std::string from) {
    w.from = std::move(from);
    w.error.clear();
    fill_in(s, w);
}

// The chosen host and the sub-level the map replaces; both empty when the map is its own level.
std::pair<std::string, std::string> chosen_host(const NewMapForm& w) {
    if (!w.hosts || w.host < 0 || w.host >= static_cast<int>(w.hosts->size())) return {};
    const ui::HostChoice& choice = (*w.hosts)[static_cast<std::size_t>(w.host)];
    if (w.replaces < 0 || w.replaces >= static_cast<int>(choice.sublevels.size())) return {choice.host, {}};
    return {choice.host, choice.sublevels[static_cast<std::size_t>(w.replaces)]};
}

// Whether a custom copy of `host` can work, read once per chosen host. The copy is the default only when it can;
// otherwise the default is replacing the sub-level in place, and the reason shows under the choice. A host's loader
// script is lifted and verified by the background service, so while that runs the answer is read again twice a second.
const std::optional<std::string>& copy_refusal(const Shell& s, NewMapForm& w, const std::string& host) {
    const bool recheck = w.copy_pending && ImGui::GetTime() - w.copy_checked_at > 0.5;
    if (w.copy_checked_host != host || recheck) {
        const ui::LoaderLift background = [](u64 asset) -> std::optional<script::StockLift> {
            ui::request_stock_lift(asset);
            const ui::StockLifts lifts = ui::stock_lift_results();
            const auto it = lifts.find(asset);
            if (it == lifts.end()) return std::nullopt;
            return *it->second;
        };
        const std::optional<Diagnostic> refused = ui::host_copy_script_refusal(s.settings.corpus, host, background);
        const bool pending = refused && refused->code == "UI.EXPORT.HOST_COPY_CHECKING";
        if (w.copy_checked_host != host || !pending) w.replace_in_place = refused.has_value();
        w.copy_checked_host = host;
        w.copy_pending = pending;
        w.copy_checked_at = ImGui::GetTime();
        w.copy_refused = refused ? std::optional<std::string>(refused->message) : std::nullopt;
    }
    return w.copy_refused;
}

// A hosted map sits where the sub-level it replaces sits: under that sub-level's parent.
std::string parent_for(const NewMapForm& w, std::string_view replaces) {
    if (!replaces.empty()) {
        if (const std::optional<std::string> name = parent_of_game_level(static_cast<u64>(rad_hash(replaces)))) return *name;
    }
    return kParents[static_cast<std::size_t>(w.parent)].level;
}

// Why a template cannot be picked, "" when it can.
std::string template_refusal(const Shell& s, const ui::MapTemplate& t) {
    if (!t.lighting_refused.empty()) return t.lighting_refused;
    if (!is_stock(s, t.source)) return "Needs " + t.source + ", which is not in the game data folder.";
    return {};
}

// The rooms and ready-made starts are made from the game's files after the first copy. Until then their recipes name them,
// and they can be picked: Create map waits for them.
struct StartState {
    std::string          refused;      // why it can't be picked, "" when it can
    std::optional<float> prepared{};   // as in PictureCard
};
StartState start_state(const Shell& s, const NewMapForm& w, std::string_view key) {
    if (const ui::MapTemplate* t = template_of(w, key)) return {template_refusal(s, *t)};
    const ui::GeneratedContentStatus status = ui::generated_content_status();
    if (status.state == ui::GeneratedState::Failed) return {status.message};
    if (status.state == ui::GeneratedState::Ready) return {"It can't be read from the prepared files."};
    return {{}, status.share};
}

constexpr std::string_view kStillPrepared = "The editor is still making this from your game's files, once. You can pick it now: Create map waits until it is done.";

void dim_wrapped(const ui::UserText& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, tok::text_dim);
    kit::TextWrapped(text);
    ImGui::PopStyleColor();
}

// A wrapped tooltip on the last item, shown when it is disabled too.
void hover_tip(std::string_view text) {
    if (text.empty() || !ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled)) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(px(420));
    kit::TextUnformatted(kit::gated_text(text.data(), text.data() + text.size()));
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// Before the map's history starts, so the backdrop belongs to the new map and is not an edit of it.
void give_chosen_backdrop(Shell& s, const ui::BackdropChoice& backdrop, Status& status) {
    if (const Status given = ui::apply_backdrop_choice(s.controller, backdrop); !given.ok() && !given.diagnostics().empty())
        status.add({Severity::Warning, "UI.NEW.BACKDROP", "The backdrop stayed as it was: " + given.diagnostics().front().message, {}, {}});
}

Status refusal(const char* code, std::string why) { return Status({{Severity::Blocking, code, std::move(why), {}, {}}}); }
Status cancelled() { return Status({{Severity::Info, "UI.NEW.CANCELLED", "The new map was not created.", {}, {}}}); }

// Turns the picked How to play into a ready mode, or says why it can't.
void give_chosen_mode(Shell& s, int intent_row) {
    const ui::gamemode::Intents* intents = ui::gamemode::mode_intents();
    const ui::gamemode::Presets* modes = ui::gamemode::mode_presets();
    if (intent_row <= 0 || intents == nullptr || modes == nullptr || static_cast<std::size_t>(intent_row) > intents->rows.size()) return;
    const ui::gamemode::Intent& intent = intents->rows[static_cast<std::size_t>(intent_row - 1)];
    const Result<const ui::gamemode::Preset*> offered =
        ui::gamemode::intent_preset(*intents, *modes, intent.key, ui::gamemode::request_family(s.controller));
    if (!offered.has_value()) {
        log(s, LogLevel::Info, offered.diagnostics().front().message + ". Pick the mode in Map settings > Game mode.");
        return;
    }
    choose_ready_mode(s, offered.value()->key);
    log(s, LogLevel::Info, "Mode: " + offered.value()->title + " (" + intent.title + "). Its points and time are in Map settings > Game mode.");
}

Status create(Shell& s, NewMapForm& w) {
    refresh(s, w);
    const std::string_view mode = gp::presets()[static_cast<std::size_t>(w.mode)].key;
    const auto [host, replaces] = chosen_host(w);
    const std::string parent = parent_for(w, replaces);
    Status            status, healed;
    const std::string name = ui::heal_new_map_name(w.name, healed);
    if (!healed.ok()) return healed;
    w.name = name;
    if (!host.empty() && !w.replace_in_place) {
        if (const std::optional<std::string>& refused = copy_refusal(s, w, host)) {
            status.add({Severity::Blocking, w.copy_pending ? "UI.EXPORT.HOST_COPY_CHECKING" : "UI.EXPORT.HOST_COPY_STOCK_REF", *refused, host, {}});
            return status;
        }
    }
    if (!host.empty() && !w.replace_in_place && w.host_suffix.empty()) {
        w.host_suffix = kDefaultHostSuffix;
        healed.add({Severity::Info, "UI.NEW.HOST_SUFFIX",
                    "The copy of " + host + " had no suffix, so it is called " + ui::host_copy_name(host, kDefaultHostSuffix) + ".", host, {}});
    }
    const Status named = ui::new_map_name_notice(name, is_stock(s, name));
    if (!named.ok()) return named;
    const auto add_notices = [&](const Status& notices) {
        for (const Diagnostic& d : notices.diagnostics()) {
            log(s, LogLevel::Info, d.message);
            status.add(d);
        }
    };

    if (const ui::UserTemplate* mine = chosen_mine(w)) {
        if (!resolve_unsaved(s)) return cancelled();
        const Result<fs::path> copy = ui::new_from_template(*mine, name);
        if (!copy.has_value()) return Status(std::vector<Diagnostic>(copy.diagnostics().begin(), copy.diagnostics().end()));
        status = s.controller.open_project(copy.value());
        if (!status.ok() || !s.session().is_open()) return status;
        if (w.backdrop) give_chosen_backdrop(s, *w.backdrop, status);
        if (const Status begun = ui::begin_map_from_template(s.controller, name); !begun.ok()) return begun;
        log(s, LogLevel::Info, "New map " + name + " from your template " + mine->name + ", saved at " + echo::path_utf8(copy.value()) + ".");
        add_notices(healed);
        add_notices(named);
        return status;
    }

    const ui::MapTemplate* t = chosen_template(w);
    if (t != nullptr) {
        if (s.settings.corpus.empty()) return refusal("UI.NEW.NO_CORPUS", ui_text("console.no_corpus"));
        if (std::string refused = template_refusal(s, *t); !refused.empty()) return refusal("UI.NEW.TEMPLATE_REFUSED", t->title + ": " + refused);
        if (!resolve_unsaved(s)) return cancelled();
        status = ui::create_from_template(s.controller, s.settings.corpus, *t, name, parent);
        if (status.ok() && s.session().is_open()) {
            add_notices(healed);
            add_notices(named);
        }
    } else if (const ui::StockLevelEntry* level = chosen_level(s, w)) {
        // project_menu's entry point accepts a stock name and shows the same Info itself.
        status = new_from_template(s, level->stem, name);
        if (status.ok() && s.session().is_open()) add_notices(healed);
    } else if (needs_templates(w.from) && ui::generated_content_status().state == ui::GeneratedState::Working) {
        return refusal("UI.NEW.TEMPLATE_REFUSED", "The editor is still making that start from your game's files. Try again in a few minutes.");
    } else {
        return s.levels.empty() ? refusal("UI.NEW.NO_CORPUS", ui_text("console.no_corpus"))
                                : refusal("UI.NEW.TEMPLATE_REFUSED", "That starting point isn't there any more. Pick another one.");
    }
    const bool made = status.ok() && s.session().is_open()
                      && std::ranges::none_of(status.diagnostics(), [](const Diagnostic& d) { return d.code == "UI.NEW.CANCELLED"; });
    if (!made) return status;

    if (w.backdrop) {
        give_chosen_backdrop(s, *w.backdrop, status);
    } else if (t != nullptr) {
        if (Status none = s.controller.set_backdrop_none(true); !none.ok()) return none;
    }
    s.session().set_rules_preset(std::string(mode));
    s.session().set_parent_level(parent);
    const std::string suffix = host.empty() || w.replace_in_place ? std::string() : w.host_suffix;
    s.session().set_host(host, replaces, suffix);
    if (t != nullptr)
        if (const Status limited = ui::limit_clock_round(s.controller); !limited.ok()) return limited;
    // A game level's copy is finished too: Undo must not reach back into how it was made.
    if (t != nullptr) {
        const Status finished = ui::finish_new_map(s.controller, *t);
        if (!finished.ok()) return finished;
        add_notices(finished);
    } else {
        s.controller.start_history_here();
    }
    if (!suffix.empty()) {
        log(s, LogLevel::Info, name + " loads inside " + ui::host_copy_name(host, suffix) + ", a custom copy of " + host + " that loads it in place of "
                                   + replaces + "; Play starts the copy, and stock " + host + " stays as it is.");
    } else if (!host.empty()) {
        log(s, LogLevel::Info, name + " loads inside " + host + " in place of " + replaces + "; Play starts " + host + ".");
    }
    log(s, LogLevel::Info, "New map " + name + " (" + std::string(gp::presets()[static_cast<std::size_t>(w.mode)].label)
                               + "). Save it to keep it; Export writes it for the game.");
    give_chosen_mode(s, w.intent);
    return status;
}

constexpr int kCopyNameTries = 99;

// Where a copy of a map in `folder` goes: a folder of its own beside the original's.
fs::path copy_target(const fs::path& folder, const std::string& name) { return ui::own_folder_file(folder / echo::path_from_utf8(name + ".emk2")); }

// `name`, or name_2, name_3 ... (shortened to stay a map name), whichever is free beside the map in `folder`.
std::optional<std::string> free_copy_name(const fs::path& folder, const std::string& name) {
    std::string candidate = name;
    for (int n = 2;; ++n) {
        std::error_code ec;
        if (!fs::exists(folder / (candidate + ".emk2"), ec) && !ec && echo::path_utf8(copy_target(folder, candidate).stem()) == candidate) return candidate;
        if (n > kCopyNameTries + 1) return std::nullopt;
        const std::string suffix = "_" + std::to_string(n);
        candidate = name.substr(0, std::min(name.size(), kfclvl::kMaxMapNameLength - suffix.size())) + suffix;
    }
}

void remember_copy(Shell& s, const fs::path& file) {
    std::vector<fs::path>& recent = s.settings.recent;
    std::erase(recent, file);
    recent.insert(recent.begin(), file);
    if (recent.size() > 8) recent.resize(8);   // project_menu.cpp's kRecentLimit
    save_settings(s);
}

// ---- The form

// Where fields.cpp puts a field's box, for a row that holds a picture instead.
float row_label(const char* text) {
    const float  room = ImGui::GetContentRegionAvail().x;
    const float  label_w = std::min(std::clamp(room * 0.36f, px(102), px(180)), room * 0.42f);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddText(ImVec2(at.x, at.y + (px(kit::size::field_h) - ImGui::GetFontSize()) * 0.5f), ImGui::GetColorU32(tok::text_2),
                                        text);
    ImGui::Dummy(ImVec2(label_w, px(kit::size::field_h)));
    ImGui::SameLine(0.f, px(8));
    return room - label_w - px(8);
}

// A field that shows a picture and its name; a click opens the pictures to pick from.
bool picture_field(const char* label, const fs::path& picture, const char* icon, const std::string& title) {
    const float  width = row_label(label);
    const ImVec2 at = ImGui::GetCursorScreenPos(), size(width, px(54));
    ImGui::PushID(label);
    const bool clicked = ImGui::InvisibleButton("##picture", size);
    ImGui::PopID();
    ImDrawList*  draw = ImGui::GetWindowDrawList();
    const ImVec2 end(at.x + size.x, at.y + size.y);
    const bool   hovered = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    draw->AddRectFilled(at, end, ImGui::GetColorU32(hovered ? ImGuiCol_FrameBgHovered : ImGuiCol_FrameBg), px(4));
    draw->AddRect(at, end, hovered ? tok::text_faint : tok::border_field, px(4));
    draw_map_picture(draw, picture, icon, ImVec2(at.x + px(3), at.y + px(3)), ImVec2(px(86), size.y - px(6)));
    draw_card_line(ImVec2(at.x + px(98), at.y + (size.y - ImGui::GetTextLineHeight()) * 0.5f), end.x - px(26), tok::text, title);
    draw->AddText(ImGui::GetFont(), px(12), ImVec2(end.x - px(20), (at.y + end.y - px(12)) * 0.5f), tok::text_dim, ICON_LC_CHEVRON_DOWN);
    return clicked;
}

struct Picked {
    std::optional<std::size_t> tile;
    bool                       file{};   // the button under the pictures
};

Picked draw_picture_popup(const char* id, const std::vector<Tile>& tiles, bool file_button) {
    Picked              picked;
    const ImGuiViewport* screen = ImGui::GetMainViewport();
    ImGui::SetNextWindowSize(ImVec2(std::min(px(660), screen->WorkSize.x - px(40)), std::min(px(470), screen->WorkSize.y - px(40))));
    if (!ImGui::BeginPopup(id)) return picked;
    const float under = file_button ? ImGui::GetFrameHeightWithSpacing() + px(10) : 0.f;
    ImGui::BeginChild("##pictures", ImVec2(0, -under));
    kit::ReserveScrollbar();
    PictureGrid grid = begin_picture_grid(px(140));
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        const Tile& tile = tiles[i];
        ImGui::PushID(static_cast<int>(i));
        if (draw_picture_card(grid, {.picture = tile.picture, .icon = tile.icon, .title = tile.title, .below = tile.below, .chosen = tile.chosen,
                                     .enabled = tile.enabled, .prepared = tile.prepared}) && tile.enabled) picked.tile = i;
        hover_tip(tile.tip);
        ImGui::PopID();
    }
    end_picture_grid();
    ImGui::EndChild();
    if (file_button) picked.file = kit::Button(ICON_LC_FOLDER_OPEN "  A map file...", kit::Kind::Secondary, kit::Size::Md, "maps_window.open_file");
    if (picked.tile || picked.file) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return picked;
}

// The game's levels, then the rooms that are cut from one.
std::vector<Tile> level_tiles(const Shell& s, const NewMapForm& w) {
    std::vector<Tile> tiles;
    for (const GameLevelCard& level : game_level_cards(s))
        tiles.push_back({"level:" + level.stem, level.title, level.below, level.tip, level_picture_path(level.name), level.icon, level.can_open});
    for (const ui::TemplateRecipe& room : ui::template_recipes()) {
        if (room.core_shell) continue;
        const std::string key(room.key);
        const auto [refused, prepared] = start_state(s, w, key);
        tiles.push_back({.key = "room:" + key, .title = level_display_name(room.source), .below = "Only the room",
                         .tip = !refused.empty() ? refused : prepared ? std::string(kStillPrepared) : "The walls of the level, with only what the mode needs inside: " + std::string(room.title) + ".",
                         .picture = start_picture_path(key), .icon = ICON_LC_BOX, .enabled = refused.empty(), .prepared = prepared});
    }
    return tiles;
}

std::vector<Tile> own_map_tiles(const Shell& s) {
    std::vector<Tile> tiles;
    for (const OwnMap& map : own_maps(s))
        tiles.push_back({"own:" + echo::path_utf8(map.file), map.name, map.saved, echo::path_utf8(map.file), map.file, ICON_LC_MAP, map.present});
    return tiles;
}

// None and its own first, then the game's levels under the names their cards have.
std::vector<ui::BackdropChoice> named_backdrops(const Shell& s, const std::string& source, const std::string& own_title) {
    using Kind = ui::BackdropChoice::Kind;
    std::vector<ui::BackdropChoice> choices = ui::backdrop_choices(s.controller, s.settings.corpus, source);
    for (ui::BackdropChoice& c : choices) {
        if (c.kind == Kind::Own) c.title = own_title;
        else if (c.kind == Kind::Level && level_display_name(c.level) != c.level) c.title = level_display_name(c.level);
    }
    const auto levels = std::ranges::stable_partition(choices, [](const ui::BackdropChoice& c) { return c.kind != Kind::Level; });
    std::ranges::sort(levels, {}, &ui::BackdropChoice::title);
    return choices;
}

std::vector<Tile> backdrop_tiles(const std::vector<ui::BackdropChoice>& choices, const std::string& source, ui::BackdropChoice::Kind kind, const std::string& chosen_level) {
    std::vector<Tile> tiles;
    for (const ui::BackdropChoice& c : choices) {
        const bool        none = c.kind == ui::BackdropChoice::Kind::None;
        const std::string level = c.kind == ui::BackdropChoice::Kind::Own ? source : c.level;
        tiles.push_back({.title = c.title, .below = std::string(level_kind(level)), .tip = c.note, .picture = level.empty() ? fs::path() : level_picture_path(level),
                         .icon = none ? ICON_LC_BAN : ICON_LC_IMAGE, .chosen = c.kind == kind && (c.kind != ui::BackdropChoice::Kind::Level || c.level == chosen_level)});
    }
    return tiles;
}

// The game level whose scenery the start would keep as its own; "" for the user's template.
std::string backdrop_source(const Shell& s, const NewMapForm& w) {
    if (const ui::MapTemplate* t = chosen_template(w)) return t->source;
    if (const ui::StockLevelEntry* level = chosen_level(s, w)) return level_name(*level);
    return {};
}

void draw_backdrop_row(Shell& s, NewMapForm& w) {
    using Kind = ui::BackdropChoice::Kind;
    const std::string source = backdrop_source(s, w);
    const Kind        fallback = chosen_level(s, w) != nullptr || chosen_mine(w) != nullptr ? Kind::Own : Kind::None;
    const Kind        kind = w.backdrop ? w.backdrop->kind : fallback;
    const std::string own_title = source.empty() ? std::string("As in the template") : "Its own (" + level_display_name(source) + ")";
    const std::string title = kind == Kind::None ? "No backdrop" : kind == Kind::Own ? own_title : w.backdrop->title;
    const std::string level = kind == Kind::None ? std::string() : kind == Kind::Own ? source : w.backdrop->level;
    if (picture_field("Backdrop", level.empty() ? fs::path() : level_picture_path(level), kind == Kind::None ? ICON_LC_BAN : ICON_LC_IMAGE, title)) {
        w.backdrops = named_backdrops(s, source, own_title);
        w.tiles = backdrop_tiles(w.backdrops, source, kind, level);
        ImGui::OpenPopup("##backdrops");
    }
    item_tooltip("maps_window.backdrop");
    if (const Picked picked = draw_picture_popup("##backdrops", w.tiles, false); picked.tile) w.backdrop = w.backdrops[*picked.tile];
}

void ask_own_map_file(const Shell& s, NewMapForm& w) {
    if (const fs::path file = project_prompts().choose_file(false, {}); !file.empty()) pick(s, w, "own:" + echo::path_utf8(file));
}

// The two cards that copy something open their pictures at once.
void draw_copy_pickers(const Shell& s, NewMapForm& w, bool level_card, bool own_card) {
    const std::string_view kind = kind_of(w.from);
    bool                   levels = level_card, owns = own_card;
    if (kind == "level" || kind == "room") {
        const ui::StockLevelEntry* level = chosen_level(s, w);
        const auto                 rooms = ui::template_recipes();   // names a room before it is made
        const auto                 room = std::ranges::find_if(rooms, [&](const ui::TemplateRecipe& r) { return kind == "room" && r.key == key_of(w.from); });
        const std::string          title = level != nullptr ? level_display_name(level_name(*level))
                                           : room != rooms.end() ? level_display_name(room->source) + ", only the room" : std::string("Pick one");
        const fs::path picture = level != nullptr ? level_picture_path(level_name(*level)) : room != rooms.end() ? start_picture_path(room->key) : fs::path();
        levels |= picture_field("Level to copy", picture, ICON_LC_MAP, title);
        item_tooltip("newmap.copy");
    } else if (kind == "own") {
        const fs::path source = chosen_own_map(w);
        owns |= picture_field("Map to copy", source, ICON_LC_MAP, echo::path_utf8(source.stem()));
        item_tooltip("newmap.copy_map");
    }
    if (levels) {
        w.tiles = level_tiles(s, w);
        ImGui::OpenPopup("##levels");
    }
    if (owns) {
        w.tiles = own_map_tiles(s);
        ImGui::OpenPopup("##own_maps");
    }
    if (const Picked picked = draw_picture_popup("##levels", w.tiles, false); picked.tile) pick(s, w, w.tiles[*picked.tile].key);
    const Picked own = draw_picture_popup("##own_maps", w.tiles, true);
    if (own.tile) pick(s, w, w.tiles[*own.tile].key);
    if (own.file) ask_own_map_file(s, w);
}

// The cards to start from. The hint of the picked one is returned, for the line under them.
std::string draw_start_cards(Shell& s, NewMapForm& w) {
    std::string hint;
    const auto  card = [&](PictureGrid& grid, const std::string& from, PictureCard look, const std::string& about, const std::string& refused) {
        look.chosen = w.from == from;
        look.enabled = refused.empty();
        if (look.chosen) hint = about;
        ImGui::PushID(from.c_str());
        if (draw_picture_card(grid, look) && look.enabled) {
            pick(s, w, from);
            hint = about;
        }
        if (kind_of(from) == "starter") w.starter_card = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        if (look.enabled && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) w.create_now = true;
        hover_tip(!refused.empty() ? refused : look.prepared ? about + "\n" + std::string(kStillPrepared) : about);
        ImGui::PopID();
    };
    const float card_w = px(104);

    kit::SubHeading("From scratch");
    PictureGrid blanks = begin_picture_grid(card_w, false);
    for (const BlankCard& blank : kBlanks) {
        const ui::MapTemplate* t = template_of(w, key_of(blank.from));
        card(blanks, blank.from, {.picture = start_picture_path(key_of(blank.from)), .icon = blank.icon, .title = blank.title}, blank.hint,
             t != nullptr ? template_refusal(s, *t) : std::string());
    }
    end_picture_grid();

    kit::SubHeading("Start from something");
    PictureGrid more = begin_picture_grid(card_w, false);
    for (const ui::TemplateRecipe& starter : ui::starter_recipes()) {
        const std::string key(starter.key);
        const auto [refused, prepared] = start_state(s, w, key);
        card(more, "starter:" + key, {.picture = start_picture_path(key), .icon = ICON_LC_LAYOUT_TEMPLATE, .title = std::string(starter.title), .prepared = prepared},
             std::string(starter.description), refused);
    }
    for (const ui::UserTemplate& t : w.mine) {
        card(more, "mine:" + t.name, {.picture = t.folder / echo::path_from_utf8(t.name + ".emk2"), .icon = ICON_LC_BOOKMARK, .title = t.name},
             t.level_name.empty() ? std::string("One of your maps, kept as a template.") : "Your map " + t.level_name + ", kept as a template.", {});
    }
    const std::string_view kind = kind_of(w.from);
    ImGui::PushID("copy");
    const bool level_card = draw_picture_card(more, {.icon = ICON_LC_COPY, .title = "A game level", .chosen = kind == "level" || kind == "room", .enabled = !s.levels.empty()})
                            && !s.levels.empty();
    item_tooltip("newmap.copy");
    ImGui::PopID();
    ImGui::PushID("copy_own");
    const bool own_card = draw_picture_card(more, {.icon = ICON_LC_COPY, .title = "One of my maps", .chosen = kind == "own"});
    item_tooltip("newmap.copy_map");
    ImGui::PopID();
    end_picture_grid();
    if (w.mine.empty()) kit::TextDisabled("Your own templates show here too: File > Save as a template.");
    for (const std::string& why : w.unreadable) kit::TextColored(to_vec4(tok::warn), kit::format("%s", why.c_str()));

    if (kind == "level") hint = "The whole level under your map's name. The game's own level stays as it is.";
    if (kind == "room") hint = "The level's walls, with only what the mode needs inside.";
    if (kind == "own") hint = "The copy is saved beside the original and opens. The original stays as it is.";
    if (!hint.empty()) kit::TextWrapped(ui::shown_text(hint));
    ImGui::Spacing();
    draw_copy_pickers(s, w, level_card, own_card);
    return hint;
}

void draw_after_row(NewMapForm& w) {
    kit::TextDisabled("Go on with, as soon as the map is open:");
    const auto choice = [&](const ui::UserText& label, AfterNewMap after, const char* tip) {
        kit::SameLineIfFits(kit::ButtonWidth(label.c_str(), kit::Kind::Secondary, kit::Size::Sm));
        const bool on = w.after == after;
        if (kit::Button(label, on ? kit::Kind::Primary : kit::Kind::Secondary, kit::Size::Sm, ui::shown_text(tip))) w.after = on ? AfterNewMap::Nothing : after;
    };
    ImGui::Dummy(ImVec2(0, px(kit::size::button_sm_h)));
    choice(ICON_LC_IMPORT "  Import a model", AfterNewMap::Import, "home.import");
    choice(ICON_LC_TROPHY "  Make a game mode", AfterNewMap::GamePage, "home.game_mode");
    choice(ICON_LC_BOXES "  Place kits", AfterNewMap::Kits, "home.kits");
}

void draw_how_to_play(NewMapForm& w) {
    const ui::gamemode::Intents* intents = ui::gamemode::mode_intents();
    if (intents == nullptr) return;
    std::vector<ui::UserText> titles{"Decide later"};
    for (const ui::gamemode::Intent& intent : intents->rows) titles.push_back(ui::shown_text(intent.title));
    choice_field(kit::label("How to play"), titles, w.intent, w.intent);
    if (w.intent > 0) dim_wrapped(ui::shown_text(intents->rows[static_cast<std::size_t>(w.intent - 1)].sentence));
}

void draw_host_options(const Shell& s, NewMapForm& w, const std::string& host, const std::string& replaces) {
    std::vector<ui::UserText> parts;
    for (const std::string& sublevel : (*w.hosts)[static_cast<std::size_t>(w.host)].sublevels) parts.push_back(ui::shown_text(level_display_name(sublevel)));
    choice_field(kit::label("Replaces"), parts, w.replaces, w.replaces);
    item_tooltip("newmap.replaces");
    dim_wrapped(ui::shown_text("Parent level: " + level_display_name(parent_for(w, replaces)) + ", as " + level_display_name(replaces) + " has."));

    const std::optional<std::string>& copy_refused = copy_refusal(s, w, host);
    kit::BeginDisabled(copy_refused.has_value(), "why.project.no_copy");
    if (kit::RadioButton("Load it inside a custom copy of the host", !w.replace_in_place)) w.replace_in_place = false;
    kit::EndDisabled();
    hover_tip("Stock " + host + " stays as it is. " + ui_text("newmap.host_copy"));
    if (copy_refused) {
        ImGui::PushStyleColor(ImGuiCol_Text, tok::warn);
        kit::TextWrapped(ui::shown_text(*copy_refused));
        ImGui::PopStyleColor();
    }
    if (kit::RadioButton(ui::shown_text("Replace " + level_display_name(replaces) + " in place"), w.replace_in_place)) w.replace_in_place = true;
    hover_tip("Every load of " + host + " gets the map. " + ui_text("newmap.replace_in_place"));
    if (w.replace_in_place) return;
    text_field(kit::label("Copy suffix"), w.host_suffix);
    hover_tip("Play starts " + ui::host_copy_name(host, w.host_suffix) + ", which loads this map; " + host + "'s other sub-levels ship as copies named <name>"
              + w.host_suffix + ".");
}

void draw_more_options(const Shell& s, NewMapForm& w) {
    if (!w.hosts) w.hosts = ui::stock_hosts(s.levels);
    const auto [host, replaces] = chosen_host(w);
    const ui::MapTemplate* t = chosen_template(w);
    const std::string_view submode = submode_of(t);
    const std::size_t      count = ui::more_options_count(!host.empty(), !host.empty() && !w.replace_in_place, !submode.empty());
    if (!kit::CollapsingHeader(ui::shown_text("More options (" + std::to_string(count) + ")###more_options"))) return;

    std::vector<ui::UserText> modes, parents, hosts{"Its own level"};
    for (const auto& preset : gp::presets()) modes.push_back(ui::shown_text(preset.label));
    for (const ParentLevel& parent : kParents) parents.push_back(ui::shown_text(parent.title));
    for (const ui::HostChoice& h : *w.hosts) hosts.push_back(ui::shown_text(level_display_name(h.host)));
    choice_field(kit::label("Game mode"), modes, w.mode, w.mode);
    hover_tip("The rules the map runs. What you start from sets it; change it here.");
    choice_field(kit::label("Parent level"), parents, w.parent, w.parent);
    item_tooltip("newmap.parent");
    int host_row = w.host + 1;
    if (choice_field(kit::label("Load inside"), hosts, host_row, host_row)) {
        w.host = host_row - 1;
        w.replaces = 0;
    }
    item_tooltip("newmap.host");
    if (!host.empty() && w.host >= 0) draw_host_options(s, w, host, replaces);
    if (submode.empty()) return;

    // The game alone runs a sub-mode only on its own levels of that sub-mode: the template's no-loader name.
    const std::string& stock_name = ui::no_loader_name(*t);
    std::string        mode_words(submode);
    std::ranges::replace(mode_words, '_', ' ');
    const std::string stock_label = "Name it " + stock_name + " for players without the map loader";
    if (kit::Checkbox(kit::label(stock_label.c_str()), &w.submode_stock_name)) w.name = w.submode_stock_name ? stock_name : own_name_for(*t);
    hover_tip("The map loader runs this map as " + mode_words + " under any name; without it the game runs " + mode_words
              + " only on its own level names, such as " + stock_name + ". This name replaces that level.");
}

// Why Create can't be pressed, or "".
std::string create_refusal(const Shell& s, const NewMapForm& w) {
    if (const ui::MapTemplate* t = chosen_template(w)) return template_refusal(s, *t);
    if (kind_of(w.from) == "level" && chosen_level(s, w) == nullptr) return "Pick the level to copy.";
    return {};
}

}  // namespace

// Opens the map, renames it and saves it in a folder of its own; the original's file is never written.
Status copy_own_map(Shell& s, const fs::path& source, std::string_view name) {
    if (source.empty()) return refusal("UI.NEW.COPY_SOURCE", "Choose the map to copy.");
    Status            status;
    const std::string typed = ui::heal_new_map_name(name, status);
    if (!status.ok()) return status;
    const std::optional<std::string> free_name = free_copy_name(source.parent_path(), typed);
    if (!free_name) {
        return refusal("UI.NEW.COPY_EXISTS", typed + ".emk2 and " + std::to_string(kCopyNameTries) + " numbered names after it are already beside that map; "
                                                     "give the copy another name.");
    }
    if (*free_name != typed)
        status.add({Severity::Info, "UI.NEW.COPY_EXISTS", typed + ".emk2 is already beside that map, so the copy is called " + *free_name + ".", *free_name, {}});
    const fs::path target = copy_target(source.parent_path(), *free_name);
    // The path alone can't tell: `source` may be the map that is open now, kept by a Cancel to its unsaved changes.
    const u64 opened_before = s.controller.document_generation();
    open_project(s, source);
    if (!s.session().is_open() || s.controller.document_generation() == opened_before || s.session().project_path() != source)
        return refusal("UI.NEW.COPY_OPEN", echo::path_utf8(source.stem()) + " was not opened, so nothing was copied.");
    const std::size_t steps = s.session().history_group_count();
    if (Status renamed = ui::gamemode::rename_map(s.controller, *free_name); !renamed.ok()) return renamed;
    const Status saved = s.controller.save_project(target);
    if (!saved.ok()) {
        if (s.session().history_group_count() != steps) s.controller.undo();
        return saved;
    }
    remember_copy(s, target);
    for (const Diagnostic& d : status.diagnostics()) log(s, LogLevel::Info, d.message);
    log(s, LogLevel::Info, "Copied " + echo::path_utf8(source.filename()) + " to " + echo::path_utf8(target) + "; the original is unchanged.");
    return status;
}

// The form's Create without the form: filled in as a click on that card would.
Status create_new_map(Shell& s, std::string_view from, std::string_view name, const ui::BackdropChoice* backdrop) {
    const auto refuse = [](std::string why) { return refusal("UI.NEW.TEMPLATE_REFUSED", std::move(why)); };
    NewMapForm w;
    refresh(s, w);
    pick(s, w, std::string(from));
    const std::string      key(key_of(from));
    const std::string_view kind = kind_of(from);
    const ui::MapTemplate* t = chosen_template(w);
    if (kind == "blank" && t != nullptr && ui::is_room_template(*t)) pick(s, w, "room:" + key);   // a blank with walls
    if (kind == "level") {
        if (chosen_level(s, w) == nullptr) return refuse(key + " is not one of the game's levels in the game data folder.");
    } else if (kind == "mine") {
        if (chosen_mine(w) == nullptr) return refuse("None of your templates is called \"" + key + "\"; Home lists them under My templates.");
    } else if (kind == "blank" || kind == "starter") {
        const auto is_this_kind = [&](const ui::MapTemplate& each) { return ui::blank_path_of(each.key).has_value() == (kind == "blank"); };
        if (t == nullptr || !is_this_kind(*t)) {
            std::string names;
            for (const ui::MapTemplate& each : w.templates)
                if (is_this_kind(each)) names += (names.empty() ? "" : ", ") + each.key;
            return refuse("There is no " + std::string(kind) + " called " + key + (names.empty() ? "." : "; choose one of: " + names + "."));
        }
    } else if (kind == "room") {
        if (t == nullptr || !ui::is_room_template(*t)) return refuse("There is no room called " + key + ".");
    } else {
        return refuse("A new map starts from blank:<key>, starter:<key>, room:<key>, mine:<template name> or level:<game level>.");
    }
    w.name = name;
    if (backdrop != nullptr) w.backdrop = *backdrop;
    return make_new_map(s, [&] { return create(s, w); });
}

// "None" is decided against the decoded mesh list, so it is read again only when the hidden pieces or the source change.
bool map_has_no_backdrop(Shell& s) {
    static std::vector<model::BackdropPiece> seen_hidden;
    static std::string                       seen_source;
    static u64                               seen_map = ~0ull;
    static bool                              none = false;
    const model::Document&                   doc = s.controller.document();
    const u64                                map = s.controller.document_generation();
    if (map != seen_map || doc.hidden_backdrop != seen_hidden || doc.backdrop_source.level != seen_source) {
        seen_map = map;
        seen_hidden = doc.hidden_backdrop;
        seen_source = doc.backdrop_source.level;
        none = s.controller.backdrop_is_none();
    }
    return none;
}

void draw_map_backdrop(Shell& s) {
    using Kind = ui::BackdropChoice::Kind;
    static std::vector<ui::BackdropChoice> choices;
    static std::vector<Tile>               tiles;
    const model::Document&                 doc = s.controller.document();
    const std::string&                     own = s.session().settings().level_name;
    const Kind        kind = map_has_no_backdrop(s) ? Kind::None : doc.backdrop_source.level.empty() ? Kind::Own : Kind::Level;
    const std::string level = kind == Kind::None ? std::string() : kind == Kind::Own ? own : doc.backdrop_source.level;
    const std::string own_title = "Its own (" + level_display_name(own) + ")";
    const std::string title = kind == Kind::None ? "No backdrop" : kind == Kind::Own ? own_title : level_display_name(level);
    const auto        give = [&s](const ui::BackdropChoice& choice) {
        level_rules::report_status(s, ui::apply_backdrop_choice(s.controller, choice));
        redraw_viewport(s);
    };
    if (picture_field("Backdrop", level.empty() ? fs::path() : level_picture_path(level), kind == Kind::None ? ICON_LC_BAN : ICON_LC_IMAGE, title)) {
        choices = named_backdrops(s, own, own_title);
        tiles = backdrop_tiles(choices, own, kind, level);
        if (!codecs::stock_world_removed(doc)) {
            for (std::size_t i = 0; i < choices.size(); ++i) {
                if (choices[i].kind == Kind::Level) tiles[i].tip += " It takes the place of this level's own backdrop. Players can fly through where that one was.";
            }
        }
        ImGui::OpenPopup("##map_backdrops");
    }
    item_tooltip("map_settings.backdrop");
    if (kind != Kind::None && kit::Button(ICON_LC_TRASH_2 "  Remove the backdrop", kit::Kind::Secondary, kit::Size::Sm, "map_settings.backdrop_remove")) give({});
    if (const Picked picked = draw_picture_popup("##map_backdrops", tiles, false); picked.tile) give(choices[*picked.tile]);
}

void draw_new_map_form(Shell& s) {
    NewMapForm& w = form();
    refresh(s, w);
    if (w.from.empty()) pick(s, w, kBlanks.front().from);
    draw_start_cards(s, w);
    text_field(kit::label("Name"), w.name);
    w.intro_text = ImRect(ImGui::GetItemRectMin(), ImVec2(ImGui::GetItemRectMin().x + px(40), ImGui::GetItemRectMax().y));
    item_tooltip("newmap.name");
    if (const NameNote& note = name_note(s, w); !note.text.empty()) dim_wrapped(ui::shown_text(note.text));
    if (kind_of(w.from) != "own") {
        draw_backdrop_row(s, w);
        // A template of the user's brings its own rules.
        if (kind_of(w.from) != "mine") {
            draw_how_to_play(w);
            draw_more_options(s, w);
        }
    }
    ImGui::Spacing();
    draw_after_row(w);
}

bool draw_create_map_button(Shell& s) {
    NewMapForm&       w = form();
    const std::string refused = create_refusal(s, w);
    kit::BeginDisabled(!refused.empty(), "why.project.cannot_create");
    const bool pressed = kit::Button(ICON_LC_FILE_PLUS "  Create map", kit::Kind::Primary);
    kit::EndDisabled();
    w.create_button = ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
    hover_tip(refused);
    const bool twice = std::exchange(w.create_now, false);
    return refused.empty() && (pressed || twice);
}

const std::string& new_map_error() { return form().error; }
void               refuse_new_map(std::string why) { form().error = std::move(why); }
const std::string& new_map_start() { return form().from; }
bool               new_map_needs_templates() { return needs_templates(form().from); }

Status make_chosen_map(Shell& s) {
    NewMapForm&    w = form();
    const fs::path source = chosen_own_map(w);
    const Status   status = source.empty() ? make_new_map(s, [&] { return create(s, w); }) : copy_own_map(s, source, w.name);
    const bool     left = std::ranges::any_of(status.diagnostics(), [](const Diagnostic& d) { return d.code == "UI.NEW.CANCELLED"; });
    if (left) return status;
    if (status.ok() && s.session().is_open()) {
        go_on_with(w.after);
        w = NewMapForm{};
    } else {
        w.error = status.diagnostics().empty() ? "The map could not be made, and the editor doesn't know why. Try once more; if it fails again, close the editor and start it again." : status.diagnostics().front().message;
    }
    return status;
}

void start_new_map_from(Shell& s, std::string from) {
    NewMapForm& w = form();
    if (from.starts_with("level:") && ui::level_menu_rows(s.levels).empty()) return;
    pick(s, w, std::move(from));
}

bool new_map_window_open() { return new_layout() ? window_is_open("maps") : form().open; }

void open_new_map_window() {
    if (ask_new_home("new_map")) return;
    form() = NewMapForm{.open = true};
}

void open_new_map_wizard(Shell& s, NewMapStart start, std::string_view chosen) {
    open_new_map_window();
    NewMapForm& w = form();
    refresh(s, w);
    const std::string key(chosen);
    if (start == NewMapStart::MapCopy) {
        pick(s, w, "own:" + (key.empty() && !own_maps(s).empty() ? echo::path_utf8(own_maps(s).front().file) : key));
    } else if (start == NewMapStart::GameLevelCopy) {
        if (!s.levels.empty()) pick(s, w, "level:" + (key.empty() ? s.levels.front().stem : key));
    } else if (key.starts_with("mine:")) {
        pick(s, w, key);
    } else if (!key.empty()) {
        pick(s, w, (ui::blank_path_of(key) ? "blank:" : "starter:") + key);
    }
}

// The old layout's window round the same form.
void draw_new_map_wizard(Shell& s) {
    NewMapForm& w = form();
    if (!w.open) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(px(560), std::min(px(700), vp->WorkSize.y - px(40))), ImGuiCond_Appearing);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    bool                       create_pressed = false, keep_open = true;
    if (kit::Begin(kit::label(ICON_LC_FILE_PLUS "  New Map###new_map"), &keep_open, kFlags)) {
        if (s.settings.corpus.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", ui_text("console.no_corpus")));
        ImGui::BeginChild("##form", ImVec2(0, -(ImGui::GetFrameHeightWithSpacing() + px(26))));
        draw_new_map_form(s);
        ImGui::EndChild();
        kit::TextColored(to_vec4(tok::error), kit::format("%s", w.error.c_str()));
        create_pressed = draw_create_map_button(s);
        ImGui::SameLine();
        if (kit::Button("Cancel")) keep_open = false;
    }
    ImGui::End();
    if (create_pressed) (void)make_chosen_map(s);   // a finished map resets the form, and with it `open`
    else w.open = keep_open;
}

// Opens File > New Map, then makes a map by a real click on Create from the first start of each kind, or with --every-start
// from all of them: each opens, is saved, and opens again with the same objects. The pictures of an --every-start run are
// the ones the cards show (data/ui/start_pictures).
int run_new_map_click_selftest(Shell& s, const NewMapClickHooks& hooks) {
    int        failures = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::printf("%s %s\n", ok ? "  ok" : "FAIL", what.c_str());
        std::fflush(stdout);
        failures += !ok;
        return ok;
    };
    const auto frames = [&](int n) {
        while (n-- > 0 && hooks.frame()) {}
    };
    const auto shot = [&](const std::string& name) {
        if (hooks.shot) hooks.shot(name + ".png");
        frames(2);
    };
    const auto click_at = [&](const ImRect& r) {
        const ImVec2 at = r.GetCenter();
        hooks.click(at.x, at.y);
    };
    const fs::path own_folder = echo::app_data_root().filename();
    if (!check(own_folder != echo::kAppDataFolderName && own_folder != echo::kOldAppDataFolderName, "ECHO_APP_DATA keeps the maps this makes away from the user's")) return 1;
    const fs::path maps = echo::app_data_root() / "new_map_check", pictures = echo::app_data_root() / "start_pictures";
    std::error_code ec;
    fs::create_directories(maps, ec);
    fs::create_directories(pictures, ec);

    // Sixty frames are enough for the pictures in the cards; the templates may still have to be made.
    const auto open_form = [&](const std::string& from) {
        run_command(s, Command::NewFromTemplate);
        frames(5);
        NewMapForm& w = form();
        if (!from.empty()) pick(s, w, from);
        w.create_button.reset();
        frames(3);
        return new_map_window_open() && w.create_button.has_value();
    };
    if (!check(open_form({}), "File > New Map opens the start page with its Create button")) return 1;
    if (ui::generated_content_status().state == ui::GeneratedState::Working && form().starter_card) {
        click_at(*form().starter_card);
        frames(3);
        check(form().from.starts_with("starter:"), "a click picks a ready-made start that is still being prepared");
        click_at(*form().create_button);
        frames(5);
        check(new_map_window_open() && !s.session().is_open() && form().error.empty(), "Create waits for it");
        pick(s, form(), kBlanks.front().from);   // another pick takes Create back
        frames(3);
    }
    for (int i = 0; i < 20000 && ui::generated_content_status().state == ui::GeneratedState::Working; ++i) frames(1);
    frames(60);
    shot("start_page");

    // Control: a click on the window's text, not on Create, must leave everything as it was.
    if (form().intro_text) click_at(*form().intro_text);
    frames(3);
    check(new_map_window_open() && !s.session().is_open(), "CONTROL a click beside the button leaves the window open and creates nothing");

    std::vector<std::string> starts;
    for (const BlankCard& blank : kBlanks) starts.push_back(blank.from);
    for (const ui::MapTemplate& t : form().templates) {
        if (!ui::blank_path_of(t.key)) starts.push_back("starter:" + t.key);
        else if (ui::is_room_template(t)) starts.push_back("room:" + t.key);
    }
    for (const LevelTemplate& level : level_templates()) {
        const auto found = std::ranges::find_if(s.levels, [&](const ui::StockLevelEntry& l) { return level_name(l) == level.stem; });
        if (found != s.levels.end()) starts.push_back("level:" + found->stem);
    }
    if (std::wstring_view(GetCommandLineW()).find(L"--every-start") == std::wstring_view::npos) {
        std::set<std::string_view> kinds;
        std::vector<std::string>   firsts;
        for (const std::string& from : starts) {
            if (kinds.insert(kind_of(from)).second) firsts.push_back(from);
        }
        starts = firsts;
    }
    fs::path last_saved;
    const auto make = [&](const std::string& from) {
        if (!check(open_form(from), from + ": picked on the start page")) return;
        NewMapForm& w = form();
        if (from.starts_with("own:")) w.name = "copy_of_mine";
        const std::string name = w.name;
        const u64         before = s.controller.document_generation();
        click_at(*w.create_button);
        for (int i = 0; i < 400 && (s.controller.document_generation() == before || new_map_window_open()); ++i) frames(1);
        if (!check(!new_map_window_open() && s.session().is_open() && s.session().map_name() == name, from + ": a click on Create opens " + name)) {
            std::printf("     error: %s\n", form().error.c_str());
            close_window(s);
            return;
        }
        const std::span<const std::string> skipped = ui::skipped_starter_steps(s.controller);
        check(skipped.empty(), from + ": every step of its starting map ran");
        for (const std::string& step : skipped) std::printf("     skipped: %s\n", step.c_str());
        frames(40);
        for (const ui::PreflightFinding& f : preflight_findings(s, ui::PreflightIntent::Export, export_map_name_view(s), true))
            std::printf("     problem [%s] %s\n", f.severity == Severity::Blocking ? "must" : f.severity == Severity::Warning ? "should" : "note", f.message.c_str());
        check(things_left(s, {.pc = true, .quest = false}) == 0, from + ": an untouched map has no problems");
        const std::string key(key_of(from));
        if (!from.starts_with("own:") && !from.starts_with("mine:")) {
            const fs::path picture = level_picture_path(s.session().settings().level_name);
            const auto     kept = fs::last_write_time(picture, ec);
            check(open_form({}), from + ": the start page opens over the new map");
            frames(10);
            check(fs::last_write_time(picture, ec) == kept, from + ": the game's level doesn't get the picture of the new map");
            close_window(s);
            frames(3);
        }
        if (!from.starts_with("own:") && !from.starts_with("mine:")) {
            const ui::StockLevelEntry* level = nullptr;
            for (const ui::StockLevelEntry& l : s.levels) {
                if (from == "level:" + l.stem) level = &l;
            }
            (void)capture_view_picture(s, pictures / echo::path_from_utf8((level != nullptr ? level_name(*level) : key) + ".png"));
        }
        const std::size_t actors = s.session().document().actors.size();
        const fs::path    file = maps / echo::path_from_utf8(std::to_string(starts.size()) + "_" + name + ".emk2");
        if (!check(s.controller.save_project(file).ok(), from + ": saves")) return;
        open_project(s, file);
        frames(3);
        check(s.session().is_open() && s.session().project_path() == file && s.session().document().actors.size() == actors,
              from + ": opens again with its " + std::to_string(actors) + " objects");
        last_saved = file;
    };
    for (const std::string& from : starts) make(from);
    if (!last_saved.empty()) {
        make("own:" + echo::path_utf8(last_saved));
        if (check(ui::save_as_template(s.controller, "check_template").ok(), "the open map is saved as a template")) make("mine:check_template");
    }
    if (check(open_form({}), "the start page opens over a map")) {
        frames(60);
        shot("start_page_from_file");
        close_window(s);
    }
    std::printf("NEW MAP CLICK %s, %d failures\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace echo::shell
