// BAKE_LIGHTS_AUTHORING §6.2: the controller's light entry points. Every edit is one journaled undo entry through
// persist::author_*_light; select_light and preview_light_pose are LS0's.
#include <ui/controller.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <unordered_set>

#include <echo/persistence/journal_lights.hpp>
#include <ui/light_defaults.hpp>

namespace echo::persist::detail {
extern bool g_owner_scale_refuses;   // journal_lights.cpp
}

namespace echo::ui {
namespace {

template <class R>
std::vector<Diagnostic> diagnostics(const R& r) {
    return {r.diagnostics().begin(), r.diagnostics().end()};
}

Result<persist::AuthoredCommand> refused_by(const auto& failed) { return diagnostics(failed); }

const model::SceneLight* find_light(const model::Document& doc, LightId id) {
    for (const model::SceneLight& light : doc.lights) {
        if (light.id == id) return &light;
    }
    return nullptr;
}

persist::LightState state_of(const model::SceneLight& light) {
    return {light.name, light.pose, light.baked, light.row};
}

bool same_trs(const Trs& a, const Trs& b) { return std::memcmp(&a, &b, sizeof(Trs)) == 0; }

std::string kind_name(LightKind kind, bool sun) {
    switch (kind) {
        case LightKind::Spot: return "Spot light";
        case LightKind::Directional: return sun ? "Sun" : "Directional light";
        default: return "Point light";
    }
}

std::string use_name(model::LightUse use) {
    switch (use) {
        case model::LightUse::RuntimeOnly: return "Live only";
        case model::LightUse::BakedOnly: return "Finished only";
        default: return "Both";
    }
}

bool has_sun(const model::Document& doc) {
    return std::any_of(doc.lights.begin(), doc.lights.end(), [](const model::SceneLight& l) { return model::read_fields(l).sun; });
}

// "Lamp 3" -> "Lamp": a copy counts on from its source's base name.
std::string base_of(const std::string& name) {
    std::size_t end = name.size();
    while (end > 0 && std::isdigit(static_cast<unsigned char>(name[end - 1]))) --end;
    if (end == name.size() || end < 2 || name[end - 1] != ' ') return name;
    return name.substr(0, end - 1);
}

struct FreshName {
    std::string name;
    u64         engine_id{};
};

// The first of "base", "base 2", "base 3", ... whose name and minted engine id no light holds: the engine id is
// minted from the name once, and a renamed light keeps the id of its first name.
class NameMinter {
public:
    NameMinter(const model::Document& doc, std::string map) : map_(std::move(map)) {
        for (const model::SceneLight& light : doc.lights) {
            names_.insert(light.name);
            ids_.insert(model::light_engine_id(light));
        }
    }
    // next() skips every name whose id mints as 0; a scope that mints none would make it spin forever.
    bool can_mint() const { return model::mint_light_engine_id(map_, "light") != 0; }
    FreshName next(const std::string& base) {
        for (u32 n = 1;; ++n) {
            std::string name = n == 1 ? base : base + " " + std::to_string(n);
            if (names_.contains(name)) continue;
            const u64 id = model::mint_light_engine_id(map_, name);
            if (id == 0 || ids_.contains(id)) continue;
            names_.insert(name);
            ids_.insert(id);
            return {std::move(name), id};
        }
    }

private:
    std::string                     map_;
    std::set<std::string>           names_;
    std::unordered_set<u64>         ids_;
};

// Engine ids are scoped like new nodeids (edit_wiring's key_scope): by the map's name, else by the stock level's,
// so a level opened as it is mints too.
std::string mint_scope(const EditorSession& session) {
    return session.map_name().empty() ? session.settings().level_name : session.map_name();
}

Diagnostic no_map_name() {
    return {Severity::Blocking, "UI.LIGHT.NO_MAP_NAME", "This level has no map name to mint a light's id from. Name the map in Level rules first.", {}, {}};
}

// A copy of `light` standing at `world`: every setting of it, a fresh name and engine id. It moves with `owner`, when
// that object is in the level.
Result<persist::AuthoredCommand> author_light_copy(const model::Document& doc, const model::SceneLight& light, const Trs& world,
                                                   std::optional<ActorId> owner, NameMinter& minter, const std::string& label) {
    const model::Actor* moves_with = owner ? model::find_actor(doc, *owner) : nullptr;
    persist::NewLight   copy{state_of(light), moves_with != nullptr ? owner : std::nullopt, std::nullopt};
    // The level keeps one sun (LIGHT.SUN_COUNT): a sun's copy is a plain directional light, as a second added sun is.
    model::LightFields fields = model::read_fields(light);
    const bool         second_sun = fields.sun && has_sun(doc);
    if (second_sun) {
        model::SceneLight plain = light;
        fields.sun = false;
        if (const Status written = model::write_fields(plain, fields); !written.ok()) return diagnostics(written);
        copy.state.row = plain.row;
    }
    copy.state.pose = world;
    if (moves_with != nullptr) {
        const Result<Trs> local = model::light_local_pose(moves_with->transform, world);
        if (!local.has_value()) return refused_by(local);
        copy.state.pose = local.value();
    }
    const FreshName fresh = minter.next(second_sun ? kind_name(LightKind::Directional, false) : base_of(light.name));
    copy.state.name = fresh.name;
    std::memcpy(copy.state.row.data() + model::kLightEngineIdOffset, &fresh.engine_id, sizeof fresh.engine_id);
    return persist::author_add_light(doc, copy, label);
}

// One Inspector gesture's coalesce key; distinct from every other gesture's, never zero.
CommandId gesture_key(CommandId& key, u64& serial) {
    if (key == CommandId{}) {
        u64 x = ++serial + 0x4C55'4C49'4748'5400ull;   // "LULIGHT"
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
        key = CommandId{(x ^ (x >> 31)) | 1};
    }
    return key;
}

}  // namespace

Result<persist::AuthoredCommand> EditorController::author_imported_light(const importers::ImportedLight& source, ActorId owner,
                                                                       const std::string& label) const {
    using Authored = Result<persist::AuthoredCommand>;
    const model::Document& doc = document();
    const LightKind kind = source.fields.kind;
    const bool sun = kind == LightKind::Directional && !has_sun(doc);
    NameMinter minter(doc, mint_scope(session_));
    if (!minter.can_mint()) return Authored(std::vector<Diagnostic>{no_map_name()});
    const FreshName fresh = minter.next(source.name.empty() ? kind_name(kind, sun) : source.name);
    Result<model::SceneLight> light = new_scene_light(kind, model::LightUse::Both, sun, fresh.name, fresh.engine_id);
    if (!light.has_value()) return Authored(std::vector<Diagnostic>(light.diagnostics().begin(), light.diagnostics().end()));
    model::LightFields fields = model::read_fields(light.value());
    fields.colour_linear = source.fields.colour_linear;
    fields.intensity = source.fields.intensity;
    if (kind != LightKind::Directional) {
        fields.range = source.fields.range;
        fields.fade_range = source.fields.fade_range;
    }
    if (kind == LightKind::Spot) {
        fields.cone_outer_deg = source.fields.cone_outer_deg;
        fields.cone_inner_deg = source.fields.cone_inner_deg;
    }
    if (const Status written = model::write_fields(light.value(), fields); !written.ok()) {
        return Authored(std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end()));
    }
    persist::NewLight add{state_of(light.value()), owner, std::nullopt};
    add.state.pose = source.pose;
    return persist::author_add_light(doc, add, label);
}

