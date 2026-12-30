#include "script_values.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <imgui.h>
#include <lucide_icons.h>

#include <echo/persistence/edit_ops.hpp>
#include <echo/scripting/graph_commands.hpp>
#include <echo/scripting/script_schema.hpp>
#include <ui/event_xref.hpp>
#include <ui/finding_text.hpp>
#include <ui/light_defaults.hpp>
#include <ui/quest_value_reach.hpp>
#include <ui/script_defaults.hpp>
#include <ui/script_instances.hpp>
#include <ui/shell_layout.hpp>
#include <ui/symbol_choices.hpp>
#include <ui/views.hpp>

#include "colour_field.hpp"
#include "editors/script_component_editor.hpp"
#include "inspector_bodies.hpp"
#include "panels.hpp"
#include "shell.hpp"
#include "theme.hpp"
#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {
namespace {

using script::ParamUsage;
using script::ScriptParam;
using script::ScriptParamValue;
using ui::script_card::RowKind;

// One object's value: a row it stores, or the script's own value where it stores none.
struct Holder {
    ActorId          object{};
    Symbol64         instance{};
    script::ParamKey key;
    ScriptParamValue value;
    bool             stored{};
    std::optional<ScriptParamValue> reset;           // what Reset puts back; none: not known
    bool                            reset_removes{};   // going back to it means the object stores nothing
};

struct Value {
    std::string         label;
    std::string         tip;
    const char*         unit{""};   // only where it is proven
    RowKind             kind{};
    ParamUsage          usage{};
    std::string         why_not;   // why it can only be looked at; empty when it can be changed
    std::vector<Holder> held;      // the last picked object first
};

// One copy of the script on the last picked object, with the same copy on the others.
struct Copy {
    bool               starts_on{};
    std::vector<Value> named, unnamed;
    std::vector<Value> left_to_script, changed_by_script;   // no picked object stores them
    std::vector<Value> fixed;
};

// The game's own levels, to tell what a value was.
struct Game {
    std::shared_ptr<const ui::StockScriptValues> values;
    std::string                                  level;
};

struct Read {
    u64                 generation{}, revision{}, scripts{}, defaults{}, asset{};
    std::vector<ActorId> objects;
    std::vector<Copy>    copies;
};

// ---- Names and units

struct Word {
    std::string_view raw, plain;
};
constexpr Word kWords[] = {
    {"cd", "cooldown"}, {"dur", "duration"}, {"trans", "transition"}, {"pos", "position"},   {"ori", "rotation"},
    {"aoe", "blast"},   {"fx", "effect"},    {"btn", "button"},       {"vis", "visibility"}, {"smoothtime", "smoothing time"},
    {"teamid", "team"}, {"dist", "distance"}, {"evt", "event"},       {"vol", "volume"},     {"idx", "number"},
    {"init", "first"},  {"prev", "previous"}, {"dims", "size"},
};

std::vector<std::string> words_of(std::string_view label) {
    std::vector<std::string> out;
    while (!label.empty()) {
        const std::size_t end = std::min(label.find(' '), label.size());
        if (end != 0) out.emplace_back(label.substr(0, end));
        label.remove_prefix(std::min(end + 1, label.size()));
    }
    for (std::string& word : out) std::ranges::transform(word, word.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return out;
}

std::string plain_label(const std::vector<std::string>& words) {
    std::string out;
    for (const std::string& word : words) {
        if (out.empty() && word == "is" && words.size() > 1) continue;   // "Is enable volume" is the switch "Enable volume"
        const auto known = std::ranges::find(kWords, std::string_view(word), &Word::raw);
        out += (out.empty() ? "" : " ") + (known != std::end(kWords) ? std::string(known->plain) : word);
    }
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') out[0] = static_cast<char>(out[0] - 'a' + 'A');
    return out;
}

const char* unit_text(script::ParamUnit unit) {
    return unit == script::ParamUnit::Seconds ? "s" : unit == script::ParamUnit::Metres ? "m" : "";
}

// ---- Reading the objects

using View = script::ScriptInstanceView;

// Copy number `n` of the script on an object.
const View* copy_on(std::span<const View> views, u64 asset, std::size_t n) {
    for (const View& view : views)
        if (view.asset == asset && n-- == 0) return &view;
    return nullptr;
}

// The same value on another object. Two objects may store one variable in different ways.
const ScriptParam* same_on(const View& view, const ScriptParam& p) {
    const auto at = std::ranges::find_if(view.params, [&](const ScriptParam& o) {
        return p.variable != 0 ? o.table == p.table && o.variable == p.variable : script::key_of(o) == script::key_of(p);
    });
    return at != view.params.end() ? &*at : nullptr;
}

std::string why_fixed(const ScriptParam& p, const Value& v, std::size_t objects) {
    if (p.unused) return "This script doesn't use this value, so changing it would do nothing in the game.";
    if (!p.authorable) return p.why_not;
    if (v.held.size() < objects) return "Not all of these objects have this value.";
    if (p.table == script::ScriptTable::Connection) return "It links two parts of the game's scripts and can't be changed here yet.";
    if (p.table == script::ScriptTable::Symbol && v.kind == RowKind::Name) return "Names other than events and sounds can't be picked here yet.";
    return {};
}

// What Reset goes back to: the game's own value on an object of the game's, else the script's.
void find_reset(const model::Document& doc, const Game& game, u64 asset, const ScriptParam& p, Holder& h) {
    if (!h.stored || game.values == nullptr) return;
    const model::Actor* actor = model::find_actor(doc, h.object);
    const auto*         was = actor != nullptr ? game.values->find(game.level, static_cast<u64>(actor->nodeid), h.instance, asset) : nullptr;
    if (was != nullptr && was->twice(h.key)) return;
    if (actor != nullptr && game.values->levels_disagree(game.level, static_cast<u64>(actor->nodeid), h.instance, asset)) return;
    const ScriptParamValue* own = was != nullptr ? was->find(h.key) : nullptr;
    h.reset = own != nullptr ? std::optional(*own) : p.script_value;
    h.reset_removes = own == nullptr;
}

Value value_of(const model::Document& doc, const Game& game, const ui::script_card::CardRow& row, const ScriptParam& p, std::span<const View* const> on) {
    Value v{.label = plain_label(words_of(row.label)), .tip = row.tooltip, .unit = unit_text(p.unit), .kind = row.kind, .usage = p.usage};
    for (const View* view : on) {
        const ScriptParam* same = view == on.front() ? &p : same_on(*view, p);
        if (same == nullptr) continue;
        Holder& h = v.held.emplace_back(Holder{view->host, view->instance, script::key_of(*same), same->value, same->source == ScriptParam::Source::Row});
        find_reset(doc, game, view->asset, *same, h);
    }
    v.why_not = why_fixed(p, v, on.size());
    return v;
}

void add_value(Copy& copy, Value v, const ScriptParam& p, bool named) {
    if (!named) v.tip = "The game's files don't say what this value is for. Change it, then try it in the game.";
    const bool stored = std::ranges::any_of(v.held, &Holder::stored);
    if (!v.why_not.empty()) copy.fixed.push_back(std::move(v));
    else if (!stored) (p.written ? copy.changed_by_script : copy.left_to_script).push_back(std::move(v));
    else (named ? copy.named : copy.unnamed).push_back(std::move(v));
}

// Has the editor know the script's variables. The map's own scripts are read now, the game's when they arrive.
void read_script(Shell& s, u64 asset) {
    const auto& graphs = s.session().graphs();
    if (graphs != nullptr) {
        for (const script::Attached& a : script::attached_scripts(s.controller.document(), *graphs, s.session().export_map_name())) {
            if (a.asset != asset || !a.graph) continue;
            if (const auto graph = graphs->get(*a.graph)) script::publish_schema(script::schema_from_graph(asset, *graph));
            return;
        }
    }
    ui::request_script_schema(s.session().corpus(), asset);
}

void read_copies(const model::Document& doc, const Game& game, Read& r) {
    std::vector<std::vector<View>> all;
    all.reserve(r.objects.size());
    for (const ActorId id : r.objects) all.push_back(script::script_instances(doc, id));
    if (all.empty()) return;
    for (std::size_t n = 0; copy_on(all.front(), r.asset, n) != nullptr; ++n) {
        std::vector<const View*> on;
        for (const std::vector<View>& views : all)
            if (const View* view = copy_on(views, r.asset, n)) on.push_back(view);
        if (on.size() != all.size()) break;
        const ui::script_card::CardModel card = ui::script_card::card_model(doc, *on.front());
        Copy&                            copy = r.copies.emplace_back();
        copy.starts_on = on.front()->starts_enabled;
        for (const bool named : {true, false}) {
            for (const ui::script_card::CardRow& row : named ? card.named : card.unnamed) {
                const ScriptParam& p = on.front()->params[row.param];
                add_value(copy, value_of(doc, game, row, p, on), p, named);
            }
        }
    }
}

// Read again only after an edit, or when something of the game's has been read. The picked object's (Details) and the open
// script's (its page) are drawn in the same frame, so another object's doesn't push these out.
const Read& values(Shell& s, std::span<const ActorId> objects, u64 asset) {
    static std::vector<Read> kept;
    const u64                generation = s.controller.document_generation(), revision = s.controller.edit_revision(), defaults = ui::script_defaults_generation();
    // An edit in a script's own page doesn't raise the edit revision.
    const u64 scripts = s.session().graphs() != nullptr ? s.session().graphs()->revision() : 0;
    std::erase_if(kept, [&](const Read& r) { return r.generation != generation || r.revision != revision || r.scripts != scripts || r.defaults != defaults; });
    for (const Read& r : kept)
        if (r.asset == asset && std::ranges::equal(r.objects, objects)) return r;
    if (kept.size() == 64) kept.erase(kept.begin());
    Read& r = kept.emplace_back(Read{generation, revision, scripts, defaults, asset, {objects.begin(), objects.end()}, {}});
    read_script(s, asset);
    read_copies(s.controller.document(), {ui::stock_script_values(s.session().corpus()), s.session().settings().level_name}, r);
    return r;
}

// ---- Changing them

using Next = std::function<ScriptParamValue(const Holder&)>;

std::string why_of(const auto& result) { return result.diagnostics().empty() ? std::string("That didn't work.") : result.diagnostics().front().message; }

// Gives each object its next value, all as one undo step. Returns why it was refused; then nothing has changed.
std::string write(Shell& s, std::span<const Holder> held, const std::string& label, const Next& next) {
    std::vector<persist::AuthoredCommand> parts;
    for (const Holder& h : held) {
        const ScriptParamValue value = next(h);
        if (value == h.value) continue;
        const model::Document& doc = s.controller.document();
        Result<persist::AuthoredCommand> made = !h.stored                              ? script::author_add_param(doc, h.object, h.instance, h.key, value)
                                                : h.reset_removes && h.reset == value ? script::author_remove_param(doc, h.object, h.instance, h.key)
                                                                                       : script::author_set_param(doc, h.object, h.instance, h.key, value);
        if (!made.has_value()) return why_of(made);
        parts.push_back(std::move(made.value()));
    }
    if (parts.empty()) return {};
    if (parts.size() > 1) {
        Result<persist::AuthoredCommand> together = persist::author_compound(std::move(parts), label);
        if (!together.has_value()) return why_of(together);
        parts.clear();
        parts.push_back(std::move(together.value()));
    }
    const Status done = s.controller.submit_command(std::move(parts.front()), label);
    if (!done.ok()) return why_of(done);
    return {};
}

// ---- One value

// What every object has, or nothing when they differ.
template <class Get>
auto shared(const Value& v, Get&& get) {
    std::optional first = get(v.held.front().value);
    for (const Holder& h : v.held)
        if (!(get(h.value) == *first)) return decltype(first){};
    return first;
}

std::size_t lanes_of(RowKind kind) { return kind == RowKind::Pair ? 2 : kind == RowKind::Vector ? 3 : 4; }

std::span<const f32> lanes(const ScriptParamValue& value) {
    if (const auto* two = std::get_if<std::array<f32, 2>>(&value)) return *two;
    if (const auto* three = std::get_if<std::array<f32, 3>>(&value)) return *three;
    if (const auto* four = std::get_if<std::array<f32, 4>>(&value)) return *four;
    if (const f32* one = std::get_if<f32>(&value)) return {one, 1};
    return {};
}
void set_lane(ScriptParamValue& value, std::size_t i, f32 x) {
    if (auto* two = std::get_if<std::array<f32, 2>>(&value)) (*two)[i] = x;
    else if (auto* three = std::get_if<std::array<f32, 3>>(&value)) (*three)[i] = x;
    else if (auto* four = std::get_if<std::array<f32, 4>>(&value)) (*four)[i] = x;
    else value = x;
}

std::optional<double> shared_lane(const Value& v, std::size_t i) {
    return shared(v, [i](const ScriptParamValue& x) { return static_cast<double>(lanes(x)[i]); });
}
Next change_lane(std::size_t i, const NumberEdit& edit) {
    return [i, edit](const Holder& h) {
        ScriptParamValue next = h.value;
        set_lane(next, i, static_cast<f32>(edit.on(lanes(h.value)[i])));
        return next;
    };
}

bool is_sound(const Value& v) { return v.held.front().key.table == script::ScriptTable::SoundSymbol; }

std::string symbol_text(const Value& v, u64 value) {
    if (v.kind != RowKind::Event && !is_sound(v)) return value == 0 || value == ~u64{0} ? "None" : ui::shown_symbol(value);
    return ui::symbol_choices().plain_of(v.kind == RowKind::Event ? ui::SymbolKind::Event : ui::SymbolKind::Sound, value);
}

std::string object_text(Shell& s, u64 nodeid) {
    const model::Document& doc = s.controller.document();
    const model::Actor*    a = nodeid != 0 ? model::find_actor_by_nodeid(doc, ActorNameHash{nodeid}) : nullptr;
    if (a == nullptr) return nodeid == 0 ? "None" : "An object that isn't in this map";
    const auto index = static_cast<std::size_t>(a - doc.actors.data());
    return index < s.outline.size() ? s.outline[static_cast<u32>(index)].label : ui::actor_label(*a, s.session().names());
}

std::string number_text(double x) {
    char text[64];
    std::snprintf(text, sizeof text, "%.3f", x == 0 ? 0.0 : x);
    std::string out = text;
    if (out.find('.') == std::string::npos) return out;   // inf or nan
    while (out.back() == '0') out.pop_back();
    if (out.back() == '.') out.pop_back();
    return out;
}

// The value in words, for a row that is only looked at.
std::string value_text(Shell& s, const Value& v) {
    const std::optional<ScriptParamValue> value = shared(v, [](const ScriptParamValue& x) { return x; });
    if (!value) return "Mixed";
    const std::string unit = *v.unit != 0 ? " " + std::string(v.unit) : std::string();
    if (const i64* whole = std::get_if<i64>(&*value)) return std::to_string(*whole) + unit;
    if (const bool* on = std::get_if<bool>(&*value)) return *on ? "On" : "Off";
    if (const u64* symbol = std::get_if<u64>(&*value)) return symbol_text(v, *symbol);
    if (const std::string* text = std::get_if<std::string>(&*value)) return text->empty() ? "Empty" : *text;
    if (const auto* object = std::get_if<script::ActorRefValue>(&*value)) return object_text(s, object->actor_name);
    if (const auto* link = std::get_if<script::ConnectionValue>(&*value)) return symbol_text(v, link->node_name);
    const std::span<const f32> parts = lanes(*value);
    if (v.usage == ParamUsage::Rotation && parts.size() == 4) {
        const Vec3 turn = ui::euler_degrees_of({parts[0], parts[1], parts[2], parts[3]});
        return number_text(turn.x) + "\xC2\xB0, " + number_text(turn.y) + "\xC2\xB0, " + number_text(turn.z) + "\xC2\xB0";
    }
    std::string out;
    for (const f32 x : parts) out += (out.empty() ? "" : ", ") + number_text(x);
    return out.empty() ? "Set by the game" : out + unit;
}

// One answer for all of a script's values: they reach Quest when the Quest game has the script.
void draw_quest_note(Shell& s, u64 asset) {
    const ui::QuestValueReach quest = ui::quest_object_value_reach(s.session().corpus(), asset);
    if (quest.reach != ui::QuestReach::PcOnly) return;
    kit::TextDisabled("PC only");
    kit::SetItemTooltip(ui::shown_text(quest.why));
}

void draw_read_only(Shell& s, const Value& v) {
    ImGui::BeginGroup();
    kit::TextColored(to_vec4(tok::text_2), kit::format("%s", v.label.c_str()));
    ImGui::SameLine();
    kit::TextDisabled(kit::format("%s", value_text(s, v).c_str()));
    ImGui::EndGroup();
    kit::SetItemTooltip(ui::shown_text(v.why_not.empty() ? v.tip : v.why_not));
}

void ask_new_event(Shell& s, std::function<void(Shell&, u64)> pick) {
    AskSpec question;
    question.title = "New event";
    question.text = "Other scripts can wait for it by this name.";
    question.yes = "Make it";
    question.name = ui::free_event_name("my_event");
    question.refuse = [](Shell&, const std::string& name) { return std::string(name.empty() ? "Type a name." : ""); };
    question.on_yes = [pick = std::move(pick)](Shell& shell, const std::string& name) {
        std::string why;
        if (const u64 made = ui::mint_project_event(shell.session(), ui::editor_event_registry(), name, why); made != 0) pick(shell, made);
        else message(shell, why);
    };
    ask(s, std::move(question));
}

void draw_symbol(Shell& s, const Value& v) {
    ImGui::AlignTextToFramePadding();
    kit::TextColored(to_vec4(tok::text_2), kit::format("%s", v.label.c_str()));
    ImGui::SameLine();
    const std::optional<u64> now = shared(v, [](const ScriptParamValue& x) { return std::get<u64>(x); });
    const std::string        button = (now ? symbol_text(v, *now) : std::string("Mixed")) + "###pick";
    if (!kit::Button(ui::shown_text(button), kit::Kind::Secondary, kit::Size::Sm)) return;

    const bool event = v.kind == RowKind::Event;
    ChooseSpec spec;
    spec.title = event ? "Pick an event" : "Pick a sound";
    spec.rows.push_back({.key = event ? ui::script_card::kNoEvent : 0, .name = "None", .icon = ICON_LC_BAN});
    for (const ui::SymbolChoice& choice : ui::symbol_choices().choices(event ? ui::SymbolKind::Event : ui::SymbolKind::Sound))
        if (choice.offered) spec.rows.push_back({.key = choice.value, .name = choice.plain, .where = event ? choice.label : std::string(), .icon = event ? ICON_LC_ZAP : ICON_LC_VOLUME_2});
    const auto pick = [held = v.held, label = "Change " + v.label](Shell& shell, u64 key) {
        if (const std::string why = write(shell, held, label, [key](const Holder&) { return ScriptParamValue(key); }); !why.empty()) message(shell, why);
    };
    spec.on_pick = pick;
    if (v.usage == ParamUsage::EventSend) {
        spec.browse = "New event...";
        spec.on_browse = [pick](Shell& shell) { ask_new_event(shell, pick); };
    }
    choose(s, std::move(spec));
}

Next draw_object_link(Shell& s, const Value& v, bool locked) {
    kit::TextColored(to_vec4(tok::text_2), kit::format("%s", v.label.c_str()));
    kit::SetItemTooltip(ui::shown_text(v.tip));
    const std::optional<u64> now = shared(v, [](const ScriptParamValue& x) { return std::get<script::ActorRefValue>(x).actor_name; });
    if (!now) kit::TextDisabled("They use different objects. Pick one to set it for all.");
    const model::Actor* lead = model::find_actor(s.controller.document(), v.held.front().object);
    if (lead == nullptr) return {};
    Next next;
    inspector::draw_object_ref_row(s, *lead, locked, now.value_or(0), [&](u64 nodeid) {
        next = [nodeid](const Holder& h) {
            script::ActorRefValue link = std::get<script::ActorRefValue>(h.value);
            link.actor_name = nodeid;
            return ScriptParamValue(link);
        };
    });
    return next;
}

Next draw_colour(const Value& v) {
    const auto now = shared(v, [](const ScriptParamValue& x) { return std::array{lanes(x)[0], lanes(x)[1], lanes(x)[2]}; });
    const auto shown = now ? std::optional(ui::linear_to_srgb({(*now)[0], (*now)[1], (*now)[2]})) : std::nullopt;
    Rgb        picked{};
    Next       next;
    if (colour_field(kit::label(v.label.c_str()), shown, object_colours(), picked) == FieldState::Final) {
        next = [linear = ui::srgb_to_linear(picked)](const Holder& h) {
            ScriptParamValue colour = h.value;
            set_lane(colour, 0, linear.r);
            set_lane(colour, 1, linear.g);
            set_lane(colour, 2, linear.b);
            return colour;
        };
    }
    NumberEdit edit;
    if (lanes(v.held.front().value).size() == 4
        && slider_field(kit::label((v.label + " opacity").c_str()), shared_lane(v, 3), {.min = 0, .max = 1}, edit))
        next = change_lane(3, edit);
    return next;
}

Next draw_lanes(const Value& v) {
    const NumberSpec spec{.unit = v.unit};
    NumberEdit       edit;
    if (v.kind == RowKind::Vector) {
        int axis = 0;
        if (!xyz_field(kit::label(v.label.c_str()), {shared_lane(v, 0), shared_lane(v, 1), shared_lane(v, 2)}, spec, axis, edit)) return {};
        return change_lane(static_cast<std::size_t>(axis), edit);
    }
    constexpr const char* kLetters[] = {" X", " Y", " Z", " W"};
    Next                  next;
    for (std::size_t i = 0; i < lanes_of(v.kind); ++i)
        if (number_field(kit::label((v.label + kLetters[i]).c_str()), shared_lane(v, i), spec, edit)) next = change_lane(i, edit);
    return next;
}

Next draw_whole(const Value& v) {
    const auto whole = [](const ScriptParamValue& x) { return static_cast<double>(std::get<i64>(x)); };
    NumberEdit edit;
    if (!number_field(kit::label(v.label.c_str()), shared(v, whole), {.unit = v.unit, .decimals = 0}, edit)) return {};
    return [whole, edit](const Holder& h) {
        // Past 32 bits the command refuses the value; this only keeps the rounding defined.
        constexpr double kFar = 1e15;
        const double     typed = edit.on(whole(h.value));
        return ScriptParamValue(static_cast<i64>(std::llround(std::isnan(typed) ? kFar : std::clamp(typed, -kFar, kFar))));
    };
}

Next draw_text(const Value& v) {
    const std::optional<std::string> now = shared(v, [](const ScriptParamValue& x) { return std::get<std::string>(x); });
    std::string                      text = now.value_or(std::string());
    if (!text_field(kit::label(v.label.c_str()), text, kit::opt_text(now ? nullptr : "Mixed"))) return {};
    return [text](const Holder&) { return ScriptParamValue(text); };
}

// Draws the value's box and returns the change the user made, if any.
Next draw_box(Shell& s, const Value& v, bool locked) {
    if (v.usage == ParamUsage::Color && lanes(v.held.front().value).size() >= 3) return draw_colour(v);
    switch (v.kind) {
    case RowKind::Number: {
        NumberEdit edit;
        return number_field(kit::label(v.label.c_str()), shared_lane(v, 0), {.unit = v.unit}, edit) ? change_lane(0, edit) : Next{};
    }
    case RowKind::Toggle: {
        bool now = false;
        if (!switch_field(kit::label(v.label.c_str()), shared(v, [](const ScriptParamValue& x) { return std::get<bool>(x); }), now)) return {};
        return [now](const Holder&) { return ScriptParamValue(now); };
    }
    case RowKind::Integer: return draw_whole(v);
    case RowKind::Text: return draw_text(v);
    case RowKind::Link: return draw_object_link(s, v, locked);
    case RowKind::Event:
    case RowKind::Name: draw_symbol(s, v); return {};
    default: return draw_lanes(v);
    }
}

void draw_value(Shell& s, const Value& v, bool locked) {
    const bool resets = std::ranges::any_of(v.held, [](const Holder& h) { return h.reset && *h.reset != h.value; });
    const bool one_line = v.kind == RowKind::Number || v.kind == RowKind::Integer || v.kind == RowKind::Toggle || v.kind == RowKind::Text;
    if (resets && one_line) ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - px(34));
    Next next = draw_box(s, v, locked);
    if (v.kind != RowKind::Link) kit::SetItemTooltip(ui::shown_text(v.tip));
    std::string label = "Change " + v.label;
    if (resets) {
        if (one_line) ImGui::SameLine();
        if (kit::IconButton("Reset", ICON_LC_ROTATE_CCW, "ux6.value_reset")) {
            label = "Reset " + v.label;
            next = [](const Holder& h) { return h.reset.value_or(h.value); };
        }
    }
    if (!next) return;
    if (const std::string why = write(s, v.held, label, next); !why.empty()) refuse_field(why);
}

using DrawValue = std::function<void(const Value&)>;

void draw_list(std::span<const Value> list, const DrawValue& draw) {
    int id = 0;
    for (const Value& v : list) {
        ImGui::PushID(id++);
        draw(v);
        ImGui::PopID();
    }
}

void draw_closed(const char* title, std::span<const Value> list, const DrawValue& draw, const char* note = nullptr) {
    if (list.empty()) return;
    const std::string heading = std::string(title) + " (" + std::to_string(list.size()) + ")###" + title;
    if (!kit::TreeNodeEx(kit::label(heading.c_str()), ImGuiTreeNodeFlags_SpanAvailWidth)) return;
    if (note != nullptr) kit::TextWrapped(ui::shown_text(note));
    draw_list(list, draw);
    ImGui::TreePop();
}

void draw_copies(Shell& s, const Read& read, const DrawValue& draw) {
    int at = 0;
    for (const Copy& copy : read.copies) {
        ImGui::PushID(at++);
        if (read.copies.size() > 1) kit::TextDisabled(kit::format("%d of %zu on this object", at, read.copies.size()));
        if (!copy.starts_on) kit::TextDisabled("It starts switched off.");
        draw_list(copy.named, draw);
        draw_closed("Values without a name", copy.unnamed, draw);
        draw_closed("More values", copy.left_to_script, draw, "The script uses its own value for these. Change one to set it here.");
        draw_closed("Values the script changes itself", copy.changed_by_script, draw, "The script changes these while the map runs. You set what they start with.");
        draw_closed("Can't be changed here", copy.fixed, [&](const Value& v) { draw_read_only(s, v); });
        ImGui::PopID();
    }
}

// ---- Copying them to another script

struct CopiedValue {
    std::size_t      copy{};
    script::ParamKey key;
    std::string      label;
    bool             named{};
    ScriptParamValue value;
};
struct Clipboard {
    u64                      asset{}, map{};   // links point at this map's objects
    std::vector<CopiedValue> values;
};
Clipboard g_copied;

constexpr std::vector<Value> Copy::*kChangeable[] = {&Copy::named, &Copy::unnamed, &Copy::left_to_script, &Copy::changed_by_script};

void copy_values(Shell& s, std::span<const ActorId> objects, u64 asset, const std::string& script) {
    g_copied = {asset, s.session().generation(), {}};
    const std::vector<Copy>& copies = values(s, objects, asset).copies;
    for (std::size_t n = 0; n < copies.size(); ++n) {
        for (const auto list : kChangeable) {
            for (const Value& v : copies[n].*list)
                g_copied.values.push_back({n, v.held.front().key, v.label, list == &Copy::named, v.held.front().value});
        }
    }
    message(s, "Copied the values of " + script + ". Right-click a script to paste them.");
}

// The copied value for `v`: the same one in the same script, or the one with its name and kind in another script.
const CopiedValue* copied_for(u64 asset, std::size_t copy, bool named, const Value& v) {
    const auto at = std::ranges::find_if(g_copied.values, [&](const CopiedValue& c) {
        if (c.value.index() != v.held.front().value.index()) return false;
        return asset == g_copied.asset ? c.copy == copy && c.key == v.held.front().key : named && c.named && c.label == v.label;
    });
    return at != g_copied.values.end() ? &*at : nullptr;
}

struct Paste {
    Value                   to;
    const ScriptParamValue* value{};
};
std::vector<Paste> paste_plan(Shell& s, std::span<const ActorId> objects, u64 asset) {
    std::vector<Paste> plan;
    if (g_copied.map != s.session().generation()) return plan;
    const std::vector<Copy>& copies = values(s, objects, asset).copies;
    for (std::size_t n = 0; n < copies.size(); ++n) {
        for (const auto list : kChangeable) {
            for (const Value& v : copies[n].*list)
                if (const CopiedValue* from = copied_for(asset, n, list == &Copy::named, v)) plan.push_back({v, &from->value});
        }
    }
    return plan;
}

void paste_values(Shell& s, std::span<const Paste> plan, const std::string& script) {
    ui::BatchScope step(s.controller, "Paste values into " + script, false);
    for (const Paste& paste : plan) {
        const std::string why = write(s, paste.to.held, "Change " + paste.to.label, [&](const Holder&) { return *paste.value; });
        if (why.empty()) continue;
        step.rollback();
        return message(s, "Nothing was pasted. " + paste.to.label + ": " + why);
    }
    step.commit();
    message(s, "Pasted " + std::to_string(plan.size()) + (plan.size() == 1 ? " value." : " values."));
}

}  // namespace

