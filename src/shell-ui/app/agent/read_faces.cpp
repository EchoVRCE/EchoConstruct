// The `faces` read kind: the triangles face mode edits, in a box or under a ray, as face.split names them.
#include <algorithm>

#include <echo/document-model/document.hpp>
#include <echo/renderer/live_scene.hpp>
#include <ui/controller.hpp>

#include "agent/faces.hpp"
#include "agent/op_registry.hpp"
#include "agent/row_source.hpp"
#include "agent/spatial.hpp"
#include "agent/spatial_math.hpp"

namespace echo::agent {
namespace {

constexpr u32 kDefaultMax = 200;
constexpr u32 kMaxFaces   = 5000;

Result<std::string> refuse(std::string code, std::string message) {
    return Result<std::string>(std::vector<Diagnostic>{agent_error(std::move(code), std::move(message), {})});
}

std::string handle_of_actor(const model::Document& doc, ActorId id) {
    const model::Actor* a = model::find_actor(doc, id);
    return a != nullptr ? handle_of(*a) : std::string();
}

Result<std::string> run_faces(const ReadContext& rc, const Json& args) {
    if (rc.shell == nullptr || !rc.shell->session().is_open()) return refuse("E_NO_LEVEL", "No level is open");
    if (rc.live == nullptr) return refuse("E_NO_VIEWPORT", "faces: reads the viewport's triangles, and this editor has no viewport scene yet");
    const render::LiveScene& live = *rc.live;
    const model::Document&   doc = rc.shell->document();

    Json terms = Json::object();
    for (const char* key : {"facing", "within_deg", "material"})
        if (const Json* v = args.find(key)) terms.set(key, *v);
    std::optional<FaceSelector> filter;
    if (!terms.keys().empty()) {
        Result<FaceSelector> parsed = parse_face_selector(terms, "faces");
        if (!parsed.has_value()) return Result<std::string>(std::vector<Diagnostic>(parsed.diagnostics().begin(), parsed.diagnostics().end()));
        filter = parsed.value();
    }
    const u32 max = args["max"].is_number() ? static_cast<u32>(std::clamp(args["max"].as_number(), 1.0, double(kMaxFaces))) : kDefaultMax;

    Json out = Json::object();
    Json faces = Json::array();
    if (const Json& ray = args["ray"]; ray.is_object()) {
        Vec3 from, dir;
        if (!read_vec3(ray["from"], from) || !read_vec3(ray["dir"], dir) || length(dir) < 1e-6f) return refuse("E_ARGS", "faces: ray is {from:[x,y,z], dir:[x,y,z], max?}");
        dir = normalized(dir);
        const f32 reach = ray["max"].is_number() ? static_cast<f32>(ray["max"].as_number()) : 1000.f;
        render::PickFilter pick;
        pick.markers = false;   // invisible markers (lod regions, triggers) would stop the ray
        const std::optional<render::PickHit> hit = live.pick(render::Ray{from, dir}, nullptr, pick);
        if (hit && hit->distance <= reach && hit->actor != ActorId{}) {
            std::string why;
            const std::optional<PropFaces> prop = prop_faces(live, hit->actor, why);
            const std::optional<render::LiveScene::FaceHit> face = prop ? live.pick_face(render::Ray{from, dir}, prop->placement) : std::nullopt;
            if (face) {
                Json f = face_json(handle_of_actor(doc, hit->actor), world_face(*prop, face->triangle));
                f.set("distance", num(face->distance, 3));
                f.set("point", vec_json(face->point, 3));
                faces.push(std::move(f));
            } else {
                out.set("hit", handle_of_actor(doc, hit->actor));
                out.set("why", "the object hit " + why);
            }
        }
        out.set("faces", std::move(faces));
        out.set("total", static_cast<u64>(out["faces"].size()));
        return out.dump();
    }
    const Json& box = args["box"];
    Vec3 c, h;
    if (!box.is_object() || !read_vec3(box["center"], c) || !read_vec3(box["half"], h) || h.x <= 0 || h.y <= 0 || h.z <= 0) {
        return refuse("E_ARGS", "faces: give box:{center:[x,y,z], half:[x,y,z]} or ray:{from, dir, max?}");
    }
    FaceSelector in_box = filter.value_or(FaceSelector{});
    in_box.box = Aabb{c - h, c + h};

    std::vector<std::string> only;
    if (const Json& ids = args["ids"]; ids.is_string()) only.push_back(ids.as_string());
    else for (const Json& id : ids.items()) if (id.is_string()) only.push_back(id.as_string());

    // Candidates by the viewport's placement bounds: the snapshot's boxes are pivot placeholders until the first edit.
    const Aabb& want = *in_box.box;
    const render::SceneData& scene = live.scene();
    std::vector<u32> actors;
    for (u32 p = 0; p < live.document_placements(); ++p) {
        if (live.is_marker(p) || p >= scene.placement_actor.size()) continue;
        const Aabb b = live.world_bounds(p);
        if (b.hi.x < want.lo.x || b.lo.x > want.hi.x || b.hi.y < want.lo.y || b.lo.y > want.hi.y || b.hi.z < want.lo.z || b.lo.z > want.hi.z) continue;
        if (const u32 a = scene.placement_actor[p]; a < scene.actor_ids.size()) actors.push_back(static_cast<u32>(scene.actor_ids[a]));
    }
    std::ranges::sort(actors);
    actors.erase(std::unique(actors.begin(), actors.end()), actors.end());
    u64  total = 0;
    Json skipped = Json::array();
    for (const u32 value : actors) {
        const ActorId     id{value};
        const std::string handle = handle_of_actor(doc, id);
        if (handle.empty() || (!only.empty() && std::ranges::find(only, handle) == only.end())) continue;
        std::string why;
        const std::optional<PropFaces> prop = prop_faces(live, id, why);
        if (!prop) {
            if (!only.empty()) skipped.push(handle + " " + why);
            continue;
        }
        for (u32 t = 0; t < prop->faces->triangle_count(); ++t) {
            const WorldFace f = world_face(*prop, t);
            if (!face_selected(in_box, f)) continue;
            if (total++ < max) faces.push(face_json(handle, f));
        }
    }
    out.set("faces", std::move(faces));
    out.set("total", total);
    out.set("truncated", Json(total > max));
    if (!skipped.items().empty()) out.set("skipped", std::move(skipped));
    return out.dump();
}

const bool registered = [] {
    ReadKindDef faces;
    faces.kind      = "faces";
    faces.signature = R"(faces {box:{center,half} | ray:{from,dir,max?}, ids?, facing?:[x,y,z]|"up"|"down", within_deg?, material?, max?})";
    faces.summary   = "The triangles face mode edits, in world space: in a box (by triangle centre) or the one under a ray. Each is {h, mesh_row, triangle, "
                      "normal, facing, material, area, centre}; [mesh_row, triangle] is what face.split takes, and the same terms work as its selector.";
    faces.examples  = {R"({"k":"faces","box":{"center":[0,1,0],"half":[2,1,2]},"facing":"up","max":50})",
                       R"({"k":"faces","ray":{"from":[0,3,0],"dir":[0,-1,0]}})"};
    faces.main_thread = true;
    faces.cost_ms     = 20;
    faces.run         = run_faces;
    register_read_kind(std::move(faces));
    return true;
}();

}  // namespace
}  // namespace echo::agent
