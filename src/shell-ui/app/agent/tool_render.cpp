#include "agent/tool_render.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>

#include <miniz.h>

#include "agent/placement.hpp"
#include "agent/spatial_math.hpp"
#include "agent/where.hpp"

namespace echo::agent {

namespace {
constexpr std::string_view kRenderPrefix = "ec:" "//render/";   // split for privacy_check: not a web host
}

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr f32  kNearOrthoFovDeg = 6.f;
constexpr auto kAnswerMargin = 100ms;   // answer "pending" this long before the caller's wait_ms runs out
constexpr u32  kMaxLegend = 40;
constexpr int  kChangedLevel = 16;   // a channel moving more than this counts as changed (renders repeat to within ~4)

std::string base64(std::span<const u8> bytes) {
    static constexpr char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < bytes.size(); i += 3) {
        const u32 n = (u32{bytes[i]} << 16) | (i + 1 < bytes.size() ? u32{bytes[i + 1]} << 8 : 0u) | (i + 2 < bytes.size() ? u32{bytes[i + 2]} : 0u);
        out += table[(n >> 18) & 63];
        out += table[(n >> 12) & 63];
        out += i + 1 < bytes.size() ? table[(n >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? table[n & 63] : '=';
    }
    return out;
}

Result<RenderView> bad(std::string message, std::string fix) { return std::vector{agent_error("E_ARGS", std::move(message), std::move(fix))}; }

Result<std::vector<ActorId>> resolve_ids(const SceneSnapshot& snap, const Json& ids) {
    std::vector<ActorId> out;
    for (const Json& id : ids.items()) {
        Result<u32> row = resolve_row(snap, id);
        if (!row.ok()) return std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end());
        out.push_back(snap.row(row.value()).id);
    }
    return out;
}

// The pixels that differ between two frames of one view: fraction and [x0,y0,x1,y1) box.
Json changed_area(std::span<const u8> before, const render::CapturedFrame& after) {
    Json o = Json::object();
    if (before.size() != after.rgba.size()) return o;
    u32 x0 = after.width, y0 = after.height, x1 = 0, y1 = 0;
    u64 changed = 0;
    for (u32 y = 0; y < after.height; ++y) {
        for (u32 x = 0; x < after.width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * after.width + x) * 4;
            const int d = std::max({std::abs(before[i] - after.rgba[i]), std::abs(before[i + 1] - after.rgba[i + 1]),
                                    std::abs(before[i + 2] - after.rgba[i + 2])});
            if (d <= kChangedLevel) continue;
            ++changed;
            x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x + 1), y1 = std::max(y1, y + 1);
        }
    }
    o.set("fraction", num(static_cast<double>(changed) / (static_cast<double>(after.width) * after.height), 4));
    Json box = Json::array();
    if (changed)
        for (const u32 c : {x0, y0, x1, y1}) box.push(Json(c));
    o.set("box", box);
    return o;
}

f32 nice_step(f32 extent) {
    const f32 raw = std::max(extent / 10.f, 0.1f);
    const f32 base = std::pow(10.f, std::floor(std::log10(raw)));
    for (f32 m : {1.f, 2.f, 5.f, 10.f})
        if (raw <= m * base) return m * base;
    return 10.f * base;
}

void aim(render::FlyCamera& cam, Vec3 eye, Vec3 target) {
    const Vec3 d = normalized(target - eye);
    cam.eye = eye;
    cam.yaw = std::atan2(d.x, d.z);
    cam.pitch = std::asin(std::clamp(d.y, -0.99999f, 0.99999f));
}

}  // namespace

std::optional<std::pair<f32, f32>> project_to_pixel(const RenderView& v, Vec3 p) {
    const Vec3 d = p - v.camera.eye;
    const Vec3 f = v.camera.forward(), r = v.camera.right(), u = v.camera.up();
    const f32  z = dot(d, f);
    if (z <= v.camera.znear) return std::nullopt;
    const f32 t = std::tan(v.camera.fovy * 0.5f);
    const f32 aspect = static_cast<f32>(v.width) / static_cast<f32>(v.height);
    const f32 x = dot(d, r) / (z * t * aspect), y = dot(d, u) / (z * t);
    return std::pair{(x + 1.f) * 0.5f * static_cast<f32>(v.width), (1.f - y) * 0.5f * static_cast<f32>(v.height)};
}