Result<LightId> EditorController::add_light(LightKind kind, model::LightUse use, const Trs& at) {
    end_light_edit();
    if (!session_.is_open()) return diagnostics(refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    const model::Document& doc = document();
    const bool sun = kind == LightKind::Directional && !has_sun(doc);
    NameMinter minter(doc, mint_scope(session_).empty() ? edit_map_name(true) : mint_scope(session_));
    if (!minter.can_mint()) return std::vector<Diagnostic>{no_map_name()};
    const FreshName fresh = minter.next(kind_name(kind, sun));
    Result<model::SceneLight> light = new_scene_light(kind, use, sun, fresh.name, fresh.engine_id);
    if (!light.has_value()) return diagnostics(apply_authored(refused_by(light), "light add"));
    const bool use_healed = model::use_of(light.value()) != use;   // LIGHT.DIR_BAKED: a Baked only directional uses Both
    {
        model::LightFields fields = model::read_fields(light.value());
        if (kind != LightKind::Directional) {
            fields.intensity = lamp_intensity(doc, fields).value_or(fields.intensity);
        } else if (const std::optional<OpenAirLight> open_air = open_air_light(doc)) {
            fields.colour_linear = open_air->sun_colour_linear;
            fields.intensity = open_air->sun_intensity;
        }
        if (Status written = model::write_fields(light.value(), fields); !written.ok()) return diagnostics(written);
    }

    persist::NewLight add{state_of(light.value()), std::nullopt, std::nullopt};
    add.state.pose = at;
    const std::size_t before = doc.lights.size();
    const Status status = apply_authored(persist::author_add_light(doc, add, "Add " + fresh.name), "light add");
    if (!status.ok()) return diagnostics(status);
    if (document().lights.size() != before + 1 || document().lights.back().name != fresh.name) {
        return diagnostics(refuse("UI.LIGHT.ADD", "The light was not added."));
    }
    const LightId id = document().lights.back().id;
    select_light(id, false);
    Result<LightId> added{id};
    if (use_healed) {
        added.add({Severity::Info, "LIGHT.DIR_BAKED",
                   fresh.name + " uses Both: a directional light cannot be Finished only, because the bake has no baked directional.",
                   fresh.name, {}});
    }
    return added;
}

namespace {
bool g_sun_handover = true;

// LIGHT.OWNER_SCALE: under a zero scale every local position lands on the owner's origin, so the light is detached
// where it stands and then moved, as one undo entry.
Result<persist::AuthoredCommand> move_off_flat_owner(const model::Document& doc, const model::SceneLight& light, const Trs& world) {
    Result<Trs> standing = model::light_world_pose(doc, light);
    if (!standing.ok()) return refused_by(standing);
    Result<persist::AuthoredCommand> detach = persist::author_attach_light(doc, light.id, std::nullopt, "Detach " + light.name);
    if (!detach.has_value()) return detach;
    model::Document detached = doc;   // what the detach leaves, which the move is authored against
    for (model::SceneLight& l : detached.lights) {
        if (l.id != light.id) continue;
        l.attached_to.reset();
        l.pose = standing.value();
    }
    persist::LightState next = state_of(light);
    next.pose = world;
    Result<persist::AuthoredCommand> move = persist::author_set_light(detached, light.id, next, "Move " + light.name);
    if (!move.has_value()) return move;
    std::vector<persist::AuthoredCommand> parts;
    parts.push_back(std::move(detach.value()));
    parts.push_back(std::move(move.value()));
    Result<persist::AuthoredCommand> both = persist::author_light_compound(doc, std::move(parts), "Move " + light.name);
    if (both.has_value()) {
        both.add({Severity::Warning, "LIGHT.OWNER_SCALE",
                  "Light '" + light.name + "' no longer follows its object: the object is scaled to zero (or its scale is "
                      "not a number), so the light was moved on its own.",
                  light.name, {}});
    }
    return both;
}
// Writes `wanted` into the light. LL item 7: a Baked only light that becomes a point or spot takes its bytes from
// baked_point / baked_spot, as an added one does.
Status rewrite(model::SceneLight& light, model::LightFields wanted) {
    if (wanted.kind != model::read_fields(light).kind && wanted.kind != LightKind::Directional
        && model::use_of(light) == model::LightUse::BakedOnly) {
        const auto stored = light.row;
        light.row = registry::light_prototype(new_light_prototype(wanted.kind, model::LightUse::BakedOnly, false)).bytes;
        std::memcpy(light.row.data() + model::kLightEngineIdOffset, stored.data() + model::kLightEngineIdOffset, 8);
        if (const Status used = model::set_use(light, model::LightUse::BakedOnly); !used.ok()) return used;
        if (wanted.kind != LightKind::Spot) {
            const model::LightFields seeded = model::read_fields(light);
            wanted.cone_outer_deg = seeded.cone_outer_deg;
            wanted.cone_inner_deg = seeded.cone_inner_deg;
            wanted.spot_falloff = seeded.spot_falloff;
        }
    }
    return model::write_fields(light, wanted);
}

}  // namespace

void set_sun_handover_for_test(bool on) { g_sun_handover = on; }

Status EditorController::edit_lights(std::span<const LightId> ids, const std::function<void(model::LightFields&)>& edit,
                                     std::optional<model::LightUse> use, std::string label) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    std::unordered_set<u32> wanted;
    for (const LightId id : ids) wanted.insert(static_cast<u32>(id));
    std::vector<persist::AuthoredCommand> parts;
    for (const model::SceneLight& light : document().lights) {
        if (!wanted.contains(static_cast<u32>(light.id))) continue;
        model::SceneLight  next = light;
        model::LightFields fields = model::read_fields(light);
        if (edit) edit(fields);
        Status written = rewrite(next, fields);
        if (written.ok() && use && model::use_of(next) != *use) written = model::set_use(next, *use);
        if (!written.ok()) {
            for (const Diagnostic& d : written.diagnostics()) issues_.push_back({d.severity, d.code, d.message, {}});
            return written;
        }
        if (next.row == light.row && next.baked == light.baked) continue;
        Result<persist::AuthoredCommand> part = persist::author_set_light(document(), light.id, state_of(next), label);
        if (!part.has_value()) return apply_authored(std::move(part), "light edit");
        parts.push_back(std::move(part.value()));
    }
    if (parts.empty()) return {};
    return apply_authored(persist::author_light_compound(document(), std::move(parts), std::move(label)), "light edit");
}

