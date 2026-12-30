// --selftest: the legacy Win32 host's 87-line self test, re-hosted on the EditorController. Every
// edit goes through the call a panel makes; every assertion is on the Document, the journal, the
// undo stack, the exported package or a rendered frame -- never on a file merely appearing.

#include <ui/controller.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <ostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <echo/foundation/primitives.hpp>
#include <echo/assembler/stages.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/renderer/camera.hpp>
#include <echo/renderer/look_constants.hpp>
#include <echo/renderer/material_scene.hpp>
#include <echo/renderer/mesh_scene.hpp>
#include <echo/renderer/preview.hpp>
#include <echo/renderer/scene.hpp>
#include <echo/renderer/shaderset_link.hpp>
#include <ui/map_builder.hpp>
#include <ui/mesh_source.hpp>
#include <ui/transform_gesture.hpp>
#include <ui/play_job.hpp>

namespace echo::ui {

namespace {

class Report {
public:
    explicit Report(std::ostream& out) : out_(out) {}
    void say(bool ok, const std::string& what) {
        if (!ok) ++failures_;
        out_ << (ok ? "ok   " : "FAIL ") << what << "\n";
    }
    std::ostream& note() { return out_ << "     "; }
    int failures() const noexcept { return failures_; }

private:
    std::ostream& out_;
    int           failures_ = 0;
};

std::filesystem::path fresh_dir(const char* leaf) {
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec) / leaf;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

bool same_pos(const Vec3& a, const Vec3& b) { return a.x == b.x && a.y == b.y && a.z == b.z; }

const model::PostProcessBody* look_body(const EditorController& c) {
    const model::Resource* resource = c.look_resource();
    return resource == nullptr ? nullptr : std::get_if<model::PostProcessBody>(&resource->body);
}

std::optional<f32> vignette_of(std::span<const u8> raw) {
    render::LookConstants look;
    std::string           error;
    if (!render::decode_look_constants(raw, look, error)) return std::nullopt;
    return look.vignette_intensity;
}

// The first hierarchy root that is an actor, as the tree shows it.
std::optional<ActorId> first_root_actor(const EditorSession& session) {
    const std::span<const u32> roots = session.hierarchy().roots();
    if (roots.empty() || roots.front() >= session.document().actors.size()) return std::nullopt;
    return session.document().actors[roots.front()].id;
}

std::optional<InspectorRow> row_of(std::span<const InspectorRow> rows, RowKind kind,
                                   std::string_view label = {}) {
    for (const InspectorRow& row : rows) {
        if (row.kind == kind && (label.empty() || row.label == label)) return row;
    }
    return std::nullopt;
}

// Types `value` into the look row `label`, exactly as the Inspector's in-place editor commits it.
bool drive_look_edit(EditorController& c, const std::string& label, const std::string& value) {
    const model::PostProcessBody* body = look_body(c);
    if (body == nullptr) return false;
    const std::optional<InspectorRow> row = row_of(inspect_look(body->raw), RowKind::Look, label);
    if (!row) return false;
    c.commit_inspector_text(*row, value);
    return true;
}

void look_row_census(Report& r, const std::vector<u8>& shipped_look) {
    const std::vector<InspectorRow> rows = inspect_look(shipped_look);
    std::vector<bool>               writable(shipped_look.size(), false);
    std::vector<bool>               shown(shipped_look.size(), false);
    std::vector<std::vector<u32>>   per_row;
    std::size_t                     look_rows = 0;
    std::size_t                     dead_rows = 0;

    for (const InspectorRow& row : rows) {
        if (row.kind != RowKind::Look) continue;
        ++look_rows;
        const char* candidates[2] = {"1234.5678", "-8765.4321"};
        if (row.value_kind == registry::ValueKind::U32) {
            candidates[0] = "305419896";
            candidates[1] = "2271560481";
        } else if (row.value_kind == registry::ValueKind::U64 || row.value_kind == registry::ValueKind::Sym) {
            candidates[0] = "0x0123456789ABCDEF";
            candidates[1] = "0xFEDCBA9876543210";
        } else if (row.value_kind == registry::ValueKind::Vec3) {
            candidates[0] = "1234.5678, 2345.6789, 3456.789";
            candidates[1] = "-8765.4321, -7654.3219, -6543.2198";
        }
        std::vector<u32> row_moved;
        for (const char* text : candidates) {
            std::vector<u8> encoded;
            std::string     why;
            if (!edit_look(shipped_look, row.label, text, encoded, why)) continue;
            if (encoded.size() != shipped_look.size()) continue;
            for (std::size_t i = 0; i < shipped_look.size(); ++i) {
                if (encoded[i] != shipped_look[i]) row_moved.push_back(static_cast<u32>(i));
            }
        }
        std::sort(row_moved.begin(), row_moved.end());
        row_moved.erase(std::unique(row_moved.begin(), row_moved.end()), row_moved.end());
        if (row_moved.empty()) {
            ++dead_rows;
            r.note() << "look row writes NOTHING: " << row.label << "\n";
        }
        for (u32 at : row_moved) writable[at] = true;
        per_row.push_back(std::move(row_moved));
    }

    std::size_t aliased = 0;
    for (std::size_t a = 0; a < per_row.size(); ++a) {
        for (std::size_t b = a + 1; b < per_row.size(); ++b) {
            if (!per_row[a].empty() && per_row[a] == per_row[b]) ++aliased;
        }
    }

    const auto displayed = [](std::span<const u8> raw) {
        std::string all;
        for (const InspectorRow& row : inspect_look(raw)) {
            all += row.value;
            all.push_back('\n');
        }
        return all;
    };
    const std::string baseline = displayed(shipped_look);
    std::vector<u8>   probe = shipped_look;
    for (std::size_t i = 0; i < probe.size(); ++i) {
        probe[i] = static_cast<u8>(probe[i] ^ 0xFFu);
        shown[i] = displayed(probe) != baseline;
        probe[i] = shipped_look[i];
    }

    std::size_t writable_bytes = 0;
    std::size_t shown_bytes = 0;
    std::size_t shown_not_writable = 0;
    for (std::size_t i = 0; i < shipped_look.size(); ++i) {
        if (writable[i]) ++writable_bytes;
        if (shown[i]) ++shown_bytes;
        if (shown[i] && !writable[i]) {
            ++shown_not_writable;
            r.note() << "shown but NOT editable: +" << i << "\n";
        }
    }
    r.note() << "the look inspector offers " << look_rows << " editable rows covering "
             << writable_bytes << " of " << shipped_look.size()
             << " bytes; flipping a byte changes what the grid shows for " << shown_bytes
             << " of them\n";
    r.say(look_rows > 0 && dead_rows == 0,
          "** every look row the grid offers actually writes bytes - a row wired to nothing would "
          "be a field the user types into and loses");
    r.say(aliased == 0,
          "** and no two rows write the same bytes, so no member is reachable under two names while "
          "another is reachable under none");
    r.say(shown_not_writable == 0,
          "** every byte the inspector SHOWS is a byte the inspector can EDIT - \"decoded but not "
          "editable\" is the same loss as \"editable but discarded\"");
}

void exported_look(Report& r, const EditorController& c, const model::PostProcessBody& redone) {
    Result<Package> exported = assemble_document_only(c.document());
    r.say(exported.has_value(), "the edited document assembles");
    if (!exported.has_value()) {
        for (const Diagnostic& d : exported.diagnostics()) std::printf("      %s %s\n", d.code.c_str(), d.message.c_str());
        return;
    }
    const auto bare = static_cast<u64>(rad_hash("CGFSEffectsResource"));
    const auto win10 = static_cast<u64>(rad_hash("CGFSEffectsResourceWin10"));
    const Package::IndexEntry* hit = nullptr;
    std::size_t                at = 0;
    std::size_t                offset = 0;
    for (const Package::IndexEntry& entry : exported.value().index()) {
        const auto type = static_cast<u64>(entry.type);
        if (hit == nullptr && (type == bare || type == win10)) {
            hit = &entry;
            offset = at;
        }
        at += entry.bytes;
    }
    r.note() << "the exported package holds " << exported.value().index().size()
             << " artifacts; a CGFSEffectsResource artifact is "
             << (hit != nullptr ? "PRESENT" : "ABSENT") << "\n";
    r.say(hit != nullptr, "** the exported package holds a CGFSEffectsResource artifact");
    const std::span<const u8> sealed = exported.value().bytes();
    if (hit == nullptr || offset + hit->bytes > sealed.size()) return;
    const std::span<const u8> artifact = sealed.subspan(offset, hit->bytes);
    const std::optional<f32>  from_package = vignette_of(artifact);
    r.note() << "read back OUT OF THE PACKAGE: vignette_intensity "
             << (from_package.has_value() ? *from_package : 0.f) << " (the inspector authored 37.25)\n";
    r.say(from_package.has_value() && *from_package == 37.25f,
          "** THE VALUE THE INSPECTOR AUTHORED IS THE ONE READ BACK OUT OF THE EXPORTED PACKAGE");
    r.say(artifact.size() == redone.raw.size() &&
              std::equal(artifact.begin(), artifact.end(), redone.raw.begin()),
          "** and the artifact is that body byte for byte, not a re-read of the stock file");
}

// The level look: edit one float through the Inspector path, prove only its four bytes moved, that
// it journals, undoes, exports, and survives save -> reopen -> undo -> redo.
void look_section(Report& r, EditorController& c) {
    const model::PostProcessBody* look_before = look_body(c);
    r.say(look_before != nullptr, "** the reopened project carries the level's look");
    if (look_before == nullptr) return;
    const std::vector<u8> shipped_look = look_before->raw;
    r.say(vignette_of(shipped_look).has_value(), "and its bytes decode as CGFullScreenEffectSettings");

    const auto changed = [&] {
        const model::PostProcessBody* now = look_body(c);
        return now != nullptr && now->raw != shipped_look;
    };
    r.say(!changed(),
          "CONTROL the change predicate answers UNCHANGED before the edit - without this arm an "
          "always-CHANGED predicate would score full marks on the next one");

    EditorSession& s = c.session();
    const std::size_t journal_before = s.history_size();
    const std::size_t undo_before = s.commands().undo_depth();

    r.say(drive_look_edit(c, "vignette_intensity", "37.25"),
          "** the level-look row vignette_intensity was found and typed into through Details path");
    r.say(changed(), "** and the typed value reached the Document");

    const model::PostProcessBody* edited = look_body(c);
    const std::optional<f32>      authored = edited ? vignette_of(edited->raw) : std::nullopt;
    r.say(authored.has_value() && *authored == 37.25f,
          "** the value the INSPECTOR authored is the value the Document holds");

    std::size_t moved_bytes = 0;
    if (edited != nullptr && edited->raw.size() == shipped_look.size()) {
        for (std::size_t i = 0; i < shipped_look.size(); ++i) {
            if (shipped_look[i] != edited->raw[i]) ++moved_bytes;
        }
    }
    r.note() << "the edit moved " << moved_bytes << " of " << shipped_look.size() << " bytes\n";
    r.say(edited != nullptr && edited->raw.size() == shipped_look.size() && moved_bytes == 4,
          "** and it moved exactly the four bytes of one float - every other byte of the level's "
          "look is the byte it shipped with");

    const std::vector<persist::JournaledCommand> journal = s.history();
    r.say(s.history_size() == journal_before + 1, "** the edit reached the JOURNAL - exactly one new entry");
    r.say(!journal.empty() && journal.back().kind == "SetResourceBody",
          "** and it is recorded as a SetResourceBody command, so it is an edit with a name rather "
          "than an untracked write");
    r.say(s.commands().undo_depth() == undo_before + 1, "** and it pushed exactly one undo entry");

    const std::vector<u8> authored_bytes = edited == nullptr ? std::vector<u8>{} : edited->raw;
    r.say(drive_look_edit(c, "vignette_intensity", "not a number"),
          "the inspector was then driven with a value that cannot parse");
    const model::PostProcessBody* after_junk = look_body(c);
    r.say(after_junk != nullptr && after_junk->raw == authored_bytes,
          "CONTROL an unparseable look value leaves the field alone");
    r.say(s.history_size() == journal_before + 1, "CONTROL and adds NO journal entry");

    c.undo();
    r.say(!changed(), "** Edit > Undo put the level's look back, byte for byte");
    r.say(s.history_size() == journal_before, "and the journal entry went back with it");

    c.redo();
    const model::PostProcessBody* redone = look_body(c);
    const std::optional<f32>      again = redone ? vignette_of(redone->raw) : std::nullopt;
    r.say(changed() && again.has_value() && *again == 37.25f,
          "** and Edit > Redo brought the authored value back");

    if (redone != nullptr) exported_look(r, c, *redone);
    look_row_census(r, shipped_look);

    const std::filesystem::path dir2 = fresh_dir("echo_editor_selftest_look");
    const std::filesystem::path project2 = dir2 / "look.emk2";
    r.say(c.save_project(project2).ok(), "saved a project carrying BOTH a transform edit and a look edit");
    c.open_project(project2);
    r.note() << "reopened: undo " << s.commands().undo_depth() << ", journal " << s.history_size()
             << " entries in " << s.history_group_count() << " groups\n";
    r.say(s.commands().undo_depth() == s.history_group_count() && s.history_group_count() == 2,
          "** the reopened project's undo stack carries BOTH gestures");

    const model::PostProcessBody* reopened_look = look_body(c);
    const std::optional<f32> survived = reopened_look ? vignette_of(reopened_look->raw) : std::nullopt;
    r.say(survived.has_value() && *survived == 37.25f,
          "** the look the inspector authored survived save -> close -> reopen");

    c.undo();
    const model::PostProcessBody* undone = look_body(c);
    r.say(undone != nullptr && undone->raw == shipped_look,
          "** and Ctrl+Z on the REOPENED project put the level's look back, byte for byte - the "
          "SetResourceBody entry re-hosted and reverted");
    c.redo();
    const model::PostProcessBody* redone2 = look_body(c);
    const std::optional<f32> again2 = redone2 ? vignette_of(redone2->raw) : std::nullopt;
    r.say(again2.has_value() && *again2 == 37.25f, "** and redo brought it back");
    std::error_code ec;
    std::filesystem::remove_all(dir2, ec);
}

Aabb framing_bounds(const render::PreviewRenderer& renderer) {
    Aabb box = renderer.scene().focus;
    const render::MeshScene& mesh = renderer.mesh_scene();
    if (!mesh.has_bounds) return box;
    box.lo = {std::min(box.lo.x, mesh.bounds.lo.x), std::min(box.lo.y, mesh.bounds.lo.y),
              std::min(box.lo.z, mesh.bounds.lo.z)};
    box.hi = {std::max(box.hi.x, mesh.bounds.hi.x), std::max(box.hi.y, mesh.bounds.hi.y),
              std::max(box.hi.z, mesh.bounds.hi.z)};
    return box;
}

// The viewport, headless: the same scene, mesh and material builds the viewport runs, then a frame.
void viewport_section(Report& r, const EditorController& c) {
    Result<render::PreviewPtr> created =
        render::PreviewRenderer::create(render::PreviewOptions{});
    if (!created.ok()) {
        std::string why = "no reason recorded";
        for (const Diagnostic& d : created.diagnostics()) {
            if (d.severity == Severity::Blocking) why = d.message;
        }
        r.note() << "n/a  the preview renderer: no D3D12 device on this machine (" << why << ")\n";
        return;
    }
    render::PreviewRenderer& renderer = *created.value();
    const EditorSession& s = c.session();
    r.say(true, "the preview renderer was created");

    std::vector<Diagnostic> notices;
    const Status placed = renderer.set_scene(render::build_scene(s.document(), 1));
    r.say(placed.ok(), "the open document became a preview scene");

    CorpusMeshProvider     statics(s.corpus(), MeshBucket::Instanced);
    CorpusMeshProvider     dynamics(s.corpus(), MeshBucket::MeshList);
    CorpusMaterialProvider material_files(s.corpus());
    CorpusTextureProvider  texture_files(s.corpus());
    render::MaterialCatalogue catalogue(&material_files);
    const render::MeshSources sources{&statics, &dynamics, &catalogue, false};
    const render::MeshScene   mesh = render::build_mesh_scene(renderer.scene(), sources);
    const Status              meshed = renderer.set_mesh_scene(mesh);
    CorpusShaderSetProvider   shaderset_files(s.corpus(), s.settings().level_name);
    render::ShaderSetLink     link(&shaderset_files);
    link.open();
    const render::MaterialSources material_sources{&catalogue, &texture_files, &link, false, true};
    const Status coloured_status =
        renderer.set_material_scene(render::build_material_scene(mesh, material_sources));
    for (const Status* st : {&meshed, &coloured_status}) {
        for (const Diagnostic& d : st->diagnostics()) {
            if (d.severity != Severity::Blocking) notices.push_back(d);
        }
    }

    const render::SceneData& scene = renderer.scene();
    r.say(scene.actor_instances == s.document().actors.size() &&
              scene.instances.size() >= scene.actor_instances,
          "the scene carries an actor-indexed drawable for every actor in the open level");
    r.say(!scene.classes.empty(), "and a class census the legend can name");

    constexpr u32 kWidth = 1280;
    constexpr u32 kHeight = 720;
    render::FlyCamera camera;
    camera.frame(framing_bounds(renderer), static_cast<f32>(kWidth) / static_cast<f32>(kHeight));
    const Vec3 centre = render::vec3_scale(render::vec3_add(scene.focus.lo, scene.focus.hi), 0.5f);
    r.say(render::vec3_dot(render::vec3_normalize(render::vec3_sub(centre, camera.eye)),
                           camera.forward()) > 0.9f,
          "opening a level pointed the camera at it");

    Result<render::CapturedFrame> frame = renderer.capture(camera, kWidth, kHeight);
    r.say(frame.ok(), "the viewport rendered a frame through the whole graph");
    if (frame.ok()) {
        r.say(frame.value().width == kWidth && frame.value().height == kHeight &&
                  frame.value().rgba.size() == std::size_t{kWidth} * kHeight * 4,
              "the frame has the size the viewport asked for");
        std::size_t lit = 0;
        const std::vector<u8>& rgba = frame.value().rgba;
        for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) {
            if (rgba[i] + rgba[i + 1] + rgba[i + 2] > 24) ++lit;
        }
        r.note() << (100.0 * static_cast<double>(lit) / static_cast<double>(rgba.size() / 4))
                 << " % of the viewport is not background\n";
        r.say(lit > 1000, "the viewport frame is not blank (markers alone satisfy this)");
    }

