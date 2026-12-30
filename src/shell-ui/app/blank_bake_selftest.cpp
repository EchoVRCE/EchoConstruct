#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include <echo/foundation/primitives.hpp>
#include <echo/bakes/bake.hpp>
#include <ui/bake_job.hpp>
#include <ui/map_templates.hpp>

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>
#include <imgui.h>
#include <imgui_internal.h>
#include <echo/bakes/probe_set.hpp>
#include "dock_layout.hpp"
#include <echo/document-model/physics_tunables.hpp>
#include <echo/importers/palette_index.hpp>
#include <echo/importers/mesh/interchange.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/lightmap_scene.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/collision_model.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/assembler/bake_stage.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>
#include <unordered_map>
#include <ui/transform_gesture.hpp>
#include "panels.hpp"
#include "viewport_tools.hpp"
#include "bake_ui.hpp"
#include "commands.hpp"
#include "play_panel.hpp"
#include "shell.hpp"

namespace echo::shell {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
namespace {

// This build's own baker and bind, counted.
class CountingPipeline final : public ui::BakePipeline {
public:
    explicit CountingPipeline(const ui::EditorSession& viewport_session) : ui::BakePipeline(&viewport_session) {}

    std::atomic<int> lighting_bakes{0};
    int              binds{0};   // UI thread only

