// The Script page: its bar, its three columns, the New script window, and what the rest of the editor asks about scripts
// (ux6_parts.hpp). The graph itself is drawn and edited by graph_panel.cpp.
#include <ui/shell_layout.hpp>
#include <ui/ux6_parts.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

#include <lucide_icons.h>

#include <echo/foundation/keys.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include <echo/scripting/node_palette.hpp>
#include <echo/scripting/stock_structure.hpp>
#include <ui/evidence_gate.hpp>
#include <ui/gamemode_screen.hpp>
#include <ui/proof_census.hpp>
#include <ui/script_export.hpp>
#include <ui/stock_lift_service.hpp>
#include <ui/symbol_choices.hpp>
#include <ui/view_hide.hpp>
#include <ui/views.hpp>

#include "agent/row_source.hpp"
#include "commands.hpp"
#include "gizmo_overlay.hpp"
#include "graph_page.hpp"
#include "graph_panel.hpp"
#include "node_library_panel.hpp"
#include "panels.hpp"
#include "ready_lines.hpp"
#include "script_values.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

constexpr const char* kPage = "script";
constexpr const char* kNewScript = "script.new";
constexpr const char* kAddPart = "script.part";
constexpr const char* kLimited =
    "This script can't be opened as a full graph. You can still skip steps, change values, switch it off or replace it.";

// ---- Every script in the map, read again only after an edit

struct StockRow {
    u64                  asset{};
    std::string          title;
    std::vector<ActorId> hosts;
    bool                 on{};
};

struct OwnOn {
    ActorId actor{};
    u64     key{};     // the page key
    u64     asset{};
};

struct ScriptIndex {
    bool                                 built{};
    u64                                  serial{};   // another number each time it is read again
    u64                                  generation{}, revision{}, graphs{};
    std::size_t                          side_edits{};
    const script::GraphStore*            store{};
    std::string                          map;
    std::vector<ScriptRow>               own;
    std::unordered_map<u64, std::string> names;      // by page key
    std::vector<OwnOn>                   attached;   // the map's own scripts, by the object that runs them
    std::vector<StockRow>                stock;
    std::optional<ActorId>               host;       // the object that runs the whole map's scripts
};

u64 key_of(const std::string& name) { return static_cast<u64>(rad_hash("graph/" + name)); }

const ScriptIndex& scripts(Shell& s) {
    static ScriptIndex c;
    const std::shared_ptr<script::GraphStore>& store = s.session().graphs();
    const u64         graphs = store ? store->revision() : 0;
    const std::string map = s.session().export_map_name();
    if (c.built && c.generation == s.controller.document_generation() && c.revision == s.controller.content_revision() && c.side_edits == s.controller.counters().side_edits && c.store == store.get() &&
        c.graphs == graphs && c.map == map) {
        return c;
    }
    c = {.serial = c.serial + 1};
    c.built = true;
    c.generation = s.controller.document_generation();
    c.revision = s.controller.content_revision();
    c.side_edits = s.controller.counters().side_edits;
    c.graphs = graphs;
    c.store = store.get();
    c.map = map;
    if (!store || !s.session().is_open()) return c;
    const model::Document&              doc = s.controller.document();
    const std::optional<ActorId>        host = c.host = s.session().level_script_host();
    const std::vector<script::Attached> attached = script::attached_scripts(doc, *store, map);
    std::vector<u64>                    own_assets;
    for (const std::string& name : store->names()) {
        const u64 key = key_of(name);
        c.names.emplace(key, name);
        if (const auto asset = keys::map_scoped(map, name); asset.has_value()) own_assets.push_back(static_cast<u64>(asset.value().hash));
        bool runs = false;
        for (const script::Attached& a : attached) {
            if (a.graph != name) continue;
            if (!runs) c.own.push_back({key, name, host == a.actor ? std::nullopt : std::optional(a.actor)});
            runs = true;
            c.attached.push_back({a.actor, key, a.asset});
        }
        if (!runs) c.own.push_back({key, name + " (runs on nothing)", std::nullopt});
    }
    std::unordered_map<u64, std::size_t> at;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (std::ranges::find(own_assets, row.asset) != own_assets.end()) continue;
        const auto [it, fresh] = at.try_emplace(row.asset, c.stock.size());
        if (fresh) c.stock.push_back({row.asset, ui::script_level_title(s.controller, row.asset), {}, false});
        StockRow& stock = c.stock[it->second];
        if (std::ranges::find(stock.hosts, row.actor) == stock.hosts.end()) stock.hosts.push_back(row.actor);
        stock.on = stock.on || row.on;
    }
    return c;
}

const std::string* own_name(Shell& s, u64 key) {
    const ScriptIndex& c = scripts(s);
    const auto         it = c.names.find(key);
    return it == c.names.end() ? nullptr : &it->second;
}

const StockRow* stock_row(Shell& s, u64 key) {
    const std::vector<StockRow>& all = scripts(s).stock;
    const auto                   it = std::ranges::find(all, key, &StockRow::asset);
    return it == all.end() ? nullptr : &*it;
}

std::string object_name(Shell& s, ActorId id) {
    const auto&         actors = s.controller.document().actors;
    const model::Actor* a = model::find_actor(s.controller.document(), id);
    if (a == nullptr) return "A deleted object";
    const auto index = static_cast<std::size_t>(a - actors.data());
    return index < s.outline.size() ? s.outline[static_cast<u32>(index)].label : ui::actor_label(*a, s.session().names());
}

void show_in_map(Shell& s, std::span<const ActorId> objects) {
    s.controller.select(objects, ui::SelectMode::Replace);
    show_map(s);
}

void say(Shell& s, const std::string& why) {
    if (!why.empty()) message(s, why);
}

std::vector<ChooseRow> object_rows(Shell& s) {
    std::vector<ChooseRow> rows;
    for (const model::Actor& a : s.controller.document().actors)
        rows.push_back({.key = static_cast<u64>(static_cast<u32>(a.id)), .name = object_name(s, a.id), .icon = ICON_LC_BOX});
    return rows;
}
ActorId actor_of(u64 key) { return static_cast<ActorId>(static_cast<u32>(key)); }

// ---- Starters, ready-made parts and their short form

struct Value {
    script::Literal                      literal;
    std::optional<script::ScreenBinding> screen;
    std::string                          shown;   // a sound's, an object's or a screen's name, or the typed text
    int                                  choice{};
    bool                                 set{};
};

struct Form {
    std::string            key;      // "" is the empty script
    std::optional<ActorId> object;   // none: the whole map
    std::string            name;     // "": the editor picks one
    std::vector<Value>     values;   // one for each of the starter's params
    std::string            why;
};

struct Page {
    int                  tab{};     // Nodes, Scripts, Events
    bool                 why{};     // Details also answers "Why didn't it run?"
    bool                 stock{};   // the page in front is one of the game's own scripts
    script::NodeListFilters nodes;        // what the node list leaves out
    std::string          name;      // else the script's name
    Form                 form;
    std::array<char, 96> search{};
};
Page& page() {
    static Page p;
    return p;
}

std::vector<script::StarterOffer> offers(Shell& s, bool parts) {
    const script::StarterLibrary* library = graph_starter_library();
    if (library == nullptr) return {};
    const std::string family = graph_panel_gametype(s);
    return ui::evidence::gated_offers(parts, parts ? script::patterns_for(*library, family) : script::starters_for(*library, family));
}

const script::Starter* offered(Shell& s, bool parts, std::string_view key) {
    for (const script::StarterOffer& offer : offers(s, parts)) {
        if (offer.available && offer.starter->key == key) return offer.starter;
    }
    return nullptr;
}