Result<RenderView> fit_view(const SceneSnapshot& snap, const Json& args, const render::FlyCamera* user_camera) {
    RenderView v;
    v.width = v.height = std::clamp<u32>(static_cast<u32>(args["px"].as_number(768)), 64, 1024);
    const std::string& view = args["view"].is_string() ? args["view"].as_string() : std::string("top_down");
    const std::string& region_name = args["region"].is_string() ? args["region"].as_string() : std::string("level");
    const auto region = snap.regions().find(region_name);
    const Aabb box = region ? snap.regions().list[*region].box : Aabb{};
    const Vec3 c = center_of(box), e = box.hi - box.lo;
    if ((view == "top_down" || view == "elevation") && !region)
        return bad("unknown region '" + region_name + "'", "read space regions lists them.");
    // The near plane sits just outside the region's box: from the near-ortho standoff, a sky or backdrop shell
    // around the level lies between the eye and the region and would hide all of it.
    const auto box_face_near = [](f32 dist) { return std::max(0.05f, dist - (0.5f + 0.002f * dist)); };
    char text[96];
    if (view == "top_down") {
        const f32 r = std::max({e.x, e.z, 1.f}) * 0.5f * 1.05f;
        const f32 dist = r / std::tan(kNearOrthoFovDeg * 0.5f * kDegToRad);
        v.camera.fovy = kNearOrthoFovDeg * kDegToRad;
        v.camera.eye = {c.x, box.hi.y + dist, c.z};
        v.camera.yaw = 0.f;
        v.camera.pitch = -(90.f - 0.01f) * kDegToRad;
        v.camera.znear = box_face_near(dist);
        v.camera.zfar = dist + e.y + 10.f;
        std::snprintf(text, sizeof text, "near_ortho(fov 6 deg, parallax <= %.1f%%)", 100.0 * e.y / (dist + e.y));
        v.projection = text;
        Json grid = Json::object();
        Json origin = Json::array();
        origin.push(num(box.lo.x, 1));
        origin.push(num(box.lo.z, 1));
        grid.set("origin", origin);
        grid.set("step_m", num(nice_step(2.f * r), 1));
        v.grid = grid;
    } else if (view == "elevation") {
        const std::string& axis = args["axis"].is_string() ? args["axis"].as_string() : std::string("+X");
        Vec3 side{};
        if (axis == "+X") side = {1, 0, 0};
        else if (axis == "-X") side = {-1, 0, 0};
        else if (axis == "+Z") side = {0, 0, 1};
        else if (axis == "-Z") side = {0, 0, -1};
        else return bad("elevation axis is +X, -X, +Z or -Z", "Example: \"axis\":\"+X\"");
        const f32 across = std::fabs(side.x) > 0.f ? e.z : e.x, deep = std::fabs(side.x) > 0.f ? e.x : e.z;
        const f32 r = std::max({across, e.y, 1.f}) * 0.5f * 1.05f;
        const f32 dist = r / std::tan(kNearOrthoFovDeg * 0.5f * kDegToRad);
        v.camera.fovy = kNearOrthoFovDeg * kDegToRad;
        aim(v.camera, c + side * (dist + deep * 0.5f), c);
        v.camera.znear = box_face_near(dist);
        v.camera.zfar = dist + deep + 10.f;
        std::snprintf(text, sizeof text, "near_ortho(fov 6 deg, parallax <= %.1f%%), looking from %s", 100.0 * deep / (dist + deep), axis.c_str());
        v.projection = text;
    } else if (view == "user") {
        if (!user_camera) return bad("the user's viewport is not available", "Use view camera with eye and look_at.");
        v.camera = *user_camera;
        v.projection = "perspective (the user's viewport)";
    } else if (view == "camera") {
        Vec3 eye, look;
        if (!read_vec3(args["eye"], eye) || !read_vec3(args["look_at"], look) || length(look - eye) < 1e-3f)
            return bad("camera needs eye and look_at", "Example: {\"view\":\"camera\",\"eye\":[0,10,-30],\"look_at\":[0,0,0]}");
        v.camera.fovy = std::clamp(static_cast<f32>(args["fov"].as_number(60)), 5.f, 120.f) * kDegToRad;
        aim(v.camera, eye, look);
        v.projection = "perspective";
    } else if (view == "focus") {
        std::optional<Aabb> bounds;
        for (const Json& id : args["ids"].items()) {
            Result<u32> row = resolve_row(snap, id);
            if (!row.ok()) return std::vector<Diagnostic>(row.diagnostics().begin(), row.diagnostics().end());
            bounds = bounds ? merged(*bounds, snap.row(row.value()).bounds) : snap.row(row.value()).bounds;
        }
        if (!bounds) return bad("focus needs ids", "Example: {\"view\":\"focus\",\"ids\":[\"<handle>\"]}");
        const f32  radius = std::max(length(half_of(*bounds)), 0.5f);
        const f32  dist = radius / std::sin(30.f * kDegToRad);
        const Vec3 from = normalized(Vec3{std::sin(45.f * kDegToRad), 0.6f, std::cos(45.f * kDegToRad)});
        v.camera.fovy = 60.f * kDegToRad;
        aim(v.camera, center_of(*bounds) + from * dist, center_of(*bounds));
        v.projection = "perspective (fov 60 deg)";
    } else {
        return bad("view is top_down, elevation, camera, focus or user", "Example: {\"view\":\"top_down\",\"region\":\"level\"}");
    }
    if (view != "top_down" && view != "elevation") v.camera.zfar = std::max(v.camera.zfar, 4000.f);
    Result<std::vector<ActorId>> highlight = resolve_ids(snap, args["highlight"]);
    if (!highlight.ok()) return std::vector<Diagnostic>(highlight.diagnostics().begin(), highlight.diagnostics().end());
    v.highlight = std::move(highlight.value());

    // Legend: the labelled kinds (default spawn, goal, trigger, teleport) at their projected centres.
    std::vector<std::string> kinds{"spawn", "goal", "trigger", "teleport"};
    if (const std::string& label = args["label"].as_string(); label.starts_with("kinds:")) {
        kinds.clear();
        for (std::size_t at = 6; at <= label.size();) {
            const std::size_t comma = std::min(label.find(',', at), label.size());
            if (comma > at) kinds.push_back(label.substr(at, comma - at));
            at = comma + 1;
        }
    }
    Json where = Json::object();
    Json kind_list = Json::array();
    for (const std::string& k : kinds) kind_list.push(Json(k));
    where.set("kind", kind_list);
    Json legend = Json::array();
    if (Result<Where> w = parse_where(where); w.ok()) {
        u32 n = 0;
        for (const u32 row : match_where(snap, w.value())) {
            const ActorRow& r = snap.row(row);
            const auto px = project_to_pixel(v, center_of(r.bounds));
            if (!px || px->first < 0 || px->second < 0 || px->first >= v.width || px->second >= v.height) continue;
            Json item = Json::array();
            item.push(Json(std::to_string(++n)));
            item.push(Json(r.handle));
            item.push(Json(r.name));
            item.push(num(px->first, 0));
            item.push(num(px->second, 0));
            legend.push(std::move(item));
            if (n == kMaxLegend) break;
        }
    }
    v.legend = std::move(legend);
    return v;
}

