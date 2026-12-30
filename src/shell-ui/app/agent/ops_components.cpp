// MCP_DESIGN 7.3 and 7.5: set_fields, add_component and light.set. Fields are found and checked through the
// Inspector's own specs (editor_for / auto_fields), so an agent can set exactly what a card shows, in the card's
// units, and nothing a card hides.

#include <ui/app_jobs.hpp>
#include <ui/cosmetic_display.hpp>
#include <ui/names.hpp>
#include <ui/session.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/persistence/project.hpp>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <future>
#include <limits>
#include <iterator>
#include <optional>
#include <utility>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/gameplay.hpp>
#include <echo/document-model/scene_lights.hpp>
#include <ui/audio_parts.hpp>
#include <ui/kit_catalog.hpp>
#include <ui/particle_fork.hpp>
#include <ui/particle_parts.hpp>
#include <echo/importers/effect_catalog.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/persistence/stock_scripts.hpp>
#include "agent/content.hpp"
#include <ui/inspect.hpp>
#include <ui/inspect_setup.hpp>
#include <ui/inspect_widgets.hpp>
#include <ui/views.hpp>

#include "agent/colour_transform.hpp"
#include "agent/spatial_math.hpp"
#include "agent/entity_registry.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "entity_registry.hpp"
#include "texture_files.hpp"

#include "agent/row_source.hpp"

namespace echo::agent {
namespace {

namespace inspect = ui::inspect;

Status status_of(Diagnostic d) {
    Status s;
    s.add(std::move(d));
    return s;
}

std::string folded(std::string_view text) {
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

// The name Add Component and the card header show: the friendly editor's title, else the display name.
std::string component_name(CsNameHash system) {
    if (const inspect::ComponentEditor* editor = inspect::editor_for(system)) return std::string(editor->title);
    model::ComponentInstance probe;
    probe.system = system;
    return ui::component_display_name(probe);
}

bool names_component(std::string_view wanted, CsNameHash system) {
    const std::string w = folded(wanted);
    if (w == folded(component_name(system))) return true;
    if (const inspect::ComponentEditor* editor = inspect::editor_for(system); editor && w == folded(editor->type_name)) return true;
    std::string_view digits = w;
    if (!digits.starts_with("0x")) return false;
    digits.remove_prefix(2);
    u64 value = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
    return !digits.empty() && ec == std::errc{} && end == digits.data() + digits.size() && value == static_cast<u64>(system);
}

std::span<const inspect::FieldSpec> specs_of(CsNameHash system) {
    if (const inspect::ComponentEditor* editor = inspect::editor_for(system)) return editor->fields;
    return inspect::auto_fields(system);
}

std::string field_list(std::span<const inspect::FieldSpec> specs) {
    std::string out;
    for (const inspect::FieldSpec& spec : specs) {
        if (spec.read_only || spec.widget == inspect::Widget::Hidden || spec.widget == inspect::Widget::ReadOnly) continue;
        out += (out.empty() ? "" : ", ") + std::string(spec.label.empty() ? spec.field : spec.label);
    }
    return out.empty() ? "none" : out;
}

const inspect::FieldSpec* find_spec(std::span<const inspect::FieldSpec> specs, std::string_view wanted) {
    const std::string w = folded(wanted);
    for (const inspect::FieldSpec& spec : specs) {
        if (folded(spec.label) == w || folded(spec.field) == w) return &spec;
    }
    return nullptr;
}

std::optional<double> integer_of(const Json& v) {
    if (v.is_bool()) return v.as_bool() ? 1.0 : 0.0;
    if (!v.is_number() || std::floor(v.as_number()) != v.as_number()) return std::nullopt;
    return v.as_number();
}

// A raw symbol: "0x<hash>" (every 64-bit value) or a whole number.
std::optional<u64> symbol_of(const Json& v) {
    if (v.is_number()) {
        const std::optional<double> n = integer_of(v);
        if (!n || *n < 0 || *n > 9007199254740992.0) return std::nullopt;
        return static_cast<u64>(*n);
    }
    if (!v.is_string()) return std::nullopt;
    const std::string& s = v.as_string();
    if (s.size() < 3 || s.size() > 18 || s[0] != '0' || (s[1] != 'x' && s[1] != 'X')) return std::nullopt;
    u64 out = 0;
    const auto [end, ec] = std::from_chars(s.data() + 2, s.data() + s.size(), out, 16);
    if (ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return out;
}

// An enum or flags field also takes an item's label.
std::optional<double> enum_value(const inspect::FieldSpec& spec, const Json& v) {
    if (!v.is_string()) return integer_of(v);
    const std::string w = folded(v.as_string());
    for (const inspect::EnumItem& item : spec.items) {
        if (folded(item.label) == w) return static_cast<double>(item.value);
    }
    return std::nullopt;
}

// An Enum takes exactly one item's value; Flags take any union of the items' bits.
bool among_items(const inspect::FieldSpec& spec, double n) {
    if (g_mutant_enum_unchecked) return true;
    if (spec.widget == inspect::Widget::Flags) {
        u64 allowed = 0;
        for (const inspect::EnumItem& item : spec.items) allowed |= item.value;
        return n >= 0 && (static_cast<u64>(n) & ~allowed) == 0;
    }
    return std::any_of(spec.items.begin(), spec.items.end(), [&](const inspect::EnumItem& item) { return static_cast<double>(item.value) == n; });
}

std::string item_list(const inspect::FieldSpec& spec) {
    std::string out;
    for (const inspect::EnumItem& item : spec.items) out += (out.empty() ? "" : ", ") + std::string(item.label) + " (" + std::to_string(item.value) + ")";
    return out;
}

bool in_range(const inspect::FieldSpec& spec, double shown) {
    if (g_mutant_field_range_unchecked || spec.min >= spec.max) return true;
    return shown >= spec.min && shown <= spec.max;
}

std::string range_text(const inspect::FieldSpec& spec) {
    char text[96];
    std::snprintf(text, sizeof text, "%g to %g%s%s", spec.min, spec.max, spec.unit.empty() ? "" : " ", std::string(spec.unit).c_str());
    return text;
}

// A picker row takes one of the choices its picker lists: the item's label or its value's name, its id ("0x<hash>" or a
// whole number), or "" for None. The value the row holds now stays acceptable even when the list no longer offers it.
Result<u64> picked_value(const inspect::Scope& scope, const inspect::FieldSpec& spec, const model::FieldValue& current, const Json& value,
                         const std::string& label) {
    auto refuse = [&](const std::string& why) { return Result<u64>(std::vector<Diagnostic>{agent_error("E_FIELD_CHOICE", "set_fields: " + label + " " + why)}); };
    std::vector<inspect::SymbolItem> items;
    if (spec.source != nullptr) spec.source(scope, spec.source_filter, items);
    else inspect::level_actors(scope, spec.source_filter, items);
    // A picker's note rows say why its list is short; the refusal repeats them.
    std::string notes;
    for (const inspect::SymbolItem& item : items) {
        if (item.note) notes += " " + item.label;
    }
    std::erase_if(items, [](const inspect::SymbolItem& item) { return item.note; });
    const bool narrow = std::holds_alternative<u32>(current.v) || std::holds_alternative<ResourceId>(current.v);
    const u64  none   = narrow ? static_cast<u32>(inspect::none_value(spec)) : inspect::none_value(spec);
    const u64  held   = std::visit(
        [](const auto& x) -> u64 {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, ResourceId>) return static_cast<u32>(x);
            else if constexpr (std::is_same_v<T, u64> || std::is_same_v<T, Symbol64>) return static_cast<u64>(x);
            else return 0;
        },
        current.v);
    const auto listed = [&](u64 v) {
        return v == none || v == held || g_mutant_picker_choice_unchecked
            || std::ranges::any_of(items, [&](const inspect::SymbolItem& item) { return item.value == v; });
    };
    std::optional<u64> id;
    if (value.is_string()) {
        const std::string& text = value.as_string();
        if (text.empty()) return none;
        const inspect::SymbolItem* match = nullptr;
        for (const inspect::SymbolItem& item : items) {
            if (item.label != text && ui::display_symbol(scope.names(), item.value) != text) continue;
            if (match != nullptr && match->value != item.value) return refuse("has several choices named \"" + text + "\"; give its id (\"0x<hash>\")");
            match = &item;
        }
        if (match != nullptr) return match->value;
        const bool hex = text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X');
        const char* first = text.data() + (hex ? 2 : 0);
        const char* last  = text.data() + text.size();
        u64 parsed = 0;
        const std::from_chars_result read = std::from_chars(first, last, parsed, hex ? 16 : 10);
        if (read.ec == std::errc{} && read.ptr == last) id = parsed;
    } else if (const std::optional<double> n = value.is_number() ? integer_of(value) : std::nullopt; n && *n >= 0) {
        id = static_cast<u64>(*n);
    }
    if (id && (!narrow || *id <= std::numeric_limits<u32>::max()) && listed(*id)) return *id;
    std::string offered;
    const std::size_t shown = std::min<std::size_t>(items.size(), 12);
    for (std::size_t i = 0; i < shown; ++i) offered += (i == 0 ? "" : ", ") + items[i].label;
    if (items.size() > shown) offered += ", and " + std::to_string(items.size() - shown) + " more";
    return refuse("takes the name or id of one of its picker's choices, or \"\" for None; " + (offered.empty() ? std::string("it lists none") : "it lists " + offered) + (notes.empty() ? "" : "." + notes));
}

// `value` in the card's units (degrees, distance) becomes the stored FieldValue, shaped like `current`.
// An event field takes the event's name; `event_name` receives the name the event is kept under.
Result<model::FieldValue> to_field_value(ui::EditorController& c, const inspect::Scope& scope, const inspect::FieldSpec& spec, const model::FieldValue& current,
                                         const Json& value, std::string& event_name) {
    const std::string label(spec.label.empty() ? spec.field : spec.label);
    auto refuse = [&](std::string code, std::string why) {
        return Result<model::FieldValue>(std::vector<Diagnostic>{agent_error(std::move(code), "set_fields: " + label + " " + why)});
    };
    if (spec.read_only || !spec.disabled_reason.empty() || spec.widget == inspect::Widget::ReadOnly || spec.widget == inspect::Widget::Hidden) {
        // The card's own reason, as its locked row shows it.
        return refuse("E_FIELD_READ_ONLY", "is read-only on its card" + (spec.disabled_reason.empty() ? std::string() : ". " + std::string(spec.disabled_reason)));
    }
    if (spec.channel_fields[0].empty() && inspect::picks_from_list(spec, current)) {
        const Result<u64> chosen = picked_value(scope, spec, current, value, label);
        if (!chosen.has_value()) return Result<model::FieldValue>(std::vector<Diagnostic>(chosen.diagnostics().begin(), chosen.diagnostics().end()));
        model::FieldValue picked = current;
        std::visit(
            [&](auto& slot) {
                using T = std::decay_t<decltype(slot)>;
                if constexpr (std::is_same_v<T, u32> || std::is_same_v<T, ResourceId>) slot = static_cast<T>(static_cast<u32>(chosen.value()));
                else if constexpr (std::is_same_v<T, u64> || std::is_same_v<T, Symbol64>) slot = static_cast<T>(chosen.value());
            },
            picked.v);
        return inspect::stored_value(spec, std::move(picked));
    }
    if (!spec.channel_fields[0].empty() || std::holds_alternative<ResourceId>(current.v)) {
        return refuse("E_FIELD_UNSUPPORTED", "is edited through its card's picker only");
    }
    model::FieldValue next = current;
    if (spec.flag_bit != 0) {
        const u32* word = std::get_if<u32>(&current.v);
        if (word == nullptr || !value.is_bool()) return refuse("E_FIELD_TYPE", "takes true or false");
        next.v = value.as_bool() ? (*word | spec.flag_bit) : (*word & ~spec.flag_bit);
        return next;
    }
    const bool enumerated = spec.widget == inspect::Widget::Enum || spec.widget == inspect::Widget::Flags;
    auto whole = [&](auto& slot, double lo, double hi) -> Status {
        const std::optional<double> n = enumerated ? enum_value(spec, value) : integer_of(value);
        if (!n || *n < lo || *n > hi) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes a whole number" + (enumerated ? " or an item's label" : "")));
        if (enumerated && !spec.items.empty() && !among_items(spec, *n)) {
            const char* what = spec.widget == inspect::Widget::Flags ? " takes a combination of " : " takes one of ";
            return status_of(agent_error("E_FIELD_ENUM", "set_fields: " + label + what + item_list(spec)));
        }
        if ((!enumerated || spec.items.empty()) && !in_range(spec, *n)) return status_of(agent_error("E_FIELD_RANGE", "set_fields: " + label + " takes " + range_text(spec)));
        slot = static_cast<std::remove_reference_t<decltype(slot)>>(*n);
        return {};
    };
    Status shaped = std::visit(
        [&](auto& slot) -> Status {
            using T = std::decay_t<decltype(slot)>;
            if constexpr (std::is_same_v<T, u32>) {
                return whole(slot, 0.0, static_cast<double>(std::numeric_limits<u32>::max()));
            } else if constexpr (std::is_same_v<T, i32>) {
                return whole(slot, static_cast<double>(std::numeric_limits<i32>::min()), static_cast<double>(std::numeric_limits<i32>::max()));
            } else if constexpr (std::is_same_v<T, u64>) {
                return whole(slot, 0.0, 9007199254740992.0);   // exact in a JSON number
            } else if constexpr (std::is_same_v<T, f32>) {
                if (!value.is_number() || !std::isfinite(value.as_number())) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes a number"));
                if (!in_range(spec, value.as_number())) return status_of(agent_error("E_FIELD_RANGE", "set_fields: " + label + " takes " + range_text(spec)));
                slot = static_cast<f32>(value.as_number());
                return {};
            } else if constexpr (std::is_same_v<T, Vec3>) {
                if (!value.is_array() || value.size() != 3) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes [x,y,z]"));
                f32 lanes[3];
                for (std::size_t i = 0; i < 3; ++i) {
                    const Json& lane = value[i];
                    if (!lane.is_number() || !std::isfinite(lane.as_number())) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes [x,y,z]"));
                    if (!in_range(spec, lane.as_number())) return status_of(agent_error("E_FIELD_RANGE", "set_fields: " + label + " lanes take " + range_text(spec)));
                    lanes[i] = static_cast<f32>(lane.as_number());
                }
                slot = Vec3{lanes[0], lanes[1], lanes[2]};
                return {};
            } else if constexpr (std::is_same_v<T, std::vector<u8>>) {
                if (!value.is_string()) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes text"));
                const std::string& text = value.as_string();
                if (spec.max_len != 0 && text.size() > spec.max_len) {
                    return status_of(agent_error("E_FIELD_RANGE", "set_fields: " + label + " takes at most " + std::to_string(spec.max_len) + " characters"));
                }
                if (spec.ascii_only && std::any_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) > 0x7e || c < 0x20; })) {
                    return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes printable ASCII only"));
                }
                slot.assign(text.begin(), text.end());
                return {};
            } else if constexpr (std::is_same_v<T, Quat>) {
                if (!value.is_array() || value.size() != 4) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes a quaternion [x,y,z,w]"));
                f32 q[4];
                double length = 0;
                for (std::size_t i = 0; i < 4; ++i) {
                    const Json& lane = value[i];
                    if (!lane.is_number() || !std::isfinite(lane.as_number())) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes a quaternion [x,y,z,w]"));
                    q[i] = static_cast<f32>(lane.as_number());
                    length += lane.as_number() * lane.as_number();
                }
                if (length < 1e-12) return status_of(agent_error("E_FIELD_RANGE", "set_fields: " + label + " takes a non-zero quaternion"));
                const f32 inv = static_cast<f32>(1.0 / std::sqrt(length));
                slot = Quat{q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv};
                return {};
            } else if constexpr (std::is_same_v<T, Symbol64>) {
                if (spec.widget == inspect::Widget::Symbol) {
                    const std::optional<u64> raw = symbol_of(value);
                    if (!raw) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes \"0x<hash>\" or a whole number"));
                    slot = Symbol64{*raw};
                    return {};
                }
                if (spec.widget != inspect::Widget::Event || g_mutant_event_field_refused) {
                    return status_of(agent_error("E_FIELD_UNSUPPORTED", "set_fields: " + label + " is edited through its card's picker only"));
                }
                if (!value.is_string()) return status_of(agent_error("E_FIELD_TYPE", "set_fields: " + label + " takes an event name, \"0x<hash>\" or \"\" for none"));
                if (value.as_string().empty()) {
                    // The card's None: stock stores an unset event as all ones, and 0 is an event hash.
                    slot = Symbol64{g_mutant_event_none_zero ? 0 : inspect::kNoEvent};
                    event_name.clear();
                    return {};
                }
                Result<ui::gamemode::NamedEvent> event = ui::gamemode::name_event(c, value.as_string());
                if (!event.has_value()) return status_of(agent_error("E_FIELD_EVENT", "set_fields: " + label + ": " + event.diagnostics().front().message));
                slot       = Symbol64{event.value().hash};
                event_name = event.value().name;
                return {};
            } else {
                return status_of(agent_error("E_FIELD_UNSUPPORTED", "set_fields: " + label + " is edited through its card's picker only"));
            }
        },
        next.v);
    if (!shaped.ok()) return Result<model::FieldValue>(std::vector<Diagnostic>(shaped.diagnostics().begin(), shaped.diagnostics().end()));
    return inspect::stored_value(spec, std::move(next));
}