void start_form(Shell& s, const script::Starter* starter, std::string key, std::optional<ActorId> object) {
    Form& f = page().form;
    f = {.name = std::exchange(f.name, {})};
    f.key = std::move(key);
    f.object = object;
    if (starter == nullptr) return;
    f.values.resize(starter->params.size());
    for (std::size_t i = 0; i < starter->params.size(); ++i) {
        const script::StarterParam& p = starter->params[i];
        Value&                      v = f.values[i];
        v.literal.type = p.type;
        if (p.fallback) {
            v.literal = *p.fallback;
            v.set = true;
            v.shown = p.fallback->text;
            const auto it = std::ranges::find_if(p.choices, [&](const script::StarterChoice& c) { return c.value.bits == p.fallback->bits; });
            if (it != p.choices.end()) v.choice = static_cast<int>(it - p.choices.begin());
        } else if (p.type == script::PinType::Actor && !p.screen && object) {
            v.literal.bits = static_cast<u32>(*object);
            v.set = true;
            v.shown = object_name(s, *object);
        }
        if (!p.choices.empty() || p.actors || p.rows) v.set = true;
    }
}

// A pick lands in the form only while the same starter is still open in it. `take` returns why it can't use the pick.
void pick(Shell& s, std::size_t i, std::string title, std::vector<ChooseRow> rows, std::string (*take)(Shell&, u64 key, Value&)) {
    ChooseSpec spec;
    spec.title = std::move(title);
    spec.rows = std::move(rows);
    spec.on_pick = [i, key = page().form.key, take](Shell& shell, u64 picked) {
        Form& f = page().form;
        if (f.key != key || i >= f.values.size()) return;
        f.why = take(shell, picked, f.values[i]);
        if (f.why.empty()) f.values[i].set = true;
    };
    choose(s, std::move(spec));
}

bool pick_button(const std::string& label, const Value& v) {
    const float left = ImGui::GetCursorPosX(), room = ImGui::GetContentRegionAvail().x;
    ImGui::AlignTextToFramePadding();
    kit::TextUnformatted(kit::text(label.c_str()));
    ImGui::SameLine(left + std::min(px(kit::size::label_col), room * 0.42f));
    return kit::Button(ui::shown_text(v.set && !v.shown.empty() ? v.shown : std::string("Pick...")));
}

void sound_pick(Shell& s, std::size_t i) {
    std::vector<ChooseRow> rows;
    for (const ui::SymbolChoice& c : ui::symbol_choices().choices(ui::SymbolKind::Sound)) {
        if (c.offered) rows.push_back({.key = c.value, .name = c.label, .where = c.usage, .icon = ICON_LC_VOLUME_2});
    }
    pick(s, i, "Pick a sound", std::move(rows), [](Shell&, u64 key, Value& v) -> std::string {
        const ui::SymbolChoice* c = ui::symbol_choices().find(ui::SymbolKind::Sound, key);
        if (c == nullptr) return "That sound isn't there any more.";
        v.literal = ui::picked_symbol(v.literal.type, *c);
        v.shown = c->label;
        return {};
    });
}

void object_pick(Shell& s, std::size_t i) {
    pick(s, i, "Pick an object", object_rows(s), [](Shell& shell, u64 key, Value& v) -> std::string {
        v.literal = {script::PinType::Actor, key, {}};
        v.shown = object_name(shell, actor_of(key));
        return {};
    });
}

void screen_pick(Shell& s, std::size_t i) {
    std::vector<ChooseRow> rows;
    for (const model::Actor& a : s.controller.document().actors) {
        if (const auto target = screen_target(s, a.id); target && target->actor == a.id)
            rows.push_back({.key = static_cast<u64>(static_cast<u32>(a.id)), .name = object_name(s, a.id), .icon = ICON_LC_MONITOR});
    }
    pick(s, i, "Pick a screen", std::move(rows), [](Shell& shell, u64 key, Value& v) -> std::string {
        const model::Actor* a = model::find_actor(shell.controller.document(), actor_of(key));
        if (a == nullptr) return "That screen isn't there any more.";
        const std::string             handle = agent::handle_of(*a);
        Result<script::ScreenBinding> bound = ui::gamemode::resolve_screen_arg(shell.controller.document(), handle);
        if (!bound.has_value()) return bound.diagnostics().front().message;
        v.screen = std::move(bound.value());
        v.shown = object_name(shell, a->id);
        return {};
    });
}

void draw_value(Shell& s, const script::StarterParam& p, std::size_t i) {
    using script::PinType;
    Value&            v = page().form.values[i];
    const std::string label = ui::friendly_label(p.name);
    if (p.actors || p.rows) return;   // drawn below as lists to tick
    if (!p.choices.empty()) {
        std::vector<ui::UserText> names;
        for (const script::StarterChoice& c : p.choices) names.push_back(ui::shown_text(c.label));
        choice_field(kit::label(label.c_str()), names, v.choice, v.choice);
    } else if (p.team || p.player) {
        const std::array<ui::UserText, 2> names{ui::shown_text(p.team ? "Blue" : "This player"), ui::shown_text(p.team ? "Orange" : "The host")};
        int now = 0;
        if (choice_field(kit::label(label.c_str()), names, v.literal.bits == 0 ? 0 : 1, now)) v.literal.bits = static_cast<u64>(now);
        v.literal.type = PinType::Int;
        v.set = true;
    } else if (p.screen) {
        if (pick_button(label, v)) screen_pick(s, i);
    } else if (p.sound || p.type == PinType::SoundSymbol) {
        if (pick_button(label, v)) sound_pick(s, i);
    } else if (p.type == PinType::Actor) {
        if (pick_button(label, v)) object_pick(s, i);
    } else if (p.type == PinType::Real || p.type == PinType::Int) {
        const bool   whole = p.type == PinType::Int;
        const double old = whole ? static_cast<double>(static_cast<i32>(static_cast<u32>(v.literal.bits)))
                                 : static_cast<double>(std::bit_cast<float>(static_cast<u32>(v.literal.bits)));
        const NumberSpec spec{.min = p.minimum.value_or(whole ? -2147483648.0 : -1e9), .max = whole ? 2147483647.0 : 1e9, .decimals = whole ? 0 : 2};
        NumberEdit edit;
        if (number_field(kit::label(label.c_str()), old, spec, edit)) {
            const double next = edit.on(old);
            v.literal.bits = whole ? static_cast<u32>(static_cast<i32>(std::llround(next))) : std::bit_cast<u32>(static_cast<float>(next));
        }
        v.set = true;
    } else if (p.type == PinType::Bool) {
        bool now = false;
        if (switch_field(kit::label(label.c_str()), v.literal.bits != 0, now)) v.literal.bits = now ? 1 : 0;
        v.set = true;
    } else if (p.type == PinType::Vector || p.type == PinType::Real2) {
        kit::TextDisabled(kit::format("%s: set it on the step afterwards.", label.c_str()));
        v.set = true;
    } else if (text_field(kit::label(label.c_str()), v.shown)) {
        v.set = !v.shown.empty();
        if (p.type == PinType::Symbol) {
            const ui::SymbolChoice* known = p.item ? nullptr : ui::symbol_choices().by_label(ui::SymbolKind::Event, v.shown);
            v.literal = known != nullptr ? ui::picked_symbol(p.type, *known) : ui::named_symbol(p.type, v.shown);
        } else {
            v.literal = {p.type, 0, v.shown};
        }
    }
}

void draw_form(Shell& s, const script::Starter& starter) {
    if (page().form.values.size() != starter.params.size()) return;
    for (std::size_t i = 0; i < starter.params.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));
        draw_value(s, starter.params[i], i);
        ImGui::PopID();
    }
    if (std::ranges::any_of(starter.params, [](const script::StarterParam& p) { return p.actors || p.rows; })) draw_starter_objects(s, starter);
}

// The form's values, or nothing after saying what is missing.
std::optional<std::vector<script::StarterArg>> form_args(Shell& s, const script::Starter& starter) {
    Form&                           f = page().form;
    std::vector<script::StarterArg> args;
    if (f.values.size() != starter.params.size()) return std::nullopt;
    for (std::size_t i = 0; i < starter.params.size(); ++i) {
        const script::StarterParam& p = starter.params[i];
        const Value&                v = f.values[i];
        if (!v.set) {
            f.why = "Fill in \"" + ui::friendly_label(p.name) + "\" first.";
            return std::nullopt;
        }
        if (p.actors || p.rows) args.push_back({p.name, {}, {}, starter_objects(s, starter, p)});
        else if (!p.choices.empty()) args.push_back({p.name, p.choices[static_cast<std::size_t>(v.choice)].value, {}, {}});
        else if (p.screen) args.push_back({p.name, {}, v.screen, {}});
        else if (p.type != script::PinType::Vector && p.type != script::PinType::Real2) args.push_back({p.name, v.literal, {}, {}});
    }
    return args;
}