Result<persist::AuthoredCommand> EditorController::author_light_pose(const model::SceneLight& light, const Trs& world) const {
    persist::LightState next = state_of(light);
    next.pose = world;
    if (const model::Actor* owner = light.attached_to ? model::find_actor(document(), *light.attached_to) : nullptr) {
        Result<Trs> local = model::light_local_pose(owner->transform, world);
        if (!local.has_value()) return move_off_flat_owner(document(), light, world);
        next.pose = local.value();
    }
    return persist::author_set_light(document(), light.id, next, "Move " + light.name);
}

Status EditorController::set_light_fields(LightId id, const model::LightFields& fields) {
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::SceneLight* light = find_light(document(), id);
    if (light == nullptr) return refuse("LIGHT.GONE", "That light is no longer in this level.");

    model::SceneLight next = *light;
    const model::LightFields current = model::read_fields(*light);
    model::LightFields       wanted = fields;
    if (wanted.sun && !current.sun) wanted.live_shadow = true;   // the game shadows a sun only with this flag
    const Status written = rewrite(next, wanted);
    if (!written.ok()) {
        for (const Diagnostic& d : written.diagnostics()) issues_.push_back({d.severity, d.code, d.message, {}});
        return written;
    }
    if (next.row == light->row && next.baked == light->baked) return written;   // a drag frame that moved nothing

    // A level has one sun (LIGHT.SUN_COUNT): making this light the sun takes the role from the old one in the
    // same undo step, instead of refusing the tick.
    if (g_sun_handover && wanted.sun && !current.sun) {
        model::Document handed = document();
        std::vector<persist::AuthoredCommand> parts;
        std::string former;
        for (model::SceneLight& other : handed.lights) {
            if (other.id == id) continue;
            model::LightFields plain = model::read_fields(other);
            if (!plain.sun) continue;
            plain.sun = false;
            plain.live_shadow = false;
            if (const Status demoted = model::write_fields(other, plain); !demoted.ok()) return demoted;
            Result<persist::AuthoredCommand> part = persist::author_set_light(document(), other.id, state_of(other), "Edit " + other.name);
            if (!part.has_value()) return apply_authored(std::move(part), "light edit");
            parts.push_back(std::move(part.value()));
            former += (former.empty() ? "" : ", ") + other.name;
        }
        if (!parts.empty()) {
            const std::string name = light->name;
            Result<persist::AuthoredCommand> made = persist::author_set_light(handed, id, state_of(next), "Edit " + name);
            if (!made.has_value()) return apply_authored(std::move(made), "light edit");
            parts.push_back(std::move(made.value()));
            Status status = apply_authored(persist::author_light_compound(document(), std::move(parts), "Make " + name + " the sun"), "light edit");
            if (status.ok()) {
                status.add(Diagnostic{Severity::Info, "LIGHT.SUN_MOVED",
                                      name + " is the level's sun now; " + former + " became a plain directional light.", name});
            }
            for (const Diagnostic& d : written.diagnostics()) status.add(d);
            return status;
        }
    }

    const CommandId key = gesture_key(light_edit_key_, light_edit_serial_);
    Status status = apply_authored(persist::author_set_light(document(), id, state_of(next), "Edit " + light->name, key), "light edit");
    for (const Diagnostic& d : written.diagnostics()) status.add(d);
    return status;
}