// The writes `fields` makes to `actor`'s component `index`, every value checked before anything is written
// (a new event name is kept with the project as it is checked, as the picker's New... keeps it).
// `events` receives {label: name} for each event field.
Result<std::vector<ui::FieldWrite>> field_writes(ui::EditorController& c, const model::Actor& actor, int index, const Json& fields, Json& events) {
    using Writes = Result<std::vector<ui::FieldWrite>>;
    if (!fields.is_object() || fields.size() == 0) return Writes(std::vector<Diagnostic>{agent_error("E_ARGS", "set_fields: `fields` is an object {label: value}")});
    const model::ComponentInstance& comp = actor.components[static_cast<std::size_t>(index)];
    const std::span<const inspect::FieldSpec> specs = specs_of(comp.system);
    std::vector<ui::FieldWrite> writes;
    inspect::EditContextHost    card(c, std::span<const ActorId>(&actor.id, 1), index);
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& key = fields.keys()[i];
        const inspect::FieldSpec* spec = find_spec(specs, key);
        // A covered marker only names a split row's leaves, so the leaf is written by its record name.
        if (spec != nullptr && spec->widget == inspect::Widget::Hidden && !spec->channel_fields[0].empty()) spec = nullptr;
        // Card rows first (their labels, ranges and pickers); any other record field by its record name.
        if (spec == nullptr && !g_mutant_card_fields_only) spec = find_spec(inspect::record_fields(comp.system), key);
        const std::optional<FieldId> id = spec ? inspect::field_id(comp.system, spec->field) : std::nullopt;
        const auto current = !id ? comp.fields.end() : std::find_if(comp.fields.begin(), comp.fields.end(), [&](const auto& f) { return f.first == *id; });
        if (current == comp.fields.end()) {
            return Writes(std::vector<Diagnostic>{agent_error("E_FIELD_UNKNOWN", "set_fields: " + component_name(comp.system) + " has no field \"" + key +
                                                                                     "\"; its card edits " + field_list(specs) +
                                                                                     "; its record holds " + field_list(inspect::record_fields(comp.system)))});
        }
        std::string               event_name;
        Result<model::FieldValue> value = to_field_value(c, card, *spec, current->second, fields.items()[i], event_name);
        if (!value.ok()) return Writes(std::vector<Diagnostic>(value.diagnostics().begin(), value.diagnostics().end()));
        if (spec->widget == inspect::Widget::Event) events.set(std::string(spec->label.empty() ? spec->field : spec->label), event_name);
        writes.push_back({actor.id, index, *id, std::move(value.value())});
    }
    return writes;
}

// "<title> #n" names the n-th card of that type, as find lists a second card of the same type.
int component_index(const model::Actor& actor, std::string_view wanted) {
    std::size_t nth = 1;
    if (const std::size_t mark = wanted.rfind(" #"); mark != std::string_view::npos && mark + 2 < wanted.size() &&
                                                       wanted.find_first_not_of("0123456789", mark + 2) == std::string_view::npos && wanted.size() - mark <= 6) {
        nth    = std::stoul(std::string(wanted.substr(mark + 2)));
        wanted = wanted.substr(0, mark);
    }
    for (std::size_t i = 0; i < actor.components.size(); ++i) {
        if (names_component(wanted, actor.components[i].system) && --nth == 0) return static_cast<int>(i);
    }
    return -1;
}

std::string components_of(const model::Actor& actor) {
    std::string out;
    for (const model::ComponentInstance& c : actor.components) out += (out.empty() ? "" : ", ") + component_name(c.system);
    return out;
}

Result<OpResult> run_card_fields(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args));
    if (!targets.ok()) return failed_from(targets);
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (!args["component"].is_string()) return failed("E_ARGS", "set_fields: `component` is the card title or type name");
    const std::string& wanted = args["component"].as_string();
    std::vector<ui::FieldWrite> writes;
    Json                        events = Json::object();
    for (ActorId id : live.value()) {
        const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
        if (actor == nullptr) return failed("E_TARGET_GONE", "set_fields: a target was deleted earlier in this batch");
        const int index = component_index(*actor, wanted);
        if (index < 0) return failed("E_COMPONENT_UNKNOWN", "set_fields: " + handle_of(*actor) + " carries no \"" + wanted + "\"; it carries " + components_of(*actor));
        Result<std::vector<ui::FieldWrite>> mine = field_writes(ctx.shell, *actor, index, args["fields"], events);
        if (!mine.ok()) return failed_from(mine);
        writes.insert(writes.end(), mine.value().begin(), mine.value().end());
    }
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = static_cast<u32>(live.value().size());
    if (events.size() > 0) result.value_json = "{\"events\":" + events.dump() + "}";
    return settle(ctx.shell.commit_component_fields(writes, "Set " + wanted), std::move(result));
}

// The kind an id names when the call does not say: the id's prefix, else the shape of `sub` on an object handle.
const EntityAdapter* adapter_for(std::string_view id, std::string_view sub, const Json& kind) {
    if (kind.is_string()) return find_entity_adapter(kind.as_string());
    const auto prefixed = [id](std::string_view p) { return id.starts_with(p); };
    std::string_view name = prefixed("gc:") ? "comment" : prefixed("n:") ? "node" : handle_kind(id) == HandleKind::Light ? "light" : prefixed("vol:") ? "volumetric" : prefixed("snd:") ? "sound_zone" : prefixed("vz:") ? "vis_zone" : prefixed("src:") ? "import_source"
                          : prefixed("mat:") ? (sub.empty() ? "material" : "texture_slot")
                          : prefixed("gv:") ? "graph_variable"
                          : sub.find('/') != std::string_view::npos ? "screen_element"
                          : !sub.empty() && std::isdigit(static_cast<unsigned char>(sub.front())) ? "colour_source" : "actor";
    return find_entity_adapter(name);
}

constexpr const char* kQueryKeys[] = {"where", "filters", "kinds", "except", "and", "or"};

void bump(Json& counts, const std::string& key) { counts.set(key, Json(counts[key].as_number() + 1)); }

Json colour_array(const std::array<f32, 3>& c) {
    Json a = Json::array();
    for (const f32 x : c) a.push(Json(static_cast<double>(x)));
    return a;
}

// Whether a value read back is the value asked for: numbers to float round-off, everything else exactly.
bool same_json_value(const Json& a, const Json& b) {
    if (a.is_number() && b.is_number()) return std::fabs(a.as_number() - b.as_number()) <= 1e-6 * std::max(1.0, std::fabs(b.as_number()));
    if (a.is_array() && b.is_array()) {
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i)
            if (!same_json_value(a.items()[i], b.items()[i])) return false;
        return true;
    }
    return a.dump() == b.dump();
}

bool writes_something(const Json& fields) {
    return std::ranges::any_of(fields.keys(), [](const std::string& k) { return !k.starts_with('$'); });
}

// `fields` made concrete for one entity: a pattern key ("*colour*", "glow*") becomes each editable label it matches,
// and a colour transform becomes that colour's new value in the field's units. `lenient` (a query reaching many
// kinds) drops labels the entity lacks or cannot edit; otherwise check_field_writes refuses them. `before` gets the
// current value of each label written; `why_empty` says why nothing is left.
// A field label in a message to the agent: its key parts by name (FWR-149 R3).
std::string shown_label(const EntityScope& scope, const KeyText& label) {
    static const ui::NameTable no_names;
    if (scope.shell == nullptr) return ui::shown_key_text(label, no_names);
    return ui::shown_key_text(label, scope.shell->session().names(), &scope.shell->document());
}

Result<Json> concrete_fields(const EntityAdapter& a, const EntityScope& scope, const Entity& e, const Json& fields, bool lenient, Json& before,
                             std::string& why_empty) {
    const std::vector<FieldDescriptor> descriptors = a.fields(scope, e);
    Json out = Json::object();
    why_empty = "no_matching_field";
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& key   = fields.keys()[i];
        const Json&        value = fields.items()[i];
        if (key.starts_with('$')) {
            out.set(key, value);
            continue;
        }
        const bool pattern = key.find_first_of("*?") != std::string::npos;
        std::vector<const FieldDescriptor*> named;
        for (const FieldDescriptor& d : descriptors) {
            const bool exact = d.label == key || std::ranges::find(d.aliases, key) != d.aliases.end();
            if (pattern ? field_label_matches(key, d) && d.editable && !d.computed : exact && (d.editable || !lenient)) named.push_back(&d);
        }
        if (named.empty()) {
            if (!lenient && !pattern) out.set(key, value);   // check_field_writes names the problem
            continue;
        }
        std::optional<ColourTransform> transform;
        if (is_colour_transform(value)) {
            Result<ColourTransform> parsed = parse_colour_transform(value);
            if (!parsed.ok()) return Result<Json>(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
            transform = parsed.value();
        }
        for (const FieldDescriptor* d : named) {
            const FieldRead now = a.read(scope, e, *d);
            if (!transform) {
                set_keyed(out, d->label, value);
                set_keyed(before, d->label, now.linear ? colour_array(*now.linear) : now.value);
                continue;
            }
            if (d->type != FieldType::Colour || !now.linear) {
                if (lenient || pattern) continue;
                return Result<Json>(std::vector<Diagnostic>{agent_error("E_FIELD_TYPE", "set_fields: " + shown_label(scope, d->label) + " is not a colour with a value; transforms take colour fields")});
            }
            const std::optional<std::array<f32, 3>> next = apply_colour_transform(*transform, *now.linear);
            if (!next) {
                why_empty = "outside_only_hue";
                continue;
            }
            Json rgb = Json::array();
            for (const f32 c : *next) rgb.push(Json(static_cast<double>(d->units == "srgb" ? linear_to_srgb_channel(c) : c)));
            set_keyed(out, d->label, std::move(rgb));
            set_keyed(before, d->label, colour_array(*now.linear));
        }
    }
    return out;
}