// Why no new script can go on `object` (none: the whole map), or "".
std::string cannot_take_script(Shell& s, std::optional<ActorId> object) {
    if (!s.session().is_open()) return "Open or make a map first.";
    if (s.controller.edit_locked()) return "This map can't be changed right now.";
    if (!object) return {};
    if (ui::selectable_actors(s.controller, std::span<const ActorId>(&*object, 1)).locked > 0) return object_name(s, *object) + " is locked. Unlock it first.";
    for (const OwnOn& on : scripts(s).attached) {
        if (on.actor == *object) return object_name(s, *object) + " already has a script. Open that one and add to it.";
    }
    return {};
}

bool make_and_open(Shell& s, std::optional<ActorId> object, const script::Starter* starter, std::vector<script::StarterArg> args, std::string& why,
                   const std::string& wanted = {}) {
    const std::string name = make_script(s, object, starter, std::move(args), why, wanted);
    if (name.empty()) return false;
    open_workspace(s, kPage, key_of(name));
    return true;
}

void draw_new_script(Shell& s) {
    Form&             f = page().form;
    const std::string where = f.object ? object_name(s, *f.object) : std::string("the whole map");
    kit::TextDisabled(kit::format("It will run on %s.", where.c_str()));
    text_field(kit::label("Name"), f.name, "Picked for you");
    const auto card = [&](const std::string& key, const char* title, const char* hint, const script::Starter* starter) {
        ImGui::PushID(key.c_str());
        if (kit::ListRow("##card", ui::shown_text(title), {.icon = ICON_LC_WORKFLOW, .selected = f.key == key}) && f.key != key)
            start_form(s, starter, key, f.object);
        if (f.key == key) {
            ImGui::Indent();
            kit::TextWrapped(kit::format("%s", hint));
            if (starter != nullptr) draw_form(s, *starter);
            if (!f.why.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", f.why.c_str()));
            ImGui::Unindent();
        }
        ImGui::PopID();
    };
    card({}, "Empty script", "Starts with one step: When it starts.", nullptr);
    const std::vector<script::StarterOffer> all = offers(s, false);
    for (const script::StarterOffer& offer : all) {
        if (offer.available) card(offer.starter->key, offer.starter->title.c_str(), offer.sentence.c_str(), offer.starter);
    }
    for (const script::StarterOffer& offer : all) {
        if (offer.available) continue;
        kit::TextDisabled(kit::format("%s", offer.starter->title.c_str()));
        if (ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", offer.sentence.c_str()));
    }
}

void draw_new_script_footer(Shell& s) {
    if (kit::Button("Cancel")) return close_window(s);
    ImGui::SameLine();
    if (!kit::Button("Make it", kit::Kind::Primary)) return;
    Form& f = page().form;
    f.why = cannot_take_script(s, f.object);
    if (!f.why.empty()) return;
    const script::Starter*          starter = f.key.empty() ? nullptr : offered(s, false, f.key);
    std::vector<script::StarterArg> args;
    if (!f.key.empty()) {
        if (starter == nullptr) return;
        std::optional<std::vector<script::StarterArg>> filled = form_args(s, *starter);
        if (!filled) return;
        args = std::move(*filled);
    }
    if (make_and_open(s, f.object, starter, std::move(args), f.why, f.name)) close_window(s);
}

void open_new_script(Shell& s, std::optional<ActorId> object, const script::Starter* starter = nullptr) {
    page().form.name.clear();
    start_form(s, starter, starter != nullptr ? starter->key : std::string(), object);
    open_window(s, kNewScript);
}

void draw_part(Shell& s) {
    const script::Starter* part = offered(s, true, page().form.key);
    if (part == nullptr) return;
    kit::TextWrapped(kit::format("%s", part->sentence.c_str()));
    draw_form(s, *part);
    if (!page().form.why.empty()) kit::TextColored(to_vec4(tok::warn), kit::format("%s", page().form.why.c_str()));
}

void draw_part_footer(Shell& s) {
    if (kit::Button("Cancel")) return close_window(s);
    ImGui::SameLine();
    if (!kit::Button("Add it", kit::Kind::Primary)) return;
    const script::Starter* part = offered(s, true, page().form.key);
    if (part == nullptr) return;
    if (auto args = form_args(s, *part)) {
        script_page_add_part(part->key, std::move(*args));
        close_window(s);
    }
}

const WindowRegistration kNewScriptWindow{{.id = kNewScript, .title = "New script", .size = {560, 520}, .body = draw_new_script, .footer = draw_new_script_footer}};
const WindowRegistration kPartWindow{{.id = kAddPart, .title = "Add a ready-made part", .size = {520, 0}, .body = draw_part, .footer = draw_part_footer}};

void use_part(Shell& s, const script::Starter& part) {
    if (page().stock) return message(s, "Make your own copy of this script first.");
    if (part.params.empty()) return script_page_add_part(part.key, {});
    start_form(s, &part, part.key, std::nullopt);
    open_window(s, kAddPart);
}

void pick_part(Shell& s) {
    ChooseSpec spec;
    spec.title = "Pick a ready-made part";
    spec.empty = "There are no ready-made parts for this kind of map.";
    u64 at = 0;
    for (const script::StarterOffer& offer : offers(s, true)) {
        if (offer.available) spec.rows.push_back({.key = at, .name = offer.starter->title, .where = offer.sentence, .icon = ICON_LC_PUZZLE});
        ++at;
    }
    spec.on_pick = [](Shell& shell, u64 key) {
        const std::vector<script::StarterOffer> all = offers(shell, true);
        if (key < all.size()) use_part(shell, *all[key].starter);
    };
    choose(s, std::move(spec));
}

// ---- The node list

constexpr std::array<const char*, 10> kGroups{"Used most", "Score and match", "Players and teams", "Objects", "Movement",
                                              "Screens",   "Sound",           "Time",              "Logic",   "Maths"};
constexpr std::size_t kUsedMost = 12;

std::size_t group_of(std::string_view category) {
    const std::string_view top = script::category_parent(category);
    if (top == "Match and Score") return 1;
    if (top == "Players and Teams") return 2;
    if (top == "Objects" || top == "Levels" || top == "Visuals") return 3;
    if (top == "Transform" || top == "Physics") return 4;
    if (top == "UI" || top == "Text") return 5;
    if (top == "Audio") return 6;
    if (top == "Time") return 7;
    if (top == "Math" || top == "Compare" || top == "Convert") return 9;
    return 8;
}

struct NodeList {
    const script::NodePalette*                   palette{};
    u64                                          badged{};
    script::NodeListFilters                      filters;
    std::string                                  text;
    std::array<std::vector<u32>, kGroups.size()> groups;   // every usable node, while nothing is typed
    std::vector<u32>                             found;    // the usable nodes a search finds
    std::vector<u32>                             closed;   // the ones that can't be used yet
};

const NodeList& node_list(const script::NodePalette& palette) {
    static NodeList        l;
    const std::string_view typed = page().search.data();
    const auto&            wanted = page().nodes;
    const bool same = l.filters.proven_only == wanted.proven_only && l.filters.show_unavailable == wanted.show_unavailable && l.filters.kind == wanted.kind;
    if (l.palette == &palette && l.badged == palette.badged_generation() && same && l.text == typed) return l;
    l = {};
    l.palette = &palette;
    l.badged = palette.badged_generation();
    l.filters = wanted;
    l.text = typed;
    const auto       entries = palette.entries();
    std::vector<u32> rows;
    list_nodes(typed, nullptr, rows);
    if (l.filters.kind != script::PaletteKind::All) {
        std::vector<u32> of_kind;
        palette.search(script::node_list_query({}, {.kind = l.filters.kind}), of_kind);
        std::vector<char> listed(entries.size());
        for (const u32 i : of_kind) listed[i] = 1;
        std::erase_if(rows, [&](u32 i) { return listed[i] == 0; });
    }
    std::erase_if(rows, [&](u32 i) {
        if (entries[i].badge == script::Proof::Unavailable) return !l.filters.show_unavailable;
        return l.filters.proven_only && entries[i].badge != script::Proof::Proven;
    });
    for (const u32 i : rows) {
        if (entries[i].badge == script::Proof::Unavailable) l.closed.push_back(i);
        else if (typed.empty()) l.groups[group_of(entries[i].category)].push_back(i);
        else l.found.push_back(i);
    }
    if (typed.empty()) {
        std::vector<u32>& most = l.groups[0];
        for (const u32 i : rows) {
            if (entries[i].badge != script::Proof::Unavailable) most.push_back(i);
        }
        std::ranges::stable_sort(most, std::greater{}, [&](u32 i) { return entries[i].stock_uses; });
        most.resize(std::min(kUsedMost, most.size()));
        for (std::size_t g = 1; g < l.groups.size(); ++g)
            std::ranges::sort(l.groups[g], {}, [&](u32 i) { return node_label(*entries[i].info); });
    }
    return l;
}

void node_rows(Shell& s, std::span<const script::PaletteEntry> entries, const std::vector<u32>& rows, bool usable) {
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(rows.size()));
    while (clipper.Step()) {
        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
            const script::PaletteEntry& e = entries[rows[static_cast<std::size_t>(r)]];
            const std::string           name(node_label(*e.info));
            ImGui::PushID(r);
            if (!usable) {
                kit::TextDisabled(kit::format("%s", name.c_str()));
            } else if (kit::Selectable(kit::label(name.c_str()))) {
                if (page().stock) message(s, "Make your own copy of this script first.");
                else script_page_add_type(e.info->name);
            }
            if (usable && ImGui::BeginDragDropSource()) {
                ImGui::SetDragDropPayload(kNodeTypePayload, e.info->name.data(), e.info->name.size());
                kit::TextUnformatted(kit::text(name.c_str()));
                ImGui::EndDragDropSource();
            } else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                ImGui::BeginTooltip();
                palette_entry_tooltip(e);
                ImGui::EndTooltip();
            }
            ImGui::SetNextWindowSizeConstraints({px(380), 0}, {px(520), px(560)});
            if (ImGui::BeginPopupContextItem("##about")) {
                draw_node_facts(e);
                ImGui::EndPopup();
            }
            ImGui::PopID();
        }
    }
}