Status EditorController::set_light_use(LightId id, model::LightUse use) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::SceneLight* light = find_light(document(), id);
    if (light == nullptr) return refuse("LIGHT.GONE", "That light is no longer in this level.");
    if (model::use_of(*light) == use) return {};
    model::SceneLight next = *light;
    const Status used = model::set_use(next, use);
    if (!used.ok()) {
        for (const Diagnostic& d : used.diagnostics()) issues_.push_back({d.severity, d.code, d.message, {}});
        return used;
    }
    if (next.row == light->row && next.baked == light->baked) return used;   // healed to the use it already has
    const model::LightUse written = model::use_of(next);
    Status status = apply_authored(
        persist::author_set_light(document(), id, state_of(next), "Use " + light->name + ": " + use_name(written)), "light use");
    for (const Diagnostic& d : used.diagnostics()) status.add(d);
    return status;
}

Status EditorController::set_light_pose(LightId id, const Trs& world) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::SceneLight* light = find_light(document(), id);
    if (light == nullptr) return refuse("LIGHT.GONE", "That light is no longer in this level.");
    Trs stored = world;
    const model::Actor* owner = light->attached_to ? model::find_actor(document(), *light->attached_to) : nullptr;
    // An owner no longer in the level leaves `stored` as the world pose: light_world_pose reads it so (LIGHT.OWNER_GONE).
    if (owner != nullptr) {
        Result<Trs> local = model::light_local_pose(owner->transform, world);
        if (!local.has_value() && !persist::detail::g_owner_scale_refuses)
            return apply_authored(move_off_flat_owner(document(), *light, world), "light move");
        if (!local.has_value()) return apply_authored(refused_by(local), "light move");
        stored = local.value();
    }
    if (same_trs(stored, light->pose)) return {};
    const bool orphan = light->attached_to && owner == nullptr;
    const std::string name = light->name;
    persist::LightState next = state_of(*light);
    next.pose = stored;
    Status moved = apply_authored(persist::author_set_light(document(), id, next, "Move " + name), "light move");
    if (orphan && moved.ok()) {
        moved.add({Severity::Warning, "LIGHT.OWNER_GONE",
                   "Light '" + name + "' followed an object that is no longer in the level, so it was moved on its own.", name, {}});
    }
    return moved;
}