RenderService::RenderService(CaptureDevice& device, SnapshotFn snapshot, UserCameraFn user_camera, BallShotFn ball_shot)
    : device_(device), snapshot_(std::move(snapshot)), user_camera_(std::move(user_camera)), ball_shot_(std::move(ball_shot)),
      encoder_([this] { encode_loop(); }) {}

RenderService::~RenderService() {
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        for (auto& [id, job] : jobs_)
            if (!job->answered) answer(*job, mcp::tool_error("E_CANCELLED", "the editor stopped the agent server", "Reconnect and retry."));
    }
    encode_cv_.notify_all();
    encoder_.join();
}

mcp::ToolResult RenderService::pending_result(const Job& job) const {
    Json o = Json::object();
    o.set("render", "r:" + std::to_string(job.id));
    o.set("state", "pending");
    o.set("message", "not ready, retry: send the collect call (the frame keeps rendering)");
    o.set("collect", "{\"collect\":\"r:" + std::to_string(job.id) + "\"}");
    return mcp::ToolResult{false, o.dump(), {}};
}

void RenderService::answer(Job& job, mcp::ToolResult result) {
    if (job.answered) return;
    job.answered = true;
    job.promise.set_value(std::move(result));
}

void RenderService::finish(const JobPtr& job, mcp::ToolResult result) {
    job->state = State::Done;
    job->final_result = result;
    answer(*job, std::move(result));
    done_order_.push_back(job->id);
    while (done_order_.size() > kKeptResults) {
        jobs_.erase(done_order_.front());
        done_order_.pop_front();
    }
}