const char* scripts_not_checked() {
    if (page().nodes.proven_only || ui::script_proof_known()) return nullptr;
    static ui::ProofCensusStatus check;
    ui::proof_census_status(check);
    using State = ui::ProofCensusStatus::State;
    if (check.state == State::Checking || check.state == State::Running) return "wait, the scripts are being checked";
    return "first: More, Check the game's scripts";
}

void draw_node_filter() {
    static constexpr std::array<const char*, 4> kKinds{"All", "Steps", "Values", "Flow"};
    script::NodeListFilters& f = page().nodes;
    const bool        narrowed = f.proven_only || !f.show_unavailable;
    const std::string shown = std::string(kKinds[static_cast<std::size_t>(f.kind)]) + (narrowed ? " *" : "");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (!kit::BeginCombo(kit::label("##node_kind"), kit::opt_text(shown.c_str()), ImGuiComboFlags_HeightLargest)) return;
    for (std::size_t k = 0; k < kKinds.size(); ++k) {
        const auto kind = static_cast<script::PaletteKind>(k);
        if (kit::Selectable(kit::label(kKinds[k]), f.kind == kind)) f.kind = kind;
    }
    ImGui::Separator();
    const char* const not_checked = scripts_not_checked();
    if (kit::MenuItem("Only proven nodes", nullptr, f.proven_only, kit::enabled_unless(ui::shown_text(not_checked)), kit::Tone::Neutral, ui::shown_text(not_checked)))
        f.proven_only = !f.proven_only;
    if (kit::MenuItem("Also the ones that can't be used yet", nullptr, f.show_unavailable)) f.show_unavailable = !f.show_unavailable;
    ImGui::EndCombo();
}

void draw_parts_group(Shell& s) {
    if (!kit::TreeNodeEx(kit::label("Ready-made parts"), ImGuiTreeNodeFlags_SpanAvailWidth)) return;
    for (const script::StarterOffer& offer : offers(s, true)) {
        const std::string& title = offer.starter->title;
        ImGui::PushID(offer.starter->key.c_str());
        if (!offer.available) kit::TextDisabled(kit::format("%s", title.c_str()));
        else if (kit::Selectable(kit::label(title.c_str()))) use_part(s, *offer.starter);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) kit::SetTooltip(kit::format("%s", offer.sentence.c_str()));
        ImGui::PopID();
    }
    ImGui::TreePop();
}

void draw_recent_group(Shell& s, const script::NodePalette& palette) {
    if (node_recents().empty()) return;
    if (!kit::TreeNodeEx(kit::label("Used last"), ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen)) return;
    std::vector<u32> rows;
    for (const std::string& type : node_recents()) {
        if (const script::PaletteEntry* e = palette.find(type)) rows.push_back(static_cast<u32>(e - palette.entries().data()));
    }
    node_rows(s, palette.entries(), rows, true);
    ImGui::TreePop();
}

void draw_nodes_tab(Shell& s) {
    const script::NodePalette* palette = editor_palette();
    if (palette == nullptr) {
        if (editor_palette_reading()) return kit::TextDisabled("Reading the list of nodes...");
        kit::TextWrapped("The list of nodes is missing. Installing the editor again brings it back.");
        return;
    }
    ImGui::SetNextItemWidth(std::max(ImGui::GetContentRegionAvail().x - px(92), px(80)));
    kit::SearchField("##find_node", page().search.data(), page().search.size(), "Find a node");
    ImGui::SameLine();
    draw_node_filter();
    const NodeList& l = node_list(*palette);
    const auto      entries = palette->entries();
    ImGui::BeginChild("##nodes");
    if (l.text.empty()) {
        draw_parts_group(s);
        if (l.filters.kind == script::PaletteKind::All) draw_recent_group(s, *palette);
        for (std::size_t g = 0; g < kGroups.size(); ++g) {
            if (l.groups[g].empty()) continue;
            const ImGuiTreeNodeFlags open = g == 0 ? ImGuiTreeNodeFlags_DefaultOpen : ImGuiTreeNodeFlags_None;
            if (!kit::TreeNodeEx(kit::label(kGroups[g]), open | ImGuiTreeNodeFlags_SpanAvailWidth)) continue;
            node_rows(s, entries, l.groups[g], true);
            ImGui::TreePop();
        }
    } else if (l.found.empty() && l.closed.empty()) {
        kit::TextDisabled("Nothing found. Try another word.");
    } else {
        node_rows(s, entries, l.found, true);
    }
    if (!l.closed.empty()) {
        const std::string title = "Can't be used yet (" + std::to_string(l.closed.size()) + ")###closed";
        if (kit::TreeNodeEx(kit::label(title.c_str()), ImGuiTreeNodeFlags_SpanAvailWidth)) {
            node_rows(s, entries, l.closed, false);
            ImGui::TreePop();
        }
    }
    ImGui::EndChild();
}

// ---- The list of scripts

bool script_row(const char* icon, const std::string& name, const std::string& where, bool selected) {
    const bool clicked = kit::ListRow("##script", ui::shown_text(name), {.icon = ui::shown_text(icon), .selected = selected});
    if (!where.empty() && ImGui::IsItemHovered()) kit::SetTooltip(kit::format("%s", where.c_str()));
    return clicked;
}

std::string hosts_text(Shell& s, const StockRow& row) {
    if (row.hosts.size() == 1) return object_name(s, row.hosts.front());
    return std::to_string(row.hosts.size()) + " objects";
}

// The object in Details, or why the script can't also run on it.
std::string cannot_run_on_selected(Shell& s) {
    const std::optional<ActorId> object = selected_object(s);
    return object ? cannot_take_script(s, object) : std::string("Click an object in the map first.");
}

void run_on_selected(Shell& s, const std::string& name) {
    std::string why = cannot_run_on_selected(s);
    if (why.empty()) why = also_run_script_on(s, name, *selected_object(s));
    say(s, why);
}