Status EditorController::rename_light(LightId id, std::string name) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::SceneLight* light = find_light(document(), id);
    if (light == nullptr) return refuse("LIGHT.GONE", "That light is no longer in this level.");
    const auto blank = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!name.empty() && blank(static_cast<unsigned char>(name.back()))) name.pop_back();
    name.erase(name.begin(), std::find_if_not(name.begin(), name.end(), blank));
    if (name.empty()) return refuse("UI.LIGHT.NAME", "A light needs a name.");
    if (name == light->name) return {};
    persist::LightState next = state_of(*light);
    next.name = name;
    return apply_authored(persist::author_set_light(document(), id, next, "Rename " + light->name), "light rename");
}

Status EditorController::attach_light(LightId id, std::optional<ActorId> owner) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    const model::SceneLight* light = find_light(document(), id);
    if (light == nullptr) return refuse("LIGHT.GONE", "That light is no longer in this level.");
    if (light->attached_to == owner) return {};
    Result<persist::AuthoredCommand> authored =
        persist::author_attach_light(document(), id, owner, (owner ? "Attach " : "Detach ") + light->name);
    const auto blocking = [](const Diagnostic& d) { return d.severity == Severity::Blocking; };
    if (!authored.has_value() && !authored.diagnostics().empty()
        && std::none_of(authored.diagnostics().begin(), authored.diagnostics().end(), blocking)) {
        // Healed to no change (LIGHT.OWNER_SCALE): the Warning is the whole answer.
        Status told;
        for (const Diagnostic& d : authored.diagnostics()) {
            issues_.push_back({d.severity, d.code, d.message, {}});
            told.add(d);
        }
        return told;
    }
    return apply_authored(std::move(authored), "light attach");
}