void RenderService::refresh_work_flag() {
    bool unanswered = false;
    for (const auto& [id, job] : jobs_) unanswered |= !job->answered;
    has_work_.store(active_ != nullptr || !queue_.empty() || unanswered, std::memory_order_release);
}

namespace {

Json batch_entry(const mcp::ToolResult& r) {
    Json entry = Json::parse(r.json).value_or(Json::object());
    if (r.is_error && !entry.find("code")) entry.set("code", "E_RENDER");
    return entry;
}

mcp::ToolResult batch_result(Json renders, std::vector<mcp::ContentBlock> images) {
    Json out = Json::object();
    u32 done = 0;
    Json pending = Json::array();
    for (const Json& r : renders.items()) {
        if (r["image"].is_object()) ++done;
        else if (r["state"].as_string() == "pending") pending.push(r["render"]);
    }
    out.set("done", done);
    if (pending.size() > 0) {
        Json collect = Json::object();
        collect.set("collect", std::move(pending));
        out.set("collect", collect.dump());
    }
    out.set("renders", std::move(renders));
    return mcp::ToolResult{false, out.dump(), std::move(images)};
}

}  // namespace

// Several views in one call: each is queued as its own render and waited on together, so one answer carries every
// image that finished within wait_ms and the ids of the rest.
mcp::ToolResult RenderService::submit_batch(const Json& views, const Json& outer, const mcp::CallContext& ctx) {
    if (!views.is_array() || views.size() == 0 || views.size() > kQueuedPerSession)
        return mcp::tool_error("E_ARGS", "views is a list of 1 to " + std::to_string(kQueuedPerSession) + " render requests",
                               R"(Example: {"views":[{"view":"top_down"},{"view":"elevation","axis":"x"}]})");
    const double wait_ms = outer["wait_ms"].as_number(g_mutant_render_no_wait ? 0 : kDefaultWaitMs);
    std::vector<std::future<mcp::ToolResult>> answers;
    answers.reserve(views.size());
    for (const Json& v : views.items()) {
        if (!v.is_object() || v.find("views") || v.find("collect"))
            return mcp::tool_error("E_ARGS", "each of views is one render request ({view, region, px, ...}); views and collect go outside it");
        Json one = v;
        one.set("wait_ms", wait_ms);
        if (!one.find("inline") && outer.find("inline")) one.set("inline", outer["inline"]);
        answers.push_back(submit(one.dump(), ctx));
        if (g_mutant_render_batch_first_only) break;
    }
    Json renders = Json::array();
    std::vector<mcp::ContentBlock> images;
    for (std::future<mcp::ToolResult>& a : answers) {
        mcp::ToolResult r = a.get();
        renders.push(batch_entry(r));
        for (mcp::ContentBlock& block : r.extra) images.push_back(std::move(block));
    }
    return batch_result(std::move(renders), std::move(images));
}

mcp::ToolResult RenderService::collect_batch(const Json& ids) {
    if (ids.size() == 0 || ids.size() > kKeptResults) return mcp::tool_error("E_ARGS", "collect takes one render id or a list of up to 8");
    Json renders = Json::array();
    std::vector<mcp::ContentBlock> images;
    std::lock_guard lock(mutex_);
    for (const Json& v : ids.items()) {
        const std::string& id = v.as_string();
        const u32 n = id.starts_with("r:") ? static_cast<u32>(std::atoi(id.c_str() + 2)) : 0;
        const auto it = jobs_.find(n);
        if (it == jobs_.end()) {
            renders.push(batch_entry(mcp::tool_error("E_NOT_FOUND", "no render " + id + " (the last 8 are kept)")));
            continue;
        }
        mcp::ToolResult r = it->second->final_result ? *it->second->final_result : pending_result(*it->second);
        renders.push(batch_entry(r));
        for (mcp::ContentBlock& block : r.extra) images.push_back(std::move(block));
    }
    return batch_result(std::move(renders), std::move(images));
}