std::vector<ActorId> hosts_of(Shell& s, u64 key) {
    std::vector<ActorId> hosts;
    for (const OwnOn& on : scripts(s).attached) {
        if (on.key == key) hosts.push_back(on.actor);
    }
    return hosts;
}

enum class RowAsk : u8 { None, Show, RunOnSelected, OwnCopy, Switch };

void answer_row(Shell& s, RowAsk asked, u64 key);

RowAsk own_row_menu(Shell& s, u64 key) {
    RowAsk asked = RowAsk::None;
    if (!ImGui::BeginPopupContextItem("##row_menu")) return asked;
    const std::string why = cannot_run_on_selected(s);
    if (kit::MenuItem(ICON_LC_LINK "  Run on the selected object too", nullptr, false, kit::enabled_unless(ui::shown_text(why)))) asked = RowAsk::RunOnSelected;
    if (kit::MenuItem(ICON_LC_MOUSE_POINTER_CLICK "  Show what runs it")) asked = RowAsk::Show;
    if (const std::string* name = own_name(s, key)) copy_menu_item(ICON_LC_COPY "  Copy name", ClipboardData(*name));
    ImGui::EndPopup();
    return asked;
}

RowAsk stock_row_menu(const StockRow& row) {
    RowAsk asked = RowAsk::None;
    if (!ImGui::BeginPopupContextItem("##row_menu")) return asked;
    if (kit::MenuItem(ICON_LC_MOUSE_POINTER_CLICK "  Show what runs it")) asked = RowAsk::Show;
    if (kit::MenuItem(ICON_LC_COPY_PLUS "  Make my own copy")) asked = RowAsk::OwnCopy;
    if (kit::MenuItem(ui::shown_text(row.on ? ICON_LC_POWER_OFF "  Switch it off for this map" : ICON_LC_POWER "  Switch it back on"))) asked = RowAsk::Switch;
    ImGui::Separator();
    std::array<char, 17> id{};
    std::snprintf(id.data(), id.size(), "%016llx", static_cast<unsigned long long>(row.asset));
    copy_menu_item(ICON_LC_COPY "  Copy name", ClipboardData(row.title));
    copy_menu_item(ICON_LC_COPY "  Copy asset id", ClipboardData(std::string(id.data())));
    ImGui::EndPopup();
    return asked;
}

void draw_scripts_tab(Shell& s, u64 open) {
    if (kit::Button(ICON_LC_PLUS " New script")) open_new_script(s, std::nullopt);
    script_page_search(s);
    const ScriptIndex& all = scripts(s);
    std::optional<u64> go;
    RowAsk             asked = RowAsk::None;
    u64                asked_of = 0;
    const auto ask_of = [&](RowAsk what, u64 key) {
        if (what != RowAsk::None) asked = what, asked_of = key;
    };
    ImGui::BeginChild("##scripts");
    int id = 0;
    for (const ScriptRow& row : all.own) {
        ImGui::PushID(id++);
        const auto        on = std::ranges::count(all.attached, row.key, &OwnOn::key);
        const std::string where = on > 1 ? "Runs on " + std::to_string(on) + " objects" : row.runs_on ? "Runs on " + object_name(s, *row.runs_on) : std::string();
        if (script_row(ICON_LC_WORKFLOW, row.name, where.empty() ? row.name : row.name + ". " + where, row.key == open)) go = row.key;
        ask_of(own_row_menu(s, row.key), row.key);
        ImGui::PopID();
    }
    if (!all.stock.empty()) kit::GroupLabel("The game's own scripts");
    for (const StockRow& row : all.stock) {
        ImGui::PushID(id++);
        if (script_row(row.on ? ICON_LC_FILE_CODE : ICON_LC_POWER_OFF, row.title, (row.on ? "Runs on " : "Switched off on ") + hosts_text(s, row), row.asset == open))
            go = row.asset;
        ask_of(stock_row_menu(row), row.asset);
        ImGui::PopID();
    }
    ImGui::EndChild();
    if (go) open_workspace(s, kPage, *go);
    if (asked != RowAsk::None) answer_row(s, asked, asked_of);
}

// ---- One of the game's own scripts

bool has_small_edits(Shell& s, u64 asset) {
    const model::Document& doc = s.controller.document();
    return !script::stock_edits_of(doc, asset).empty() || std::ranges::any_of(doc.script_const_edits, [&](const auto& e) { return e.asset == asset; });
}

void ask_own_copy(Shell& s, u64 asset) {
    const ui::StockScriptEntry* e = stock_script_entry(s, asset);
    const StockRow*             row = stock_row(s, asset);
    if (e == nullptr || row == nullptr) return;
    if (e->lifting) return message(s, "Still reading this script from the game. Try again in a moment.");
    if (!e->openable) return message(s, kLimited);
    AskSpec question;
    question.title = "Make your own copy?";
    question.text = "This makes your own copy of the script. It needs the script tools to export.";
    if (has_small_edits(s, asset)) question.text += " Your changes to it come along.";
    if (row->hosts.size() > 1) question.text += " The copy runs on all " + std::to_string(row->hosts.size()) + " objects that run this script.";
    question.yes = "Make a copy";
    question.on_yes = [asset](Shell& shell, const std::string&) {
        std::string       why;
        const std::string name = own_copy_of_stock(shell, asset, why);
        if (name.empty()) return say(shell, why);
        close_workspace(shell, kPage, asset);
        open_workspace(shell, kPage, key_of(name));
    };
    ask(s, std::move(question));
}

// What the script's objects set for it, to look at. Details is where it is changed.
void draw_values_section(Shell& s, std::span<const ActorId> objects, u64 asset) {
    if (objects.empty() || !script_has_values(s, objects, asset)) return;
    if (!begin_section("script.on_objects", ui::shown_text(objects.size() == 1 ? "Values on its object" : "Values on its objects"), nullptr, true)) return;
    const bool go = kit::Button(ICON_LC_PENCIL " Change in Details", kit::Kind::Secondary, kit::Size::Sm, "ux6.values_change");
    draw_script_values_read_only(s, objects, asset);
    end_section();
    if (!go) return;
    s.controller.select(objects, ui::SelectMode::Replace);
    open_details(s, "script");
}

// Switching off a script that runs the game mode asks first.
void switch_script(Shell& s, const StockRow& row, const ui::StockScriptEntry* e) {
    const std::string loses = row.on && e != nullptr ? ui::switch_off_warning(*e) : std::string();
    if (loses.empty()) return say(s, switch_stock_script(s, row.asset, !row.on));
    AskSpec question;
    question.title = "Switch this script off?";
    question.text = loses;
    question.yes = "Switch it off";
    question.on_yes = [asset = row.asset](Shell& shell, const std::string&) { say(shell, switch_stock_script(shell, asset, false)); };
    ask(s, std::move(question));
}

void answer_row(Shell& s, RowAsk asked, u64 key) {
    const std::string* own = own_name(s, key);
    const StockRow*    row = own == nullptr ? stock_row(s, key) : nullptr;
    if (own != nullptr && asked == RowAsk::RunOnSelected) return run_on_selected(s, std::string(*own));
    if (asked == RowAsk::Show) {
        const std::vector<ActorId> hosts = row != nullptr ? row->hosts : hosts_of(s, key);
        return hosts.empty() ? message(s, "Nothing in this map runs it.") : show_in_map(s, hosts);
    }
    if (row == nullptr) return;
    if (asked == RowAsk::OwnCopy) ask_own_copy(s, key);
    if (asked == RowAsk::Switch) switch_script(s, StockRow(*row), stock_script_entry(s, key));
}

// Each object on a line of its own; a click shows it in the map.
void draw_host_list(Shell& s, const std::vector<ActorId>& hosts) {
    const float rows = std::min(static_cast<float>(hosts.size()), 6.0f);
    std::optional<ActorId> go;
    if (ImGui::BeginChild("##hosts", {0, rows * ImGui::GetTextLineHeightWithSpacing() + px(8)}, ImGuiChildFlags_Borders)) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(hosts.size()));
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const ActorId id = hosts[static_cast<std::size_t>(i)];
                ImGui::PushID(i);
                if (kit::Selectable(kit::label(object_name(s, id).c_str()))) go = id;
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    if (go) show_in_map(s, std::span<const ActorId>(&*go, 1));
}