void script_values_menu(Shell& s, std::span<const ActorId> objects, u64 asset, const std::string& script, bool locked) {
    if (!ImGui::BeginPopupContextItem("##script_values")) return;
    if (kit::MenuItem("Copy values", nullptr, false, kit::EnabledIf{script_has_values(s, objects, asset), "why.script.no_values"})) copy_values(s, objects, asset, script);
    const std::vector<Paste> plan = paste_plan(s, objects, asset);
    const bool copied = !g_copied.values.empty() && g_copied.map == s.session().generation();
    const kit::EnabledIf can_paste = locked ? kit::EnabledIf{false, "why.object.locked"} : !copied ? kit::EnabledIf{false, "why.script.nothing_copied"} : kit::EnabledIf{!plan.empty(), "why.script.other_values"};
    if (kit::MenuItem("Paste values", nullptr, false, can_paste)) paste_values(s, plan, script);
    ImGui::EndPopup();
}

bool script_has_values(Shell& s, std::span<const ActorId> objects, u64 asset) {
    return std::ranges::any_of(values(s, objects, asset).copies, [](const Copy& c) { return !c.named.empty() || !c.unnamed.empty() || !c.left_to_script.empty() || !c.changed_by_script.empty() || !c.fixed.empty(); });
}

void draw_script_values(Shell& s, std::span<const ActorId> objects, u64 asset, bool locked) {
    draw_quest_note(s, asset);
    kit::BeginDisabled(locked, "why.object.locked");
    draw_copies(s, values(s, objects, asset), [&](const Value& v) { draw_value(s, v, locked); });
    kit::EndDisabled();
}

void draw_script_values_read_only(Shell& s, std::span<const ActorId> objects, u64 asset) {
    draw_quest_note(s, asset);
    draw_copies(s, values(s, objects, asset), [&](const Value& v) { draw_read_only(s, v); });
}

}  // namespace echo::shell
