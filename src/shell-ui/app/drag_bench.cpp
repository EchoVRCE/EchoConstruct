#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <map>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>

#include <echo/bakes/bake_inputs.hpp>
#include <echo/persistence/project.hpp>
#include <ui/finding_producers.hpp>
#include <ui/preflight.hpp>
#include <ui/transform_gesture.hpp>

#include "commands.hpp"
#include "library_panel.hpp"
#include "page_work.hpp"
#include "stage_timer.hpp"
#include "viewport_tools.hpp"
#include "kit_imgui.hpp"

// The number of the timed frame being made, 0 between two. A sampler outside the program reads it to tell slow frames apart.
extern "C" volatile unsigned long long echo_bench_frame = 0;

namespace echo::shell {
namespace {

constexpr std::size_t kGestures = 10;
constexpr std::size_t kFramesPerGesture = 20;
constexpr std::size_t kWarmupFrames = 30;
constexpr std::size_t kGroupSize = 500;

using Clock = std::chrono::steady_clock;

struct Samples {
    std::vector<double> ms;
    double median() const { return at(0.5); }
    double p95() const { return at(0.95); }
    double at(double q) const {
        if (ms.empty()) return 0.0;
        std::vector<double> sorted = ms;
        std::sort(sorted.begin(), sorted.end());
        return sorted[std::min(sorted.size() - 1, static_cast<std::size_t>(q * static_cast<double>(sorted.size())))];
    }
};

// The path counters a drag or commit must leave at zero: no level-load rebuild, no queue drain.
struct PathCounters {
    u64 scene{}, mesh{}, material{}, drains{}, structural{}, transforms{}, slots{};
    static PathCounters of(const render::PreviewStats& st) {
        return {st.scene_rebuilds, st.mesh_rebuilds, st.material_rebuilds, st.gpu_idle_waits,
                st.structural_rebuilds, st.transform_updates, st.slots_uploaded};
    }
    PathCounters since(const PathCounters& before) const {
        return {scene - before.scene, mesh - before.mesh, material - before.material, drains - before.drains,
                structural - before.structural, transforms - before.transforms, slots - before.slots};
    }
    void add(const PathCounters& d) {
        scene += d.scene;
        mesh += d.mesh;
        material += d.material;
        drains += d.drains;
        structural += d.structural;
        transforms += d.transforms;
        slots += d.slots;
    }
    bool rebuilt() const { return scene + mesh + material + drains + structural != 0; }
};

void print(const char* id, const Samples& s, const PathCounters& k, std::size_t actors) {
    std::printf("BENCH %s median=%.3f p95=%.3f counters=n=%zu,actors=%zu,scene_rebuilds=%llu,mesh_rebuilds=%llu,"
                "material_rebuilds=%llu,gpu_idle_waits=%llu,structural_rebuilds=%llu,transform_updates=%llu,"
                "slots_uploaded=%llu\n",
                id, s.median(), s.p95(), s.ms.size(), actors, static_cast<unsigned long long>(k.scene),
                static_cast<unsigned long long>(k.mesh), static_cast<unsigned long long>(k.material),
                static_cast<unsigned long long>(k.drains), static_cast<unsigned long long>(k.structural),
                static_cast<unsigned long long>(k.transforms), static_cast<unsigned long long>(k.slots));
}

// Root actors the renderer draws, in placement order; a root drags its subtree along.
std::vector<ActorId> drawn_roots(const Shell& s, std::size_t count) {
    std::unordered_set<u32> roots;
    for (const model::Actor& a : s.controller.document().actors) {
        if (!a.parent) roots.insert(static_cast<u32>(a.id));
    }
    const render::SceneData& scene = s.renderer->live_scene().scene();
    std::vector<ActorId>     out;
    for (u32 actor : scene.placement_actor) {
        if (out.size() == count) break;
        if (actor == render::SceneData::kNoActor || actor >= scene.actor_ids.size()) continue;
        const u32 id = static_cast<u32>(scene.actor_ids[actor]);
        if (roots.erase(id) != 0) out.push_back(scene.actor_ids[actor]);
    }
    return out;
}

struct Result {
    Samples      drag, commit;
    PathCounters drag_path, commit_path;
    bool         ran{};
};

// kGestures drags of kFramesPerGesture steps, each step timed from the preview call to the GPU
// finishing the frame that shows it; then mouse-up, timed the same way. Undone afterwards.
Result drag_group(Shell& s, std::span<const ActorId> group, const std::function<bool()>& frame,
                  const std::function<void()>& wait_gpu) {
    Result                r;
    ui::EditorController& c = s.controller;
    const ActorId         pivot = group.front();
    c.select(group, ui::SelectMode::Replace);
    frame();
    wait_gpu();
    const std::size_t depth = c.session().commands().undo_depth();
    ui::TransformGesture gesture;
    for (std::size_t g = 0; g < kGestures; ++g) {
        if (!gesture.begin(c, c.selection().actors(), pivot)) return r;
        ui::Transform to = gesture.pivot_start();
        const PathCounters before = PathCounters::of(s.renderer->stats());
        for (std::size_t step = 1; step <= kFramesPerGesture; ++step) {
            to.pos.x += 0.05f;
            const auto start = Clock::now();
            gesture.update(c, to);
            if (!frame()) return r;
            wait_gpu();
            r.drag.ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        }
        const PathCounters dragged = PathCounters::of(s.renderer->stats());
        r.drag_path.add(dragged.since(before));
        const auto start = Clock::now();
        const Status committed = gesture.commit(c);
        if (!frame()) return r;
        wait_gpu();
        r.commit.ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        if (!committed.ok()) return r;
        r.commit_path.add(PathCounters::of(s.renderer->stats()).since(dragged));
    }
    while (c.session().commands().undo_depth() > depth && c.undo()) {
    }
    c.clear_selection();
    frame();
    r.ran = true;
    return r;
}

}  // namespace

namespace {

std::vector<char> file_bytes(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// What the renderer draws after a full light refresh: a structural delta re-reads every document light.
void refresh_renderer_fully(Shell& s, ActorId any) {
    const model::SceneDelta structural{model::DeltaKind::ComponentChanged, any, {}};
    s.renderer->apply_deltas(std::span<const model::SceneDelta>(&structural, 1), s.controller.document());
}

}  // namespace

int run_drag_lights_selftest(Shell& s, const std::function<bool()>& frame,
                             const std::function<Status(const std::filesystem::path&)>& screenshot,
                             const std::filesystem::path& shots) {
    if (!s.session().is_open() || !s.renderer) {
        std::printf("DRAG-LIGHTS FAIL: no level open (pass --level and --corpus)\n");
        return 2;
    }
    std::filesystem::create_directories(shots);
    s.reset_layout = true;
    // The Content pre-render's "Preparing previews N/M" counts on while the shots are taken.
    s.hide_progress_counters = true;
    for (std::size_t i = 0; i < kWarmupFrames; ++i) {
        if (!frame()) return 2;
    }
    // The viewport shares its dock with the Graph panel, which the reset layout leaves in front.
    kit::SetWindowFocus(kit::label("###Viewport"));
    for (int i = 0; i < 3; ++i) {
        if (!frame()) return 2;
    }
    ui::EditorController& c = s.controller;
    bakes::DocumentLightRig rig;
    if (!rig.read(c.document(), bakes::LightAssignment{}).ok()) {
        std::printf("DRAG-LIGHTS FAIL: the level's lights do not read\n");
        return 2;
    }
    std::vector<ActorId> owners, others;
    for (ActorId id : drawn_roots(s, c.document().actors.size())) (rig.owns_light(id) ? owners : others).push_back(id);
    for (const model::Actor& a : c.document().actors) {
        if (rig.owns_light(a.id) && std::find(owners.begin(), owners.end(), a.id) == owners.end()) owners.push_back(a.id);
    }
    std::printf("DRAG-LIGHTS level has %zu lights; %zu light owners, %zu other drawn roots\n", rig.lights().size(),
                owners.size(), others.size());
    if (owners.empty()) std::printf("DRAG-LIGHTS note: no actor owns a light, so no drag re-places one\n");
    if (!owners.empty()) {
        // Framed, an owned light's moves reach pixels rather than only the light buffer.
        const u32 row = rig.rows_owned_by(owners.front()).front();
        const bakes::BakeLight& light = rig.lights()[row];
        const f32 back = std::clamp(light.range * 0.75f, 2.f, 12.f);
        render::FlyCamera& focus = s.viewport.camera;
        focus.eye = {light.position.x, light.position.y + back * 0.5f, light.position.z - back};
        focus.look_at(light.position);
        std::printf("DRAG-LIGHTS framing light row %u (kind %d, route %d, range %.1f m)\n", row, static_cast<int>(light.kind),
                    static_cast<int>(light.rule.route), light.range);
    }
    if (others.empty()) {
        std::printf("DRAG-LIGHTS FAIL: the level needs actors that own lights and roots that do not\n");
        return 2;
    }
    const auto shot = [&](const char* name) {
        const std::filesystem::path file = shots / name;
        const Status status = screenshot(file);
        if (!status.ok()) {
            const auto& why = status.diagnostics();
            std::printf("DRAG-LIGHTS screenshot %s failed: %s\n", name, why.empty() ? "?" : why.front().message.c_str());
        }
        return file_bytes(file);
    };
    render::FlyCamera& camera = s.viewport.camera;
    const std::vector<char> framed = shot("framed.png");
    camera.yaw += 0.2f;
    const std::vector<char> turned = shot("turned.png");
    camera.yaw -= 0.2f;
    if (framed.empty() || framed == turned) {
        std::printf("DRAG-LIGHTS FAIL: turning the camera does not change the screenshot, so the viewport is not in it\n");
        return 2;
    }
    // The full refresh is only a fair reference if it changes nothing on an undragged level.
    const std::vector<char> before = shot("before.png");
    refresh_renderer_fully(s, others.front());
    const std::vector<char> before_full = shot("before_full.png");

    // After each commit the packed lights must equal what a full refresh packs, byte for byte.
    std::vector<u8> settled = s.renderer->runtime_light_bytes();
    bool            lights_equal = true;
    const auto      check_lights = [&](const char* step) {
        const std::vector<u8> incremental = s.renderer->runtime_light_bytes();
        refresh_renderer_fully(s, others.front());
        const std::vector<u8> full = s.renderer->runtime_light_bytes();
        const bool equal = incremental == full;
        const bool changed = full != settled;
        lights_equal = lights_equal && equal;
        std::printf("DRAG-LIGHTS %s: packed lights (%zu bytes) %s the full refresh's%s\n", step, incremental.size(),
                    equal ? "equal" : "DIFFER FROM", changed ? "; the step changed them" : "");
        settled = full;
        return changed;
    };
    const auto drag = [&](const std::vector<ActorId>& group) {
        c.select(group, ui::SelectMode::Replace);
        ui::TransformGesture gesture;
        if (!gesture.begin(c, c.selection().actors(), group.front())) return false;
        ui::Transform to = gesture.pivot_start();
        for (int step = 0; step < 4; ++step) {
            to.pos.x += 0.75f;
            to.pos.y += 0.25f;
            gesture.update(c, to);
            if (!frame()) return false;
        }
        return gesture.commit(c).ok() && frame();
    };

    if (!drag({others.begin(), others.begin() + std::min<std::ptrdiff_t>(20, std::ssize(others))})) return 2;
    check_lights("other roots moved");
    if (!drag({others.back()})) return 2;
    check_lights("one other root moved");
    bool owner_move_relit = true;
    if (!owners.empty()) {
        if (!drag({owners.front()})) return 2;
        owner_move_relit = check_lights("light owner moved");
        if (!c.undo() || !frame()) return 2;
        owner_move_relit = check_lights("light owner move undone") && owner_move_relit;
    }
    // The last commit, an undo or a redo of other roots, leaves the light buffer as the full refresh left it.
    if (!c.undo() || !frame() || !c.redo() || !frame()) return 2;
    c.clear_selection();
    if (!frame()) return 2;
    const std::vector<char> incremental = shot("incremental.png");
    const std::vector<char> incremental_again = shot("incremental_again.png");
    check_lights("other roots undone and redone");
    const std::vector<char> full = shot("full.png");

    const bool fair = !before.empty() && before == before_full;
    const bool steady = !incremental.empty() && incremental == incremental_again;
    const bool moved = incremental != before;
    const bool equal = incremental == full;
    if (!owner_move_relit) std::printf("DRAG-LIGHTS the light owner's move or its undo left the packed lights as they were\n");
    std::printf("DRAG-LIGHTS before == before_full: %s; incremental == incremental_again: %s; dragged frame differs from before: %s\n",
                fair ? "yes" : "NO", steady ? "yes" : "NO", moved ? "yes" : "NO");
    const bool pass = fair && steady && moved && equal && lights_equal && owner_move_relit;
    std::printf("DRAG-LIGHTS %s: packed lights %s; the incremental frame %s the full-refresh frame (%zu PNG bytes)\n",
                pass ? "PASS" : "FAIL", lights_equal ? "equal at every step" : "DIFFER at some step", equal ? "equals" : "DIFFERS FROM", incremental.size());
    std::fflush(stdout);
    return pass ? 0 : 1;
}

int run_drag_bench(Shell& s, const std::function<bool()>& frame, const std::function<void()>& wait_gpu) {
    if (!s.session().is_open() || !s.renderer) {
        std::printf("BENCH B2 FAIL: no level open (pass --level and --corpus)\n");
        for (const LogLine& line : s.log) std::printf("  %s\n", line.text.c_str());
        return 2;
    }
    s.reset_layout = true;
    for (std::size_t i = 0; i < kWarmupFrames; ++i) {
        if (!frame()) return 2;
    }
    const std::vector<ActorId> group = drawn_roots(s, kGroupSize);
    if (group.size() < kGroupSize) {
        std::printf("BENCH B2 FAIL: the level has %zu drawn root actors, fewer than %zu\n", group.size(), kGroupSize);
        return 2;
    }
    const Result one = drag_group(s, std::span<const ActorId>(group.data(), 1), frame, wait_gpu);
    const Result many = drag_group(s, group, frame, wait_gpu);
    if (!one.ran || !many.ran) {
        std::printf("BENCH B2 FAIL: a drag did not complete (window closed, device lost or commit refused)\n");
        return 2;
    }
    print("B2.ui_drag_1", one.drag, one.drag_path, 1);
    print("B2.ui_commit_1", one.commit, one.commit_path, 1);
    print("B2.ui_drag_500", many.drag, many.drag_path, group.size());
    print("B2.ui_commit_500", many.commit, many.commit_path, group.size());

    bool pass = true;
    for (const Result* r : {&one, &many}) {
        for (const Samples* samples : {&r->drag, &r->commit}) {
            pass = pass && samples->median() <= 16.0 && samples->p95() <= 33.0;
        }
        pass = pass && !r->drag_path.rebuilt() && !r->commit_path.rebuilt();
    }
    std::printf("BENCH B2 %s (budget median<=16 p95<=33 per drag frame and commit; no rebuild or drain)\n",
                pass ? "PASS" : "FAIL");
    std::fflush(stdout);
    return pass ? 0 : 1;
}

namespace {

double private_mb() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    return static_cast<double>(counters.PrivateUsage) / (1024.0 * 1024.0);
}

struct FrameWindow {
    double                        total{}, worst{}, commit{};
    std::size_t                   frames{};
    std::map<std::string, double> stage_worst;
    std::vector<std::string>      slow;   // each frame over kFrameGoalMs: when, how long, its longest stages
};
constexpr double kFrameGoalMs = 33.0;

bool timed_frame(const std::function<bool()>& frame, FrameWindow& w) {
    static unsigned long long number = 0;
    stage_samples().clear();
    echo_bench_frame = ++number;
    const auto start = Clock::now();
    const bool ok = frame();
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    echo_bench_frame = 0;
    w.total += ms;
    w.worst = std::max(w.worst, ms);
    ++w.frames;
    for (const StageSample& stage : stage_samples()) {
        double& worst = w.stage_worst[stage.name];
        worst = std::max(worst, stage.ms);
    }
    if (ms > kFrameGoalMs) {
        std::vector<StageSample> longest = stage_samples();
        std::ranges::sort(longest, std::greater{}, &StageSample::ms);
        char text[64];
        std::snprintf(text, sizeof text, "at %.0f: %.0f ms, frame %llu:", w.total - ms, ms, number);
        std::string line = text;
        for (std::size_t i = 0; i < std::min<std::size_t>(longest.size(), 6); ++i) {
            std::snprintf(text, sizeof text, " %s=%.0f", longest[i].name, longest[i].ms);
            line += text;
        }
        w.slow.push_back(std::move(line));
    }
    return ok;
}

bool settle(const std::function<bool()>& frame, FrameWindow& w, double seconds) {
    const auto until = Clock::now() + std::chrono::duration<double>(seconds);
    while (Clock::now() < until) {
        if (!timed_frame(frame, w)) return false;
    }
    return true;
}

void report(const char* step, int index, const FrameWindow& w, const PathCounters& k) {
    std::printf("STUTTER %s %d frames=%zu total_ms=%.0f worst_ms=%.0f commit_ms=%.0f private_mb=%.0f scene=%llu mesh=%llu "
                "material=%llu structural=%llu drains=%llu slots=%llu slow:",
                step, index, w.frames, w.total, w.worst, w.commit, private_mb(), static_cast<unsigned long long>(k.scene),
                static_cast<unsigned long long>(k.mesh), static_cast<unsigned long long>(k.material),
                static_cast<unsigned long long>(k.structural), static_cast<unsigned long long>(k.drains),
                static_cast<unsigned long long>(k.slots));
    for (const auto& [name, worst] : w.stage_worst) {
        if (worst >= 20.0) std::printf(" %s=%.0f", name.c_str(), worst);
    }
    std::printf("\n");
    std::fflush(stdout);
}

constexpr std::size_t kStutterCopies = 620;

void timed_autosave(Shell& s, int index) {
    const double before = private_mb();
    const auto   start = Clock::now();
    autosave_now(s);
    const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::error_code ec;
    const std::filesystem::path file = std::filesystem::path(s.session().project_path()) += ".autosave";
    const auto file_bytes = s.session().project_path().empty() ? 0 : std::filesystem::file_size(file, ec);
    std::size_t journal_bytes = 0;
    for (const persist::JournaledCommand& entry : s.session().history()) journal_bytes += entry.payload.size();
    std::size_t opaque_bytes = 0;
    std::size_t largest_bytes = 0;
    u64         largest_name = 0;
    for (const model::Resource& r : s.controller.document().resources) {
        const auto* body = std::get_if<model::OpaqueBody>(&r.body);
        if (body == nullptr) continue;
        std::size_t bytes = 0;
        for (const model::OpaqueRawField& f : body->fields) bytes += f.bytes.size();
        opaque_bytes += bytes;
        if (bytes > largest_bytes) largest_bytes = bytes, largest_name = static_cast<u64>(r.name);
    }
    std::printf("STUTTER autosave %d ms=%.0f private_mb_before=%.0f after=%.0f file_mb=%.1f history=%zu journal_mb=%.1f "
                "opaque_mb=%.1f largest=%llx:%.1f\n",
                index, ms, before, private_mb(), ec ? -1.0 : file_bytes / 1048576.0, s.session().history_size(),
                journal_bytes / 1048576.0, opaque_bytes / 1048576.0, static_cast<unsigned long long>(largest_name),
                largest_bytes / 1048576.0);
    if (s.bake) {
        std::printf("STUTTER bake bound_lighting=%d badge=%d text=%s\n", s.bake->bound().lighting ? 1 : 0,
                    static_cast<int>(s.bake->status().badge), s.bake->status().text.c_str());
    }
    std::fflush(stdout);
}
constexpr int         kStutterMoves = 30;

int env_int(const char* name, int fallback) {
    char text[32]{};
    const DWORD len = GetEnvironmentVariableA(name, text, sizeof text);
    return len != 0 && len < sizeof text ? std::atoi(text) : fallback;
}
constexpr double      kStutterMemoryCapMb = 16384.0;

void report_op(const char* op, const FrameWindow& drag, const FrameWindow& after) {
    std::printf("MOVES %s: drag worst %.0f ms of %zu frames, average %.1f; commit %.0f ms; after it worst %.0f ms, %zu frames over %.0f\n",
                op, drag.worst, drag.frames, drag.frames != 0 ? drag.total / static_cast<double>(drag.frames) : 0.0, after.commit, after.worst,
                after.slow.size(), kFrameGoalMs);
    for (const std::string& line : drag.slow) std::printf("  drag %s\n", line.c_str());
    for (const std::string& line : after.slow) std::printf("  after %s\n", line.c_str());
    std::fflush(stdout);
}

bool timed_drag(Shell& s, const std::function<bool()>& frame, const char* op, std::vector<ActorId> group) {
    constexpr int kSteps = 40;
    ui::EditorController& c = s.controller;
    FrameWindow           drag, after;
    if (group.empty()) {
        std::printf("MOVES %s: no such object in this map\n", op);
        return true;
    }
    c.select(group, ui::SelectMode::Replace);
    FrameWindow picked;
    if (!settle(frame, picked, 1.0)) return false;
    ui::TransformGesture gesture;
    if (!gesture.begin(c, c.selection().actors(), group.front())) return false;
    ui::Transform to = gesture.pivot_start();
    for (int step = 0; step < kSteps; ++step) {
        to.pos.x += 0.05f;
        gesture.update(c, to);
        if (!timed_frame(frame, drag)) return false;
    }
    const auto start = Clock::now();
    if (!gesture.commit(c).ok()) return false;
    after.commit = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (!settle(frame, after, 4.0)) return false;
    report_op(op, drag, after);
    return true;
}

bool timed_edit(const std::function<bool()>& frame, const char* op, const std::function<bool()>& edit) {
    FrameWindow after;
    const auto  start = Clock::now();
    if (!edit()) std::printf("MOVES %s: refused\n", op);
    after.commit = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    if (!settle(frame, after, 4.0)) return false;
    report_op(op, {}, after);
    return true;
}

// Undo and Save while a prop's level is still being read: Undo leaves nothing behind, Save has the whole prop in the map.
bool check_prop_being_read(Shell& s, const std::function<bool()>& frame, const std::string& read_level, ImVec2 pixel) {
    const std::vector<PropListing>& props = prop_listings(s);
    const auto other = std::ranges::find_if(props, [&](const PropListing& p) {
        const std::string& level = content_entries()[p.entry].level;
        return level != read_level && level != s.session().settings().level_name;
    });
    if (other == props.end()) return true;
    const std::size_t entry = other->entry;
    const auto        count = [&] { return s.controller.document().actors.size(); };
    const std::size_t before = count(), depth = s.session().commands().undo_depth();
    FrameWindow       window;
    place_prop_tile(s, entry, pixel);
    const bool nothing_yet = count() == before && page_work_waiting(s);
    undo(s);
    if (!settle(frame, window, 4.0)) return false;
    const bool undone = nothing_yet && count() == before && s.session().commands().undo_depth() == depth && !page_work_waiting(s);
    place_prop_tile(s, entry, pixel);
    bool        kept = false;
    FrameWindow waited;
    after_page_work(s, [&](Shell&) { kept = count() > before && s.session().commands().undo_depth() == depth + 1; });
    const bool at_once = kept;
    while (page_work_waiting(s))
        if (!timed_frame(frame, waited)) return false;
    if (!settle(frame, waited, 2.0)) return false;
    report_op("save while a prop is read", {}, waited);
    kept = kept && !at_once;
    if (kept) s.controller.undo();
    const bool gone = count() == before;
    std::printf("MOVES check a prop being read: undo %s, save %s, undo after it %s\n", undone ? "ok" : "FAIL", kept ? "ok" : "FAIL", gone ? "ok" : "FAIL");
    return undone && kept && gone && settle(frame, window, 3.0);
}

void press_ctrl(std::initializer_list<ImGuiKey> letters, bool down) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, down);
    for (const ImGuiKey letter : letters) io.AddKeyEvent(letter, down);
}

}  // namespace

