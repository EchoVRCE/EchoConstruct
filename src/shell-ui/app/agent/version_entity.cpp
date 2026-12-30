// W7-SHARE: a project's versions for find / describe / set_fields. The `version` kind lists what File > Versions
// lists; `note` (what changed, in the map maker's words) is the one field that can be set, and it is what the
// player package's changelog is written from. Not a document edit: the note lives beside the version file.

#include <echo/persistence/versions.hpp>
#include <ui/controller.hpp>

#include "entity_registry.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"

namespace echo::agent {
namespace {
namespace fs = std::filesystem;

constexpr std::size_t kNoteMax = 2000;

FieldDescriptor field(std::string label, FieldType type, std::string why_readonly) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = type;
    d.editable = why_readonly.empty();
    d.why_readonly = std::move(why_readonly);
    return d;
}

std::string_view kind_text(persist::VersionKind kind) {
    switch (kind) {
        case persist::VersionKind::Manual: return "manual";
        case persist::VersionKind::Export: return "export";
        case persist::VersionKind::BeforeRestore: return "before_restore";
    }
    return "manual";
}

class VersionAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "version"; }
    std::string_view summary() const override {
        return "The project's saved versions, newest first (File > Versions): label, kind (manual, export, before_restore), "
               "saved_utc and bytes are read-only; note says what changed and can be set (it becomes the player package's "
               "changelog). The id is the version's file name. Needs a saved project.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        return {field("label", FieldType::Text, "given when the version was saved"), field("kind", FieldType::Text, "how the version was made"),
                field("saved_utc", FieldType::Text, "when the version was saved"), field("bytes", FieldType::Number, "the version's size on disk"),
                field("note", FieldType::Text, {})};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped || scope.shell == nullptr) return;
        const std::vector<persist::VersionInfo>& versions = listed(*scope.shell);
        for (std::size_t i = 0; i < versions.size(); ++i) {
            Entity e;
            e.id = path_utf8(versions[i].file.filename());
            e.key[0] = i;
            if (!emit(std::move(e))) return;
        }
    }
    FieldRead read(const EntityScope& scope, const Entity& e, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        const std::vector<persist::VersionInfo>& versions = listed(*scope.shell);
        if (e.key[0] >= versions.size() || path_utf8(versions[e.key[0]].file.filename()) != e.id) return {};
        const persist::VersionInfo& v = versions[e.key[0]];
        FieldRead out;
        if (d.label == "label") out.value = Json(v.label);
        else if (d.label == "kind") out.value = Json(kind_text(v.kind));
        else if (d.label == "saved_utc") out.value = Json(v.saved_utc);
        else if (d.label == "bytes") out.value = Json(static_cast<double>(v.bytes));
        else if (d.label == "note") out.value = Json(v.note);
        return out;
    }
    Status write(OpContext& ctx, const Entity& e, const Json& fields) const override {
        Status             status;
        const fs::path&    project = ctx.shell.session().project_path();
        const Json&        note = fields["note"];
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            if (fields.keys()[i] != "note") status.add(agent_error("E_FIELD_READONLY", "version: only note can be set, not " + fields.keys()[i], {}));
        }
        if (!note.is_string()) status.add(agent_error("E_FIELD_TYPE", "version: note is text", {}));
        std::string_view file;   // a version's id is its file name
        if (const auto file_text = e.id.text_form()) {
            file = *file_text;
            if (note.as_string().size() > kNoteMax) status.add(agent_error("E_FIELD_RANGE", "version: a note is at most 2000 characters", {}));
        } else {
            status.add(agent_error("E_TARGET_UNKNOWN", "version: the id names no version file", {}));
        }
        if (!status.ok() || ctx.dry_run) return status;   // not a document edit: the batch's rollback cannot revert it
        for (const persist::VersionInfo& v : persist::list_versions(project))
            if (path_utf8(v.file.filename()) == file) return persist::set_version_note(v.file, note.as_string());
        return persist::set_version_note(persist::versions_dir(project) / path_from_utf8(file).filename(), note.as_string());
    }
    std::vector<std::string_view> written_labels() const override { return {"note"}; }

private:
    // Read from disk when the project or the versions change, not per entity.
    const std::vector<persist::VersionInfo>& listed(const ui::EditorController& shell) const {
        const fs::path& project = shell.session().project_path();
        if (project != listed_for_ || persist::versions_generation() != generation_) {
            listed_for_ = project;
            generation_ = persist::versions_generation();
            listed_ = persist::list_versions(project);
        }
        return listed_;
    }
    mutable fs::path                          listed_for_;
    mutable u64                               generation_{~0ull};
    mutable std::vector<persist::VersionInfo> listed_;
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<VersionAdapter>());
    return true;
}();

}  // namespace
}  // namespace echo::agent