Result<std::vector<LightId>> EditorController::duplicate_lights(std::span<const LightId> ids) {
    return duplicate_lights(ids, Vec3{0.5f, 0.f, 0.f});   // §7.5: half a metre aside, so the copy is not hidden inside its source
}

Result<std::vector<LightId>> EditorController::duplicate_lights(std::span<const LightId> ids, Vec3 aside,
                                                                const std::unordered_map<u32, ActorId>& owner_copies) {
    end_light_edit();
    if (!session_.is_open()) return diagnostics(refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing."));
    const model::Document& doc = document();
    std::unordered_set<u32> wanted;
    for (LightId id : ids) {
        if (find_light(doc, id) == nullptr) return diagnostics(refuse("LIGHT.GONE", "That light is no longer in this level."));
        wanted.insert(static_cast<u32>(id));
    }
    if (wanted.empty()) return std::vector<LightId>{};

    NameMinter minter(doc, mint_scope(session_).empty() ? edit_map_name(true) : mint_scope(session_));
    if (!minter.can_mint()) return std::vector<Diagnostic>{no_map_name()};
    std::vector<persist::AuthoredCommand> parts;
    for (const model::SceneLight& light : doc.lights) {   // row order, so the copies keep their sources' order
        if (!wanted.contains(static_cast<u32>(light.id))) continue;
        Result<Trs> world = model::light_world_pose(doc, light);
        if (!world.has_value()) return diagnostics(apply_authored(refused_by(world), "light duplicate"));
        Trs moved = world.value();
        moved.pos.x += aside.x;
        moved.pos.y += aside.y;
        moved.pos.z += aside.z;
        std::optional<ActorId> owner = light.attached_to;
        if (owner) {
            if (const auto copied = owner_copies.find(static_cast<u32>(*owner)); copied != owner_copies.end()) owner = copied->second;
        }
        Result<persist::AuthoredCommand> part = author_light_copy(doc, light, moved, owner, minter, "Duplicate " + light.name);
        if (!part.has_value()) return diagnostics(apply_authored(std::move(part), "light duplicate"));
        parts.push_back(std::move(part.value()));
    }

    const std::size_t count = parts.size();
    const std::size_t before = doc.lights.size();
    Result<persist::AuthoredCommand> authored = count == 1
        ? Result<persist::AuthoredCommand>(std::move(parts.front()))
        : persist::author_light_compound(doc, std::move(parts), "Duplicate " + std::to_string(count) + " lights");
    const Status status = apply_authored(std::move(authored), "light duplicate");
    if (!status.ok()) return diagnostics(status);
    if (document().lights.size() != before + count) return diagnostics(refuse("UI.LIGHT.DUPLICATE", "The lights were not duplicated."));

    std::vector<LightId> copies;
    for (std::size_t i = before; i < document().lights.size(); ++i) copies.push_back(document().lights[i].id);
    selection_.clear();
    selection_.lights_ = copies;
    notify_selection();
    return copies;
}

std::vector<LightId> EditorController::lights_with(std::span<const ActorId> actors, std::span<const LightId> lights) const {
    std::unordered_set<u32> owners, wanted;
    for (const ActorId id : actors) owners.insert(static_cast<u32>(id));
    for (const LightId id : lights) wanted.insert(static_cast<u32>(id));
    std::vector<LightId> out;
    for (const model::SceneLight& light : document().lights) {
        if (wanted.contains(static_cast<u32>(light.id)) || (light.attached_to && owners.contains(static_cast<u32>(*light.attached_to)))) out.push_back(light.id);
    }
    return out;
}

Result<persist::AuthoredCommand> EditorController::author_pasted_lights(const ActorClipboard& clipboard, std::span<const ActorId> placed) {
    const model::Document& doc = document();
    NameMinter minter(doc, mint_scope(session_).empty() ? edit_map_name(true) : mint_scope(session_));
    if (!minter.can_mint()) return std::vector<Diagnostic>{no_map_name()};
    std::vector<persist::AuthoredCommand> parts;
    for (const ActorClipboard::Light& copied : clipboard.lights) {
        std::optional<ActorId> owner;
        if (copied.owner) owner = placed[*copied.owner];
        else if (clipboard.document == generation_) owner = copied.light.attached_to;
        Result<persist::AuthoredCommand> part = author_light_copy(doc, copied.light, copied.world, owner, minter, "Paste");
        if (!part.has_value()) return part;
        parts.push_back(std::move(part.value()));
    }
    if (parts.size() == 1) return std::move(parts.front());
    return persist::author_light_compound(doc, std::move(parts), "Paste");
}

Status EditorController::delete_lights(std::span<const LightId> ids) {
    end_light_edit();
    if (!session_.is_open()) return refuse("UI.EDIT.NO_LEVEL", "Open a level or project before editing.");
    if (ids.empty()) return {};
    const std::string label = ids.size() == 1 && find_light(document(), ids.front()) != nullptr
                                  ? "Delete " + find_light(document(), ids.front())->name
                                  : "Delete " + std::to_string(ids.size()) + " lights";
    return apply_authored(persist::author_delete_lights(document(), ids, label), "light delete");
}

Status EditorController::make_level_all_visible() {
    Status status;
    status.add({Severity::Blocking, "LS0.NOT_BUILT", "make_level_all_visible is not built yet (packet AV)", "make_level_all_visible", {}});
    return status;
}

void EditorController::select_light(LightId id, bool add_to_selection) {
    end_light_edit();
    if (!session_.is_open() || session_.commands().editor().light(id) == nullptr) return;
    if (!add_to_selection) selection_.clear();
    selection_.scene_object_.reset();
    if (!selection_.contains_light(id)) selection_.lights_.push_back(id);
    notify_selection();
}

void EditorController::preview_light_pose(LightId id, const Trs& world) {
    if (!session_.is_open() || session_.commands().editor().light(id) == nullptr) return;
    for (const LightPreviewListener& listener : light_preview_listeners_) listener(id, world);
}

}  // namespace echo::ui
