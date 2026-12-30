#include <echo/document-model/physics.hpp>
#include <echo/document-model/document.hpp>
#include <echo/document-model/physics_tunables.hpp>

#include <echo/spec-registry/physics_tables.hpp>
#include <echo/spec-registry/registry.hpp>

#include <algorithm>
#include <array>
#include <variant>

namespace echo::model::physics {
namespace {

CsNameHash system_of(std::string_view type_name) noexcept {
    const registry::CrLayout* layout =
        registry::cr_layout_for_type(registry::type_key_of_name(type_name));
    return layout != nullptr ? registry::system_key_of(*layout) : CsNameHash{};
}

const std::vector<CsNameHash>& stack_systems() {
    static const std::vector<CsNameHash> systems = [] {
        std::vector<CsNameHash> out;
        for (std::string_view type_name : registry::physics_type_names()) {
            out.push_back(system_of(type_name));
        }
        return out;
    }();
    return systems;
}

const ComponentInstance* component(const Actor& actor, std::string_view type_name) noexcept {
    const CsNameHash system = system_of(type_name);
    for (const ComponentInstance& c : actor.components) {
        if (c.system == system) return &c;
    }
    return nullptr;
}

// A stock row always holds every field its layout declares; a missing one reads as T{}.
template <typename T>
T read(const ComponentInstance& comp, std::string_view type_name, std::string_view name) noexcept {
    const std::optional<FieldId> id = field_id(type_name, name);
    if (!id) return T{};
    for (const auto& [fid, value] : comp.fields) {
        if (fid != *id) continue;
        const T* v = std::get_if<T>(&value.v);
        return v != nullptr ? *v : T{};
    }
    return T{};
}

u32 flags_of(const ComponentInstance& comp, std::string_view type_name) noexcept {
    return read<u32>(comp, type_name, "component_flags");
}

}  // namespace

bool is_physics_system(CsNameHash system) noexcept {
    const std::vector<CsNameHash>& systems = stack_systems();
    return std::find(systems.begin(), systems.end(), system) != systems.end();
}

std::vector<const ComponentInstance*> components(const Actor& actor) {
    std::vector<const ComponentInstance*> out;
    for (const ComponentInstance& c : actor.components) {
        if (is_physics_system(c.system)) out.push_back(&c);
    }
    return out;
}

std::optional<FieldId> field_id(std::string_view type_name, std::string_view field) noexcept {
    const registry::CrLayout* layout =
        registry::cr_layout_for_type(registry::type_key_of_name(type_name));
    if (layout == nullptr) return std::nullopt;
    for (const registry::FieldSpec& f : layout->record->fields) {
        if (f.name == field) return f.id;
    }
    return std::nullopt;
}

bool has_body(const Actor& actor) noexcept {
    return component(actor, registry::kPhysicsType) != nullptr;
}

bool is_networked(const Actor& actor) noexcept {
    return has_body(actor) && component(actor, registry::kNetPhysicsType) != nullptr;
}

bool is_grabbable(const Actor& actor) noexcept {
    return component(actor, registry::kTouchInteractType) != nullptr;
}

bool is_grab_system(CsNameHash system) noexcept {
    static const std::array<CsNameHash, 4> grab = {system_of(registry::kTouchInteractType),
                                                   system_of(registry::kNetTouchInteractType),
                                                   system_of(registry::kSyncGrabType),
                                                   system_of(registry::kImpulseToHandType)};
    return system != CsNameHash{} && std::find(grab.begin(), grab.end(), system) != grab.end();
}

GrabClass grab_class(const Actor& actor) {
    if (is_disc(actor)) return GrabClass::Disc;
    const std::optional<Bounce> b = bounce(actor);
    return b && b->ball_like() ? GrabClass::Ball : GrabClass::Other;
}

std::optional<Body> body(const Actor& actor) {
    const ComponentInstance* c = component(actor, registry::kPhysicsType);
    if (c == nullptr) return std::nullopt;
    const std::string_view t = registry::kPhysicsType;
    return Body{flags_of(*c, t), read<f32>(*c, t, "initpriority"), read<f32>(*c, t, "initmass"),
                read<Symbol64>(*c, t, "assetname")};
}

std::size_t name_bodies_as_scripts_address(Document& doc) {
    if (g_mutant_bodies_keep_owner_name) return 0;
    const CsNameHash system = system_of(registry::kPhysicsType);
    const std::optional<Symbol64> stock = stock_component_name(system);
    if (!stock) return 0;
    const auto from_model = [](const ComponentInstance& c) { return (flags_of(c, registry::kPhysicsType) & kUseInstanceModel) != 0; };
    std::size_t changed = 0;
    for (Actor& actor : doc.actors) {
        const Symbol64 owner_name = static_cast<Symbol64>(static_cast<u64>(actor.nodeid));
        if (owner_name == *stock) continue;
        ComponentInstance* by_owner = nullptr;
        ComponentInstance* named    = nullptr;
        for (ComponentInstance& c : actor.components) {
            if (c.system != system) continue;
            if (c.instance_name == owner_name) by_owner = &c;
            else if (c.instance_name == *stock) named = &c;
        }
        if (by_owner == nullptr) continue;
        if (named != nullptr) {
            if (!from_model(*by_owner) || from_model(*named)) continue;
            named->instance_name = owner_name;
        }
        by_owner->instance_name = *stock;
        ++changed;
    }
    return changed;
}

std::optional<Bounce> bounce(const Actor& actor) {
    const ComponentInstance* c = component(actor, registry::kBounceType);
    if (c == nullptr) return std::nullopt;
    const std::string_view t = registry::kBounceType;
    return Bounce{flags_of(*c, t), read<f32>(*c, t, "parallelrestitution"),
                  read<f32>(*c, t, "perpendicularrestitution"),
                  read<f32>(*c, t, "perpendicularrestitutionbegin"),
                  read<f32>(*c, t, "perpendicularrestitutionend")};
}

std::optional<NetTouch> net_touch(const Actor& actor) {
    const ComponentInstance* c = component(actor, registry::kNetTouchInteractType);
    if (c == nullptr) return std::nullopt;
    const std::string_view t = registry::kNetTouchInteractType;
    return NetTouch{flags_of(*c, t), read<f32>(*c, t, "resetonidletime")};
}

}  // namespace echo::model::physics