// set_fields over any registry kind, through the descriptors find and describe expose: by `ids`, or by a query
// (where, filters, kinds, except, and, or: find's grammar) reaching every match across kinds. Every target is resolved
// and its fields checked before anything is written, so one bad field changes nothing; the batch is one undo step.
Result<OpResult> run_entity_fields(OpContext& ctx, const Json& args) {
    std::vector<std::string> ids;
    if (args["id"].is_string()) ids.push_back(args["id"].as_string());
    for (const Json& j : args["ids"].items()) {
        if (j.is_string()) ids.push_back(j.as_string());
    }
    const bool by_query = std::ranges::any_of(kQueryKeys, [&args](const char* k) { return args.find(k) != nullptr; });
    if (by_query && !ids.empty()) return failed("E_ARGS", "set_fields: give `ids` or a query (where, filters, kinds, except, and, or), not both");
    if (!by_query && ids.empty()) {
        return failed("E_ARGS", "set_fields: `id` or `ids` names what to write (ids as find returns them), or `where`/`filters` reach every match; "
                                "plus `component` for a card in Details");
    }
    const std::string sub        = args["sub"].as_string();
    const std::string scope_name = args["scope"].is_string() ? args["scope"].as_string() : "everywhere";
    if (scope_name != "everywhere" && scope_name != "only_selected") return failed("E_ARGS", "set_fields: `scope` is \"everywhere\" or \"only_selected\"");
    Json fields = args["fields"];
    if (!fields.is_object() || !writes_something(fields)) return failed("E_ARGS", "set_fields: `fields` is an object {label: value | colour transform}");
    if (scope_name == "only_selected") {
        // where:{ids} already names the objects; they are the props unless `props` says otherwise.
        const Json& where_ids = args["where"]["ids"].is_null() ? args["where"]["id"] : args["where"]["ids"];
        const Json& props_arg = args["props"].is_null() ? where_ids : args["props"];
        if (!props_arg.is_array() && !props_arg.is_string()) {
            return failed("E_ARGS", "set_fields: scope only_selected takes `props` (or where:{ids}), the objects whose own copy of the material the edit goes to");
        }
        Result<std::vector<std::string>> props = resolve_targets(ctx, props_arg);
        if (!props.ok()) return failed_from(props);
        const Result<std::vector<ActorId>> live = live_actors(ctx, props.value());
        if (!live.ok()) return failed_from(live);
        ctx.shell.select(live.value(), ui::SelectMode::Replace);   // the batch restores the user's selection
        fields.set("$scope", Json("only_selected"));
    }
    Result<EntityScope> scope = entity_scope(&ctx.shell, ctx.current(), Json());
    if (!scope.ok()) return failed_from(scope);

    struct Target {
        const EntityAdapter* adapter{};
        std::string          id, sub;
    };
    std::vector<Target> targets;
    Json skipped = Json::object();
    if (by_query) {
        Result<EntityScope> where = entity_scope(&ctx.shell, ctx.current(), args["where"]);
        if (!where.ok()) return failed_from(where);
        Json query = Json::object();
        for (const char* key : {"kinds", "filters", "except", "and", "or", "pixels"}) {
            if (args.find(key)) query.set(key, args[key]);
        }
        Json wanted = Json::array();
        wanted.push(Json("shared_outside"));
        query.set("fields", std::move(wanted));
        query.set("max", Json(10000));
        const Result<Json> found = find_entities(where.value(), query);
        if (!found.ok()) return failed_from(found);
        if (found.value()["truncated"].as_bool()) return failed("E_TOO_MANY", "set_fields: the query matches more than 10000 entities; narrow it");
        for (const Json& row : found.value()["results"].items()) {
            const EntityAdapter* adapter = find_entity_adapter(row["kind"].as_string());
            if (adapter == nullptr) continue;
            // A material other props outside the where also draw: scope everywhere would reach them too.
            if (scope_name == "everywhere" && row["values"]["shared_outside"].as_bool() && !args["include_shared"].as_bool()) {
                bump(skipped, "shared_outside");
                continue;
            }
            targets.push_back({adapter, row["id"].as_string(), row["sub"].as_string()});
        }
        if (const std::size_t n = found.value()["unreachable"].size()) skipped.set("unreachable", Json(static_cast<u64>(n)));
        if (const std::size_t n = found.value()["undecided"].size()) skipped.set("undecided", Json(static_cast<u64>(n)));
    } else {
        for (const std::string& id : ids) {
            const EntityAdapter* adapter = adapter_for(id, sub, args["kind"]);
            if (adapter == nullptr) return failed("E_ARGS", "set_fields: no kind \"" + args["kind"].as_string() + "\"");
            targets.push_back({adapter, id, sub});
        }
    }
    const auto resolved = [&](const Target& t) -> Result<Entity> {
        std::optional<Entity> e = t.adapter->resolve(scope.value(), t.id, t.sub);
        if (!e) {
            return Result<Entity>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", "set_fields: no " + std::string(t.adapter->kind()) + " \"" + t.id + "\"" +
                                                                                               (t.sub.empty() ? std::string() : " sub \"" + t.sub + "\"") + "; find lists ids")});
        }
        if (!e->unreachable.empty()) return Result<Entity>(std::vector<Diagnostic>{agent_error(e->unreachable, "set_fields: " + t.id + ": " + e->why)});
        return Result<Entity>(std::move(*e));
    };

    struct Planned {
        Target target;
        Json   fields, before;
    };
    std::vector<Planned> plan;
    for (const Target& t : targets) {
        const Result<Entity> e = resolved(t);
        if (!e.ok()) return failed_from(e);
        Json         before = Json::object();
        std::string  why_empty;
        Result<Json> concrete = concrete_fields(*t.adapter, scope.value(), e.value(), fields, by_query, before, why_empty);
        if (!concrete.ok()) return failed_from(concrete);
        if (!writes_something(concrete.value())) {
            bump(skipped, why_empty);
            continue;
        }
        const Status checked = check_field_writes(t.adapter->fields(scope.value(), e.value()), concrete.value());
        if (!checked.ok()) return settle(checked, {});
        plan.push_back({t, std::move(concrete.value()), std::move(before)});
    }

    const bool dry_run = args["dry_run"].as_bool();
    // `stored`: after the writes, "after" is each field read back as describe shows it, and "requested" is
    // added where that is not what was asked for. Before them (a dry run, a failed write) it is the request.
    const auto report_json = [&](bool stored) {
        Json report = Json::object(), counts = Json::object(), samples = Json::array();
        for (const Planned& p : plan) {
            bump(counts, std::string(p.target.adapter->kind()));
            if (samples.size() >= 12) continue;
            Json sample = Json::object(), after = Json::object(), requested = Json::object();
            sample.set("kind", std::string(p.target.adapter->kind()));
            sample.set("id", p.target.id);
            if (!p.target.sub.empty()) sample.set("sub", p.target.sub);
            const Result<Entity> e = stored && !g_mutant_set_fields_echo ? resolved(p.target) : Result<Entity>(std::vector<Diagnostic>{});
            const std::vector<FieldDescriptor> described = e.ok() ? p.target.adapter->fields(scope.value(), e.value()) : std::vector<FieldDescriptor>{};
            for (std::size_t i = 0; i < p.fields.keys().size(); ++i) {
                const std::string& key = p.fields.keys()[i];
                if (key.starts_with('$')) continue;
                const auto d = std::ranges::find(described, key, &FieldDescriptor::label);
                const FieldRead now = d != described.end() ? p.target.adapter->read(scope.value(), e.value(), *d) : FieldRead{};
                if (!now.linear && now.value.is_null()) {
                    after.set(key, p.fields.items()[i]);
                    continue;
                }
                Json read_back = now.linear ? colour_array(*now.linear) : now.value;
                if (!same_json_value(read_back, p.fields.items()[i])) requested.set(key, p.fields.items()[i]);
                after.set(key, std::move(read_back));
            }
            sample.set("before", p.before);
            sample.set("after", std::move(after));
            if (requested.size() > 0) sample.set("requested", std::move(requested));
            samples.push(std::move(sample));
        }
        report.set("dry_run", dry_run);
        report.set(dry_run ? "would_change" : "changed", Json(static_cast<u64>(plan.size())));
        report.set("counts", std::move(counts));
        if (skipped.size() > 0) report.set("skipped", skipped);
        report.set("samples", std::move(samples));
        return report.dump();
    };

    OpResult result;
    result.value_json = report_json(false);
    result.resolved   = static_cast<u32>(plan.size());
    if (dry_run) return settle(Status{}, std::move(result));
    for (const Planned& p : plan) {
        if (p.target.adapter->kind() == "component") {   // cards write through the Inspector's path
            Json card = Json::object(), card_fields = Json::object();
            for (std::size_t i = 0; i < p.fields.keys().size(); ++i) {
                if (!p.fields.keys()[i].starts_with('$')) card_fields.set(p.fields.keys()[i], p.fields.items()[i]);
            }
            card.set("id", p.target.id);
            card.set("component", p.target.sub);
            card.set("fields", std::move(card_fields));
            const Result<OpResult> written = run_card_fields(ctx, card);
            if (!written.ok()) return written;
            result.changed.push_back(p.target.id);
            continue;
        }
        const Result<Entity> e = resolved(p.target);   // adapters cache one walk: resolve again before writing
        if (!e.ok()) return failed_from(e);
        const Status written = p.target.adapter->write(ctx, e.value(), p.fields);
        if (!written.ok()) return settle(written, std::move(result));
        result.changed.push_back(p.target.id);
    }
    result.value_json = report_json(true);
    return settle(Status{}, std::move(result));
}

// Patterns, colour transforms and queries resolve per entity, which the registry path does for cards too.
bool needs_registry_path(const Json& args) {
    if (std::ranges::any_of(kQueryKeys, [&args](const char* k) { return args.find(k) != nullptr; })) return true;
    const Json& fields = args["fields"];
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        if (fields.keys()[i].find_first_of("*?") != std::string::npos || is_colour_transform(fields.items()[i])) return true;
    }
    return false;
}

Result<OpResult> run_set_fields(OpContext& ctx, const Json& args) {
    if (needs_registry_path(args) && (args["component"].is_string() || args["kind"].as_string() == "component")) {
        Json card = args;
        if (args["component"].is_string()) card.set("sub", args["component"]), card.set("component", Json());
        card.set("kind", Json("component"));
        return run_entity_fields(ctx, card);
    }
    if (args["component"].is_string()) return run_card_fields(ctx, args);
    if (args["kind"].as_string() == "component" && args["sub"].is_string()) {   // a component row as find returns it
        Json card = args;
        card.set("component", args["sub"]);
        return run_card_fields(ctx, card);
    }
    return run_entity_fields(ctx, args);
}

// Add Component lists exactly the components the editor can author: the game's CR emitters.
std::optional<CsNameHash> addable_system(std::string_view wanted) {
    for (const codecs::CrEmitter& emitter : codecs::cr_emitters()) {
        if (names_component(wanted, emitter.system) || folded(wanted) == folded(emitter.type_name)) return emitter.system;
    }
    return std::nullopt;
}

// The Inspector's Remove component: one undo step; the controller refuses what the card would.
Result<OpResult> run_remove_component(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "remove_component: `id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (!args["component"].is_string()) return failed("E_ARGS", "remove_component: `component` is a card name the object carries");
    const model::Actor* actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (actor == nullptr) return failed("E_TARGET_GONE", "remove_component: the target was deleted earlier in this batch");
    const int index = component_index(*actor, args["component"].as_string());
    if (index < 0) {
        return failed("E_COMPONENT_UNKNOWN", "remove_component: " + handle_of(*actor) + " carries no \"" + args["component"].as_string() + "\" (it has " + components_of(*actor) + ")");
    }
    const std::string name = component_name(actor->components[static_cast<std::size_t>(index)].system);
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = 1;
    return settle(ctx.shell.remove_component(actor->id, index, "Remove " + name), std::move(result));
}

Result<OpResult> run_add_component(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "add_component: `id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (!args["system"].is_string()) return failed("E_ARGS", "add_component: `system` is a component name as Add Component lists it");
    const std::optional<CsNameHash> system = addable_system(args["system"].as_string());
    if (!system) return failed("E_NOT_ADDABLE", "add_component: \"" + args["system"].as_string() + "\" is not a game component Add Component offers");
    const ActorId id = live.value().front();
    const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
    if (actor == nullptr) return failed("E_TARGET_GONE", "add_component: the target was deleted earlier in this batch");
    if (component_index(*actor, component_name(*system)) >= 0) return failed("E_ALREADY_PRESENT", "add_component: " + handle_of(*actor) + " already carries " + component_name(*system));

    // A kind's own component brings the components every stock object of that kind carries (object_templates).
    std::vector<CsNameHash> systems{*system};
    OpResult result;
    const TemplateServices& templates = template_services();
    if (templates.kind_refusals && !g_mutant_skip_kind_refusals) {
        const Status refusals = templates.kind_refusals(*actor, *system);
        if (!refusals.ok()) return settle(refusals, {});
        for (const Diagnostic& d : refusals.diagnostics()) result.warnings.push_back(d.code + ": " + d.message);
    }
    if (templates.missing_required && !g_mutant_skip_requirements) {
        model::Actor with = *actor;
        with.components.push_back(model::ComponentInstance{});
        with.components.back().system = *system;
        for (CsNameHash need : templates.missing_required(with, *system)) {
            systems.push_back(need);
            result.warnings.push_back("added " + component_name(need) + ", which every stock " + component_name(*system) + " carries");
        }
    }
    Status status = ctx.shell.add_components(id, systems, "Add " + component_name(*system));
    if (status.ok() && args.find("init")) {
        const model::Actor* now = model::find_actor(ctx.shell.document(), id);
        const int index = now ? component_index(*now, component_name(*system)) : -1;
        if (index < 0) return failed("E_NOTHING_CREATED", "add_component: the component did not appear");
        Json                                events = Json::object();
        Result<std::vector<ui::FieldWrite>> writes = field_writes(ctx.shell, *now, index, args["init"], events);
        if (!writes.ok()) return failed_from(writes);
        for (const Diagnostic& d : ctx.shell.commit_component_fields(writes.value(), "Set " + component_name(*system)).diagnostics()) status.add(d);
    }
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = 1;
    return settle(status, std::move(result));
}

