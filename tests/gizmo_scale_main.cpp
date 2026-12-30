// gizmo_scale_tests: ImGuizmo's scale handles driven headless with synthetic mouse input, set up the way
// app/gizmo.cpp sets them up. A handle must keep up with the mouse from every side, straight along an
// axis too. Any argument lists the factor of every drag.

#include <cmath>
#include <cstdio>
#include <optional>

#include <imgui.h>
#include <ImGuizmo.h>

#include <echo/renderer/camera.hpp>
#include <ui/transform_gesture.hpp>

using namespace echo;

namespace {

constexpr float kWidth = 1280.f;
constexpr float kHeight = 720.f;
constexpr float kAspect = kWidth / kHeight;

int g_failed = 0;

void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failed;
}

struct Pixel {
    float x{};
    float y{};
};

float distance(Pixel a, Pixel b) { return std::hypot(a.x - b.x, a.y - b.y); }
float length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
Vec3  column(const ui::GizmoMatrix& m, int i) { return {m[i * 4], m[i * 4 + 1], m[i * 4 + 2]}; }
bool  near_to(float value, float want, float slack) { return std::abs(value - want) < slack; }   // false for NaN

struct Pose {
    const char*     name;
    ImGuizmo::MODE  mode;
    ui::GizmoMatrix model;
};

// Turned 30 degrees about Y, then 20 about X, and stretched by 2, 1 and 0.5.
constexpr ui::GizmoMatrix kTurned{1.7321f, 0.f, -1.f, 0.f, 0.171f, 0.9397f, 0.2962f, 0.f, 0.235f, -0.171f, 0.4069f, 0.f, 1.5f, 0.5f, -0.8f, 1.f};
constexpr ui::GizmoMatrix kPlain{1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
constexpr Pose            kPoses[] = {
    {"plain, world", ImGuizmo::WORLD, kPlain}, {"turned, world", ImGuizmo::WORLD, kTurned}, {"turned, local", ImGuizmo::LOCAL, kTurned}};

struct ScaleView {
    render::FlyCamera cam;
    Pose              pose;
    bool              list{};
    const float*      snap{};
    ui::GizmoMatrix   model{pose.model};

    // One frame; returns whether the mouse is over the `hover` handle.
    bool frame(Pixel mouse, bool down, ImGuizmo::OPERATION hover = ImGuizmo::SCALE) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(mouse.x, mouse.y);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0.f, 0.f});
        ImGui::SetNextWindowSize({kWidth, kHeight});
        ImGui::Begin("viewport", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings
                         | ImGuiWindowFlags_NoBackground);
        ImDrawList* draw = ImGui::GetWindowDrawList();
        ImGuizmo::BeginFrame();
        ImGuizmo::SetOrthographic(cam.projection == render::Projection::Ortho);
        ImGuizmo::SetDrawlist(draw);
        ImGuizmo::SetRect(0.f, 0.f, kWidth, kHeight);
        const ui::GizmoMatrix view = ui::gizmo_matrix(cam.view()), proj = ui::gizmo_matrix(cam.proj(kAspect));
        ImGuizmo::Manipulate(view.data(), proj.data(), ImGuizmo::SCALE, pose.mode, model.data(), nullptr, snap);
        const bool over = ImGuizmo::IsOver(hover);
        ImGui::End();
        ImGui::Render();
        return over;
    }

    float factor(int axis) const { return length(column(model, axis)) / length(column(pose.model, axis)); }

    // The pixel of the point `along` metres from the object's middle on its axis.
    Pixel on_axis(int axis, float along) const {
        const Vec3 dir = column(pose.model, axis);
        const Vec3 p = render::vec3_add(column(pose.model, 3), render::vec3_scale(dir, along / length(dir)));
        const Vec4 clip = render::mat4_transform(cam.view_proj(kAspect), Vec4{p.x, p.y, p.z, 1.f});
        return {(clip.x / clip.w * 0.5f + 0.5f) * kWidth, (0.5f - clip.y / clip.w * 0.5f) * kHeight};
    }

    void press(Pixel at) {
        model = pose.model;
        frame(at, false);
        frame(at, true);
    }

    // How far along the axis the middle of its handle is, clear of the uniform handle's square.
    std::optional<float> handle(int axis) {
        const auto hover = static_cast<ImGuizmo::OPERATION>(ImGuizmo::SCALE_X << axis);
        model = pose.model;
        for (const float side : {1.f, -1.f}) {
            float first = 0.f, last = 0.f;
            for (int step = 1; step < 150; ++step) {
                const float along = side * 0.02f * static_cast<float>(step);
                const Pixel at = on_axis(axis, along);
                if (distance(at, on_axis(axis, 0.f)) < 16.f) continue;
                bool over = frame(at, false, hover);
                // where two handles lie on each other the first axis gets the click
                for (int before = 0; before < axis; ++before) over = over && !ImGuizmo::IsOver(static_cast<ImGuizmo::OPERATION>(ImGuizmo::SCALE_X << before));
                if (over) {
                    if (first == 0.f) first = along;
                    last = along;
                } else if (first != 0.f) {
                    break;
                }
            }
            if (first != 0.f) return (first + last) * 0.5f;
        }
        return std::nullopt;
    }

    // Drags the handle to `target` times its distance, then `aside` pixels off the axis. False when a
    // frame on the way strayed from the mouse, or another axis changed.
    bool stretch(int axis, float grab, float target, float aside) {
        const Pixel from = on_axis(axis, grab), centre = on_axis(axis, 0.f);
        const float reach = distance(from, centre);
        const float slack = 0.01f + 3.f / reach;   // ImGui rounds the mouse down to whole pixels, at the grab too
        press(from);
        bool  kept_up = true;
        Pixel at = from;
        for (int i = 0; i <= 10; ++i) {
            const float want = 1.f + (target - 1.f) * static_cast<float>(i) / 10.f;
            at = on_axis(axis, grab * want);
            frame(at, true);
            kept_up = kept_up && near_to(factor(axis), want, slack);
        }
        at.x -= (from.y - centre.y) / reach * aside;
        at.y += (from.x - centre.x) / reach * aside;
        frame(at, true);
        frame(at, false);
        for (int other = 0; other < 3; ++other) kept_up = kept_up && (other == axis || near_to(factor(other), 1.f, 0.001f));
        if (list) std::printf(" %.4f", factor(axis));
        return kept_up && near_to(factor(axis), target, 0.2f);
    }

    bool axis_keeps_up(int axis, float grab) {
        const bool out = stretch(axis, grab, 1.5f, 0.f), in = stretch(axis, grab, 0.5f, 0.f), off = stretch(axis, grab, 1.5f, 10.f);
        return out && in && off;
    }

    // An axis that points at the viewer shows no handle; a drag from beside the middle must not take it.
    bool axis_left_alone(int axis) {
        bool        same = true;
        const Pixel centre = on_axis(axis, 0.f);
        for (int turn = 0; turn < 8; ++turn) {
            const float angle = static_cast<float>(turn) * 0.7853982f;
            const float corner = turn % 2 == 0 ? 1.f : 1.4142136f;   // around the uniform handle's square
            const auto  out = [&](float far_off) { return Pixel{centre.x + std::cos(angle) * corner * far_off, centre.y + std::sin(angle) * corner * far_off}; };
            press(out(11.f));
            for (const float far_off : {15.f, 25.f, 40.f}) frame(out(far_off), true);
            frame(out(40.f), false);
            if (list) std::printf(" %.4f", factor(axis));
            same = same && near_to(factor(axis), 1.f, 0.001f);
        }
        return same;
    }

    bool uniform_as_ever() {
        const Pixel centre = on_axis(0, 0.f);
        press(centre);
        for (int i = 1; i <= 3; ++i) frame({centre.x + 10.f * static_cast<float>(i), centre.y}, true);
        frame({centre.x + 30.f, centre.y}, false);
        if (list) std::printf("uniform %.4f %.4f %.4f\n", factor(0), factor(1), factor(2));
        return near_to(factor(0), 1.3f, 0.001f) && near_to(factor(1), 1.3f, 0.001f) && near_to(factor(2), 1.3f, 0.001f);
    }
};