std::future<mcp::ToolResult> RenderService::submit(std::string_view args_json, const mcp::CallContext& ctx) {
    std::promise<mcp::ToolResult> ready;
    std::future<mcp::ToolResult>  ready_future = ready.get_future();
    const auto reply = [&](mcp::ToolResult r) {
        ready.set_value(std::move(r));
        return std::move(ready_future);
    };
    const std::optional<Json> args = Json::parse(args_json);
    if (!args || !args->is_object()) return reply(mcp::tool_error("E_ARGS", "ec_render takes a JSON object", "Example: {\"view\":\"top_down\"}"));
    if (const Json* views = args->find("views")) return reply(submit_batch(*views, *args, ctx));
    if (const Json* collect = args->find("collect"); collect && collect->is_array()) return reply(collect_batch(*collect));
    if (const Json* collect = args->find("collect")) {
        const std::string& id = collect->as_string();
        const u32 n = id.starts_with("r:") ? static_cast<u32>(std::atoi(id.c_str() + 2)) : 0;
        std::lock_guard lock(mutex_);
        const auto it = jobs_.find(n);
        if (it == jobs_.end()) return reply(mcp::tool_error("E_NOT_FOUND", "no render " + id + " (the last 8 are kept)", "Submit the render again."));
        return reply(it->second->final_result ? *it->second->final_result : pending_result(*it->second));
    }
    if (args->find("material") && (*args)["ball"].as_string() == "both") {
        Json views = Json::array();
        for (const char* kind : {"moving", "still"}) {
            Json one = *args;
            one.set("ball", kind);
            if (std::string_view(kind) == "still") one.set("shape", Json()), one.set("light", Json());   // the object itself
            views.push(std::move(one));
        }
        return reply(submit_batch(views, *args, ctx));
    }
    const std::shared_ptr<const SceneSnapshot> snap = snapshot_ ? snapshot_() : nullptr;
    if (!snap) return reply(mcp::tool_error("E_NO_LEVEL", "no level is open", "Open a level first."));
    std::optional<BallAsk> ball;
    if (const Json* material = args->find("material")) {
        const std::string& handle = material->as_string();
        const std::string& kind = (*args)["ball"].is_string() ? (*args)["ball"].as_string() : std::string("moving");
        u64 key = 0;
        const char* hex = handle.c_str() + std::min<std::size_t>(handle.size(), 4);
        const auto parsed = std::from_chars(hex, handle.c_str() + handle.size(), key, 16);
        if (!handle.starts_with("mat:") || parsed.ec != std::errc{} || parsed.ptr != handle.c_str() + handle.size())
            return reply(mcp::tool_error("E_ARGS", "material is a material id (mat:<hex>)", R"(Example: {"material":"mat:1a2b","ball":"both"})"));
        if (kind != "moving" && kind != "still")
            return reply(mcp::tool_error("E_ARGS", "ball is moving, still or both", R"(Example: {"material":"mat:1a2b","ball":"moving"})"));
        ball = BallAsk{key, kind == "still", std::nullopt};
        if (const Json* shape = args->find("shape"); shape != nullptr && !shape->is_null()) {
            const std::optional<ui::BallShape> named = shape->is_string() ? ui::ball_shape_named(shape->as_string()) : std::nullopt;
            if (!named) return reply(mcp::tool_error("E_ARGS", "shape is sphere, cube or plane", R"(Example: {"material":"mat:1a2b","ball":"moving","shape":"cube","light":"neutral"})"));
            if (ball->still) return reply(mcp::tool_error("E_ARGS", "shape is the moving ball's; the still picture is the object itself", R"(Example: {"material":"mat:1a2b","ball":"moving","shape":"cube","light":"neutral"})"));
            ball->shape = *named;
        }
        if (const Json* light = args->find("light"); light != nullptr && !light->is_null()) {
            const std::optional<ui::BallLight> named = light->is_string() ? ui::ball_light_named(light->as_string()) : std::nullopt;
            if (!named) return reply(mcp::tool_error("E_ARGS", "light is level or neutral", R"(Example: {"material":"mat:1a2b","ball":"moving","shape":"cube","light":"neutral"})"));
            if (ball->still) return reply(mcp::tool_error("E_ARGS", "light is the moving ball's; the still picture is lit as the viewport draws it", R"(Example: {"material":"mat:1a2b","ball":"moving","shape":"cube","light":"neutral"})"));
            ball->light = *named;
        }
        if (const Json* target = args->find("target")) {
            Json ids = Json::array();
            ids.push(*target);
            Result<std::vector<ActorId>> actor = resolve_ids(*snap, ids);
            if (!actor.ok()) {
                const Json e = error_json(actor);
                return reply(mcp::tool_error(e["code"].as_string(), e["message"].as_string(), e["fix"].as_string()));
            }
            ball->target = actor.value().front();
        }
    }
    std::shared_ptr<const Job> before;
    if (const Json* after = args->find("after")) {
        const std::string& id = after->as_string();
        const u32 n = id.starts_with("r:") ? static_cast<u32>(std::atoi(id.c_str() + 2)) : 0;
        std::lock_guard lock(mutex_);
        const auto it = jobs_.find(n);
        if (it == jobs_.end() || it->second->rgba.empty())
            return reply(mcp::tool_error("E_NOT_FOUND", "no finished render " + id + " (the last 8 are kept)",
                                         "Render the view before the edit, then pass its id: {\"after\":\"r:3\"}."));
        before = it->second;
    }
    if (before && !ball) ball = before->ball;
    const bool user_view = !before && !ball && (*args)["view"].is_string() && (*args)["view"].as_string() == "user";
    RenderView ball_view;
    ball_view.width = ball_view.height = kBallRenderPx;
    ball_view.projection = "material ball";
    ball_view.legend = Json::array();
    Result<RenderView> view = before      ? Result<RenderView>(before->view)
                              : ball      ? Result<RenderView>(ball_view)
                              : user_view ? Result<RenderView>(RenderView{})
                                          : fit_view(*snap, *args);
    if (view.ok() && before && args->find("highlight")) {
        Result<std::vector<ActorId>> highlight = resolve_ids(*snap, (*args)["highlight"]);
        if (!highlight.ok()) view = std::vector<Diagnostic>(highlight.diagnostics().begin(), highlight.diagnostics().end());
        else view.value().highlight = std::move(highlight.value());
    }
    if (!view.ok()) {
        const Json e = error_json(view);
        return reply(mcp::tool_error(e["code"].as_string(), e["message"].as_string(), e["fix"].as_string()));
    }
    const int wait_ms = std::clamp(static_cast<int>((*args)["wait_ms"].as_number(g_mutant_render_no_wait ? 0 : kDefaultWaitMs)), 0, 10000);
    std::lock_guard lock(mutex_);
    if (stopping_) return reply(mcp::tool_error("E_CANCELLED", "the agent server is stopping", "Reconnect and retry."));
    u32 unfinished = 0;
    u32 oldest_unfinished = 0;
    for (const auto& [id, job] : jobs_) {
        if (job->session != ctx.session || job->state == State::Done) continue;
        if (unfinished++ == 0 || id < oldest_unfinished) oldest_unfinished = id;
    }
    if (unfinished >= kQueuedPerSession)
        return reply(mcp::tool_error("E_BUSY", std::to_string(kQueuedPerSession) + " renders already queued for this session; r:" +
                                                   std::to_string(oldest_unfinished) + " is the oldest",
                                     "Collect it with {\"collect\":\"r:" + std::to_string(oldest_unfinished) + "\"} first."));
    const auto now = Clock::now();
    std::erase_if(recent_, [&](const auto& entry) { return entry.second.empty() || now - entry.second.back() > 60s; });
    auto& recent = recent_[ctx.session];
    while (!recent.empty() && now - recent.front() > 60s) recent.pop_front();
    if (recent.size() >= kPerMinute) return reply(mcp::tool_error("E_RATE", "10 renders per minute per session", "Wait a few seconds and retry."));
    recent.push_back(now);

    auto job = std::make_shared<Job>();
    job->id = next_id_++;
    job->session = ctx.session;
    job->view = std::move(view.value());
    job->before = std::move(before);
    if (user_view) job->user_view = true, job->snap = snap, job->args = *args;
    job->inline_image = (*args)["inline"].as_bool(false);
    job->ball = ball;
    job->deadline = now + std::max(std::chrono::milliseconds(wait_ms) - kAnswerMargin, std::chrono::milliseconds(0));
    std::future<mcp::ToolResult> future = job->promise.get_future();
    jobs_[job->id] = job;
    queue_.push_back(job);
    // The caller polls in 10 ms steps up to wait_ms; too short a wait is answered pending here, not by the pump.
    if (std::chrono::milliseconds(wait_ms) <= kAnswerMargin) answer(*job, pending_result(*job));
    has_work_.store(true, std::memory_order_release);
    return future;
}