std::string light_handle(const model::SceneLight& light) { return agent::light_handle(light.id); }

// Lights are not actors: `id` is the light's l: handle from find or create, or its exact name.
Result<LightId> light_target(const model::Document& doc, const Json& target) {
    if (!target.is_string()) return Result<LightId>(std::vector<Diagnostic>{agent_error("E_ARGS", "light.set: `id` is the light's handle from find or create, or its name")});
    const std::string& want = target.as_string();
    for (const model::SceneLight& light : doc.lights) {
        if (light_handle(light) == want || light.name == want) return light.id;
    }
    return Result<LightId>(std::vector<Diagnostic>{agent_error("E_TARGET_UNKNOWN", "light.set: no light \"" + want + "\" in the open level")});
}

Status set_light_field(model::LightFields& f, std::string_view name, const Json& v) {
    auto number = [&](auto& slot) -> Status {
        if (!v.is_number() || !std::isfinite(v.as_number())) return status_of(agent_error("E_FIELD_TYPE", "light.set: " + std::string(name) + " takes a number"));
        slot = static_cast<std::remove_reference_t<decltype(slot)>>(v.as_number());
        return {};
    };
    auto flag = [&](bool& slot) -> Status {
        if (!v.is_bool()) return status_of(agent_error("E_FIELD_TYPE", "light.set: " + std::string(name) + " takes true or false"));
        slot = v.as_bool();
        return {};
    };
    if (name == "colour" || name == "color") {
        if (!v.is_array() || v.size() != 3 || !v[std::size_t{0}].is_number() || !v[1].is_number() || !v[2].is_number()) {
            return status_of(agent_error("E_FIELD_TYPE", "light.set: colour takes linear [r,g,b]"));
        }
        f.colour_linear = Rgb{static_cast<f32>(v[std::size_t{0}].as_number()), static_cast<f32>(v[1].as_number()), static_cast<f32>(v[2].as_number())};
        return {};
    }
    if (name == "intensity") return number(f.intensity);
    if (name == "range") return number(f.range);
    if (name == "fade_range") return number(f.fade_range);
    if (name == "cone_outer_deg") return number(f.cone_outer_deg);
    if (name == "cone_inner_deg") return number(f.cone_inner_deg);
    if (name == "spot_falloff") return number(f.spot_falloff);
    if (name == "offset_start") return number(f.offset_start);
    if (name == "atten_exponent") return number(f.atten_exponent);
    if (name == "light_mask") {
        if (!v.is_number() || std::floor(v.as_number()) != v.as_number() || v.as_number() < 0 || v.as_number() > 4294967295.0) {
            return status_of(agent_error("E_FIELD_TYPE", "light.set: light_mask takes a whole number from 0 to 4294967295"));
        }
        f.light_mask = static_cast<u32>(v.as_number());
        return {};
    }
    if (name == "baked_shadow") return flag(f.baked_shadow);
    if (name == "live_shadow") return flag(f.live_shadow);
    if (name == "sun") return flag(f.sun);
    if (name == "volumetric_fog") return flag(f.volumetric_fog);
    if (name == "light_shaft") return flag(f.light_shaft);
    if (g_mutant_light_unknown_field) return {};
    return status_of(agent_error("E_FIELD_UNKNOWN", "light.set: no field \"" + std::string(name) +
                                                     "\"; fields are colour, intensity, range, fade_range, cone_outer_deg, cone_inner_deg, spot_falloff, "
                                                     "offset_start, atten_exponent, light_mask, baked_shadow, live_shadow, sun, volumetric_fog, light_shaft, use, attach"));
}

Result<OpResult> run_light_set(OpContext& ctx, const Json& args) {
    const model::Document& doc = ctx.shell.document();
    Json target = args["id"];
    if (target.is_string() && target.as_string().starts_with('$')) {
        const std::string name = target.as_string().substr(1);
        if (ctx.handles.failed.contains(name)) return failed("E_REF_FAILED", "light.set: $" + name + " names an op that failed");
        const auto bound = ctx.handles.bound.find(name);
        if (bound == ctx.handles.bound.end() || bound->second.added.empty()) {
            return failed("E_REF_UNBOUND", "light.set: $" + name + " is not bound by an earlier create {light}");
        }
        target = id_json(bound->second.added.front());
    }
    const Result<LightId> id = light_target(doc, target);
    if (!id.ok()) return failed_from(id);
    const Json& fields = args["fields"];
    if (!fields.is_object() || fields.size() == 0) return failed("E_ARGS", "light.set: `fields` is an object {name: value}");
    const auto light = std::find_if(doc.lights.begin(), doc.lights.end(), [&](const model::SceneLight& l) { return l.id == id.value(); });
    model::LightFields next = model::read_fields(*light);
    std::optional<model::LightUse>        use;
    std::optional<std::optional<ActorId>> attach;
    bool                                  field_edits = false;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& name  = fields.keys()[i];
        const Json&        value = fields.items()[i];
        if (name == "use") {
            const std::string word = value.is_string() ? value.as_string() : std::string{};
            if (word == "runtime") use = model::LightUse::RuntimeOnly;
            else if (word == "baked") use = model::LightUse::BakedOnly;
            else if (word == "both") use = model::LightUse::Both;
            else return failed("E_FIELD_TYPE", "light.set: use is \"runtime\", \"baked\" or \"both\"");
            continue;
        }
        if (name == "attach") {
            if (value.is_null()) {
                attach.emplace(std::nullopt);
                continue;
            }
            const Result<std::vector<std::string>> targets = resolve_targets(ctx, value, 1);
            if (!targets.ok()) return failed_from(targets);
            if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "light.set: attach names exactly one object, or null to detach");
            const Result<std::vector<ActorId>> parent = live_actors(ctx, targets.value());
            if (!parent.ok()) return failed_from(parent);
            attach.emplace(parent.value().front());
            continue;
        }
        field_edits = true;
        const Status set = set_light_field(next, name, value);
        if (!set.ok()) return settle(set, {});
    }
    OpResult result;
    result.changed  = {light_handle(*light)};
    result.resolved = 1;
    // A batch's light edits never coalesce with the user's Inspector drag or with each other.
    ctx.shell.end_light_edit();
    Status status;
    if (field_edits) status = ctx.shell.set_light_fields(id.value(), next);
    if (status.ok() && use) status = ctx.shell.set_light_use(id.value(), *use);
    if (status.ok() && attach) status = ctx.shell.attach_light(id.value(), *attach);
    return settle(status, std::move(result));
}

// The actors created since the document held `count`, the new object's root (its parent is not among them) first.
std::vector<std::string> added_since(const model::Document& doc, std::size_t count) {
    std::unordered_set<u32> fresh;
    for (std::size_t i = count; i < doc.actors.size(); ++i) fresh.insert(static_cast<u32>(doc.actors[i].id));
    std::vector<std::string> added;
    for (std::size_t i = count; i < doc.actors.size(); ++i) {
        const model::Actor& a = doc.actors[i];
        const bool root = !a.parent || !fresh.contains(static_cast<u32>(*a.parent));
        added.insert(root ? added.begin() : added.end(), handle_of(a));
    }
    return added;
}

// (host id, asset) of every script row that is on, sorted.
std::vector<std::pair<u32, u64>> running_scripts(const model::Document& doc) {
    std::vector<std::pair<u32, u64>> rows;
    for (const persist::ScriptRow& row : persist::script_rows(doc)) {
        if (row.on) rows.emplace_back(static_cast<u32>(row.actor), row.asset);
    }
    std::ranges::sort(rows);
    return rows;
}

// (actor index, system) of every component on the first `count` actors, sorted.
std::vector<std::pair<u32, u64>> components_of(const model::Document& doc, std::size_t count) {
    std::vector<std::pair<u32, u64>> out;
    for (std::size_t i = 0; i < count; ++i) {
        for (const model::ComponentInstance& c : doc.actors[i].components) out.emplace_back(static_cast<u32>(i), static_cast<u64>(c.system));
    }
    std::ranges::sort(out);
    return out;
}

// What a create source can add: new actors (appended), script rows switched on, components on actors already there.
struct DocMark {
    std::size_t                      actors{};
    std::vector<std::pair<u32, u64>> scripts;
    std::vector<std::pair<u32, u64>> components;
};

DocMark mark_of(const model::Document& doc) {
    return {doc.actors.size(), running_scripts(doc), components_of(doc, doc.actors.size())};
}

// A create that adds anything (an object, a script, a component) counts; one that adds nothing is refused.
// `value` gains the scripts and components it added, as the Add menu adds the same pieces.
Result<OpResult> created(OpContext& ctx, const DocMark& before, const Status& status, Json value = Json::object()) {
    if (!status.ok()) return settle(status, {});
    const model::Document& doc = ctx.shell.document();
    OpResult result;
    const std::vector<std::string> added = added_since(doc, before.actors);
    result.added.assign(added.begin(), added.end());
    std::vector<std::pair<u32, u64>> scripts, components;
    std::ranges::set_difference(running_scripts(doc), before.scripts, std::back_inserter(scripts));
    std::ranges::set_difference(components_of(doc, before.actors), before.components, std::back_inserter(components));
    if (result.added.empty() && ((scripts.empty() && components.empty()) || g_mutant_create_counts_nothing)) {
        return failed("E_NOTHING_CREATED", "create: the source added no object, script or component");
    }
    if (!scripts.empty()) {
        std::unordered_map<u32, const model::Actor*> by_id;
        for (const model::Actor& a : doc.actors) by_id.emplace(static_cast<u32>(a.id), &a);
        Json list = Json::array();
        for (const auto& [host, asset] : scripts) {
            Json row = Json::object();
            const auto found = by_id.find(host);
            if (found != by_id.end()) row.set("object", handle_of(*found->second));
            set_id(row, "script", HexKey(static_cast<u64>(asset), foundation::k0xHex16), IdKind::Script);
            list.push(std::move(row));
        }
        value.set("scripts", std::move(list));
    }
    if (!components.empty()) {
        Json list = Json::array();
        for (const auto& [index, system] : components) {
            const model::Actor& a = doc.actors[index];
            const auto c = std::ranges::find(a.components, system, [](const model::ComponentInstance& ci) { return static_cast<u64>(ci.system); });
            Json row = Json::object();
            row.set("object", handle_of(a));
            row.set("component", component_name(c->system));
            list.push(std::move(row));
        }
        value.set("components", std::move(list));
    }
    if (!value.keys().empty()) result.value_json = value.dump();
    return settle(status, std::move(result));
}

// Every object-kind source goes through the editor's object templates (the stock census's example objects).
Result<OpResult> create_kind(OpContext& ctx, CsNameHash kind, const Trs& at) {
    const TemplateServices& templates = template_services();
    if (!templates.create) return failed("E_UNAVAILABLE", "create: object templates are not available in this editor");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, templates.create(kind, at));
}

}  // namespace

// Outside the anonymous namespace: ops_needs.cpp defines it as echo::agent::attach_created_needs.
void attach_created_needs(OpContext&, OpResult&);   // ops_needs.cpp (FW-NEEDS, FWR-26)

namespace {

Result<OpResult> run_kind_source(OpContext& ctx, const Json& from, const Trs& at) {
    if (!from.is_string()) return failed("E_ARGS", R"(create: `kind` is an object kind's name, e.g. {"kind":"Spawn point"})");
    std::optional<CsNameHash> kind;
    if (const TemplateServices& templates = template_services(); templates.find_kind) kind = templates.find_kind(from.as_string());
    if (!kind) kind = addable_system(from.as_string());
    if (!kind) return failed("E_NOT_IN_CATALOG", "create: no object kind \"" + from.as_string() + "\"; the stock census may still be running");
    Result<OpResult> made = create_kind(ctx, *kind, at);
    if (made.has_value()) attach_created_needs(ctx, made.value());   // FW-NEEDS (FWR-26)
    return made;
}

bool plain_source(const Json& from) { return (from.is_object() && from.size() == 0) || from.as_bool(); }

std::optional<model::gameplay::Team> team_named(const Json& from) {
    using model::gameplay::Team;
    if (!from.is_string()) return std::nullopt;
    const std::string name = folded(from.as_string());
    for (Team team : {Team::Blue, Team::Orange, Team::Spectator, Team::Social}) {
        if (name == folded(model::gameplay::team_name(team))) return team;
    }
    return std::nullopt;
}

// Add Spawn's own builder: numbered for the team by the gameplay facade, copied from a spawn in the level or a stock one.
Result<OpResult> run_spawn_source(OpContext& ctx, const Json& from, const Trs& at) {
    const std::optional<model::gameplay::Team> team = team_named(from);
    if (!team) return failed("E_ARGS", R"(create: {"spawn":"blue"|"orange"|"spectator"|"social"} names the spawn's team)");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_spawn_at(g_mutant_template_kind_ignored ? model::gameplay::Team::Blue : *team, at));
}