void draw_stock_details(Shell& s, const StockRow& row) {
    ImGui::PushTextWrapPos(0.0f);
    kit::PageHeading(ui::shown_text(row.title));
    ImGui::PopTextWrapPos();
    kit::TextWrapped("One of the game's own scripts. Right-click a step to skip it, and drag from a step's exit to change what runs next.");
    if (!begin_section("script.this", "This script", nullptr, true)) return;
    const ui::StockScriptEntry* e = stock_script_entry(s, row.asset);
    if (e != nullptr && !e->functions.empty()) {
        std::string does = "What it does: ";
        for (std::size_t i = 0; i < e->functions.size(); ++i) does += (i ? ", " : "") + ui::friendly_label(e->functions[i]);
        kit::TextWrapped(kit::format("%s", does.c_str()));
    }
    if (e != nullptr) {
        const std::string_view kind = ui::category_label(e->category);
        kit::TextDisabled(kit::format("%.*s", static_cast<int>(kind.size()), kind.data()));
        if (e->nodes != 0) kit::TextDisabled(kit::format("%u steps, %.1f values on each object", e->nodes, e->values_per_row));
    }
    draw_stock_loose_toggle(s, row.asset);
    kit::Text(kit::format("Runs on %s", hosts_text(s, row).c_str()));
    ImGui::SameLine();
    if (kit::Button("Show in map", kit::Kind::Tertiary, kit::Size::Sm)) show_in_map(s, row.hosts);
    if (row.hosts.size() > 1) {
        kit::TextWrapped(kit::format("A change here changes all %zu.", row.hosts.size()));
        draw_host_list(s, row.hosts);
    }
    if (kit::Button("Make my own copy")) ask_own_copy(s, row.asset);
    if (kit::Button(ui::shown_text(row.on ? "Switch it off for this map" : "Switch it back on"))) switch_script(s, row, e);
    if (row.on && !scripts(s).names.empty() && kit::Button("Replace it with my script")) {
        ChooseSpec spec;
        spec.title = "Pick your script";
        for (const auto& [key, name] : scripts(s).names) spec.rows.push_back({.key = key, .name = name, .icon = ICON_LC_WORKFLOW});
        spec.on_pick = [asset = row.asset](Shell& shell, u64 key) {
            if (const std::string* name = own_name(shell, key)) say(shell, replace_stock_with(shell, asset, std::string(*name)));
        };
        choose(s, std::move(spec));
    }
    end_section();
    if (row.on) draw_values_section(s, row.hosts, row.asset);
}

void draw_stock_centre(Shell& s, const StockRow& row) {
    const ui::StockScriptEntry* e = stock_script_entry(s, row.asset);
    if (e != nullptr && !e->openable && !e->lifting) {
        kit::TextWrapped(kit::text(kLimited));
        if (kit::TreeNodeEx(kit::label("Details"))) {
            copyable_wrapped("##reason", e->not_openable);
            if (e->lifted && ui::stock_lift_needs_compiler(*e->lifted) && kit::Button("Set up the script tools")) open_first_run_at_toolchain();
            ImGui::TreePop();
        }
    }
    std::string why;
    if (!draw_stock_script(s, row.asset, why)) {
        kit::EmptyState(ICON_LC_FILE_CODE, "This script can't be shown", "You can still switch it off or replace it, on the right.");
        copyable_wrapped("##why", why);
    }
}

// ---- The page

std::string page_title(Shell& s, u64 key) {
    if (const std::string* name = own_name(s, key)) return *name;
    const StockRow* row = stock_row(s, key);
    return row != nullptr ? row->title : std::string();
}

void draw_left(Shell& s, u64 key) {
    int& tab = page().tab;
    if (kit::BeginSegmented("##tabs")) {
        if (kit::SegmentButton("Nodes", tab == 0)) tab = 0;
        if (kit::SegmentButton("Scripts", tab == 1)) tab = 1;
        if (kit::SegmentButton("Events", tab == 2)) tab = 2;
        kit::EndSegmented();
    }
    if (tab == 0) draw_nodes_tab(s);
    else if (tab == 1) draw_scripts_tab(s, key);
    else draw_events_list(s);
}

// One line under the canvas: the problems, or why the script can't be made into a game file.
void draw_problem_line(Shell& s) {
    if (script_page_exporting()) return;
    const ScriptPageState now = script_page_state();
    const std::string     failed(now.build_error.substr(0, now.build_error.find('\n')));
    if (!now.flash.empty()) {
        kit::TextColored(to_vec4(tok::warn), kit::format("%s", std::string(now.flash).c_str()));
    } else if (now.problems != 0) {
        const std::string line = ICON_LC_TRIANGLE_ALERT "  " + std::to_string(now.problems) + (now.problems == 1 ? " problem" : " problems");
        if (kit::Selectable(kit::label(line.c_str()))) ImGui::OpenPopup("##problems");
    } else if (!failed.empty()) {
        if (kit::Selectable(kit::label((ICON_LC_TRIANGLE_ALERT "  " + failed).c_str()))) ImGui::OpenPopup("##build");
    } else {
        kit::TextColored(to_vec4(tok::ok), ICON_LC_CIRCLE_CHECK);
        ImGui::SameLine();
        kit::TextDisabled("No problems in this script");
    }
    ImGui::SetNextWindowSizeConstraints({px(420), 0}, {px(720), px(420)});
    if (ImGui::BeginPopup("##problems")) {
        script_page_problems(s);
        ImGui::EndPopup();
    }
    ImGui::SetNextWindowSizeConstraints({px(420), 0}, {px(720), px(420)});
    if (ImGui::BeginPopup("##build")) {
        kit::TextWrapped(kit::format("%s", failed.c_str()));
        if (kit::Button("Copy details")) kit::SetClipboard(ClipboardData(std::string(now.build_error)));
        ImGui::SameLine();
        if (kit::Button("Set up the script tools")) open_first_run_at_toolchain();
        if (kit::TreeNodeEx(kit::label("Details"))) {
            copyable_wrapped("##raw", now.build_error);
            ImGui::TreePop();
        }
        ImGui::EndPopup();
    }
}

