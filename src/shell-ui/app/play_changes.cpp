#include "play_changes.hpp"

#include <echo/scripting/graph_commands.hpp>
#include <ui/object_ref.hpp>
#include <ui/publish_info.hpp>

#include "ui_kit.hpp"
#include "kit_imgui.hpp"

namespace echo::shell {

namespace {

struct ChangesCache {
    // What the cached list was built from; the history labels are read only when one of these moved.
    u64                         built_mark{~u64{0}};
    u64                         generation{~u64{0}};
    u64                         edit_revision{~u64{0}};
    u64                         label_revision{~u64{0}};
    u64                         graphs_revision{~u64{0}};
    u64                         file_edits_revision{~u64{0}};
    u64                         publish_generation{~u64{0}};
    std::size_t                 side_edits{~std::size_t{0}};
    ui::PlayChanges             changes;
};

ChangesCache& cache() {
    static ChangesCache c;
    return c;
}

const char* change_text(ui::ObjectChangeKind kind) {
    switch (kind) {
        case ui::ObjectChangeKind::Added:   return "added";
        case ui::ObjectChangeKind::Removed: return "removed";
        case ui::ObjectChangeKind::Moved:   return "moved";
        case ui::ObjectChangeKind::Changed: return "changed";
    }
    return "";
}

}  // namespace

const ui::PlayChanges& changes_since_play(Shell& s) {
    ChangesCache&                 c = cache();
    const ui::EditorController&   controller = s.controller;
    const ui::EditorSession&      session = s.session();
    const u64                     graphs = session.graphs() ? session.graphs()->revision() : 0;
    const std::size_t             side_edits = controller.counters().side_edits;
    if (c.built_mark == play_mark_serial() && c.generation == session.generation() && c.edit_revision == controller.edit_revision() &&
        c.label_revision == controller.label_revision() && c.graphs_revision == graphs &&
        c.file_edits_revision == session.file_edits_revision() && c.publish_generation == ui::publish_generation() &&
        c.side_edits == side_edits) {
        return c.changes;
    }
    c.built_mark = play_mark_serial();
    c.generation = session.generation();
    c.edit_revision = controller.edit_revision();
    c.label_revision = controller.label_revision();
    c.graphs_revision = graphs;
    c.file_edits_revision = session.file_edits_revision();
    c.publish_generation = ui::publish_generation();
    c.side_edits = side_edits;
    const ui::PlayInputs now = ui::play_inputs(s.controller, ui::JobRequest{});
    c.changes = ui::play_changes(last_play_mark(), session.document(), now, session.names());
    return c.changes;
}

void draw_play_changes(Shell& s) {
    const ui::PlayChanges& changes = changes_since_play(s);
    if (changes.nothing_to_compare) {
        kit::TextDisabled("Nothing to compare yet: press Play once.");
        return;
    }
    if (changes.same) {
        kit::TextDisabled("No changes since the last Play: Play starts the same map again.");
        return;
    }
    for (const ui::ObjectChange& change : changes.objects) {
        ImGui::PushID(static_cast<int>(static_cast<u32>(change.actor)) ^ (static_cast<int>(change.kind) << 28));
        const std::string row = change.label + " (" + change_text(change.kind) + ")";
        if (change.kind == ui::ObjectChangeKind::Removed) {
            kit::TextDisabled(kit::format("%s", row.c_str()));
        } else if (kit::Selectable(kit::label(row.c_str()))) {
            const ActorId id = change.actor;
            s.controller.select(std::span(&id, 1), ui::SelectMode::Replace);
            ui::show_object(id);
        }
        ImGui::PopID();
    }
    for (const std::string& edit : changes.edits) kit::BulletText(kit::format("%s", edit.c_str()));
    for (const std::string& undone : changes.undone) kit::TextDisabled(kit::format("%s (undone since the last Play)", undone.c_str()));
}

void draw_what_to_check(Shell& s) {
    const ui::PlayChanges& changes = changes_since_play(s);
    if (changes.nothing_to_compare || changes.what_to_check.empty()) return;
    kit::TextUnformatted("What to check");
    for (const std::string& line : changes.what_to_check) kit::BulletText(kit::format("%s", line.c_str()));
}

}  // namespace echo::shell
