// BAKE_LIGHTS_AUTHORING D10: a light attached to an actor follows it rigidly. Its pose is local to the owner;
// the owner's scale moves the light's position and never its range.
#include <echo/document-model/scene_lights.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace echo::model {
namespace detail {
bool g_owner_gone_refuses = false;
}  // namespace detail
namespace {

Quat multiply(const Quat& a, const Quat& b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

Quat inverse(const Quat& q) {
    const f32 norm2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return {-q.x / norm2, -q.y / norm2, -q.z / norm2, q.w / norm2};
}

Vec3 cross(const Vec3& a, const Vec3& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

// q v q^-1 for a unit q; actor rotations are stored unit (the +816 rows' quaternions).
Vec3 rotate(const Quat& q, const Vec3& v) {
    const Vec3 u{q.x, q.y, q.z};
    const Vec3 t = cross(u, v);
    const Vec3 t2{2 * t.x, 2 * t.y, 2 * t.z};
    const Vec3 c = cross(u, t2);
    return {v.x + q.w * t2.x + c.x, v.y + q.w * t2.y + c.y, v.z + q.w * t2.z + c.z};
}

Diagnostic refusal(std::string code, std::string message, std::string subject) {
    return {Severity::Blocking, std::move(code), std::move(message), std::move(subject), {}};
}

}  // namespace

Result<Trs> light_world_pose(const Document& doc, const SceneLight& light) {
    if (!light.attached_to) return Result<Trs>(light.pose);
    const auto owner = std::find_if(doc.actors.begin(), doc.actors.end(),
                                    [&](const Actor& a) { return a.id == *light.attached_to; });
    if (owner == doc.actors.end()) {
        if (detail::g_owner_gone_refuses) {
            return Result<Trs>(std::vector<Diagnostic>{refusal("LIGHT.OWNER_GONE",
                "light '" + light.name + "' is attached to actor " + std::to_string(static_cast<u32>(*light.attached_to))
                    + ", which is not in the level; detach it or delete it",
                light.name)});
        }
        // As author_add_light's heal: the owner's pose went with it, so the light's own pose is read as a place in
        // the level, which is where a detach would leave it.
        Result<Trs> kept(light.pose);
        kept.add({Severity::Warning, "LIGHT.OWNER_GONE",
                  "Light '" + light.name + "' followed an object that is no longer in the level, so it stays on its own "
                      "where its position puts it. Attach it to an object again if it should follow one.",
                  light.name, {}});
        return kept;
    }
    const Trs& o = owner->transform;
    const Vec3 scaled{o.scale.x * light.pose.pos.x, o.scale.y * light.pose.pos.y, o.scale.z * light.pose.pos.z};
    const Vec3 offset = rotate(o.rot, scaled);
    Trs world;
    world.rot = multiply(o.rot, light.pose.rot);
    world.pos = {o.pos.x + offset.x, o.pos.y + offset.y, o.pos.z + offset.z};
    world.scale = light.pose.scale;
    return Result<Trs>(world);
}

Result<Trs> light_local_pose(const Trs& owner_world, const Trs& world) {
    const Vec3& s = owner_world.scale;
    if (s.x == 0.f || s.y == 0.f || s.z == 0.f || !std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z)) {
        return Result<Trs>(std::vector<Diagnostic>{refusal("LIGHT.OWNER_SCALE",
            "a light cannot attach to an actor with a zero or non-finite scale: its local position would be undefined",
            {})});
    }
    const Quat inv = inverse(owner_world.rot);
    const Vec3 delta{world.pos.x - owner_world.pos.x, world.pos.y - owner_world.pos.y, world.pos.z - owner_world.pos.z};
    const Vec3 unrotated = rotate(inv, delta);
    Trs local;
    local.rot = multiply(inv, world.rot);
    local.pos = {unrotated.x / s.x, unrotated.y / s.y, unrotated.z / s.z};
    local.scale = world.scale;
    return Result<Trs>(local);
}

}  // namespace echo::model