void draw_centre(Shell& s, u64 key) {
    Page&              p = page();
    const std::string* name = own_name(s, key);
    p.stock = name == nullptr;
    p.name = name != nullptr ? *name : std::string();
    if (p.stock) {
        if (const StockRow* row = stock_row(s, key)) draw_stock_centre(s, StockRow(*row));
        return;
    }
    if (!script_page_show(s, p.name)) return;
    ImGui::BeginChild("##canvas", {0, -(ImGui::GetFrameHeight() + px(6))}, 0, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    script_page_canvas(s);
    ImGui::EndChild();
    draw_problem_line(s);
}

void run_on_something_else(Shell& s) {
    constexpr u64 kWholeMap = ~u64{0};
    ChooseSpec    spec;
    spec.title = "Run it on";
    spec.rows.push_back({.key = kWholeMap, .name = "The whole map", .icon = ICON_LC_GLOBE});
    for (ChooseRow& row : object_rows(s)) spec.rows.push_back(std::move(row));
    spec.on_pick = [name = page().name](Shell& shell, u64 key) {
        const std::optional<ActorId> object = key == kWholeMap ? std::nullopt : std::optional(actor_of(key));
        std::string                  why = cannot_take_script(shell, object);
        if (why.empty()) why = run_script_on(shell, name, object);
        say(shell, why);
    };
    choose(s, std::move(spec));
}

void draw_this_script(Shell& s, u64 key) {
    const std::optional<ActorId> host = scripts(s).host;
    bool                         runs = false;
    std::optional<ActorId>       take_off;
    for (const auto& [actor, script, asset] : std::vector(scripts(s).attached)) {
        if (script != key) continue;
        runs = true;
        ImGui::PushID(static_cast<int>(actor));
        ImGui::AlignTextToFramePadding();
        kit::Text(kit::format("Runs on %s", host == actor ? "the whole map" : object_name(s, actor).c_str()));
        if (host != actor) {
            ImGui::SameLine();
            if (kit::Button("Show in map", kit::Kind::Tertiary, kit::Size::Sm)) show_in_map(s, std::span<const ActorId>(&actor, 1));
        }
        ImGui::SameLine();
        if (kit::Button("Take it off", kit::Kind::Tertiary, kit::Size::Sm)) take_off = actor;
        ImGui::PopID();
    }
    if (!runs) kit::TextWrapped("It runs on nothing yet, so it does nothing in the game.");
    if (kit::Button(ui::shown_text(runs ? "Run it on something else" : "Pick what runs it"))) run_on_something_else(s);
    const std::string why = cannot_run_on_selected(s);
    if (kit::Button("Run on the selected object too", kit::Kind::Secondary, kit::Size::Md, nullptr, ui::shown_text(why))) run_on_selected(s, page().name);
    if (take_off) say(s, take_script_off(s, page().name, *take_off));
}

// A copy of a game script keeps what each object set for the original.
void draw_own_values(Shell& s, u64 key) {
    std::vector<ActorId> objects;
    u64                  asset = 0;
    for (const OwnOn& on : scripts(s).attached) {
        if (on.key != key) continue;
        objects.push_back(on.actor);
        asset = on.asset;
    }
    draw_values_section(s, objects, asset);
}

void draw_details(Shell& s, u64 key) {
    const std::string* name = own_name(s, key);
    if (name == nullptr) {
        if (const StockRow* row = stock_row(s, key)) draw_stock_details(s, StockRow(*row));
        return;
    }
    if (!script_page_show(s, *name)) return;
    const ScriptPageState       now = script_page_state();
    const script::NodePalette*  palette = editor_palette();
    const script::PaletteEntry* e = now.node != nullptr && palette != nullptr ? palette->find(now.node->type) : nullptr;
    if (now.node != nullptr) {
        kit::PageHeading(ui::shown_text(ICON_LC_WORKFLOW "  " + (e != nullptr ? std::string(node_label(*e->info)) : std::string("A step from the game"))));
        if (e != nullptr && !e->summary.empty()) kit::TextWrapped(kit::format("%s", e->summary.c_str()));
        if (e != nullptr && !e->info->unsupported.empty()) kit::TextColored(to_vec4(tok::warn), "This node can't be used yet.");
        if (begin_section("script.settings", "Settings", nullptr, true)) {
            script_page_node_settings(s);
            end_section();
        }
    } else {
        kit::PageHeading(ui::shown_text(*name));
        kit::TextDisabled("Click a step to change its settings.");
    }
    if (page().why) script_page_why(s);
    if (now.problems != 0 && begin_section("script.problems", "Problems", ui::shown_text(std::to_string(now.problems)), true)) {
        script_page_problems(s);
        end_section();
    }
    if (begin_section("script.this", "This script", nullptr, true)) {
        draw_this_script(s, key);
        end_section();
    }
    draw_own_values(s, key);
    const std::size_t values = now.graph ? now.graph->variables.size() : 0;
    if (begin_section("script.values", "Values it remembers", ui::shown_text(values == 0 ? std::string("None") : std::to_string(values)), true)) {
        script_page_values(s);
        end_section();
    }
}

const WorkspaceRegistration kScriptPage{{.id = kPage, .icon = ICON_LC_WORKFLOW, .bar = Bar::Script, .title = page_title, .left = draw_left,
                                         .centre = draw_centre, .details = draw_details, .left_name = "Nodes and scripts", .details_name = "Step settings"}};

// The window beside the map: the same page, and while none is open the list of scripts.
const ToolWindowRegistration kScriptWindow{{.id = kPage, .title = "Script", .icon = ICON_LC_WORKFLOW, .group = kToolsEdit, .order = 1, .size = {1080, 700},
                                             .least = {480, 320}, .body = [](Shell& s) { draw_scripts_tab(s, 0); }, .workspace = kPage}};

// ---- The bar

const char* needs_own(const Shell&) { return page().stock ? "Make your own copy of this script first" : nullptr; }

void add_node(Shell& s) {
    if (page().stock) return ask_own_copy(s, current_page().key);
    script_page_add_node();
}

void fit(Shell&) {
    if (page().stock) fit_stock_script();
    else script_page_fit();
}

void ask_part_name(Shell& s) {
    AskSpec question;
    question.title = "Save as a ready-made part";
    question.text = "Saves the selected steps, or the whole script when none are selected.";
    question.yes = "Save";
    question.name = page().name;
    question.refuse = [](Shell&, const std::string& name) { return std::string(name.empty() ? "Type a name." : ""); };
    question.on_yes = [](Shell& shell, const std::string& name) { script_page_save_part(shell, name); };
    ask(s, std::move(question));
}

bool script_tools_ready() {
    const script::ToolchainReport* tools = toolchain_report();
    return tools != nullptr && tools->state == script::ToolchainState::Ready;
}

const char* cannot_check_scripts(const Shell& s) {
    if (!script_tools_ready()) return "This needs the script tools: the row below.";
    return needs_first_run(s) ? "This needs the unpacked game files: File, Settings, Game." : nullptr;
}

// It runs beside the editor's work. What it finds holds until the editor or the game files change.
void script_check_entries(std::vector<MenuEntry>& out) {
    using State = ui::ProofCensusStatus::State;
    static ui::ProofCensusStatus check;
    ui::proof_census_status(check);
    if (check.state == State::Checking || check.state == State::Running) {
        out.push_back({.icon = ICON_LC_SQUARE, .label = "Stop checking the game's scripts (" + std::to_string(check.percent) + "% done)",
                       .run = [](Shell&) { ui::cancel_proof_census(); }, .tip = "bar.script.check"});
    } else {
        out.push_back({.icon = ICON_LC_LIST_CHECKS, .label = "Check the game's scripts", .run = [](Shell& s) {
            ui::restart_proof_census();
            ui::request_proof_census(s.settings.corpus, true);
        }, .unavailable = cannot_check_scripts, .checked = [](const Shell&) { return ui::script_proof_known(); }, .tip = "bar.script.check"});
    }
    if (check.state == State::Failed) out.push_back({.label = "Why the last check failed", .run = [](Shell& s) { message(s, check.detail); }});
    if (!script_tools_ready()) out.push_back({.icon = ICON_LC_DOWNLOAD, .label = "Set up the script tools", .run = offer_script_tools, .tip = "bar.script.tools"});
}

void more_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.icon = ICON_LC_PUZZLE, .label = "Add a ready-made part", .run = pick_part, .unavailable = needs_own});
    out.push_back({.icon = ICON_LC_SAVE, .label = "Save as a ready-made part", .run = ask_part_name, .unavailable = needs_own});
    out.push_back({});
    script_check_entries(out);
}

void file_entries(Shell&, std::vector<MenuEntry>& out) {
    out.push_back({.icon = ICON_LC_FILE_DOWN, .label = "Save the script as a file", .run = script_page_save_file, .unavailable = needs_own});
    out.push_back({.icon = ICON_LC_FILE_UP, .label = "Load a script file into this one", .run = script_page_load_file, .unavailable = needs_own});
}

// The object in Details runs this script. Null when there is none.
std::optional<ActorId> selected_host(Shell& s) {
    const std::optional<ActorId> object = selected_object(s);
    const std::vector<ActorId>   hosts = hosts_of(s, key_of(page().name));
    return object && std::ranges::find(hosts, *object) != hosts.end() ? object : std::nullopt;
}

void run_entries(Shell& s, std::vector<MenuEntry>& out) {
    static std::string why;   // the rows ask for it while the dropdown is open
    why = cannot_run_on_selected(s);
    out.push_back({.icon = ICON_LC_LINK, .label = "Run on the selected object too", .run = [](Shell& shell) { run_on_selected(shell, page().name); },
                   .unavailable = [](const Shell&) { return why.c_str(); }});
    if (selected_host(s)) {
        out.push_back({.icon = ICON_LC_UNLINK, .label = "Take it off the selected object", .run = [](Shell& shell) {
            if (const std::optional<ActorId> host = selected_host(shell)) say(shell, take_script_off(shell, page().name, *host));
        }});
    }
    out.push_back({.icon = ICON_LC_GLOBE, .label = "Run on the whole map too", .run = [](Shell& shell) {
        const std::optional<ActorId> map = shell.session().level_script_host();
        say(shell, map ? also_run_script_on(shell, page().name, *map) : std::string("Put an object in the map first."));
    }});
    out.push_back({.icon = ICON_LC_BOX, .label = "Run it on something else...", .run = run_on_something_else});
}