// {"trigger":{enter?, exit?}}: the events go in through set_fields' own writer, in the batch's one undo step.
Result<OpResult> run_trigger_source(OpContext& ctx, const Json& from, const Trs& at) {
    constexpr std::string_view kUsage = R"(create: {"trigger":{"enter"?:"<event>","exit"?:"<event>"}} names the events it sends; size it with set_fields)";
    Json fields = Json::object();
    if (!plain_source(from)) {
        if (!from.is_object()) return failed("E_ARGS", std::string(kUsage));
        for (std::size_t i = 0; i < from.keys().size(); ++i) {
            const std::string& key = from.keys()[i];
            if (key != "enter" && key != "exit") return failed("E_ARGS", std::string(kUsage));
            fields.set(key == "enter" ? "enterevent" : "exitevent", from.items()[i]);
        }
    }
    const DocMark before = mark_of(ctx.shell.document());
    if (g_mutant_template_kind_ignored) return created(ctx, before, ctx.shell.add_land_zone(ui::LandZone::Arena, at));
    Result<OpResult> made = created(ctx, before, ctx.shell.add_trigger_volume(at));
    if (!made.ok() || fields.size() == 0) return made;
    const model::Actor& trigger = ctx.shell.document().actors[before.actors];
    int index = -1;
    for (std::size_t i = 0; i < trigger.components.size() && index < 0; ++i) {
        if (find_spec(specs_of(trigger.components[i].system), "enterevent") != nullptr) index = static_cast<int>(i);
    }
    if (index < 0) return failed("E_NOTHING_CREATED", "create: the trigger volume carries no Enter event field");
    Json events = Json::object();
    Result<std::vector<ui::FieldWrite>> writes = field_writes(ctx.shell, trigger, index, fields, events);
    if (!writes.ok()) return failed_from(writes);
    const Status set = ctx.shell.commit_component_fields(writes.value(), "Set trigger events");
    if (!set.ok()) return settle(set, {});
    made.value().value_json = "{\"events\":" + events.dump() + "}";
    return made;
}

// A teleport is several linked objects with no single stock kind, so it comes from the controller's own builder.
Result<OpResult> run_teleport_source(OpContext& ctx, const Json& from, const Trs& at) {
    if (!plain_source(from)) return failed("E_ARGS", R"(create: {"teleport":{}} takes no options)");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_teleport(at));
}

Result<OpResult> run_land_zone_source(OpContext& ctx, const Json& from, const Trs& at) {
    const Json* zone = from.is_object() ? from.find("zone") : nullptr;
    const std::string name = zone != nullptr && zone->is_string() ? zone->as_string() : std::string{};
    if (name != "arena" && name != "combat") return failed("E_ARGS", R"(create: {"land_zone":{"zone":"arena"|"combat"}})");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_land_zone(name == "arena" ? ui::LandZone::Arena : ui::LandZone::Combat, at));
}

// display.set_slot: the Inspector's display picker. Without `item` it changes nothing and lists the slot's choices.
Result<OpResult> run_display_set_slot(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "display.set_slot: `id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const model::Actor* actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (actor == nullptr) return failed("E_TARGET_GONE", "display.set_slot: the target was deleted earlier in this batch");
    const ui::EditorSession& session = ctx.shell.session();
    const ui::NameTable&     names = session.names();
    const u64                nodeid = static_cast<u64>(actor->nodeid);
    const ui::CosmeticDisplays mine =
        ui::displays_with_picks(ui::read_cosmetic_displays(session.carried(), session.corpus()), nodeid, ui::slot_edits_of(*actor));
    const std::string slot_name = args["slot"].as_string();
    const codecs::CosmeticSlot* slot = nullptr;
    std::string kinds;
    for (const codecs::CustomizationRow& row : mine.customization)
        for (const codecs::CosmeticSlot& s : row.slots) {
            kinds += (kinds.empty() ? "" : "|") + ui::display_symbol(names, s.slot);
            if (ui::display_symbol(names, s.slot) == slot_name) slot = &s;
        }
    if (kinds.empty()) return failed("E_NOT_DISPLAY", "display.set_slot: " + handle_of(*actor) + " is not a cosmetic display");
    if (slot == nullptr) return failed("E_ARGS", "display.set_slot: `slot` is one of " + kinds);
    const model::Document&     doc = ctx.shell.document();
    const ui::SlotListing      listing = ui::slot_listing(names, doc, ui::cosmetic_catalog(session.corpus()), *slot);
    const std::vector<u64>&    choices = listing.choices;
    OpResult result;
    result.resolved = 1;
    const Json& item = args["item"];
    if (item.is_null()) {
        Json listed = Json::array();
        for (const std::string& label : listing.labels) listed.push(label);
        Json out = Json::object();
        out.set("shows", listing.shows);
        out.set("choices", std::move(listed));
        result.value_json = out.dump();
        return result;
    }
    const auto picked = std::ranges::find_if(choices, [&](u64 c) {
        return item.is_string() && (ui::item_label(names, &doc, c) == item.as_string() || ui::display_symbol(names, c) == item.as_string());
    });
    if (picked == choices.end())
        return failed("E_ARGS", "display.set_slot: `item` is one of the slot's " + std::to_string(choices.size()) + " choices; call it without `item` to list them");
    // The Inspector picker's and the Cosmetics panel's own body, so a map's copy shows as the GUI shows it.
    result.changed = {handle_of(*actor)};
    return settle(ui::set_display_slot(ctx.shell, actor->id, slot->slot, *picked), std::move(result));
}

// display.set_customization: the Inspector's customization widgets, through the registry's customization kind.
Result<OpResult> run_display_set_customization(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "display.set_customization: `id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const model::Actor* actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (actor == nullptr) return failed("E_TARGET_GONE", "display.set_customization: the target was deleted earlier in this batch");
    const EntityAdapter* adapter = find_entity_adapter("customization");
    if (adapter == nullptr) return failed("E_NOT_IMPLEMENTED", "display.set_customization: the customization kind is not registered");
    Entity entity;
    entity.id = handle_of(*actor);
    entity.key[0] = static_cast<u32>(actor->id);
    OpResult result;
    result.resolved = 1;
    result.changed = {handle_of(*actor)};
    return settle(adapter->write(ctx, entity, args["fields"]), std::move(result));
}

// A Wwise event id: "0x0da43843", decimal text or a number.
std::optional<u32> sound_event_arg(const Json& v) {
    if (v.is_number()) {
        const double d = v.as_number(-1);
        if (d < 0 || d > 4294967295.0 || d != std::floor(d)) return std::nullopt;
        return static_cast<u32>(d);
    }
    std::string_view text = v.as_string();
    int base = 10;
    if (text.starts_with("0x") || text.starts_with("0X")) {
        text.remove_prefix(2);
        base = 16;
    }
    u32 id{};
    const auto r = std::from_chars(text.data(), text.data() + text.size(), id, base);
    if (text.empty() || r.ec != std::errc{} || r.ptr != text.data() + text.size()) return std::nullopt;
    return id;
}

// The controller places it, so the event is checked against the game's banks and starts at its stock distance.
Result<OpResult> run_ambient_sound_source(OpContext& ctx, const Json& from, const Trs& at) {
    const Json* event = from.is_object() ? from.find("event") : nullptr;
    const std::optional<u32> id = event != nullptr ? sound_event_arg(*event) : std::nullopt;
    if (!id) return failed("E_ARGS", R"(create: {"ambient_sound":{"event":"0x<hex>"}} names an event {"k":"catalog","domain":"sounds"} lists)");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_ambient_sound(*id, at));
}

// PARTICLES Â§3.7 (A1): the Effect card's "Edit this effect's look" buttons. `from` is an emitter (fx:<object>.<card>)
// or an effect stem; apply_to "one" points that emitter at the copy, "all" every emitter playing the effect, or a list
// of emitters. One History step, through ui::fork_effect as the card's buttons.
std::optional<ui::EmitterRef> emitter_handle(std::string_view id) {
    if (!id.starts_with("fx:")) return std::nullopt;
    const std::size_t dot = id.find('.', 3);
    if (dot == std::string_view::npos) return std::nullopt;
    u32 actor = 0, card = 0;
    const auto a = std::from_chars(id.data() + 3, id.data() + dot, actor);
    const auto c = std::from_chars(id.data() + dot + 1, id.data() + id.size(), card);
    if (a.ec != std::errc{} || a.ptr != id.data() + dot || c.ec != std::errc{} || c.ptr != id.data() + id.size()) return std::nullopt;
    return ui::EmitterRef{ActorId{actor}, card};
}

Result<OpResult> run_effect_fork(OpContext& ctx, const Json& args) {
    const model::Document& doc = ctx.shell.document();
    const std::string from = args["from"].is_string() ? args["from"].as_string() : std::string();
    const std::optional<ui::EmitterRef> source = emitter_handle(from);
    std::optional<u64> effect;
    if (source) {
        const model::Actor* actor = model::find_actor(doc, source->actor);
        if (actor == nullptr || source->component >= actor->components.size() || !model::particle::is_particle(actor->components[source->component])) {
            return failed("E_TARGET_GONE", "effect.fork: " + from + " is not a particle emitter");
        }
        effect = ui::played_effect(actor->components[source->component]);
    } else if (from.starts_with("0x") && from.size() > 2) {
        u64 v = 0;
        if (std::from_chars(from.data() + 2, from.data() + from.size(), v, 16).ptr == from.data() + from.size()) effect = v;
    }
    if (!effect) return failed("E_ARGS", R"(effect.fork: `from` is an emitter "fx:<object>.<card>" or an effect stem "0x<hex>")");
    std::vector<ui::EmitterRef> rows;
    const Json& apply = args["apply_to"];
    const std::string scope = apply.is_string() ? apply.as_string() : std::string(apply.is_array() ? "" : "one");
    if (apply.is_array()) {
        for (std::size_t i = 0; i < apply.size(); ++i) {
            const std::optional<ui::EmitterRef> row = emitter_handle(apply[i].is_string() ? apply[i].as_string() : std::string());
            if (!row) return failed("E_ARGS", "effect.fork: apply_to lists emitters fx:<object>.<card>");
            rows.push_back(*row);
        }
    } else if (scope == "all") {
        rows = ui::emitters_playing(doc, *effect);
    } else if (scope == "one") {
        if (!source) return failed("E_ARGS", R"(effect.fork: apply_to "one" needs `from` to be an emitter fx:<object>.<card>)");
        rows.push_back(*source);
    } else {
        return failed("E_ARGS", R"(effect.fork: apply_to is "one", "all" or a list of emitters)");
    }
    Result<u64> fork = ui::fork_effect(ctx.shell, *effect, rows);
    if (!fork.has_value()) return Result<OpResult>(std::vector<Diagnostic>(fork.diagnostics().begin(), fork.diagnostics().end()));
    const HexKey forked(fork.value(), foundation::k0xHex16);
    OpResult result;
    result.added.push_back(KeyText("fxr:", forked, IdKind::Asset));
    for (const ui::EmitterRef& r : rows) result.changed.push_back("fx:" + std::to_string(static_cast<u32>(r.actor)) + "." + std::to_string(r.component));
    Json value = Json::object();
    value.set("effect", id_json(forked));
    value.set("id", id_json(forked, "fxr:"));
    result.value_json = value.dump();
    return result;
}

