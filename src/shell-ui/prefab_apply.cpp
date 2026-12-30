#include <ui/prefabs.hpp>
#include <echo/persistence/minted_name.hpp>

#include <ui/blockout.hpp>
#include <ui/controller.hpp>
#include <ui/door_opening.hpp>
#include <ui/gamemode_build.hpp>
#include <ui/gated_insert.hpp>
#include <ui/script_export.hpp>
#include <ui/session.hpp>
#include <ui/object_names.hpp>

#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/physics.hpp>
#include <echo/scripting/graph_commands.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace echo::ui {

namespace {

std::vector<Diagnostic> refused(std::string_view code, std::string message) {
    return {Diagnostic{Severity::Blocking, std::string(code), std::move(message), {}, {}}};
}

std::vector<Diagnostic> diagnostics_of(const Status& s) { return {s.diagnostics().begin(), s.diagnostics().end()}; }

bool has_step(const Prefab& prefab, PrefabStepKind kind) { return std::ranges::find(prefab.steps, kind) != prefab.steps.end(); }

const model::Actor* live_actor(const EditorController& c, ActorId id) {
    return c.session().is_open() ? model::find_actor(c.document(), id) : nullptr;
}

std::vector<MoverDriver> drivers_of(const EditorController& c, ActorId id) {
    const std::shared_ptr<script::GraphStore>& store = c.session().graphs();
    if (store == nullptr) return {};
    return mover_drivers(c.document(), *store, c.session().export_map_name(), id);
}

const PrefabValue* given_value(std::span<const PrefabValue> given, std::string_view name) {
    const auto at = std::ranges::find(given, name, &PrefabValue::name);
    return at != given.end() ? &*at : nullptr;
}

bool type_matches(PrefabArgType type, const PrefabValue& value) {
    switch (type) {
        case PrefabArgType::Real: return std::holds_alternative<double>(value.v);
        case PrefabArgType::Vec3: return std::holds_alternative<Vec3>(value.v);
        case PrefabArgType::Event: return std::holds_alternative<u64>(value.v);
        case PrefabArgType::Bool: return std::holds_alternative<bool>(value.v);
    }
    return false;
}

f32 length_of(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

// The range and event checks every value passes, given or default; `map` names the level in an unknown event's text.
Status value_problem(const PrefabArg& arg, const PrefabValue& value, const script::EventRegistry& events, std::string_view map) {
    const auto args_refusal = [&](std::string why) { return Status(refused("UI.PREFAB.ARGS", arg.name + ": " + std::move(why))); };
    if (!type_matches(arg.type, value)) return args_refusal("the value is not of the arg's type");
    if (const double* real = std::get_if<double>(&value.v)) {
        if (!std::isfinite(*real)) return args_refusal("the value is not a finite number");
        if (arg.minimum && *real < *arg.minimum) {
            char minimum[32];
            std::snprintf(minimum, sizeof minimum, "%g", *arg.minimum);
            return args_refusal(std::string("the value is below its minimum ") + minimum);
        }
        if (arg.sink == PrefabSink::RowsDuration && !(*real > 0.0)) return args_refusal("the duration must be above 0 seconds");
    } else if (const Vec3* vec = std::get_if<Vec3>(&value.v)) {
        if (!std::isfinite(vec->x) || !std::isfinite(vec->y) || !std::isfinite(vec->z)) return args_refusal("the offset is not three finite numbers");
        if (arg.sink == PrefabSink::RowsOffset && !(length_of(*vec) > 0.0f)) return args_refusal("the offset must not be zero");
        if (arg.sink == PrefabSink::RowsTurn && !(length_of(*vec) > 0.0f)) return args_refusal("the turn must not be zero");
    } else if (const u64* event = std::get_if<u64>(&value.v)) {
        if (*event == 0 || events.find(*event) == nullptr) {
            return Status(refused("UI.PREFAB.EVENT_UNKNOWN",
                                  arg.name + ": " + (*event == 0 ? std::string("no event") : foundation::id_name(*event, foundation::IdKind::Event)) + " is no event the game or level '" +
                                      std::string(map) + "' knows. Pick one with prefab.apply's " + arg.name + " arg."));
        }
    }
    return {};
}

// The object's own open row as an offset, a duration and a turn, when it has a readable one.
struct OwnRows {
    std::optional<Vec3> offset;
    std::optional<f32>  duration;
    std::optional<Vec3> turn;
};
OwnRows own_rows(const model::Actor& actor) {
    if (const std::optional<MoverShape> shape = mover_shape(actor)) {
        OwnRows own;
        if (length_of(shape->offset) > 0.0f) own.offset = shape->offset;
        if (length_of(shape->turn) > 0.0f) own.turn = shape->turn;
        own.duration = shape->duration;
        return own;
    }
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    const model::ComponentInstance* open = model::find_component(actor, kPlatform, kMoverOpen);
    if (open == nullptr) return {};
    const auto field = [&](std::string_view name) -> const model::FieldValue* {
        const std::optional<FieldId> id = model::physics::field_id("CPlatformCRWin10", name);
        if (!id) return nullptr;
        const auto at = std::ranges::find(open->fields, *id, &std::pair<FieldId, model::FieldValue>::first);
        return at != open->fields.end() ? &at->second : nullptr;
    };
    const model::FieldValue* begin = field("update.beginpoint");
    const model::FieldValue* end   = field("update.endpoint");
    const model::FieldValue* speed = field("init.speed");
    const Vec3* from = begin != nullptr ? std::get_if<Vec3>(&begin->v) : nullptr;
    const Vec3* to   = end != nullptr ? std::get_if<Vec3>(&end->v) : nullptr;
    if (from == nullptr || to == nullptr) return {};
    const Vec3 offset{to->x - from->x, to->y - from->y, to->z - from->z};
    const f32  length = length_of(offset);
    if (!std::isfinite(length) || !(length > 0.0f)) return {};
    OwnRows own{offset, std::nullopt};
    const f32* per_second = speed != nullptr ? std::get_if<f32>(&speed->v) : nullptr;
    if (per_second != nullptr && std::isfinite(*per_second) && *per_second > 0.0f && std::isfinite(length / *per_second)) {
        own.duration = length / *per_second;
    }
    return own;
}

script::Literal literal(script::PinType type, u64 bits) {
    script::Literal lit;
    lit.type = type;
    lit.bits = bits;
    return lit;
}

// A graph arg as the starter's literal, as make_driven_mover writes them; a bool takes the param's on/off choice.
Result<script::StarterArg> starter_arg(const script::Starter& starter, const PrefabArg& arg, const PrefabValue& value) {
    const auto param = std::ranges::find(starter.params, arg.starter_param, &script::StarterParam::name);
    if (param == starter.params.end()) {
        return refused("UI.PREFAB.ARGS", arg.name + ": starter '" + starter.key + "' has no param '" + arg.starter_param + "'.");
    }
    if (const double* real = std::get_if<double>(&value.v)) {
        const f32 single = static_cast<f32>(*real);
        u32       bits{};
        std::memcpy(&bits, &single, sizeof bits);
        return script::StarterArg{arg.starter_param, literal(script::PinType::Real, bits), {}};
    }
    if (const u64* event = std::get_if<u64>(&value.v)) return script::StarterArg{arg.starter_param, literal(script::PinType::Symbol, *event), {}};
    if (const bool* on = std::get_if<bool>(&value.v)) {
        const auto choice = std::ranges::find(param->choices, std::string_view(*on ? "on" : "off"), &script::StarterChoice::label);
        if (choice == param->choices.end()) {
            return refused("UI.PREFAB.ARGS", arg.name + ": param '" + arg.starter_param + "' of starter '" + starter.key + "' has no on/off choices.");
        }
        return script::StarterArg{arg.starter_param, choice->value, {}};
    }
    return refused("UI.PREFAB.ARGS", arg.name + ": a vec3 binds no starter param.");
}

}  // namespace

PrefabRefusal prefab_target_check(EditorController& c, const script::EventRegistry&, const Prefab& prefab, ActorId id) {
    static const CsNameHash kStatic   = codecs::system_of_type("CStaticInstanceModelCRWin10");
    static const CsNameHash kDrawn    = codecs::system_of_type("CInstanceModelCRWin10");
    static const CsNameHash kPlatform = codecs::system_of_type("CPlatformCRWin10");
    if (!c.session().is_open()) return PrefabRefusal::NoLevel;
    const model::Actor* actor = live_actor(c, id);
    if (actor == nullptr) return PrefabRefusal::Gone;
    const auto holds = [&](CsNameHash system) { return std::ranges::find(actor->components, system, &model::ComponentInstance::system) != actor->components.end(); };
    if (!holds(kStatic) && !holds(kDrawn)) return PrefabRefusal::NotAModel;
    if (has_step(prefab, PrefabStepKind::Movable) && !c.movable_refusal(id).ok()) return PrefabRefusal::NotMovable;
    if (has_step(prefab, PrefabStepKind::MoverRows)) {
        if (const Status mover = c.mover_refusal(id); !mover.ok()) {
            const std::string& code = mover.diagnostics().front().code;
            if (code == "UI.MOVER.STATIC") return PrefabRefusal::BakedStatic;
            return PrefabRefusal::Gone;
        }
        const bool stock_platform = std::ranges::any_of(actor->components, [](const model::ComponentInstance& row) {
            return row.system == kPlatform && row.instance_name != kMoverOpen && row.instance_name != kMoverClose;
        });
        if (stock_platform) return PrefabRefusal::StockPlatform;
    }
    if (has_step(prefab, PrefabStepKind::Graph)) {
        if (!g_mutant_prefab_second_driver && !drivers_of(c, id).empty()) return PrefabRefusal::AlreadyDriven;
        if (c.session().graphs() == nullptr || !script::level_script_owner(c.document())) return PrefabRefusal::NoHost;
    }
    return PrefabRefusal::None;
}

std::string_view prefab_refusal_code(PrefabRefusal refusal) noexcept {
    switch (refusal) {
        case PrefabRefusal::None: return {};
        case PrefabRefusal::NoLevel: return "UI.PREFAB.NO_LEVEL";
        case PrefabRefusal::Gone: return "UI.PREFAB.GONE";
        case PrefabRefusal::NotAModel: return "UI.PREFAB.NOT_A_MODEL";
        // The builder's code (NOT_IMPORTED or ALREADY) needs the object: apply_prefab and the text read it.
        case PrefabRefusal::NotMovable: return "UI.PREFAB.NOT_MOVABLE";
        case PrefabRefusal::Parented: return "UI.MOVER.PARENTED";
        case PrefabRefusal::BakedStatic: return "UI.MOVER.STATIC";
        case PrefabRefusal::StockPlatform: return "UI.PREFAB.STOCK_PLATFORM";
        case PrefabRefusal::AlreadyDriven: return "UI.PREFAB.ALREADY_DRIVEN";
        case PrefabRefusal::NoHost: return "UI.PREFAB.NO_HOST";
    }
    return "UI.PREFAB.REFUSED";
}

std::string prefab_refusal_text(EditorController& c, const Prefab& prefab, ActorId id, PrefabRefusal refusal) {
    const model::Actor* actor = live_actor(c, id);
    const std::string   name  = actor != nullptr ? "'" + shown_object_name(*actor) + "'" : std::string("The object");
    switch (refusal) {
        case PrefabRefusal::None: return {};
        case PrefabRefusal::NoLevel: return "Open or make a map first.";
        case PrefabRefusal::Gone: return "The object is no longer in the level.";
        case PrefabRefusal::NotAModel: return name + " draws no model: " + prefab.title + " is made from a placed or imported model.";
        case PrefabRefusal::NotMovable: {
            const Status why = c.movable_refusal(id);
            return why.ok() ? name + " cannot be made movable." : name + ": " + why.diagnostics().front().message;
        }
        case PrefabRefusal::Parented:
        case PrefabRefusal::BakedStatic: {
            const Status why = c.mover_refusal(id);
            return why.ok() ? name + " cannot be moved." : why.diagnostics().front().message;
        }
        case PrefabRefusal::StockPlatform:
            return name + " carries a stock platform row that a stock script runs, so " + prefab.title + " would fight it.";
        case PrefabRefusal::AlreadyDriven: {
            std::string graphs;
            for (const MoverDriver& d : drivers_of(c, id)) graphs += (graphs.empty() ? "'" : ", '") + d.graph + "'";
            return name + " is already run by script graph " + graphs + ": change its triggers on its Movement card.";
        }
        case PrefabRefusal::NoHost: return script::attach_unavailable(c.document());
    }
    return name + " cannot take " + prefab.title + ".";
}

Result<PrefabApplied> apply_prefab(EditorController& c, const script::EventRegistry& events, const Prefab& prefab, std::span<const ActorId> ids,
                                   std::span<const PrefabValue> given, bool dry_run, std::string label) {
    std::vector<ActorId> targets;
    targets.reserve(ids.size());
    for (const ActorId id : ids) {
        if (std::ranges::find(targets, id) == targets.end()) targets.push_back(id);
    }
    if (targets.empty()) return refused("UI.PREFAB.NO_TARGETS", "Pick the objects " + prefab.title + " is made from.");
    const std::string map = c.session().is_open() ? c.session().export_map_name() : std::string();

    for (std::size_t i = 0; i < given.size(); ++i) {
        const auto arg = std::ranges::find(prefab.args, given[i].name, &PrefabArg::name);
        if (arg == prefab.args.end()) return refused("UI.PREFAB.ARGS", prefab.key + " has no arg " + given[i].name + ".");
        if (given_value(given.first(i), given[i].name) != nullptr) return refused("UI.PREFAB.ARGS", given[i].name + " is given twice.");
        if (Status bad = value_problem(*arg, given[i], events, map); !bad.ok()) return diagnostics_of(bad);
    }

    for (const ActorId id : targets) {
        const PrefabRefusal refusal = prefab_target_check(c, events, prefab, id);
        if (refusal == PrefabRefusal::None) continue;
        std::string code(prefab_refusal_code(refusal));
        if (refusal == PrefabRefusal::NotMovable) {
            if (const Status why = c.movable_refusal(id); !why.ok()) code = why.diagnostics().front().code;
        }
        return refused(code, prefab_refusal_text(c, prefab, id, refusal));
    }

    // values[i]: prefab.args[i] as given, else its default; own[i]: the rows arg may take the object's own rows.
    std::vector<PrefabValue> values;
    std::vector<bool>        own;
    values.reserve(prefab.args.size());
    for (const PrefabArg& arg : prefab.args) {
        own.push_back(false);
        if (const PrefabValue* held = given_value(given, arg.name)) {
            values.push_back(*held);
            continue;
        }
        own.back() = arg.sink != PrefabSink::GraphParam && !g_mutant_prefab_rows_default;
        Result<PrefabValue> fallback = arg.fallback_event ? Result<PrefabValue>(PrefabValue{arg.name, *arg.fallback_event})
                                                          : parse_prefab_value(arg, arg.fallback, events);
        if (!fallback.ok()) {
            if (arg.type == PrefabArgType::Event) {
                return refused("UI.PREFAB.EVENT_UNKNOWN", arg.name + ": the default " + arg.fallback + " is no event the game or level '" + map +
                                                              "' knows. Pick one with prefab.apply's " + arg.name + " arg.");
            }
            std::string why = fallback.diagnostics().empty() ? std::string("it does not parse") : fallback.diagnostics().front().message;
            return refused("UI.PREFAB.ARGS", arg.name + ": the default '" + arg.fallback + "' is refused: " + why);
        }
        PrefabValue value = std::move(fallback.value());
        value.name        = arg.name;
        if (Status bad = value_problem(arg, value, events, map); !bad.ok()) return diagnostics_of(bad);
        values.push_back(std::move(value));
    }

    const bool graph_step = has_step(prefab, PrefabStepKind::Graph);
    std::string                   why;
    const script::StarterLibrary* library = graph_step ? gamemode::mode_starter_library(&why) : nullptr;
    const script::NodeCatalog*    catalog = graph_step ? script_catalog(&why) : nullptr;
    const script::Starter*        starter = library != nullptr ? library->find(prefab.starter) : nullptr;
    if (graph_step && (catalog == nullptr || starter == nullptr)) {
        return refused("UI.PREFAB.UNAVAILABLE", prefab.title + " cannot be built here: " +
                                                    (why.empty() ? "this editor has no '" + prefab.starter + "' starter." : why));
    }
    std::vector<script::StarterArg> graph_args;
    if (graph_step) {
        for (std::size_t i = 0; i < prefab.args.size(); ++i) {
            if (prefab.args[i].sink != PrefabSink::GraphParam) continue;
            Result<script::StarterArg> bound = starter_arg(*starter, prefab.args[i], values[i]);
            if (!bound.ok()) return std::vector<Diagnostic>(bound.diagnostics().begin(), bound.diagnostics().end());
            graph_args.push_back(std::move(bound.value()));
        }
    }

    PrefabApplied applied;
    applied.objects = targets;
    std::vector<std::string> taken;
    for (const ActorId id : targets) {
        const model::Actor& actor = *live_actor(c, id);
        const OwnRows       mine  = own_rows(actor);
        PrefabPlanRow       row{id, Vec3{}, 0.0f, {}, {}};
        for (std::size_t i = 0; i < prefab.args.size(); ++i) {
            const PrefabArg& arg = prefab.args[i];
            if (arg.sink == PrefabSink::RowsOffset) {
                row.offset = own[i] && mine.offset ? *mine.offset : std::get<Vec3>(values[i].v);
            } else if (arg.sink == PrefabSink::RowsDuration) {
                row.duration = own[i] && mine.duration ? *mine.duration : static_cast<f32>(std::get<double>(values[i].v));
            } else if (arg.sink == PrefabSink::RowsTurn) {
                row.turn = own[i] && mine.turn ? *mine.turn : std::get<Vec3>(values[i].v);
            } else {
                row.graph_args.push_back(values[i]);
            }
        }
        if (graph_step) {
            row.graph = detail::free_mover_graph_name(*c.session().graphs(), actor, taken);
            taken.push_back(row.graph);
        }
        applied.plan.push_back(std::move(row));
    }
    if (dry_run) {
        applied.graphs = std::move(taken);
        return applied;
    }

    BatchScope batch(c, label, false);
    const auto keep_notices = [&](const Status& s) {
        if (perf::mutant("prefab_notices_dropped")) return;
        for (const Diagnostic& d : s.diagnostics()) {
            if (d.severity == Severity::Info) applied.notices.push_back(d);
        }
    };
    for (const PrefabPlanRow& row : applied.plan) {
        if (has_step(prefab, PrefabStepKind::Movable)) {
            if (Status s = c.make_movable(row.object, label); !s.ok()) return diagnostics_of(s);
            else keep_notices(s);
        }
        if (has_step(prefab, PrefabStepKind::MoverRows)) {
            const ActorId one[] = {row.object};
            if (Status s = c.make_mover(one, row.offset, row.duration, label, row.turn); !s.ok()) return diagnostics_of(s);
            else keep_notices(s);
        }
        if (graph_step) {
            const model::Actor* actor = model::find_actor(c.document(), row.object);
            if (actor == nullptr) return refused("UI.PREFAB.GONE", "An object of " + prefab.title + " is gone.");
            Result<std::string> graph = detail::add_driver_graph(c, *library, *catalog, prefab.starter, *actor, graph_args, label);
            if (!graph.ok()) return std::vector<Diagnostic>(graph.diagnostics().begin(), graph.diagnostics().end());
            applied.graphs.push_back(std::move(graph.value()));
        }
    }
    batch.commit();
    return applied;
}

namespace {

std::string number_cell(double v) {
    char text[32];
    std::snprintf(text, sizeof text, "%.9g", v);
    return text;
}

// The driver's literal at the param's first target, while the driver still holds that node.
const script::Literal* driver_literal(const script::AuthoredGraph& body, const script::StarterParam& param) {
    if (param.targets.empty()) return nullptr;
    const script::StarterTarget& target = param.targets.front();
    const auto node = std::ranges::find(body.nodes, target.node, &script::GraphNode::id);
    if (node == body.nodes.end()) return nullptr;
    const auto literal = node->literals.find(target.port);
    return literal != node->literals.end() ? &literal->second : nullptr;
}

// Built from `starter`: every node a param targets is there, of the starter's type (a starter keeps its node ids).
bool built_from(const script::AuthoredGraph& body, const script::Starter& starter) {
    for (const script::StarterParam& param : starter.params) {
        for (const script::StarterTarget& target : param.targets) {
            const auto mine  = std::ranges::find(body.nodes, target.node, &script::GraphNode::id);
            const auto stock = std::ranges::find(starter.graph.nodes, target.node, &script::GraphNode::id);
            if (mine == body.nodes.end() || stock == starter.graph.nodes.end() || mine->type != stock->type) return false;
        }
    }
    return true;
}

std::string saved_key(std::string_view title) {
    std::string key;
    for (const char ch : title) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u) && u < 0x80) key += static_cast<char>(std::tolower(u));
        else if (!key.empty() && key.back() != '_') key += '_';
    }
    while (!key.empty() && key.back() == '_') key.pop_back();
    return key.empty() ? key : "saved_" + key;
}

}  // namespace