    const render::MaterialScene& coloured = renderer.material_scene();
    for (const Diagnostic& d : notices) r.note() << "preview notice  " << d.code << ": " << d.message << "\n";
    const std::string level_note = " (" + s.settings().level_name + ", after the project round-trip)";
    r.note() << "preview geometry: " << coloured.batches << " batches, " << coloured.batches_textured
             << " textured, " << coloured.batches_base_named << " base colours through a name; corpus "
             << (s.corpus().empty() ? std::string("NOT SET") : echo::path_utf8(s.corpus())) << "\n";
    r.say(coloured.batches > 0, "** the reopened project has LEVEL GEOMETRY to draw" + level_note);
    r.say(coloured.batches_textured > 0,
          "** and a TEXTURED world - markers over an empty one score zero here" + level_note);
    r.say(coloured.batches_base_named > 0,
          "** and its base colours resolved THROUGH A NAME, which is the engine's own binding rule" +
              level_note);
    if (coloured.batches_base_unrecovered_name > 0) {
        const bool named = std::any_of(notices.begin(), notices.end(), [](const Diagnostic& d) {
            return d.code.find("RND.MAT.NAME.UNRECOVERED") != std::string::npos;
        });
        r.say(named, "** the preview raises a notice naming the base colours chosen by a texture's "
                     "format, for the viewport to show");
    } else {
        r.note() << "n/a  no batch on this level took its base colour without a name\n";
    }