// What a user can do in the frames right after a drop, on a prop whose level is held: nothing lost, nothing double.
// Saves the open map as `file`.
bool check_right_after_a_drop(Shell& s, const std::function<bool()>& frame, std::size_t entry, ImVec2 pixel, const std::filesystem::path& file) {
    ui::EditorController& c = s.controller;
    const auto count = [&] { return c.document().actors.size(); };
    const auto depth = [&] { return s.session().commands().undo_depth(); };
    const auto frames = [&](int n) { while (n-- > 0) (void)frame(); };
    const auto drop = [&](f32 beside = 0) { place_prop_tile(s, entry, {pixel.x + beside, pixel.y}); };
    const auto keys = [&](std::initializer_list<ImGuiKey> letters) {
        press_ctrl(letters, true);
        frames(1);
        press_ctrl(letters, false);
        frames(4);
    };
    const auto actors_in = [](const std::filesystem::path& saved) {
        const auto read = persist::load(saved);
        return read.has_value() ? read.value().doc.actors.size() : std::size_t{0};
    };
    bool       all = true;
    const auto check = [&](const char* what, bool ok) {
        std::printf("MOVES check right after a drop, %s: %s; objects %zu, undo steps %zu\n", what, ok ? "ok" : "FAIL", count(), depth());
        std::fflush(stdout);
        all &= ok;
    };

    frames(4);
    check("the map saved first", c.save_project(file).ok() && !has_unsaved_edits(s));
    const std::size_t objects = count(), steps = depth();
    const auto        one_more = [&] { return count() == objects + 1 && depth() == steps + 1 && !page_work_waiting(s); };
    const auto        as_before = [&] { return count() == objects && depth() == steps && !page_work_waiting(s); };

    drop();
    check("closing asks at once", has_unsaved_edits(s));
    save(s);
    frames(4);
    check("Save", one_more() && !has_unsaved_edits(s) && actors_in(file) == objects + 1);
    const auto first = c.document().actors.back().nodeid;
    const Vec3 first_at = c.document().actors.back().transform.pos;
    keys({ImGuiKey_Z});
    check("Undo in a later frame", as_before());
    keys({ImGuiKey_Y});
    check("Redo", one_more() && c.document().actors.back().nodeid == first);
    keys({ImGuiKey_Z});

    drop();
    keys({ImGuiKey_Z});
    check("Undo in the same frame", as_before());

    drop();
    frames(1);
    check("placed after one frame", one_more());
    (void)autosave_now(s);
    check("autosave", actors_in(persist::autosave_path_for(file)) == objects + 1);
    keys({ImGuiKey_Z});

    drop();
    drop(60);
    frames(4);
    check("two in one frame", count() == objects + 2 && depth() == steps + 2);
    keys({ImGuiKey_Z});
    keys({ImGuiKey_Z});
    drop();
    drop(60);
    frames(1);
    keys({ImGuiKey_Z});
    const Vec3 left_at = c.document().actors.back().transform.pos;
    check("two in one frame, Undo takes the second", one_more() && left_at.x == first_at.x && left_at.y == first_at.y && left_at.z == first_at.z);

    const bool copied = c.copy_selection().ok();
    keys({ImGuiKey_Z, ImGuiKey_V});
    check("Undo and Paste in one frame", copied && one_more() && c.redo_label().empty());   // the other way round Paste would wait in Redo
    keys({ImGuiKey_Z});
    check("all taken back", as_before());
    return all;
}