Result<std::vector<ActorId>> add_sliding_door(EditorController& c, const script::EventRegistry& events, const Trs& at, const DoorOpening& opening) {
    // The part above the opening is taller than the door, so the open door is out of sight on a floor and in mid-air.
    constexpr f32 kOpening = 3.2f, kDoorHeight = 3.3f;
    BlockoutParams gate = default_blockout(BlockoutShape::Arch), door = default_blockout(BlockoutShape::Box);
    gate.size = {4.8f, 6.8f, 0.8f};
    gate.opening_width = gate.opening_height = kOpening;
    door.size = {3.6f, kDoorHeight, 0.4f};

    const std::string    label = "Add sliding door";
    BatchScope           batch(c, label, false);
    std::vector<ActorId> made;
    for (const auto& [shape, name, colour] : {std::tuple{gate, "door_frame", Rgb{0.18f, 0.2f, 0.24f}}, std::tuple{door, "sliding_door", Rgb{0.8f, 0.3f, 0.04f}}}) {
        const std::size_t before = c.document().actors.size();
        if (Status placed = add_blockout(c, shape, at, name, colour); !placed.ok()) return diagnostics_of(placed);
        if (c.document().actors.size() == before) return refused("UI.PREFAB.GONE", "The sliding door's " + std::string(name) + " was not placed.");
        made.push_back(c.document().actors[before].id);
    }
    if (Status moves = c.make_mover(std::span(&made.back(), 1), Vec3{0.f, kDoorHeight, 0.f}, opening.opens == DoorOpens::Near ? 1.f : 2.f, label); !moves.ok()) return diagnostics_of(moves);
    if (Status opens = write_door_opening(c, events, made.back(), opening, label); !opens.ok()) return diagnostics_of(opens);
    batch.commit();
    c.select(made, SelectMode::Replace);
    return made;
}