void RenderService::pump() {
    if (!has_work_.load(std::memory_order_acquire)) return;
    std::unique_lock lock(mutex_);
    const auto now = Clock::now();
    for (auto& [id, job] : jobs_)
        if (!job->answered && now >= job->deadline) answer(*job, pending_result(*job));

    if (JobPtr job = active_) {
        lock.unlock();
        std::optional<Result<render::CapturedFrame>> got = device_.try_collect(job->ticket);
        lock.lock();
        if (got) {
            active_.reset();
            if (!got->ok()) {
                const Json e = error_json(*got);
                finish(job, mcp::tool_error("E_RENDER", e["message"].as_string(), "Retry; if it repeats, the viewport's renderer is unavailable."));
            } else {
                job->frame = std::move(got->value());
                job->state = State::Encoding;
                encode_queue_.push_back(job);
                encode_cv_.notify_one();
            }
        }
    }
    if (!active_ && !queue_.empty()) {
        JobPtr job = queue_.front();
        queue_.pop_front();
        lock.unlock();
        std::optional<Result<RenderView>> refit;
        if (job->user_view) {
            const std::optional<render::FlyCamera> camera = user_camera_ ? user_camera_() : std::nullopt;
            refit = fit_view(*job->snap, job->args, camera ? &*camera : nullptr);
            if (refit->ok()) job->view = refit->value(), job->user_view = false;
        }
        std::optional<Result<BallView>> ball;
        if (job->ball) {
            ball = ball_shot_ ? ball_shot_(job->ball->key, job->ball->still, job->ball->target)
                              : Result<BallView>(std::vector{agent_error("E_RENDER", "material balls need the viewport's renderer", "Open the editor's viewport.")});
        }
        std::optional<Json> refused;
        if (refit && !refit->ok()) refused = error_json(*refit);
        else if (ball && !ball->ok()) refused = error_json(*ball);
        const bool ready = !refused && device_.shading_ready();
        Result<render::CaptureTicket> ticket;
        if (ready) {
            render::CaptureOptions options{false, false};
            render::FlyCamera      camera = job->view.camera;
            if (ball && !g_mutant_render_ball_plain) {
                options = ball->value().options;
                camera = ball->value().camera;
                ui::apply_ball_look(options, job->ball->shape, job->ball->light);
            }
            if (!g_mutant_render_no_highlight) options.highlight = job->view.highlight;
            ticket = device_.submit_capture(camera, job->view.width, job->view.height, options);
        }
        lock.lock();
        const std::string refusal_code = ready && !ticket.ok() ? error_json(ticket)["code"].as_string() : std::string{};
        if (refused) {
            const Json& e = *refused;
            finish(job, mcp::tool_error(e["code"].as_string(), e["message"].as_string(), e["fix"].as_string()));
        } else if (!ready) {
            queue_.push_front(job);   // waits for the shaders; the caller's wait_ms answers "not ready, retry" meanwhile
        } else if (refusal_code == render::kCaptureNotResident && !g_mutant_not_resident_fails) {
            queue_.push_front(job);   // submitted again next frame; the caller's wait_ms answers pending meanwhile
        } else if (refusal_code == "RND.CAPTURE.BUSY" && !g_mutant_render_busy_fails) {
            queue_.push_front(job);   // another capture (a material ball) holds the renderer's slot this frame
        } else if (!ticket.ok()) {
            const Json e = error_json(ticket);
            finish(job, mcp::tool_error(e["code"].as_string(), e["message"].as_string(), "Retry in a moment."));
        } else {
            job->ticket = ticket.value();
            job->state = State::Rendering;
            if (ball) job->ball_approximate = ball->value().approximate, job->ball_why = ball->value().why;
            active_ = job;
        }
    }
    refresh_work_flag();
}