namespace {

// The assistant's create from a level nobody has read: refused at once while a worker reads it, placed when asked again, one undo step.
bool check_create_from_unread_level(Shell& s, const std::function<bool()>& frame) {
    ui::EditorController&           c = s.controller;
    const std::vector<PropListing>& props = prop_listings(s);
    const std::size_t               before = c.document().actors.size(), depth = s.session().commands().undo_depth();
    const auto pending = [](const Status& status) {
        return std::ranges::any_of(status.diagnostics(), [](const Diagnostic& d) { return d.code == "CB.STOCK.INDEXING"; });
    };
    // From the end of the list, away from the levels the checks before this one read.
    for (auto prop = props.rbegin(); prop != props.rend(); ++prop) {
        if (content_entries()[prop->entry].level == s.session().settings().level_name) continue;
        const auto  entry = static_cast<ui::PaletteEntryId>(prop->entry);
        FrameWindow waited;
        const auto  start = Clock::now();
        Status      placed = c.add_from_palette(entry, Trs{});
        waited.commit = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        const bool waits = pending(placed) && c.document().actors.size() == before;
        while (pending(placed) && Clock::now() - start < std::chrono::seconds(30)) {
            if (!timed_frame(frame, waited)) return false;
            placed = c.add_from_palette(entry, Trs{});
        }
        const bool whole = placed.ok() && c.document().actors.size() > before && s.session().commands().undo_depth() == depth + 1;
        if (whole) c.undo();
        const bool gone = c.document().actors.size() == before;
        report_op("create while a level is read", {}, waited);
        std::printf("MOVES check a create from an unread level: waits %s, placed %s, undo after it %s\n", waits ? "ok" : "FAIL", whole ? "ok" : "FAIL",
                    gone ? "ok" : "FAIL");
        return settle(frame, waited, 3.0);
    }
    return true;
}

// The needs behind Scene's marks, a few milliseconds a frame and in one go: the same rows.
void check_marks_in_pieces(Shell& s) {
    const ui::ProducerContext                 context = ui::producer_context(s.controller);
    const std::vector<ui::PreflightFinding>   none;
    const ui::PreflightSources                sources;
    const ui::ActorFindingIndex               by_actor(none);
    const model::Document&                    doc = s.controller.document();
    std::vector<ui::PreflightFinding>         whole, pieces;
    const auto                                begun = Clock::now();
    ui::detail::run_finding_producers(doc, ui::PreflightIntent::Export, sources, context, none, whole);
    const double                              at_once = std::chrono::duration<double, std::milli>(Clock::now() - begun).count();
    ui::detail::ProducerPlace place;
    std::size_t               steps = 0;
    double                    worst = 0;
    for (bool done = false; !done; ++steps) {
        const auto start = Clock::now();
        done = ui::detail::step_finding_producers({doc, ui::PreflightIntent::Export, sources, context, none, by_actor}, place, pieces);
        worst = std::max(worst, std::chrono::duration<double, std::milli>(Clock::now() - start).count());
    }
    const bool same = std::ranges::equal(whole, pieces, [](const ui::PreflightFinding& a, const ui::PreflightFinding& b) {
        return a.severity == b.severity && a.code == b.code && a.message == b.message && a.details == b.details && a.actors == b.actors;
    });
    std::printf("MOVES check the marks in pieces: %s, %zu rows; at once %.1f ms, in %zu pieces of at most %.1f ms\n", same ? "same" : "FAIL",
                whole.size(), at_once, steps, worst);
}

// Copy, move, undo and redo without a frame between them, then a save (ECHO_STUTTER_FILE): the file holds the last state.
void check_saved_after_fast_edits(Shell& s, ActorId id) {
    char file[MAX_PATH]{};
    if (GetEnvironmentVariableA("ECHO_STUTTER_FILE", file, sizeof file) == 0) return;
    ui::EditorController& c = s.controller;
    c.select({&id, 1}, ui::SelectMode::Replace);
    bool edited = c.duplicate_selected().ok() && !c.selection().actors().empty();
    const ActorId        copy = edited ? c.selection().actors().front() : id;
    ui::TransformGesture gesture;
    edited = edited && gesture.begin(c, c.selection().actors(), copy);
    if (edited) {
        ui::Transform to = gesture.pivot_start();
        to.pos.y += 3.f;
        gesture.update(c, to);
        edited = gesture.commit(c).ok() && c.undo() && c.redo();
    }
    const model::Actor* const now = model::find_actor(c.document(), copy);
    const bool                saved = edited && now != nullptr && c.save_project(file).ok();
    const auto                read = persist::load(file);
    bool                      same = saved && read.has_value() && read.value().doc.actors.size() == c.document().actors.size();
    if (same) {
        const auto held = std::ranges::find(read.value().doc.actors, now->nodeid, &model::Actor::nodeid);
        same = held != read.value().doc.actors.end() && held->transform.pos.x == now->transform.pos.x
               && held->transform.pos.y == now->transform.pos.y && held->transform.pos.z == now->transform.pos.z;
    }
    std::printf("MOVES check a save after fast edits: edits %s, saved %s, file %s\n", edited ? "ok" : "FAIL", saved ? "ok" : "FAIL", same ? "ok" : "FAIL");
}

// What a user does with a few objects. ECHO_STUTTER_PLACE: part of the name of a Library prop to place and drag.
int run_owner_moves(Shell& s, const std::function<bool()>& frame) {
    ui::EditorController& c = s.controller;
    FrameWindow           opened;
    const auto            deadline = Clock::now() + std::chrono::seconds(90);
    while (prop_lists_taken() == 0 && Clock::now() < deadline) {
        if (!timed_frame(frame, opened)) return 2;
    }
    if (!settle(frame, opened, 8.0)) return 2;
    report_op("opened", {}, opened);

    const std::vector<ActorId> roots = drawn_roots(s, c.document().actors.size());
    std::vector<ActorId>       few;
    for (const ActorId id : roots) {
        const std::optional<Aabb> box = ui::actor_bounds(s.renderer->live_scene(), id);
        if (!box) continue;
        const f32 extent = std::max({box->hi.x - box->lo.x, box->hi.y - box->lo.y, box->hi.z - box->lo.z});
        if (extent >= 1.f && extent <= 12.f) few.push_back(id);
        if (few.size() == 5) break;
    }
    std::unordered_map<u32, std::size_t> children;
    for (const model::Actor& a : c.document().actors)
        if (a.parent) ++children[static_cast<u32>(*a.parent)];
    std::vector<ActorId> parent;
    std::size_t          most = 0;
    for (const ActorId id : roots) {
        const auto found = children.find(static_cast<u32>(id));
        if (found == children.end() || found->second <= most) continue;
        most = found->second;
        parent = {id};
    }
    std::printf("MOVES map actors=%zu roots=%zu parent_children=%zu\n", c.document().actors.size(), roots.size(), most);

    const std::vector<ActorId> single(few.begin(), few.begin() + (few.empty() ? 0 : 1));
    for (const char* op : {"one object, first", "one object, second", "one object, third"})
        if (!timed_drag(s, frame, op, single)) return 2;
    if (!timed_drag(s, frame, "five objects", few) || !timed_drag(s, frame, "parent", parent)) return 2;

    char wanted[96]{};
    GetEnvironmentVariableA("ECHO_STUTTER_PLACE", wanted, sizeof wanted);
    const std::vector<PropListing>& props = prop_listings(s);
    auto prop = std::ranges::find_if(props, [&](const PropListing& p) {
        return wanted[0] != 0 && (p.name.find(wanted) != std::string::npos || p.engine.find(wanted) != std::string::npos);
    });
    if (prop == props.end()) prop = props.begin();
    if (prop == props.end()) {
        std::printf("MOVES place: the Library lists no props\n");
    } else {
        std::printf("MOVES place: '%s' (%s)\n", prop->name.c_str(), prop->engine.c_str());
        const ImVec2 middle(static_cast<f32>(s.viewport.texture_width) * 0.5f, static_cast<f32>(s.viewport.texture_height) * 0.5f);
        if (!timed_edit(frame, "place a prop", [&] { return place_prop_tile(s, prop->entry, middle); })) return 2;
        const std::vector<ActorId> placed(c.selection().actors().begin(), c.selection().actors().end());
        for (const char* op : {"placed prop, first", "placed prop, second"})
            if (!timed_drag(s, frame, op, placed)) return 2;
        char file[MAX_PATH]{};
        if (GetEnvironmentVariableA("ECHO_STUTTER_FILE", file, sizeof file) != 0 && !check_right_after_a_drop(s, frame, prop->entry, middle, file)) return 2;
        if (!check_prop_being_read(s, frame, content_entries()[prop->entry].level, middle)) return 2;
        if (!check_create_from_unread_level(s, frame)) return 2;
    }
    c.select(single, ui::SelectMode::Replace);
    const bool ok = timed_edit(frame, "duplicate one", [&] { return c.duplicate_selected().ok(); })
                    && timed_edit(frame, "delete one", [&] { return c.delete_selected().ok(); })
                    && timed_edit(frame, "undo the delete", [&] { return c.undo(); })
                    && timed_edit(frame, "undo the copy", [&] { return c.undo(); }) && timed_edit(frame, "undo a move", [&] { return c.undo(); })
                    && timed_edit(frame, "redo a move", [&] { return c.redo(); });
    check_marks_in_pieces(s);
    if (!single.empty()) check_saved_after_fast_edits(s, single.front());
    std::printf("MOVES done\n");
    std::fflush(stdout);
    return ok ? 0 : 2;
}

}  // namespace