// The palette's Effects drop and this create share EditorController::add_particle_effect: one History step.
Result<OpResult> run_particle_effect_source(OpContext& ctx, const Json& from, const Trs& at) {
    const std::shared_ptr<const importers::EffectCatalog> catalog = ui::effect_catalog();
    if (catalog == nullptr || catalog->all().empty()) return failed("PARTICLE.CATALOG_MISSING", "create particle_effect: " + ui::effect_catalog_unavailable());
    const Json* effect = from.is_object() ? from.find("effect") : nullptr;
    const importers::StockEffect* stock = effect != nullptr && effect->is_string() ? find_effect(*catalog, effect->as_string()) : nullptr;
    if (stock == nullptr) {
        return failed("E_ARGS", R"(create: {"particle_effect":{"effect":"<label or 0x stem>"}} names an effect {"k":"catalog","domain":"effects"} lists)");
    }
    const Json* host = from.find("on");
    if (host == nullptr) {
        const DocMark before = mark_of(ctx.shell.document());
        Status status = ctx.shell.add_particle_effect(stock->name, at, std::nullopt);
        if (status.ok() && g_mutant_particle_create_twice) status = ctx.shell.add_particle_effect(stock->name, at, std::nullopt);
        return created(ctx, before, status);
    }
    Result<std::vector<std::string>> targets = resolve_targets(ctx, *host, 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "create particle_effect: `on` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = 1;
    return settle(ctx.shell.add_particle_effect(stock->name, at, live.value().front()), std::move(result));
}

std::optional<Vec3> zone_vec3(const Json& j) {
    if (!j.is_array() || j.size() != 3) return std::nullopt;
    for (const Json& v : j.items()) {
        if (!v.is_number()) return std::nullopt;
    }
    return Vec3{static_cast<f32>(j[std::size_t{0}].as_number()), static_cast<f32>(j[1].as_number()), static_cast<f32>(j[2].as_number())};
}

// The Reverb zone template, standing on `at`: the same controller call as Gameplay > Audio > Add Reverb Zone.
Result<OpResult> run_reverb_zone_source(OpContext& ctx, const Json& from, const Trs& at) {
    if (!from.is_object()) return failed("E_ARGS", R"(create: {"reverb_zone":{bus?, level?, half_extents?}} takes an object)");
    std::optional<u32> bus;
    f32 level = 1.f;
    Vec3 half = persist::kReverbZoneHalfExtents;
    if (const Json* b = from.find("bus")) {
        bus = sound_event_arg(*b);
        if (!bus) return failed("E_ARGS", R"(create reverb_zone: bus is "0x<hex>" from {"k":"catalog","domain":"reverbs"})");
    }
    if (const Json* l = from.find("level")) {
        if (!l->is_number()) return failed("E_ARGS", "create reverb_zone: level is a number from 0 to 1");
        level = static_cast<f32>(l->as_number());
    }
    if (const Json* h = from.find("half_extents")) {
        const std::optional<Vec3> v = zone_vec3(*h);
        if (!v) return failed("E_ARGS", "create reverb_zone: half_extents is [x,y,z] in metres");
        half = *v;
    }
    u32 index = 0;
    const Status status = ctx.shell.add_sound_zone({Vec3{at.pos.x, at.pos.y + half.y, at.pos.z}, half}, bus, level, &index);
    OpResult result;
    if (status.ok()) result.value_json = R"({"zone":)" + std::to_string(index) + "}";
    return settle(status, std::move(result));
}

Result<OpResult> run_sound_zone_set(OpContext& ctx, const Json& args) {
    const Json& zone = args["zone"];
    if (!zone.is_number() || zone.as_number() < 0 || zone.as_number() > 1e6 || zone.as_number() != static_cast<double>(static_cast<u32>(zone.as_number()))) {
        return failed("E_ARGS", R"(sound_zone.set: zone is an index from {"k":"catalog","domain":"sound_zones"})");
    }
    if (!args["fields"].is_object() || args["fields"].keys().empty()) return failed("E_ARGS", "sound_zone.set: fields holds bus, level, center or half_extents");
    Json fields = args["fields"];
    if (args["fields"]["bus"].is_string()) {
        const std::optional<u32> bus = sound_event_arg(args["fields"]["bus"]);
        if (!bus) return failed("E_ARGS", R"(sound_zone.set: bus is "0x<hex>" from {"k":"catalog","domain":"reverbs"})");
        fields.set("bus", static_cast<double>(*bus));
    }
    const EntityAdapter* adapter = find_entity_adapter("sound_zone");
    if (adapter == nullptr) return failed("E_NOT_IMPLEMENTED", "sound_zone.set: the sound_zone kind is not registered");
    const u32 index = static_cast<u32>(zone.as_number());
    Entity entity;
    entity.id = "snd:" + std::to_string(index);
    entity.key[0] = index;
    OpResult result;
    result.value_json = R"({"zone":)" + std::to_string(index) + "}";
    return settle(adapter->write(ctx, entity, fields), std::move(result));
}

Result<OpResult> run_sound_point_source(OpContext& ctx, const Json& from, const Trs& at) {
    if (!plain_source(from)) return failed("E_ARGS", R"(create: {"sound_point":{}} takes no options)");
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_sound_point(at));
}