    Result<bakes::LightingArtifacts> bake_lighting(const bakes::BakeInputs& inputs, render::BakeProgress& progress,
                                                   const std::atomic<bool>& cancel) override {
        ++lighting_bakes;
        return ui::BakePipeline::bake_lighting(inputs, progress, cancel);
    }
    Status bind(render::PreviewRenderer& viewport, const bakes::BakeState& state) override {
        ++binds;
        return ui::BakePipeline::bind(viewport, state);
    }
    std::unique_ptr<ui::PendingBind> begin_bind(render::PreviewRenderer& viewport, const bakes::BakeState& state) override {
        ++binds;
        return ui::BakePipeline::begin_bind(viewport, state);
    }
};

std::string log_since(const Shell& s, std::uint64_t first) {
    std::string out;
    for (std::uint64_t n = std::max(first, s.log.trimmed()); n < s.log.end_number(); ++n) {
        out += "\n      | " + s.log.at_number(n).text;
    }
    return out;
}

}  // namespace

namespace {

// Test meshes live in the repo's tests\blender; a run from the build folder finds them through the
// source tree the exe was built from.
fs::path test_mesh(const char* file) {
    const fs::path here = fs::current_path() / "tests" / "blender" / file;
    if (fs::exists(here)) return here;
    return fs::path(ECHO_SOURCE_DIR) / "tests" / "blender" / file;
}

}  // namespace

int run_blank_bake_selftest(Shell& s, const BlankBakeOptions& options, const std::function<bool()>& frame) {
    int failures = 0;
    const auto check = [&](bool ok, const std::string& what) {
        std::cout << (ok ? "  ok   " : "  FAIL ") << what << std::endl;
        if (!ok) ++failures;
        return ok;
    };
    const auto pump_until = [&](const std::function<bool()>& done, double seconds) {
        const auto deadline = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
        while (!done()) {
            if (Clock::now() > deadline || !frame()) return false;
        }
        return true;
    };
    const auto pump_for = [&](double seconds) { pump_until([] { return false; }, seconds); };

    std::error_code ec;
    const fs::path scratch = fs::temp_directory_path() / ("echo_blank_bake_selftest_" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);

    ProjectPrompts& prompts = project_prompts();
    const ProjectPrompts native = prompts;
    const fs::path exported = scratch / "s30_blank.kfclvl";
    prompts.choose_export_file = [&](const std::string&) { return exported; };
    prompts.ask_unsaved = [](const std::string&) { return UnsavedChoice::DontSave; };
    prompts.ask_recover = [](const std::string&) { return false; };
    prompts.ask_discard = [](const std::string&) { return true; };

    const int result = [&] {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::optional<ui::MapTemplate> blank;
        for (auto& read : ui::read_templates(fs::path(exe).parent_path() / "templates")) {
            if (read.has_value() && read.value().key == options.template_key) blank = read.value();
        }
        if (!check(blank.has_value(), "the " + options.template_key + " template is beside the exe")) return 1;
        const Status made = ui::create_from_template(s.controller, s.settings.corpus, *blank, "s30_blank", blank->parent);
        if (!check(made.ok(), "File > New map from the " + options.template_key + " template")) return 1;
        frame();
        frame_level(s);

        auto pipeline = std::make_shared<CountingPipeline>(s.session());
        use_bake_controller(s, std::make_unique<ui::BakeController>(s.session(), *s.renderer,
                                                                    std::make_shared<ui::BakeCache>(scratch / "cache"),
                                                                    pipeline, bakes::kShippedBakeParts));
        const auto settled = [&] {
            const ui::BakeStatus& st = s.bake->status();
            return st.checked && !s.bake->prewarming() && st.badge != ui::LightingBadge::Baking;
        };
        if (!check(pump_until(settled, 120.0), "the blank map's lighting is checked")) return 1;

        // An empty blank map has nothing to bake; an imported mesh makes its lighting stale.
        const fs::path mesh = test_mesh("triaxial.glb");
        if (!check(fs::exists(mesh, ec), "the test mesh is at " + echo::path_utf8(mesh))) return 1;
        // The new map may read stale before the mesh lands (its template's own edits), so wait for the mesh.
        const auto static_instances = [&] { return bakes::fingerprints_of(s.session().document()).instances.size(); };
        const std::size_t instances_before = static_instances();
        open_import_dialog(s, mesh, true);
        if (!check(pump_until([&] { return settled() && s.bake->status().stale.lighting_stale && static_instances() > instances_before; },
                              120.0),
                   "File > Import places a mesh and the lighting reads stale")) {
            return 1;
        }

        // Bake (Final): before S3-0 the bind after it aborted the editor.
        if (!check(command_enabled(s, Command::BakeLighting), "File > Bake Lighting (Final) is offered")) return 1;
        // MOVABLE-DEFAULT: an import on a blank stays static because this bake, which Play runs by itself, is cheap.
        const auto timed_bake = [&](int bakes_after, const std::string& what) {
            const auto started = Clock::now();
            run_command(s, Command::BakeLighting);
            if (!check(s.bake->status().badge == ui::LightingBadge::Baking, "the bake starts: " + s.bake->status().text)) return false;
            auto next_report = Clock::now();
            const auto bake_done = [&] {
                if (Clock::now() >= next_report) {
                    next_report += std::chrono::seconds(15);
                    const ui::BakeStatus& st = s.bake->status();
                    std::cout << "    baking: " << st.text << " " << (st.progress ? *st.progress : -1.f) << std::endl;
                }
                return pipeline->lighting_bakes >= bakes_after && settled();
            };
            if (!check(pump_until(bake_done, 900.0), "the Final bake " + what + " finishes")) return false;
            const double seconds = std::chrono::duration<double>(Clock::now() - started).count();
            char line[160];
            std::snprintf(line, sizeof line, "the Final bake %s takes %.1f s, within the %.0f s a Play may spend on it",
                          what.c_str(), seconds, options.bake_budget_seconds);
            check(seconds <= options.bake_budget_seconds, line);
            return true;
        };
        if (!timed_bake(1, "after the first import")) return 1;
        const ui::BakeStatus& baked = s.bake->status();
        std::cout << "  badge " << static_cast<int>(baked.badge) << ": " << baked.text << std::endl;
        check(baked.badge != ui::LightingBadge::Failed, "a successful bake does not read Failed");
        check(!baked.stale.lighting_stale, "the lighting reads current, not stale");
        check(s.renderer->lightmaps().active(), "the viewport shows the bake (BK13a)");
        const bakes::BakeState bound = s.bake->bound();
        check(bound.lighting && bound.lighting->quality == bakes::BakeQuality::Final, "the Final bake is bound for Export and Play");
        // The parts as shipped: a blank map bakes its volumes too (D1).
        const std::vector<BadgeRow> blank_rows = badge_rows(baked, s.bake->parts(), bound);
        if (!check(s.bake->parts().volumes && std::any_of(blank_rows.begin(), blank_rows.end(), [](const BadgeRow& row) {
                       return row.text.rfind("Approximate lighting for moving objects", 0) == 0;
                   }),
                   "the blank map bakes its volumes and says moving objects get approximate lighting")) {
            std::cout << "    volume part " << (s.bake->parts().volumes ? "on" : "off") << ", " << blank_rows.size() << " badge rows" << std::endl;
            for (const BadgeRow& row : blank_rows) std::cout << "    row [" << row.code << "] " << row.text << std::endl;
        }
        for (int i = 0; i < 3; ++i) {
            s.bake->on_document_changed();
            pump_for(0.5);
        }
        check(pipeline->binds == 1, "the bind was attempted once, not on every refresh (binds=" + std::to_string(pipeline->binds) + ")");

        if (options.bake_only) return 0;

        // Export: ships the bound bake rather than baking again or falling back to the original lighting.
        const int bakes_before_export = pipeline->lighting_bakes;
        const int binds_before_export = pipeline->binds;
        std::uint64_t log_mark = s.log.end_number();
        check(command_enabled(s, Command::Export), "File > Export is offered");
        run_command(s, Command::Export);
        pump_for(0.2);
        pump_until([] { return !play_job_busy(); }, 900.0);
        pump_for(0.2);
        std::cout << "  export log:" << log_since(s, log_mark) << std::endl;
        check(fs::exists(exported, ec) && fs::file_size(exported, ec) > 0, "Export wrote " + echo::path_utf8(exported.filename()));
        check(pipeline->lighting_bakes == bakes_before_export, "Export shipped the Final bake without baking again");

        // Play on a folder that is not a game install: refused before anything is staged or launched.
        play_settings().game = scratch / "not_an_echo_install";
        play_settings().maps = scratch / "maps";
        fs::create_directories(play_settings().game, ec);
        fs::create_directories(play_settings().maps, ec);
        refresh_install_checks();
        log_mark = s.log.end_number();
        check(command_enabled(s, Command::Play), "Play is offered");
        run_command(s, Command::Play);
        pump_for(0.2);
        pump_until([] { return !play_job_busy(); }, 900.0);
        const std::string play_log = log_since(s, log_mark);
        std::cout << "  play log:" << play_log << std::endl;
        check(play_log.find("See the Play panel") != std::string::npos || play_log.find("Echo VR was not found") != std::string::npos,
              "Play refuses the non-install and says why");
        check(play_log.find("Starting Echo VR") == std::string::npos, "Play never starts the game from a self-test");
        check(pipeline->binds == binds_before_export, "neither Export nor Play binds again");
        return 0;
    }();

    s.controller.close();
    prompts = native;
    fs::remove_all(scratch, ec);
    std::cout << (result == 0 && failures == 0 ? "blank bake selftest passed" : "blank bake selftest FAILED") << std::endl;
    return result == 0 && failures == 0 ? 0 : 1;
}

void queue_content_place(std::string level, u64 id);   // content_panel.cpp

namespace {

}  // namespace

}  // namespace echo::shell