// A freeze seen in use: duplicate about 600 props, then move the copies again and again through the whole UI frame.
int run_stutter_bench(Shell& s, const std::function<bool()>& frame, const std::function<void()>& wait_gpu) {
    if (!s.session().is_open() || !s.renderer) {
        std::printf("STUTTER FAIL: no level open (pass --level and --corpus)\n");
        return 2;
    }
    set_recovery_folder(std::filesystem::temp_directory_path() / "stutter_recovery");
    stage_timing_enabled() = true;
    // ECHO_STUTTER_PROJECT: a copied project with its bound bake, the slow case (a bake bound, then a
    // second batch of copies with no bake rows).
    char project[MAX_PATH]{};
    const DWORD project_len = GetEnvironmentVariableA("ECHO_STUTTER_PROJECT", project, sizeof project);
    if (project_len != 0 && project_len < sizeof project) {
        open_project(s, std::filesystem::path(project));
        std::printf("STUTTER project %s open=%d\n", project, s.session().is_open() ? 1 : 0);
    }
    s.reset_layout = true;
    for (std::size_t i = 0; i < kWarmupFrames; ++i) {
        if (!frame()) return 2;
    }
    // The project's bake binds on a worker after the open; copying first would make it a bake of another map.
    if (project_len != 0 && s.bake) {
        const auto bind_deadline = Clock::now() + std::chrono::seconds(90);
        while (!s.bake->bound().lighting && Clock::now() < bind_deadline) {
            if (!frame()) return 2;
        }
        std::printf("STUTTER project bake bound_lighting=%d text=%s\n", s.bake->bound().lighting ? 1 : 0,
                    s.bake->status().text.c_str());
    }
    wait_gpu();
    if (env_int("ECHO_STUTTER_OWNER", 0) != 0) return run_owner_moves(s, frame);
    ui::EditorController&      c = s.controller;
    const std::vector<ActorId> sources = drawn_roots(s, kStutterCopies);
    std::printf("STUTTER level actors=%zu sources=%zu private_mb=%.0f\n", c.document().actors.size(), sources.size(),
                private_mb());

    // ECHO_STUTTER_CYCLES: a long session, the same sources duplicated and moved again each cycle.
    const int cycles = std::max(1, env_int("ECHO_STUTTER_CYCLES", 1));
    const int moves_per_cycle = std::max(1, env_int("ECHO_STUTTER_MOVES", kStutterMoves));
    std::vector<ActorId> copies;
    for (int cycle = 1; cycle <= cycles; ++cycle) {
        FrameWindow  dup;
        PathCounters before = PathCounters::of(s.renderer->stats());
        const auto   dup_start = Clock::now();
        copies.clear();
        std::size_t          refused = 0;
        const auto take_selection = [&] {
            const auto& selected = c.selection().actors();
            copies.insert(copies.end(), selected.begin(), selected.end());
        };
        if (c.duplicate(sources).ok()) {
            take_selection();
        } else {
            for (std::size_t at = 0; at < sources.size(); at += 50) {
                const std::span<const ActorId> chunk(sources.data() + at, std::min<std::size_t>(50, sources.size() - at));
                if (c.duplicate(chunk).ok()) take_selection();
                else ++refused;
            }
        }
        dup.commit = std::chrono::duration<double, std::milli>(Clock::now() - dup_start).count();
        if (!settle(frame, dup, 2.0)) return 2;
        report("duplicate", cycle, dup, PathCounters::of(s.renderer->stats()).since(before));
        std::printf("STUTTER copies=%zu refused_chunks=%zu\n", copies.size(), refused);
        timed_autosave(s, cycle * 1000);
        if (copies.empty()) {
            std::printf("STUTTER FAIL: nothing was duplicated\n");
            return 2;
        }

        c.select(copies, ui::SelectMode::Replace);
        for (int move = 1; move <= moves_per_cycle; ++move) {
            FrameWindow w;
            before = PathCounters::of(s.renderer->stats());
            ui::TransformGesture gesture;
            if (!gesture.begin(c, c.selection().actors(), copies.front())) {
                std::printf("STUTTER FAIL: move %d did not begin\n", move);
                return 2;
            }
            ui::Transform to = gesture.pivot_start();
            for (int step = 0; step < 5; ++step) {
                to.pos.x += 0.5f;
                gesture.update(c, to);
                if (!timed_frame(frame, w)) return 2;
            }
            const auto commit_start = Clock::now();
            const bool committed = gesture.commit(c).ok();
            w.commit = std::chrono::duration<double, std::milli>(Clock::now() - commit_start).count();
            if (!committed || !settle(frame, w, 1.5)) return 2;
            report("move", move, w, PathCounters::of(s.renderer->stats()).since(before));
            if (move % 10 == 0) timed_autosave(s, cycle * 1000 + move);
            if (private_mb() > kStutterMemoryCapMb) {
                std::printf("STUTTER FAIL: private bytes passed %.0f MB\n", kStutterMemoryCapMb);
                return 1;
            }
        }
        std::printf("STUTTER cycle %d actors=%zu private_mb=%.0f history=%zu\n", cycle, c.document().actors.size(),
                    private_mb(), s.session().history_size());
        std::fflush(stdout);
    }
    std::printf("STUTTER done\n");
    std::fflush(stdout);
    return 0;
}

}  // namespace echo::shell