Result<Prefab> prefab_from_object(EditorController& c, const PrefabLibrary& library, ActorId id, std::string_view title) {
    static const CsNameHash kDrawn = codecs::system_of_type("CInstanceModelCRWin10");
    const model::Actor* actor = live_actor(c, id);
    if (actor == nullptr) return refused("UI.PREFAB.GONE", "The object is no longer in the level.");
    std::string key = saved_key(title);
    if (key.empty()) return refused("UI.PREFAB.NAME", "Give the saved object a name with at least one letter or digit.");

    const OwnRows                  mine     = own_rows(*actor);
    const std::vector<MoverDriver> drivers  = drivers_of(c, id);
    const script::StarterLibrary*  starters = gamemode::mode_starter_library(nullptr);
    const bool movable = model::physics::has_body(*actor)
                         && std::ranges::find(actor->components, kDrawn, &model::ComponentInstance::system) != actor->components.end();
    const Prefab*          base    = nullptr;
    const script::Starter* starter = nullptr;
    for (const Prefab& p : library.prefabs) {
        const bool rows = has_step(p, PrefabStepKind::MoverRows), graph = has_step(p, PrefabStepKind::Graph);
        if (rows != mine.offset.has_value() || graph != !drivers.empty()) continue;
        if (!rows && has_step(p, PrefabStepKind::Movable) && !movable) continue;
        const script::Starter* s = graph && starters != nullptr ? starters->find(p.starter) : nullptr;
        if (graph && (s == nullptr || drivers.size() != 1 || drivers.front().body == nullptr || !built_from(*drivers.front().body, *s))) continue;
        if (base == nullptr || p.steps.size() > base->steps.size()) {
            base    = &p;
            starter = s;
        }
    }
    if (base == nullptr) {
        return refused("UI.PREFAB.NOT_MADE", "'" + shown_object_name(*actor) + "' was not made from a saved object, so there is nothing to save: use Make into on it, set it up, "
                                                                 "then save it.");
    }

    Prefab out   = *base;
    out.key      = std::move(key);
    out.title    = std::string(title);
    out.sentence = base->sentence + " Saved from '" + shown_object_name(*actor) + "'.";
    if (g_mutant_prefab_saved_defaults) return out;
    for (PrefabArg& arg : out.args) {
        if (arg.sink == PrefabSink::RowsOffset) {
            if (mine.offset) arg.fallback = number_cell(mine.offset->x) + " " + number_cell(mine.offset->y) + " " + number_cell(mine.offset->z);
            continue;
        }
        if (arg.sink == PrefabSink::RowsDuration) {
            if (mine.duration) arg.fallback = number_cell(*mine.duration);
            continue;
        }
        if (starter == nullptr) continue;
        const auto param = std::ranges::find(starter->params, arg.starter_param, &script::StarterParam::name);
        const script::Literal* held = param != starter->params.end() ? driver_literal(*drivers.front().body, *param) : nullptr;
        if (held == nullptr) continue;
        if (arg.type == PrefabArgType::Event && held->bits != 0) {
            arg.fallback.clear();
            arg.fallback_event = held->bits;
        } else if (arg.type == PrefabArgType::Real) {
            const u32 bits = static_cast<u32>(held->bits);
            f32       value{};
            std::memcpy(&value, &bits, sizeof value);
            if (std::isfinite(value)) arg.fallback = number_cell(value);
        } else if (arg.type == PrefabArgType::Bool) {
            const auto choice = std::ranges::find_if(param->choices, [&](const script::StarterChoice& ch) { return ch.value.bits == held->bits; });
            if (choice != param->choices.end() && (choice->label == "on" || choice->label == "off")) arg.fallback = choice->label;
        }
    }
    return out;
}

}  // namespace echo::ui