render::FlyCamera looking(Vec3 way, bool flat) {
    render::FlyCamera cam;
    cam.eye = render::vec3_scale(way, -8.f / length(way));
    cam.look_at({0.f, 0.f, 0.f});
    if (flat) cam.projection = render::Projection::Ortho;
    return cam;
}

void check_every_side(bool list) {
    constexpr Vec3 kWays[] = {{1.f, 0.f, 0.f},  {-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f},   {0.f, -1.f, 0.f},  {0.f, 0.f, 1.f},    {0.f, 0.f, -1.f}, {1.f, 0.f, 1.f},
                              {-1.f, 0.f, 1.f}, {1.f, 0.f, -1.f}, {-1.f, 0.f, -1.f}, {1.f, -1.4f, 1.f}, {-1.f, -1.4f, 1.f}, {1.f, 1.4f, -1.f}, {-1.f, 1.4f, -1.f}};
    int handles = 0, strayed = 0, hidden = 0, taken = 0, uniform_off = 0;
    for (const bool flat : {false, true}) {
        for (const Vec3 way : kWays) {
            for (const Pose& pose : kPoses) {
                ScaleView view{looking(way, flat), pose, list};
                for (int axis = 0; axis < 3; ++axis) {
                    const std::optional<float> grab = view.handle(axis);
                    if (list) std::printf("%s (%.1f %.1f %.1f) %s %c%s:", flat ? "flat" : "deep", way.x, way.y, way.z, pose.name, 'X' + axis, grab ? "" : " hidden");
                    const bool ok = grab ? view.axis_keeps_up(axis, *grab) : view.axis_left_alone(axis);
                    ++(grab ? handles : hidden);
                    if (!ok) ++(grab ? strayed : taken);
                    if (list) std::printf("%s\n", ok ? "" : "  <-- wrong");
                }
                if (!view.uniform_as_ever()) ++uniform_off;
            }
        }
    }
    std::printf("      %d handles, %d strayed; %d axes point at the viewer, %d taken\n", handles, strayed, hidden, taken);
    check(handles > 200 && strayed == 0, "every axis handle keeps up with the mouse from every side");
    check(hidden > 0 && taken == 0, "an axis that points at the viewer is not taken by a drag beside the middle");
    check(uniform_off == 0, "the uniform handle grows all three axes by the sideways drag");
}

void check_snap() {
    constexpr float kSnap[3] = {0.25f, 0.25f, 0.25f};
    ScaleView       view{looking({1.f, 0.f, 0.f}, false), kPoses[0], false, kSnap};
    const std::optional<float> grab = view.handle(1);
    if (grab) (void)view.stretch(1, *grab, 1.53f, 0.f);
    check(grab && near_to(view.factor(1), 1.5f, 0.001f), "looking along X, the Y handle still lands on the snap step");
}

}  // namespace

int main(int argc, char**) {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {kWidth, kHeight};
    io.DeltaTime = 1.f / 60.f;
    io.Fonts->Build();

    check_every_side(argc > 1);
    check_snap();

    ImGui::DestroyContext();
    std::printf("gizmo_scale_tests: %s (%d failed)\n", g_failed == 0 ? "PASS" : "FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}