    const render::PreviewStats& stats = renderer.stats();
    const std::size_t placements = scene.instances.size();
    const render::MeshScene& drawn = renderer.mesh_scene();
    r.note() << "marker draw: " << stats.instances << " instances submitted for " << placements
             << " placements, " << drawn.placements_drawn << " of which real geometry covers\n";
    r.say(drawn.placements_drawn > 0 && stats.instances < placements,
          "** the marker pass draws FEWER instances than the scene has placements - the suppression "
          "pass and the draw agree, and a covered placement is not drawn twice");
    r.say(stats.instances + drawn.placements_drawn <= placements,
          "** and every suppressed placement is accounted for: markers drawn plus placements covered "
          "by geometry never exceeds the placements there are");

    const auto contains = [](const Aabb& outer, const Aabb& inner) {
        return outer.lo.x <= inner.lo.x && outer.lo.y <= inner.lo.y && outer.lo.z <= inner.lo.z &&
               outer.hi.x >= inner.hi.x && outer.hi.y >= inner.hi.y && outer.hi.z >= inner.hi.z;
    };
    r.say(drawn.has_bounds, "** the mesh scene measures the extent of what it drew");
    if (drawn.has_bounds) {
        r.say(contains(framing_bounds(renderer), drawn.bounds),
              "** what the camera frames CONTAINS the geometry that is drawn");
        r.say(!contains(scene.focus, drawn.bounds),
              "** and the marker-only bounds do NOT contain it - so the union is load-bearing on this "
              "level rather than a no-op that would pass either way");
    }

