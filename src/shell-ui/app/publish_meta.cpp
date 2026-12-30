#include "publish_meta.hpp"

#include <ui/capture_cli.hpp>
#include <ui/publish_info.hpp>

#include "shell.hpp"

namespace echo::shell {
namespace fs = std::filesystem;

namespace {

constexpr u32 kThumbnailWidth = 640;
constexpr u32 kThumbnailHeight = 360;

Diagnostic publish_refusal(std::string code, std::string message) {
    return {Severity::Blocking, "UI.PUBLISH." + std::move(code), std::move(message), {}, {}};
}

}  // namespace

fs::path project_thumbnail_path(const fs::path& project) { return ui::thumbnail_path(project); }

namespace {

Status capture_view(Shell& s, render::CapturedFrame& into) {
    if (!s.renderer) return Status({publish_refusal("NO_VIEW", "There is no viewport to take the picture from.")});
    render::CaptureOptions shot;
    shot.selection_outline = false;
    s.renderer->set_game_view(true);
    s.renderer->set_view_layers(0);
    Result<render::CapturedFrame> frame = s.renderer->capture(rendered_viewport_camera(), kThumbnailWidth, kThumbnailHeight, shot);
    s.renderer->set_game_view(in_game_view(s));
    s.renderer->set_view_layers(viewport_layers(s));
    if (!frame.ok()) return Status(std::vector<Diagnostic>(frame.diagnostics().begin(), frame.diagnostics().end()));
    into = std::move(frame.value());
    for (std::size_t i = 3; i < into.rgba.size(); i += 4) into.rgba[i] = 0xFF;
    return {};
}

}  // namespace

Status capture_view_picture(Shell& s, const fs::path& png) {
    render::CapturedFrame frame;
    if (Status captured = capture_view(s, frame); !captured.ok()) return captured;
    return ui::write_png_file(png, frame);
}

Status capture_view_thumbnail(Shell& s) {
    const fs::path project = s.session().project_path();
    if (project.empty()) return Status({publish_refusal("NO_PROJECT", "Save the map first: its picture is kept beside it.")});
    render::CapturedFrame frame;
    if (Status captured = capture_view(s, frame); !captured.ok()) return captured;
    if (Status owned = ui::own_publish_info(project); !owned.ok()) return owned;
    Status written = ui::write_png_file(ui::own_thumbnail_path(project), frame);
    ui::note_publish_changed();
    return written;
}

void install_publish_hooks(Shell& s) {
    if (ui::publish_view_capture()) return;
    ui::publish_view_capture() = [&s] { return capture_view_thumbnail(s); };
}

}  // namespace echo::shell