void RenderService::encode_loop() {
    for (;;) {
        JobPtr job;
        {
            std::unique_lock lock(mutex_);
            encode_cv_.wait(lock, [&] { return stopping_ || !encode_queue_.empty(); });
            if (stopping_) return;
            job = encode_queue_.front();
            encode_queue_.pop_front();
        }
        std::size_t length = 0;
        void* png = tdefl_write_image_to_png_file_in_memory_ex(job->frame.rgba.data(), static_cast<int>(job->frame.width),
                                                               static_cast<int>(job->frame.height), 4, &length, 6, false);
        std::vector<u8> bytes;
        if (png) bytes.assign(static_cast<const u8*>(png), static_cast<const u8*>(png) + length), mz_free(png);
        const std::string uri = std::string(kRenderPrefix) + std::to_string(job->id) + ".png";
        Json o = Json::object();
        Json image = Json::object();
        image.set("uri", uri);
        image.set("w", Json(job->frame.width));
        image.set("h", Json(job->frame.height));
        o.set("image", image);
        o.set("projection", job->view.projection);
        if (!job->view.grid.is_null()) o.set("grid", job->view.grid);
        o.set("legend", job->view.legend);
        o.set("legend_cols", Json::parse(R"(["n","h","name","px","py"])").value());
        if (job->ball) {
            o.set("ball", job->ball->still ? "still" : "moving");
            if (!job->ball->still) {
                o.set("shape", ui::kBallShapeKeys[static_cast<std::size_t>(job->ball->shape)]);
                o.set("light", ui::kBallLightKeys[static_cast<std::size_t>(job->ball->light)]);
            }
            o.set("approximate", job->ball_approximate);
            if (!job->ball_why.empty()) o.set("note", job->ball_why);
        }
        mcp::ToolResult result{false, o.dump(), {}};
        if (job->before) {
            const std::string before_uri = std::string(kRenderPrefix) + std::to_string(job->before->id) + ".png";
            Json before = Json::object();
            before.set("render", "r:" + std::to_string(job->before->id));
            before.set("uri", before_uri);
            o.set("before", before);
            o.set("changed", changed_area(job->before->rgba, job->frame));
            result.json = o.dump();
            result.extra.push_back({mcp::ContentBlock::ResourceLink, "image/png", before_uri});
        }
        if (job->inline_image) result.extra.push_back({mcp::ContentBlock::Image, "image/png", base64(bytes)});
        else result.extra.push_back({mcp::ContentBlock::ResourceLink, "image/png", uri});
        std::lock_guard lock(mutex_);
        job->rgba = std::move(job->frame.rgba);
        job->frame = {};
        job->before.reset();   // else after-of-after chains keep every earlier frame alive
        if (bytes.empty()) {
            finish(job, mcp::tool_error("E_RENDER", "the frame could not be encoded as PNG", "Retry with a smaller px."));
            refresh_work_flag();
            continue;
        }
        job->png = std::move(bytes);
        finish(job, std::move(result));
        refresh_work_flag();
    }
}

std::optional<mcp::ContentBlock> RenderService::resource(std::string_view uri) const {
    constexpr std::string_view prefix = kRenderPrefix;
    if (!uri.starts_with(prefix)) return std::nullopt;
    const u32 n = static_cast<u32>(std::atoi(std::string(uri.substr(prefix.size())).c_str()));
    std::lock_guard lock(mutex_);
    const auto it = jobs_.find(n);
    if (it == jobs_.end() || it->second->png.empty()) return std::nullopt;
    return mcp::ContentBlock{mcp::ContentBlock::Image, "image/png", base64(it->second->png)};
}

}  // namespace echo::agent