const BarRegistration kAdd{{.id = "bar.script.add", .bar = Bar::Script, .group = 0, .order = 1, .icon = ICON_LC_PLUS, .label = "Add node", .run = add_node}};
const BarRegistration kComment{{.id = "bar.script.comment", .bar = Bar::Script, .group = 0, .order = 2, .icon = ICON_LC_MESSAGE_SQUARE, .label = "Comment",
                                .run = script_page_comment, .unavailable = needs_own}};
const BarRegistration kWhy{{.id = "bar.script.why", .bar = Bar::Script, .group = 1, .order = 1, .icon = ICON_LC_CIRCLE_QUESTION_MARK, .label = "Why didn't it run?",
                            .run = [](Shell&) { page().why = !page().why; }, .unavailable = needs_own, .checked = [](const Shell&) { return page().why; }}};
const BarRegistration kRuns{{.id = "bar.script.runs", .bar = Bar::Script, .group = 1, .order = 2, .icon = ICON_LC_LINK, .label = "Runs on",
                             .entries = run_entries, .unavailable = needs_own}};
const BarRegistration kPins{{.id = "bar.script.pins", .bar = Bar::Script, .group = 2, .order = 3, .icon = ICON_LC_EYE_OFF, .label = "Hide unused pins",
                             .run = [](Shell&) { set_graph_view_hide_unwired(page().name, !graph_view_hide_unwired(page().name)); },
                             .unavailable = needs_own, .checked = [](const Shell&) { return graph_view_hide_unwired(page().name); }}};
const BarRegistration kFile{{.id = "bar.script.file", .bar = Bar::Script, .group = 3, .order = 1, .icon = ICON_LC_FILE_CODE, .label = "Script file",
                             .entries = file_entries, .unavailable = needs_own}};
const BarRegistration kTidy{{.id = "bar.script.tidy", .bar = Bar::Script, .group = 2, .order = 1, .icon = ICON_LC_LAYOUT_GRID, .label = "Tidy up",
                             .run = script_page_tidy, .unavailable = needs_own}};
const BarRegistration kFit{{.id = "bar.script.fit", .bar = Bar::Script, .group = 2, .order = 2, .icon = ICON_LC_MAXIMIZE, .label = "Fit in window", .run = fit}};
const BarRegistration kMore{{.id = "bar.script.more", .bar = Bar::Script, .group = 3, .order = 2, .icon = ICON_LC_ELLIPSIS, .label = "More", .entries = more_entries}};

// ---- The scripts on the selected objects

struct ObjectScript {
    std::string name;
    u64         key{}, asset{};
    bool        own{}, on{};
};

// Those that every object runs. Worked out again only when the scripts or the objects change.
const std::vector<ObjectScript>& shared_scripts(Shell& s, std::span<const ActorId> objects) {
    static std::vector<ObjectScript> rows;
    static std::vector<ActorId>      shown;
    static u64                       serial = 0;
    const ScriptIndex&               all = scripts(s);
    if (serial == all.serial && std::ranges::equal(shown, objects)) return rows;
    serial = all.serial;
    shown.assign(objects.begin(), objects.end());
    rows.clear();
    const std::unordered_set<u32> wanted = [&] {
        std::unordered_set<u32> ids;
        for (const ActorId id : objects) ids.insert(static_cast<u32>(id));
        return ids;
    }();
    std::vector<std::pair<OwnOn, std::unordered_set<u32>>> own;
    for (const OwnOn& on : all.attached) {
        if (!wanted.contains(static_cast<u32>(on.actor))) continue;
        auto at = std::ranges::find_if(own, [&](const auto& row) { return row.first.key == on.key; });
        if (at == own.end()) at = own.insert(own.end(), {on, {}});
        at->second.insert(static_cast<u32>(on.actor));
    }
    for (const auto& [on, runs_on] : own)
        if (runs_on.size() == wanted.size()) rows.push_back({all.names.at(on.key), on.key, on.asset, true, true});
    for (const StockRow& row : all.stock) {
        const auto here = std::ranges::count_if(row.hosts, [&](ActorId id) { return wanted.contains(static_cast<u32>(id)); });
        if (static_cast<std::size_t>(here) == wanted.size()) rows.push_back({row.title, row.asset, row.asset, false, row.on});
    }
    return rows;
}

}  // namespace

// ---- What the other parts ask (ux6_parts.hpp)

std::span<const ScriptRow> list_scripts(Shell& s) { return scripts(s).own; }

std::span<const ScriptStarter> script_starters(Shell& s) {
    static std::vector<ScriptStarter> rows;
    static std::optional<std::string> family;
    const std::string                 now = graph_panel_gametype(s);
    if (family == now) return rows;
    family = now;
    rows.clear();
    for (const script::StarterOffer& offer : offers(s, false)) {
        if (offer.available) rows.push_back({offer.starter->key, offer.starter->title, offer.sentence, ICON_LC_WORKFLOW});
    }
    return rows;
}

bool create_script_for(Shell& s, std::optional<ActorId> object, const std::string& key) {
    std::string            why = cannot_take_script(s, object);
    const script::Starter* starter = nullptr;
    if (why.empty() && !key.empty()) {
        starter = offered(s, false, key);
        if (starter == nullptr) why = "That ready-made script can't be used on this kind of map.";
    }
    if (why.empty() && starter != nullptr && !starter->params.empty()) {
        open_new_script(s, object, starter);
        return true;
    }
    if (why.empty() && make_and_open(s, object, starter, {}, why)) return true;
    message(s, why);
    return false;
}

bool open_script_page(Shell& s, const std::string& name) {
    const u64 key = key_of(name);
    if (own_name(s, key) == nullptr) return false;
    open_workspace(s, kPage, key);
    return true;
}

// The Events tab, on the script in front, else the last one shown, else any the map has.
void open_events_page(Shell& s) {
    page().tab = 2;
    if (current_page().id == kPage || open_script_page(s, graph_panel_focus_target().first)) return;
    const ScriptIndex& all = scripts(s);
    if (!all.own.empty()) open_workspace(s, kPage, all.own.front().key);
    else if (!all.stock.empty()) open_workspace(s, kPage, all.stock.front().asset);
    else message(s, "This map has no scripts yet, so it has no events.");
}

void draw_object_scripts(Shell& s, std::span<const ActorId> objects, bool locked) {
    own_window_button(s, kPage);
    const bool                      one = objects.size() == 1;
    const std::vector<ObjectScript> rows = shared_scripts(s, objects);   // a copy: an edit below reads them again
    std::optional<u64>              open;
    std::string                     remove;
    for (const ObjectScript& row : rows) {
        ImGui::PushID(static_cast<int>(&row - rows.data()));
        ImGui::BeginGroup();
        ImGui::AlignTextToFramePadding();
        kit::TextUnformatted(kit::text(row.name.c_str()));
        ImGui::SameLine();
        if (kit::Button("Edit", kit::Kind::Secondary, kit::Size::Sm, "ux6.script_edit")) open = row.key;
        if (one && row.own) {
            ImGui::SameLine();
            if (kit::Button("Take it off", kit::Kind::Tertiary, kit::Size::Sm, nullptr, ui::shown_text(locked ? "This object is locked." : nullptr))) remove = row.name;
        }
        if (row.on) draw_script_values(s, objects, row.asset, locked);
        else kit::TextDisabled("Switched off for this map.");
        ImGui::EndGroup();
        if (row.on) script_values_menu(s, objects, row.asset, row.name, locked);
        ImGui::PopID();
    }
    if (rows.empty()) kit::TextDisabled(kit::text(one ? "No script on this object." : "These objects have no script in common."));
    if (one && kit::Button(ICON_LC_PLUS " Add script")) {
        if (const std::string why = cannot_take_script(s, objects.front()); !why.empty()) message(s, why);
        else open_new_script(s, objects.front());
    }
    if (!remove.empty()) say(s, take_script_off(s, remove, objects.front()));
    if (open) open_workspace(s, kPage, *open);
}

}  // namespace echo::shell