    std::size_t filled = 0;
    for (const render::StageInfo& stage : renderer.stages()) {
        if (stage.state == render::StageState::Filled) ++filled;
    }
    r.say(renderer.stages().size() == render::kStageCount && filled > 0 && filled < render::kStageCount,
          "the frame graph reports 12 declared stages, partly filled");
}

}  // namespace

std::vector<u8> file_bytes(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool has_issue(const JobUpdate& update, std::string_view code) {
    return std::any_of(update.issues.begin(), update.issues.end(), [&](const Issue& i) { return i.code == code; });
}

std::string issue_codes(const JobUpdate& update) {
    std::string codes;
    for (const Issue& i : update.issues) codes += (codes.empty() ? "" : ", ") + i.code;
    return codes.empty() ? "no issue" : codes;
}

// Drives a PlayJob the way the toolbar does, one poll per "frame", until it ends.
JobStage finish_job(PlayJob& job, JobUpdate& all) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
    while (!job.done() && std::chrono::steady_clock::now() < deadline) {
        JobUpdate update = job.poll();
        all.lines.insert(all.lines.end(), update.lines.begin(), update.lines.end());
        all.issues.insert(all.issues.end(), update.issues.begin(), update.issues.end());
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    JobUpdate last = job.poll();
    all.lines.insert(all.lines.end(), last.lines.begin(), last.lines.end());
    all.issues.insert(all.issues.end(), last.issues.begin(), last.issues.end());
    return job.stage();
}

// The Export button: a PlayJob exporting a snapshot on its worker thread. Its file must be the
// bytes the synchronous session export writes, so what Play and Export ship is what the editor holds.
void export_section(Report& r, EditorController& c) {
    const std::filesystem::path dir = fresh_dir("echo_editor_selftest_export");
    const auto                  monitor = std::make_shared<PlayMonitor>();
    const std::string           name = "emk2_selftest_export";

    // An export classifies its rows against the game's stock index. A stand-in install whose main
    // manifest ships one placeholder row makes every row the selftest writes an ADD, with no game here.
    const std::filesystem::path   install = dir / "install";
    static const std::vector<u8>  kPlaceholderBytes{0};
    const dist::MountArtifact     placeholder{0x0FEEDFACE0D2C001ULL, 0x0FEEDFACE0D2C001ULL, kPlaceholderBytes};
    r.say(dist::write_engine_mount({&placeholder, 1}, kfclvl::kStockManifestMain, install / "_data" / "0" / "rad15", "win10").ok(),
          "Export: a stand-in game install for the stock index");

    JobRequest request;
    request.kind = JobKind::Export;
    request.export_options = {name, dir / (name + ".kfclvl")};
    request.install_root = install;
    request.author = "selftest";
    const auto started = std::chrono::steady_clock::now();
    PlayJob    job(snapshot_for_export(c.session()), request, monitor);
    JobUpdate  update;
    const JobStage stage = finish_job(job, update);
    const double   ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    for (const Issue& issue : update.issues) r.note() << issue.code << ": " << issue.message << "\n";
    r.say(stage == JobStage::Finished, "Export: the job finished");
    const std::vector<u8> exported = file_bytes(request.export_options.output);
    r.note() << "Export wrote " << exported.size() << " bytes in " << static_cast<int>(ms) << " ms\n";
    r.say(exported.size() > 4 && exported[0] == 'P' && exported[1] == 'K', "Export: the .kfclvl is a zip");
    r.say(job.timings().exported.has_value() && !job.timings().launched, "Export: it exported and launched nothing");
    // The edits above leave carried files stale; the export repeats the Issues panel's warning, nothing else.
    std::string panel_stale = "(none)";
    for (const model::ValidationIssue& issue : c.validation().issues()) {
        if (issue.code == "VAL.CARRIED.STALE") panel_stale = issue.message + " " + issue.fix;
    }
    bool only_stale = true;
    for (const Issue& issue : update.issues) only_stale &= issue.code == "VAL.CARRIED.STALE" && issue.message == panel_stale;
    r.say(only_stale, "Export: the only Issue raised is the Issues panel's carried-stale warning");

    ExportOptions direct_options{name, dir / "direct.kfclvl"};
    direct_options.install_root = install;
    const Result<std::filesystem::path> direct = export_session(c.session(), direct_options, "selftest");
    r.say(direct.has_value() && file_bytes(dir / "direct.kfclvl") == exported,
          "** Export: the worker's snapshot export is byte-identical to the session export");

    JobRequest cancelled = request;
    cancelled.export_options.output = dir / "cancelled.kfclvl";
    PlayJob cancel_job(snapshot_for_export(c.session()), cancelled, monitor);
    cancel_job.cancel();
    JobUpdate cancel_update;
    r.say(finish_job(cancel_job, cancel_update) == JobStage::Cancelled && !std::filesystem::exists(dir / "cancelled.kfclvl"),
          "Export: Cancel ends the job and keeps no file");

    const std::filesystem::path kept = dir / "kept.kfclvl";
    const std::filesystem::path kept_partial = std::filesystem::path(kept).concat(".partial");
    const std::vector<u8>       original{'m', 'i', 'n', 'e'};
    std::ofstream(kept, std::ios::binary).write(reinterpret_cast<const char*>(original.data()), 4);
    JobRequest over_kept = request;
    over_kept.export_options.output = kept;
    PlayJob keep_job(snapshot_for_export(c.session()), over_kept, monitor);
    keep_job.cancel();
    JobUpdate keep_update;
    r.say(finish_job(keep_job, keep_update) == JobStage::Cancelled && file_bytes(kept) == original &&
              !std::filesystem::exists(kept_partial),
          "** Export: Cancel over an existing file leaves its bytes untouched and no temp file behind");

    PlayJob   replace_job(snapshot_for_export(c.session()), over_kept, monitor);
    JobUpdate replace_update;
    r.say(finish_job(replace_job, replace_update) == JobStage::Finished && file_bytes(kept) == exported &&
              !std::filesystem::exists(kept_partial),
          "Export: a finished export replaces the existing file with the new map");

    const std::filesystem::path folder_target = dir / "folder.kfclvl";
    std::filesystem::create_directories(folder_target / "inside");
    JobRequest onto_folder = request;
    onto_folder.export_options.output = folder_target;
    PlayJob   folder_job(snapshot_for_export(c.session()), onto_folder, monitor);
    JobUpdate folder_update;
    const JobStage folder_stage = finish_job(folder_job, folder_update);
    r.say(folder_stage == JobStage::Failed && has_issue(folder_update, "PLAY.EXPORT_REPLACE") &&
              std::filesystem::is_directory(folder_target / "inside") &&
              !std::filesystem::exists(std::filesystem::path(folder_target).concat(".partial")),
          "Export: a save that cannot replace its target fails with an Issue, leaves the target and no temp file (saw " +
              issue_codes(folder_update) + ")");
    if (!folder_update.issues.empty()) r.note() << folder_update.issues.front().code << ": " << folder_update.issues.front().message << "\n";

    JobRequest bad = request;
    bad.export_options = {"Not A Name", dir / "bad.kfclvl"};
    PlayJob   bad_job(snapshot_for_export(c.session()), bad, monitor);
    JobUpdate bad_update;
    const JobStage bad_stage = finish_job(bad_job, bad_update);
    r.say(bad_stage == JobStage::Failed && has_issue(bad_update, "KFCLVL.NAME") &&
              !bad_update.issues.front().message.empty(),
          "Export: a bad map name fails with an Issue (saw " + issue_codes(bad_update) + ")");
    if (!bad_update.issues.empty()) r.note() << bad_update.issues.front().code << ": " << bad_update.issues.front().message << "\n";

    JobRequest play = request;
    play.kind = JobKind::Play;
    play.export_options.output = dir / "play.kfclvl";
    play.install_root = install;   // the stand-in has the stock index but no bin\win10\echovr.exe
    play.maps_root = dir / "maps";
    PlayJob   play_job(snapshot_for_export(c.session()), play, monitor);
    JobUpdate play_update;
    const JobStage play_stage = finish_job(play_job, play_update);
    r.say(play_stage == JobStage::Failed && has_issue(play_update, "PLAY.NO_GAME") && !play_job.timings().launched &&
              !std::filesystem::exists(dist::maps_folder(play.install_root, play.maps_root) / (name + ".kfclvl")),
          "Play: with no game at the path it stops at the check, installs nothing and launches nothing (saw " +
              issue_codes(play_update) + ")");

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}
namespace {

// A parent change through DocumentEditor::set_actor_parent, the call E1's reparent command makes.
// Transforms are world-space (A13), so reparenting leaves every transform alone.
struct SetParents final : model::Command {
    std::vector<ActorId>                               ids;
    std::vector<std::optional<ActorId>>                before;
    ActorId                                            parent{};
    void apply(model::DocumentEditor& ed) override {
        for (ActorId id : ids) ed.set_actor_parent(id, parent);
    }
    void revert(model::DocumentEditor& ed) override {
        for (std::size_t i = 0; i < ids.size(); ++i) ed.set_actor_parent(ids[i], before[i]);
    }
    std::string label() const override { return "reparent"; }
    CommandId   coalesce_key() const override { return CommandId{0}; }
    std::size_t approx_bytes() const override { return sizeof(*this); }
};

void hierarchy_section(Report& r, EditorController& c, const HeadlessOptions& options) {
    EditorSession& s = c.session();
    c.open_stock_level(options.corpus, options.level);
    if (!s.is_open()) return r.say(false, "the level reopened for the hierarchy checks");

    ActorOutline outline;
    outline.rebuild_for(c);
    std::size_t hex_labels = 0;
    for (u32 i = 0; i < outline.size(); ++i) hex_labels += outline[i].label.find("0x") != std::string::npos;
    r.note() << "hierarchy labels: " << outline.size() << " actors, " << hex_labels << " with a hex id\n";
    r.say(outline.size() == s.document().actors.size() && hex_labels == 0,
          "** every Hierarchy label is readable: no actor is shown as a hex id");

    const std::span<const u32> roots = s.hierarchy().roots();
    if (roots.size() < 2) return r.say(false, "the level has two top-level actors to reparent");
    const ActorId child = s.document().actors[roots[0]].id;
    const ActorId parent = s.document().actors[roots[1]].id;
    const Trs child_world = s.document().actors[roots[0]].transform;

    const Status renamed = c.rename_actor(child, "Selftest Crate");
    outline.rebuild_for(c);
    r.say(renamed.ok() && outline[s.hierarchy().index_of(child)].label == "Selftest Crate",
          "renaming in the Scene list shows the new name");
    r.say(model::find_actor_by_nodeid(s.document(), s.document().actors[s.hierarchy().index_of(child)].nodeid) != nullptr
              && s.document().actors[s.hierarchy().index_of(child)].name.empty(),
          "and it is a display label: the actor's engine name and nodeid are untouched");
    c.undo();
    r.say(c.editor_labels().empty(), "Edit > Undo takes the rename back");

    const std::size_t issues_before = c.issues().size();
    r.say(!c.reparent(std::span<const ActorId>(&child, 1), parent).ok() && c.issues().size() == issues_before + 1,
          "CONTROL with no reparent backend, a drag-reparent refuses with a plain Issue");

    EditOps ops;
    ops.reparent = [](const model::Document& doc, std::span<const ActorId> ids, ActorId to) {
        auto command = std::make_unique<SetParents>();
        command->ids.assign(ids.begin(), ids.end());
        command->parent = to;
        for (ActorId id : ids) {
            const auto it = std::find_if(doc.actors.begin(), doc.actors.end(), [id](const model::Actor& a) { return a.id == id; });
            command->before.push_back(it == doc.actors.end() ? std::nullopt : it->parent);
        }
        persist::AuthoredCommand authored;
        authored.command = std::move(command);
        return Result<persist::AuthoredCommand>(std::move(authored));
    };
    c.set_edit_ops(std::move(ops));
    const Status moved = c.reparent(std::span<const ActorId>(&child, 1), parent);
    const u32 parent_index = s.hierarchy().index_of(parent);
    const std::span<const u32> children = s.hierarchy().children(parent_index);
    const model::Actor* after = s.commands().editor().actor(child);
    r.say(moved.ok() && std::find(children.begin(), children.end(), s.hierarchy().index_of(child)) != children.end(),
          "** a drag-reparent puts the actor under its new parent in the hierarchy");
    r.say(after != nullptr && same_pos(after->transform.pos, child_world.pos) && after->transform.rot.w == child_world.rot.w,
          "** and keeps its world transform (A13)");
    c.undo();
    const model::Actor* undone = s.commands().editor().actor(child);
    r.say(undone != nullptr && !undone->parent.has_value(), "Edit > Undo puts it back at the top level");
    c.set_edit_ops({});
}

}  // namespace

int run_selftest(const HeadlessOptions& options, std::ostream& out) {
    Report r(out);
    EditorController c;
    EditorSession& s = c.session();
    load_headless_sources(s, options);

    const Status opened = c.open_stock_level(options.corpus, options.level);
    for (const Diagnostic& d : opened.diagnostics()) {
        if (d.severity == Severity::Blocking) r.note() << d.code << ": " << d.message << "\n";
    }
    r.say(s.is_open(), "the level opened");
    const std::optional<ActorId> first = first_root_actor(s);
    r.say(first.has_value(), "the hierarchy has an actor root");
    if (!first) return 1;

    c.select(std::span<const ActorId>(&*first, 1), SelectMode::Replace);
    r.say(c.selection().primary() == first, "selecting a hierarchy row selected an actor");
    const model::Actor* actor = s.commands().editor().actor(*first);
    const std::vector<InspectorRow> rows =
        actor ? inspect_actor(*actor, s.names()) : std::vector<InspectorRow>{};
    r.say(!rows.empty(), "the inspector filled from the selection");
    const std::optional<InspectorRow> position = row_of(rows, RowKind::Transform);
    r.say(position.has_value() && position->editable, "the inspector offers an editable position row");
    if (!position || actor == nullptr) return 1;

    const Vec3 original = actor->transform.pos;
    Vec3 shown{};
    r.say(parse_vec3(position->value, shown) && same_pos(shown, original),
          "the in-place editor opens over the actor's current position");
    const Status typed = c.commit_inspector_text(*position, "1.5, -2.25, 3", *first);
    actor = s.commands().editor().actor(*first);
    r.say(typed.ok() && actor != nullptr && same_pos(actor->transform.pos, {1.5f, -2.25f, 3.f}),
          "the typed value reached the Document through a Command");
    r.say(s.commands().undo_depth() == 1, "and it pushed exactly one undo entry");

    const Status junk = c.commit_inspector_text(*position, "not a vector", *first);
    actor = s.commands().editor().actor(*first);
    r.say(!junk.ok() && actor != nullptr && actor->transform.pos.x == 1.5f,
          "an unparseable value leaves the field unchanged");
    r.say(s.commands().undo_depth() == 1, "and pushes no undo entry");

    c.undo();
    actor = s.commands().editor().actor(*first);
    r.say(actor != nullptr && same_pos(actor->transform.pos, original),
          "Edit > Undo put the original transform back");

    std::error_code ec;
    const std::filesystem::path dir = fresh_dir("echo_editor_selftest");
    const std::filesystem::path project = dir / "selftest.emk2";

    c.redo();
    actor = s.commands().editor().actor(*first);
    const Vec3 saved_pos = actor == nullptr ? Vec3{} : actor->transform.pos;
    r.say(s.dirty(), "the session is dirty after an edit");
    r.say(s.history_size() >= 1, "and the journal recorded it");

    s.set_project_path(project);
    r.say(c.save_project(project).ok(), "File > Save wrote the project");
    r.say(std::filesystem::exists(project, ec), "the .emk2 is on disk");
    r.say(!s.dirty(), "and the session is no longer dirty");

    c.commit_inspector_text(*position, "7, 8, 9", *first);
    r.say(s.dirty(), "a further edit dirties it again");
    r.say(s.autosave().ok(), "autosave wrote its sidecar");
    r.say(std::filesystem::exists(persist::autosave_path_for(project), ec),
          "the autosave is BESIDE the project, not over it");
    r.say(std::filesystem::exists(project, ec),
          "and the deliberate save is still there - a crash cannot destroy both");

    c.open_project(project);
    r.say(s.is_open(), "the project reopened");
    r.say(!s.dirty(), "a freshly opened project is not dirty");
    r.say(s.history_size() >= 1, "the journal came back with it");
    const model::Actor* saved = nullptr;
    for (const model::Actor& a : s.document().actors) {
        if (same_pos(a.transform.pos, saved_pos)) saved = &a;
    }
    r.say(saved != nullptr,
          "** the SAVED transform is in the reopened document and the later autosaved value is not - "
          "Save wrote what Save was asked to write");

    r.note() << "after reopening: undo " << s.commands().undo_depth() << ", journal "
             << s.history_size() << " entries in " << s.history_group_count() << " groups\n";
    r.say(s.commands().undo_depth() == s.history_group_count(),
          "** the reopened project's UNDO STACK is as deep as its journal has groups");
    const ActorNameHash moved_actor = saved == nullptr ? ActorNameHash{} : saved->nodeid;
    c.undo();
    const model::Actor* after_undo = model::find_actor_by_nodeid(s.document(), moved_actor);
    r.say(saved != nullptr && after_undo != nullptr && same_pos(after_undo->transform.pos, original),
          "** and Edit > Undo on the REOPENED project put the transform back, on the actor it was "
          "authored against");
    c.redo();
    const model::Actor* after_redo = model::find_actor_by_nodeid(s.document(), moved_actor);
    r.say(after_redo != nullptr && after_redo->transform.pos.x == saved_pos.x, "** and Edit > Redo re-applied it");
    std::filesystem::remove_all(dir, ec);

    look_section(r, c);
    viewport_section(r, c);
    r.say(viewport_tools_selftest(options, out) == 0, "pick -> drag -> undo in the viewport is exact");
    export_section(r, c);
    hierarchy_section(r, c, options);

    const std::filesystem::path dir3 = fresh_dir("echo_editor_selftest_empty");
    const std::filesystem::path project3 = dir3 / "unedited.emk2";
    c.open_stock_level(options.corpus, options.level);
    r.say(s.is_open() && s.history_size() == 0, "CONTROL a freshly imported level has an empty journal");
    r.say(c.save_project(project3).ok(), "CONTROL and it saves");
    c.open_project(project3);
    const std::size_t before_nothing = s.document().actors.size();
    c.undo();
    r.say(s.commands().undo_depth() == 0 && s.history_group_count() == 0 &&
              s.document().actors.size() == before_nothing,
          "CONTROL a reopened project with NO journal has an EMPTY undo stack and Ctrl+Z changes nothing");
    std::filesystem::remove_all(dir3, ec);

    out << (r.failures() == 0 ? "SELFTEST PASS" : "SELFTEST FAIL") << ", " << r.failures() << " failures\n";
    return r.failures() == 0 ? 0 : 1;
}

}  // namespace echo::ui