Result<OpResult> run_ambient_sound_set(OpContext& ctx, const Json& args) {
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", "ambient_sound.set: `id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    const ActorId id = live.value().front();
    const model::Actor* actor = model::find_actor(ctx.shell.document(), id);
    if (actor == nullptr) return failed("E_TARGET_GONE", "ambient_sound.set: the target was deleted earlier in this batch");
    std::optional<ui::AmbientSoundFields> now;
    for (const model::ComponentInstance& c : actor->components) {
        if ((now = ui::ambient_sound_fields(c))) break;
    }
    if (!now) return failed("E_NOT_AMBIENT", "ambient_sound.set: " + handle_of(*actor) + " has no ambient sound");
    const Json& event = args["event"];
    const Json& distance = args["distance"];
    if (event.is_null() && distance.is_null()) return failed("E_ARGS", "ambient_sound.set: give `event`, `distance` or both");
    ui::AmbientSoundFields next = *now;
    if (!event.is_null()) {
        const std::optional<u32> e = sound_event_arg(event);
        if (!e) return failed("E_ARGS", "ambient_sound.set: `event` is an event id such as \"0x0da43843\"");
        next.event = *e;
    }
    if (distance.is_number()) next.audible_distance = static_cast<f32>(distance.as_number());
    else if (distance.as_string() == "stock") next.audible_distance = ui::sound_events()->audible_distance_for(next.event);
    else if (!distance.is_null()) return failed("E_ARGS", "ambient_sound.set: `distance` is metres or \"stock\"");
    OpResult result;
    result.changed  = {handle_of(*actor)};
    result.resolved = 1;
    return settle(ctx.shell.set_ambient_sound(id, next), std::move(result));
}

// {"light":{kind, use?, <light.set field>...}}: the Add Light menu's light (EditorController::add_light), posed as the
// menu poses it, its fields set through light.set's writer, all in the batch's one undo step.
Result<OpResult> run_light_source(OpContext& ctx, const Json& from, const Trs& at) {
    constexpr std::string_view kUsage =
        R"(create: {"light":{"kind":"point"|"spot"|"directional","use"?:"both"|"live"|"baked", ...light.set fields}})";
    if (!from.is_object()) return failed("E_ARGS", std::string(kUsage));
    const std::string& kind_name = from["kind"].as_string();
    LightKind kind = LightKind::Point;
    f32       pitch_deg = 0.f;   // the menu aims a spot straight down and pitches a sun 50 degrees
    if (kind_name == "spot") {
        kind      = LightKind::Spot;
        pitch_deg = 90.f;
    } else if (kind_name == "directional") {
        kind      = LightKind::Directional;
        pitch_deg = 50.f;
    } else if (kind_name != "point") {
        return failed("E_ARGS", std::string(kUsage));
    }
    model::LightUse use = model::LightUse::Both;
    if (const Json& u = from["use"]; !u.is_null()) {
        if (u.as_string() == "live") use = model::LightUse::RuntimeOnly;
        else if (u.as_string() == "baked") use = model::LightUse::BakedOnly;
        else if (u.as_string() != "both") return failed("E_ARGS", std::string(kUsage));
    }
    // Every field is checked before the light exists, so a bad one adds nothing.
    model::LightFields probe{};
    for (std::size_t i = 0; i < from.keys().size(); ++i) {
        const std::string& key = from.keys()[i];
        if (key == "kind" || key == "use") continue;
        const Status set = set_light_field(probe, key, from.items()[i]);
        if (!set.ok()) return settle(set, {});
    }
    const f32 half = pitch_deg * 0.5f * 3.14159265f / 180.f;
    const f32 sp = std::sin(half), cp = std::cos(half);
    const Quat& yaw = at.rot;
    Trs pose = at;
    pose.rot = {yaw.w * sp + yaw.x * cp, yaw.y * cp + yaw.z * sp, yaw.z * cp - yaw.y * sp, yaw.w * cp - yaw.x * sp};   // yaw * pitch

    const Result<LightId> added = ctx.shell.add_light(kind, use, pose);
    if (!added.has_value()) return failed_from(added);
    const model::Document& doc = ctx.shell.document();
    const auto light = std::find_if(doc.lights.begin(), doc.lights.end(), [&](const model::SceneLight& l) { return l.id == added.value(); });
    if (light == doc.lights.end()) return failed("E_NOTHING_CREATED", "create: the light was not added");
    OpResult result;
    result.added      = {light_handle(*light)};
    result.value_json = "{\"light\":\"" + light_handle(*light) + "\",\"name\":" + Json(light->name).dump() + "}";
    model::LightFields next = model::read_fields(*light);
    std::size_t fields = 0;
    for (std::size_t i = 0; i < from.keys().size(); ++i) {
        const std::string& key = from.keys()[i];
        if (key == "kind" || key == "use") continue;
        (void)set_light_field(next, key, from.items()[i]);
        ++fields;
    }
    if (fields == 0 || g_mutant_light_source_drops_fields) return settle(Status{}, std::move(result));
    ctx.shell.end_light_edit();
    return settle(ctx.shell.set_light_fields(added.value(), next), std::move(result));
}

// {"kit":"<key>"} | {"kit":{"key", fill?}}: the Content panel's kit drop (EditorController::add_kit, one undo entry),
// in the kit's own rotation at `at`; a kit that needs one already placed lands with it, as the drop's ghost shows.
Result<OpResult> run_kit_source(OpContext& ctx, const Json& from, const Trs& at) {
    constexpr std::string_view kUsage = R"(create: {"kit":"<key>"} or {"kit":{"key":"<key>","fill"?:"all"|"missing_only"}})";
    std::string                     key;
    std::optional<persist::KitFill> fill;   // unset: as the Add menu, All, then Missing only where the level holds pieces
    if (from.is_string()) {
        key = from.as_string();
    } else if (from.is_object()) {
        for (std::size_t i = 0; i < from.keys().size(); ++i) {
            const std::string& k = from.keys()[i];
            const Json&        v = from.items()[i];
            if (k == "key" && v.is_string()) key = v.as_string();
            else if (k == "fill" && v.as_string() == "missing_only") fill = persist::KitFill::MissingOnly;
            else if (k == "fill" && v.as_string() == "all") fill = persist::KitFill::All;
            else return failed("E_ARGS", std::string(kUsage));
        }
    }
    if (key.empty()) return failed("E_ARGS", std::string(kUsage));
    if (std::abs(at.rot.w) < 0.99999f) return failed("E_ARGS", "create: a kit lands in its own rotation; drop `yaw`");

    std::optional<kits::Kit> kit;
    std::string              known;
    for (Result<kits::Kit>& k : kits::read_kits(ui::EditorController::kits_directory())) {
        if (!k.has_value()) continue;
        known += (known.empty() ? "" : ", ") + k.value().key;
        if (k.value().key == key) kit = std::move(k.value());
    }
    if (!kit) return failed("E_NOT_FOUND", "create: no kit \"" + key + "\"; the kits are " + known);
    const Trs         dropped = ui::kit_drop_pose(*kit, g_mutant_kit_ignores_at ? Vec3{} : at.pos, ui::stands_alone(*kit) ? ctx.shell.donor_level(kit->source) : nullptr);
    const std::string follows = ui::kit_landing(*kit, ctx.shell.document(), dropped).follows;
    const DocMark     before  = mark_of(ctx.shell.document());
    Status added = ctx.shell.add_kit(key, dropped, fill.value_or(persist::KitFill::All));
    const auto blocking = std::ranges::find(added.diagnostics(), Severity::Blocking, &Diagnostic::severity);
    if (!fill && !g_mutant_kit_fill_all && blocking != added.diagnostics().end() && blocking->code == "KIT.ALREADY_HAS") {
        added = ctx.shell.add_kit(key, dropped, persist::KitFill::MissingOnly);
    }
    Json value = Json::object();
    value.set("kit", key);
    value.set("objects", static_cast<u64>(ctx.shell.document().actors.size() - before.actors));
    if (!follows.empty()) value.set("follows", follows);
    const std::string warning = added.ok() ? ui::objective_warning(ctx.shell, *kit) : std::string();
    Result<OpResult>  made = created(ctx, before, std::move(added), std::move(value));
    if (made.has_value() && !warning.empty()) made.value().warnings.push_back(warning);
    return made;
}

// {"prop":"<name>"} | {"prop":{name, level?, n?}}: a Content panel prop from any stock level, placed as the panel's drop
// places it (EditorController::add_from_palette: one undo step, with the links and warnings it carries from its level),
// in the prop's own turn and size at `at`, with `yaw` on top.
Result<OpResult> run_prop_source(OpContext& ctx, const Json& from, const Trs& at) {
    constexpr std::string_view kUsage =
        R"(create: {"prop":"<name>"} or {"prop":{"name":"<name>","level"?:"<level>","n"?:<n>}}; ec_read {"k":"catalog","domain":"props","q":"<words>"} lists them)";
    std::string        name, level;
    std::optional<u32> n;
    if (from.is_string()) {
        name = from.as_string();
    } else if (from.is_object()) {
        for (std::size_t i = 0; i < from.keys().size(); ++i) {
            const std::string& k = from.keys()[i];
            const Json&        v = from.items()[i];
            if (k == "name" && v.is_string()) name = v.as_string();
            else if (k == "level" && v.is_string()) level = v.as_string();
            else if (k == "n" && v.is_number() && v.as_number() >= 1 && v.as_number() == std::floor(v.as_number())) n = static_cast<u32>(v.as_number());
            else return failed("E_ARGS", std::string(kUsage));
        }
    }
    if (name.empty()) return failed("E_ARGS", std::string(kUsage));
    Result<const std::vector<importers::PaletteEntry>*> props = ready_props("create");
    if (!props.has_value()) return failed_from(props);
    const std::vector<importers::PaletteEntry>& entries = *props.value();

    std::vector<std::size_t> matches;
    std::vector<std::string> on;   // every level with a prop of that name
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const importers::PaletteEntry& e = entries[i];
        if (e.label != name) continue;
        if (std::ranges::find(on, e.level) == on.end()) on.push_back(e.level);
        if (level.empty() || e.level == level) matches.push_back(i);
    }
    std::string levels;
    for (const std::string& l : on) levels += (levels.empty() ? "" : ", ") + l;
    const std::string quoted = "\"" + name + "\"";
    if (on.empty()) {
        return failed("E_NOT_FOUND", "create: the Library has no prop " + quoted + R"(; ec_read {"k":"catalog","domain":"props","q":"<words>"} finds props by name)");
    }
    if (matches.empty()) return failed("E_NOT_FOUND", "create: " + level + " has no prop " + quoted + "; it is on " + levels);
    if (level.empty() && on.size() > 1) {
        return failed("E_ARGS", "create: several levels have a prop " + quoted + "; name its `level`: " + levels);
    }
    const std::string count = std::to_string(matches.size());
    if (!n && matches.size() > 1) {
        return failed("E_ARGS", "create: " + entries[matches.front()].level + " has " + count + " props named " + quoted + "; give `n` 1.." + count +
                                    " as catalog props numbers them");
    }
    if (n && *n > matches.size()) return failed("E_ARGS", "create: `n` is 1.." + count + " for the props named " + quoted + " on " + entries[matches.front()].level);

    const std::size_t              entry = matches[n ? *n - 1 : 0];
    const importers::PaletteEntry& e     = entries[entry];
    Trs pose = e.pose;
    pose.pos = at.pos;
    pose.rot = quat_mul(at.rot, e.pose.rot);   // exact when there is no yaw: the drop's own pose
    if (g_mutant_prop_pose_dropped) pose = at;
    const DocMark before = mark_of(ctx.shell.document());
    const Status  added  = ctx.shell.add_from_palette(static_cast<ui::PaletteEntryId>(entry), pose);
    // The first prop of another level waits for a worker to read that level.
    for (const Diagnostic& d : added.diagnostics()) {
        if (d.code == "CB.STOCK.INDEXING") return failed("E_BUSY", "create: " + d.message + " retry_after 500 ms");
    }
    Json value = Json::object();
    value.set("prop", e.label);
    value.set("level", e.level);
    return created(ctx, before, added, std::move(value));
}

// Add Button surveys several stock levels for a button to copy (seconds), so the source runs that survey on a
// worker, as the menu does, and answers E_BUSY until it is done. A pick is kept per install; a refusal is not.
struct ButtonSurveyOutcome {
    Result<persist::StockButtonPick> pick;
    Status                           skipped;
};
struct ButtonSurvey {
    std::future<ButtonSurveyOutcome>   running;
    std::filesystem::path              corpus;
    std::optional<ButtonSurveyOutcome> done;
};
ButtonSurvey g_button_survey;

Result<OpResult> still_surveying() {
    return failed("E_BUSY", "create: Add Button is still finding a stock button to copy; retry_after 500 ms");
}

Result<OpResult> run_stock_button(OpContext& ctx, const std::filesystem::path& roster, const Trs& at) {
    ButtonSurvey&                b      = g_button_survey;
    const std::filesystem::path& corpus = ctx.shell.session().corpus();
    if (b.running.valid()) {
        if (b.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return still_surveying();
        b.done = b.running.get();
    }
    if (!b.done || b.corpus != corpus) {
        Result<std::vector<persist::StockKiosk>> templates = ctx.shell.stock_button_templates(roster);
        if (!templates.has_value()) return failed_from(templates);
        b.corpus = corpus;
        b.done.reset();
        b.running = ui::app_async([corpus, list = std::move(templates.value())] {
            Status                           skipped;
            Result<persist::StockButtonPick> pick = ui::EditorController::survey_stock_buttons(corpus, list, skipped);
            return ButtonSurveyOutcome{std::move(pick), std::move(skipped)};
        });
        return still_surveying();
    }
    if (!b.done->pick.has_value()) {
        Result<OpResult> refused = b.done->pick.diagnostics().empty()
                                       ? failed("BUTTON.NO_PICK", "create: Add Button found no stock button to copy")
                                       : failed_from(b.done->pick);
        b.done.reset();
        return refused;
    }
    const DocMark before = mark_of(ctx.shell.document());
    Status            added   = ctx.shell.add_stock_button(b.done->pick.value(), at);
    const Status      skipped = std::exchange(b.done->skipped, {});   // reported once, as the menu does
    for (const Diagnostic& d : skipped.diagnostics()) added.add(d);
    return created(ctx, before, added);
}

// The Screens page's Add to this level finds the library screen's donors on a worker, over the open level and then the
// roster's levels (seconds), as the page does; E_BUSY until that survey is done. A finished survey is used once.
struct LibraryScreenSurvey {
    struct Found {
        Result<std::vector<persist::StockButtonPick>> donors;
        Status                                        skipped;
    };
    std::future<Found>    running;
    std::filesystem::path corpus;
    std::string           level;
    u64                   canvas{};
    std::optional<Found>  done;
};
LibraryScreenSurvey g_library_screen_survey;

Result<OpResult> still_finding_library_screen() {
    return failed("E_BUSY", "screen.add_library: Add to this level is still finding the level that holds the screen; retry_after 500 ms");
}

std::optional<u64> canvas_arg(const Json& v) {
    if (!v.is_string()) return std::nullopt;
    if (const std::optional<u64> unnamed = ui::resolve_unnamed(v.as_string())) return unnamed;
    return foundation::parse_hex(v.as_string(), foundation::k0xHex16);
}

Result<OpResult> run_screen_add_library(OpContext& ctx, const Json& args) {
    const std::optional<u64> canvas = canvas_arg(args["canvas"]);
    Trs                      at;
    if (!canvas || !read_vec3(args["at"], at.pos)) {
        return failed("E_ARGS", R"(screen.add_library needs canvas (a library screen's canvas, "0x<16 hex>") and at:[x,y,z])");
    }
    ui::EditorSession& session = ctx.shell.session();
    if (!session.is_open()) return failed("UI.EDIT.NO_LEVEL", "screen.add_library: open a level first");
    LibraryScreenSurvey& l = g_library_screen_survey;
    if (l.running.valid()) {
        if (l.running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return still_finding_library_screen();
        l.done = l.running.get();
    }
    if (!l.done || l.corpus != session.corpus() || l.level != session.map_name() || l.canvas != *canvas) {
        const ContentServices&      services = content_services();
        const std::filesystem::path roster   = services.roster ? services.roster() : std::filesystem::path{};
        if (roster.empty()) return failed("E_UNAVAILABLE", "screen.add_library: finding the screen's level needs the level roster, which this editor has not set");
        const Result<std::vector<persist::RosterEntry>> entries = persist::read_level_roster(roster);
        if (!entries.has_value()) return failed_from(entries);
        std::vector<std::string> levels{session.map_name()};
        for (const persist::RosterEntry& r : entries.value())
            if (r.name != levels.front()) levels.push_back(r.name);
        l.corpus = session.corpus();
        l.level  = session.map_name();
        l.canvas = *canvas;
        l.done.reset();
        l.running = ui::app_async([corpus = l.corpus, canvas = *canvas, levels = std::move(levels),
                                                    doc_names = ui::snapshot_id_names(session.document(), session.names()),
                                                    game_names = ui::game_name_source(session.names_shared())] {
            const foundation::ScopedIdNamer namer(doc_names, game_names);
            Status skipped;
            Result<std::vector<persist::StockButtonPick>> donors = ui::EditorController::find_library_screen(corpus, canvas, levels, skipped);
            return LibraryScreenSurvey::Found{std::move(donors), std::move(skipped)};
        });
        return still_finding_library_screen();
    }
    LibraryScreenSurvey::Found found = std::move(*l.done);
    l.done.reset();
    foundation::fill_names(found.skipped);
    foundation::fill_names(found.donors);
    if (!found.donors.has_value()) {
        return found.donors.diagnostics().empty() ? failed("SCREEN.NO_DONOR", "screen.add_library: no level of the roster holds that screen")
                                                  : failed_from(found.donors);
    }
    const DocMark before = mark_of(ctx.shell.document());
    Status        added  = ctx.shell.add_library_screen(found.donors.value(), at, true);
    for (const Diagnostic& d : found.skipped.diagnostics()) added.add(d);
    return created(ctx, before, added);
}

Result<OpResult> run_stock_kiosk(OpContext& ctx, const std::filesystem::path& roster, const Json& spec, const Trs& at) {
    std::string title, level;
    for (std::size_t i = 0; i < spec.keys().size(); ++i) {
        const std::string& k = spec.keys()[i];
        const Json&        v = spec.items()[i];
        if (k == "kiosk" && v.is_string()) title = v.as_string();
        else if (k == "level" && v.is_string()) level = v.as_string();
        else return failed("E_ARGS", R"(create: {"stock":{"kiosk":"<title>","level"?:"<level>"}})");
    }
    Result<std::vector<persist::LibraryKiosk>> kiosks = ctx.shell.library_kiosks(roster);
    if (!kiosks.has_value()) return failed_from(kiosks);
    std::vector<const persist::LibraryKiosk*> matches;
    std::string                               known;
    for (const persist::LibraryKiosk& k : kiosks.value()) {
        known += (known.empty() ? "" : ", ") + k.kiosk.level + ": " + k.kiosk.title;
        if (k.kiosk.title == title && (level.empty() || k.kiosk.level == level)) matches.push_back(&k);
    }
    if (known.empty()) known = "none on the levels this install has";
    if (title.empty()) return failed("E_ARGS", R"(create: {"stock":{"kiosk":"<title>","level"?:"<level>"}} names a kiosk; the kiosks are )" + known);
    if (matches.empty()) return failed("E_NOT_FOUND", "create: no stock kiosk \"" + title + "\"" + (level.empty() ? "" : " on " + level) + "; the kiosks are " + known);
    if (matches.size() > 1) return failed("E_ARGS", "create: several levels have a stock kiosk \"" + title + "\"; name its `level`. The kiosks are " + known);
    const DocMark before = mark_of(ctx.shell.document());
    return created(ctx, before, ctx.shell.add_library_kiosk(*matches.front(), g_mutant_stock_ignores_at ? Trs{} : at));
}

// {"stock":"button"} | {"stock":{"kiosk", level?}}: the Gameplay menu's Add Button and Insert Stock Kiosk.
Result<OpResult> run_stock_source(OpContext& ctx, const Json& from, const Trs& at) {
    const ContentServices&      services = content_services();
    const std::filesystem::path roster   = services.roster ? services.roster() : std::filesystem::path{};
    if (roster.empty()) return failed("E_UNAVAILABLE", "create: the stock button and kiosk lists need the level roster, which this editor has not set");
    if (from.is_string() && from.as_string() == "button") return run_stock_button(ctx, roster, at);
    if (from.is_string() && from.as_string() == "kiosk") return run_stock_kiosk(ctx, roster, Json::object(), at);
    if (from.is_object()) return run_stock_kiosk(ctx, roster, from, at);
    return failed("E_ARGS", R"(create: {"stock":"button"} or {"stock":{"kiosk":"<title>","level"?:"<level>"}}; {"stock":"kiosk"} lists the kiosks)");
}

// The card's Import image...: an image file into one of a component's texture slots, as a new project texture.
Result<OpResult> run_import_texture(OpContext& ctx, const Json& args) {
    const std::string op = "component.import_texture: ";
    Result<std::vector<std::string>> targets = resolve_targets(ctx, targets_of(args), 1);
    if (!targets.ok()) return failed_from(targets);
    if (targets.value().size() != 1) return failed("E_SELECTOR_NOT_SINGLE", op + "`id` names exactly one object, not " + std::to_string(targets.value().size()));
    const Result<std::vector<ActorId>> live = live_actors(ctx, targets.value());
    if (!live.ok()) return failed_from(live);
    if (!args["component"].is_string() || !args["field"].is_string() || !args["file"].is_string()) {
        return failed("E_ARGS", op + "`component` is the card, `field` its texture slot, `file` the full path of a PNG, JPG, TGA or BMP");
    }
    const Result<std::filesystem::path> file = checked_local_path(args["file"].as_string(), "file");
    if (!file.has_value()) return failed_from(file);
    const model::Actor* actor = model::find_actor(ctx.shell.document(), live.value().front());
    if (actor == nullptr) return failed("E_TARGET_GONE", op + "the target was deleted earlier in this batch");
    const int index = component_index(*actor, args["component"].as_string());
    if (index < 0) {
        return failed("E_COMPONENT_UNKNOWN", op + handle_of(*actor) + " carries no \"" + args["component"].as_string() + "\" (it has " + components_of(*actor) + ")");
    }
    const model::ComponentInstance& comp = actor->components[static_cast<std::size_t>(index)];
    const std::span<const inspect::FieldSpec> specs = specs_of(comp.system);
    const inspect::FieldSpec* spec = find_spec(specs, args["field"].as_string());
    const std::optional<FieldId> id = spec != nullptr && spec->texture_role != 0 ? inspect::field_id(comp.system, spec->field) : std::nullopt;
    if (!id) {
        std::string slots;
        for (const inspect::FieldSpec& s : specs) {
            if (s.texture_role != 0) slots += (slots.empty() ? "" : ", ") + std::string(s.label);
        }
        return failed("E_FIELD_UNKNOWN", op + component_name(comp.system) + " has no texture slot \"" + args["field"].as_string() + "\"; its texture slots are " +
                                             (slots.empty() ? "none" : slots));
    }
    const Result<u64> texture = ctx.shell.import_component_texture(actor->id, index, *id, static_cast<codecs::InputRole>(spec->texture_role), file.value());
    if (!texture.has_value()) return failed_from(texture);
    OpResult result;
    result.changed.assign(targets.value().begin(), targets.value().end());
    result.resolved = 1;
    Json value      = Json::object();
    value.set("texture", id_json(HexKey(texture.value(), foundation::k0xHex16)));
    result.value_json = value.dump();
    return result;
}

const bool registered = [] {
    OpDef set_fields;
    set_fields.name      = "set_fields";
    set_fields.signature = "set_fields {id|ids | where?, filters?, kinds?, except?, component?, sub?, kind?, fields:{label|pattern: value|transform}, scope?: everywhere|only_selected, props?, dry_run?}";
    set_fields.summary   = "Sets fields of anything find returns (lights, volumetric vol:, materials mat:, screen elements, colour sources, sound and "
                           "visibility zones; component cards with `component`), by the labels describe lists, in their units; read-only fields refuse "
                           "with their reason, and one bad field changes nothing. A material with scope only_selected gives `props` their own copy. "
                           "A query (find's where/filters/kinds/except) instead of ids edits every match; a colour field takes a transform "
                           "({hue_to}, {hue_shift}, {sat_scale}, {val_scale}, {multiply}, only_hue) computed per colour.";
    set_fields.examples  = {R"({"op":"set_fields","id":"$door","component":"Trigger zone","fields":{"Enabled":true}})",
                            R"({"op":"set_fields","where":{"box":{"center":[0,0,0],"half":[20,10,20]}},"filters":[{"field":"*colour*","op":"hue_between","value":[190,250]}],"fields":{"*colour*":{"hue_to":280,"only_hue":[190,250],"feather":12}},"dry_run":true})"};
    set_fields.run       = run_set_fields;
    register_op(std::move(set_fields));

    OpDef add_component;
    add_component.name      = "add_component";
    add_component.signature = "add_component {id, system, init?:{label: value}}";
    add_component.summary   = "Adds a game component Add Component offers, with the components stock objects of that kind always carry.";
    add_component.examples  = {R"({"op":"add_component","id":"$crate","system":"Spawn point"})"};
    add_component.run       = run_add_component;
    register_op(std::move(add_component));

    OpDef remove_component;
    remove_component.name      = "remove_component";
    remove_component.signature = "remove_component {id, component}";
    remove_component.summary   = "Takes a component card off an object, as the Remove behaviour in Details does.";
    remove_component.examples  = {R"({"op":"remove_component","id":"<handle>","component":"Spawn point"})"};
    remove_component.run       = run_remove_component;
    register_op(std::move(remove_component));

    OpDef import_texture;
    import_texture.name      = "component.import_texture";
    import_texture.signature = "component.import_texture {id, component, field, file}";
    import_texture.summary   = "Puts an image file (PNG, JPG, TGA, BMP) in a component card's texture slot, as the card's Import image... does: the "
                               "file becomes a project texture and the slot names it, one undo step; returns {texture}. Material slots use texture.import.";
    import_texture.examples  = {R"({"op":"component.import_texture","id":"$sign","component":"Decal","field":"Colour","file":"<full path>.png"})"};
    import_texture.run       = run_import_texture;
    register_op(std::move(import_texture));

    OpDef light_set;
    light_set.name      = "light.set";
    light_set.signature = "light.set {id, fields:{name: value}}";
    light_set.summary   = "Edits a light (colour, intensity, range, cone, shadows, use, attach); the light's own rules refuse illegal values.";
    light_set.examples  = {R"({"op":"light.set","id":"<light handle from find>","fields":{"intensity":2.5,"colour":[1,0.8,0.6]}})"};
    light_set.run       = run_light_set;
    register_op(std::move(light_set));

    OpDef display_set;
    display_set.name      = "display.set_slot";
    display_set.signature = "display.set_slot {id, slot, item?}";
    display_set.summary   = "Picks the game item a cosmetic display shows in a slot (pattern, decal, tint...); without item, lists the choices.";
    display_set.examples  = {R"({"op":"display.set_slot","id":"$display","slot":"decal"})"};
    display_set.run       = run_display_set_slot;
    register_op(std::move(display_set));

    OpDef customization_set;
    customization_set.name      = "display.set_customization";
    customization_set.signature = "display.set_customization {id, fields:{chassismodel|lbracermodel|rbracermodel|boostermodel: name|\"none\", priority, modelloadtime}}";
    customization_set.summary   = "Sets the models, priority and model load time of an object's customization row; each field is one undo step. "
                                  "describe {\"kind\":\"customization\"} lists the model choices.";
    customization_set.examples  = {R"({"op":"display.set_customization","id":"$display","fields":{"boostermodel":"none","priority":5}})"};
    customization_set.run       = run_display_set_customization;
    register_op(std::move(customization_set));

    OpDef effect_fork;
    effect_fork.name      = "effect.fork";
    effect_fork.signature = R"(effect.fork {from:"fx:<object>.<card>"|"0x<effect stem>", apply_to:"one"|"all"|["fx:..."]})";
    effect_fork.summary   = "Makes an editable copy of a game particle effect under a new key and points the emitters at it (one History step); "
                            "returns {effect, id}. Edit the copy with set_fields {kind:\"effect_recipe\", id, fields:{\"texture.0\"|\"graph.0\"|\"default.<input>\": ...}}.";
    effect_fork.examples  = {R"({"op":"effect.fork","from":"fx:12.3","apply_to":"one","as":"$fork"})"};
    effect_fork.run       = run_effect_fork;
    register_op(std::move(effect_fork));

    OpDef ambient_set;
    ambient_set.name      = "ambient_sound.set";
    ambient_set.signature = "ambient_sound.set {id, event?, distance?|\"stock\"}";
    ambient_set.summary   = "Sets an ambient sound's event (from the game's banks) and audible distance in metres; \"stock\" takes the distance stock levels use.";
    ambient_set.examples  = {R"({"op":"ambient_sound.set","id":"$hum","event":"0x0da43843","distance":"stock"})"};
    ambient_set.run       = run_ambient_sound_set;
    register_op(std::move(ambient_set));

    OpDef add_library;
    add_library.name      = "screen.add_library";
    add_library.signature = R"(screen.add_library {canvas:"0x<16 hex>", at:[x,y,z]})";
    add_library.summary   = "The Screen page's Add to this level: copies an actor that shows the library screen `canvas` in a stock level (this "
                            "level first, else any level of the roster), with its model and scripts, to `at`; the export ships what it needs from "
                            "that level. One undo step. E_BUSY {retry_after} while it finds that level (seconds); ask again then.";
    add_library.examples  = {R"({"op":"screen.add_library","canvas":"0x1a2b3c4d5e6f7081","at":[0,2,5]})"};
    add_library.run       = run_screen_add_library;
    register_op(std::move(add_library));

    CreateSource kind;
    kind.key       = "kind";
    kind.signature = R"(create {from:{kind:"<object kind>"}, at})";
    kind.summary   = "A new object of a stock kind, copied from the stock census's example with the components that kind carries.";
    kind.examples  = {R"({"op":"create","from":{"kind":"Spawn point"},"at":[0,0,4],"as":"$s"})"};
    kind.run       = run_kind_source;
    register_create_source(std::move(kind));

    CreateSource spawn;
    spawn.key       = "spawn";
    spawn.signature = R"(create {from:{spawn:"blue"|"orange"|"spectator"|"social"}, at})";
    spawn.summary   = "A spawn point for the team, numbered and built as the toolbar's Add Spawn does.";
    spawn.examples  = {R"({"op":"create","from":{"spawn":"orange"},"at":[0,0,-12],"yaw":180})"};
    spawn.run       = run_spawn_source;
    register_create_source(std::move(spawn));

    CreateSource trigger;
    trigger.key       = "trigger";
    trigger.signature = R"(create {from:{trigger:{}}, at})";
    trigger.summary   = "A trigger volume that sends events when players enter or leave it, as the toolbar's Add Trigger makes it. "
                        "trigger.notices sets whom it notices.";
    trigger.examples  = {R"({"op":"create","from":{"trigger":{}},"at":[0,1,0],"as":"$zone"})"};
    trigger.run       = run_trigger_source;
    register_create_source(std::move(trigger));

    CreateSource teleport;
    teleport.key       = "teleport";
    teleport.signature = R"(create {from:{teleport:{}}, at})";
    teleport.summary   = "A teleport with its spawn point, as Add Teleport makes it.";
    teleport.examples  = {R"({"op":"create","from":{"teleport":{}},"at":[5,0,0]})"};
    teleport.run       = run_teleport_source;
    register_create_source(std::move(teleport));

    CreateSource land_zone;
    land_zone.key       = "land_zone";
    land_zone.signature = R"(create {from:{land_zone:{zone:"arena"|"combat"}}, at})";
    land_zone.summary   = "A trigger volume that swaps the player to the arena or combat chassis on entry, as stock combat lobbies place.";
    land_zone.examples  = {R"({"op":"create","from":{"land_zone":{"zone":"combat"}},"at":[0,1,0],"as":"$land"})"};
    land_zone.run       = run_land_zone_source;
    register_create_source(std::move(land_zone));

    CreateSource ambient_sound;
    ambient_sound.key       = "ambient_sound";
    ambient_sound.signature = R"(create {from:{ambient_sound:{event:"0x<hex>"}}, at})";
    ambient_sound.summary   = "A looping game sound or sound of this project, audible within the distance stock levels use for it.";
    ambient_sound.examples  = {R"({"op":"create","from":{"ambient_sound":{"event":"0x0da43843"}},"at":[0,2,0],"as":"$hum"})"};
    ambient_sound.run       = run_ambient_sound_source;
    register_create_source(std::move(ambient_sound));

    CreateSource particle_effect;
    particle_effect.key       = "particle_effect";
    particle_effect.signature = R"(create {from:{particle_effect:{effect:"<label or 0x stem>", on?:"<handle>"}}, at})";
    particle_effect.summary   = "One of the game's particle effects {k:catalog,domain:effects} lists, as dropping it from the Library places it: "
                                "a new object at `at`, or with `on` a Particle effect card on that object, its offset putting it at `at`.";
    particle_effect.examples  = {R"({"op":"create","from":{"particle_effect":{"effect":"0x0123456789abcdef"}},"at":[0,2,0],"as":"$fx"})"};
    particle_effect.run       = run_particle_effect_source;
    register_create_source(std::move(particle_effect));

    CreateSource sound_point;
    sound_point.key       = "sound_point";
    sound_point.signature = R"(create {from:{sound_point:{}}, at})";
    sound_point.summary   = "An emitter with no sound of its own; scripts play sounds on it (Send Sound Event At Point).";
    sound_point.examples  = {R"({"op":"create","from":{"sound_point":{}},"at":[0,2,0]})"};
    sound_point.run       = run_sound_point_source;
    register_create_source(std::move(sound_point));

    CreateSource reverb_zone;
    reverb_zone.key       = "reverb_zone";
    reverb_zone.signature = R"(create {from:{reverb_zone:{bus?, level?, half_extents?}}, at})";
    reverb_zone.summary   = "A sound zone standing on `at` (8 x 5 x 8 m) whose listeners hear a reverb of the game's banks; returns {zone}.";
    reverb_zone.examples  = {R"({"op":"create","from":{"reverb_zone":{"level":0.8}},"at":[0,0,0]})"};
    reverb_zone.run       = run_reverb_zone_source;
    register_create_source(std::move(reverb_zone));

    OpDef zone_set;
    zone_set.name      = "sound_zone.set";
    zone_set.signature = "sound_zone.set {zone, fields:{bus?, level?, center?, half_extents?}}";
    zone_set.summary   = "Edits a sound zone: its reverb (a bus from catalog reverbs), send level 0..1, centre, and size for box zones.";
    zone_set.examples  = {R"({"op":"sound_zone.set","zone":0,"fields":{"bus":"0x1425dcff","level":0.5}})"};
    zone_set.run       = run_sound_zone_set;
    register_op(std::move(zone_set));

    CreateSource light;
    light.key       = "light";
    light.signature = R"(create {from:{light:{kind:"point"|"spot"|"directional", use?:"both"|"live"|"baked", <light.set field>?}}, at, yaw?})";
    light.summary   = "A light as Add Light makes it (a spot aimed down, a sun pitched 50 degrees), with any light.set fields; returns its handle.";
    light.examples  = {R"({"op":"create","from":{"light":{"kind":"spot","intensity":2.5,"colour":[1,0.8,0.6]}},"at":[0,6,0],"as":"$l"})"};
    light.run       = run_light_source;
    register_create_source(std::move(light));

    CreateSource kit;
    kit.key       = "kit";
    kit.signature = R"(create {from:{kit:"<key>"|{key, fill?:"all"|"missing_only"}}, at})";
    kit.summary   = "A kit inserted as dropping it from the Library does, in its own rotation at `at` (or with the kit it needs); value {kit, objects, follows?}.";
    kit.examples  = {R"({"op":"create","from":{"kit":"arena_tubes"},"at":[0,0,0],"as":"$tubes"})"};
    kit.run       = run_kit_source;
    register_create_source(std::move(kit));

    CreateSource prop;
    prop.key       = "prop";
    prop.signature = R"(create {from:{prop:"<name>"|{name, level?, n?}}, at, yaw?})";
    prop.summary   = "A prop from any stock level, placed as dropping it from the Library places it (one undo step, in the prop's own turn and "
                     "size, with `yaw` on top); catalog props lists them with level and n. E_BUSY {retry_after} while the panel reads "
                     "the levels; value {prop, level}.";
    prop.examples  = {R"({"op":"create","from":{"prop":{"name":"<name>","level":"<level>"}},"at":[0,0,4],"as":"$prop"})"};
    prop.run       = run_prop_source;
    register_create_source(std::move(prop));

    CreateSource stock;
    stock.key       = "stock";
    stock.signature = R"(create {from:{stock:"button"|{kiosk:"<title>", level?}}, at, yaw?})";
    stock.summary   = "A game piece copied as the Gameplay menu inserts it: \"button\" is Add Button (a stock button with its companions "
                      "and script; E_BUSY {retry_after} while the first call surveys the stock levels), {kiosk} is Insert Stock Kiosk "
                      "(canvas, buttons and script, verbatim); {\"stock\":\"kiosk\"} lists the kiosks as \"<level>: <title>\".";
    stock.examples  = {R"({"op":"create","from":{"stock":"button"},"at":[0,1,3],"as":"$button"})",
                       R"({"op":"create","from":{"stock":{"kiosk":"<title>","level":"<level>"}},"at":[0,0,6]})"};
    stock.run       = run_stock_source;
    register_create_source(std::move(stock));
    return true;
}();

}  // namespace
}  // namespace echo::agent
