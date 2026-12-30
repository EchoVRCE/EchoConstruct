// The map's publish info for the agent (W2-PUBLISH): the `publish` kind (one entity, id publish) carries the Map info
// panel's fields, and publish.thumbnail sets the picture from the viewport or a PNG file. Neither is a document edit:
// they write the map's info and picture beside its file, as the panel does.

#include <ui/controller.hpp>
#include <ui/publish_info.hpp>

#include "entity_registry.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {
namespace fs = std::filesystem;

FieldDescriptor text_field(std::string label, bool editable, std::string why = {}) {
    FieldDescriptor d;
    d.label = std::move(label);
    d.type = FieldType::Text;
    d.editable = editable;
    d.why_readonly = std::move(why);
    return d;
}

class PublishAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "publish"; }
    std::string_view summary() const override {
        return "What the map says about itself when shared (one entity, id publish; Export's details): title, "
               "author, version, description and tags (comma-separated, at most 8) are written into every Export; "
               "auto_bump moves the next Export to the next version after each finished one. thumbnail is whether the "
               "map has a picture (set it with publish.thumbnail); notes say what is missing. Needs a saved project.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        FieldDescriptor bump;
        bump.label = "auto_bump";
        bump.type = FieldType::Bool;
        bump.editable = true;
        FieldDescriptor thumbnail;
        thumbnail.label = "thumbnail";
        thumbnail.type = FieldType::Bool;
        thumbnail.why_readonly = "set by publish.thumbnail";
        return {text_field("title", true),   text_field("author", true), text_field("version", true),
                text_field("description", true), text_field("tags", true), bump,
                text_field("last_exported", false, "the version the last finished Export shipped"), thumbnail,
                text_field("notes", false, "derived from the other fields")};
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped || scope.shell == nullptr || scope.shell->session().project_path().empty()) return;
        Entity e;
        e.id = "publish";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope& scope, const Entity&, const FieldDescriptor& d) const override {
        if (scope.shell == nullptr) return {};
        const fs::path                project = scope.shell->session().project_path();
        const Result<ui::PublishInfo> info = ui::read_publish_info(project);
        if (!info.has_value()) return {};
        const ui::PublishInfo& p = info.value();
        const bool has_thumbnail = !ui::read_thumbnail(project).empty();
        FieldRead out;
        if (d.label == "title") out.value = Json(p.title);
        else if (d.label == "author") out.value = Json(p.author);
        else if (d.label == "version") out.value = Json(p.version);
        else if (d.label == "description") out.value = Json(p.description);
        else if (d.label == "tags") out.value = Json(ui::join_tags(p.tags));
        else if (d.label == "auto_bump") out.value = Json(p.auto_bump);
        else if (d.label == "last_exported") out.value = Json(p.last_exported);
        else if (d.label == "thumbnail") out.value = Json(has_thumbnail);
        else if (d.label == "notes") {
            Json notes = Json::array();
            for (const ui::PublishNote& n : ui::publish_notes(p, has_thumbnail)) notes.push(Json((n.blocking ? "blocks Export: " : "") + n.text));
            out.value = std::move(notes);
        }
        return out;
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        Status         status;
        const fs::path project = ctx.shell.session().project_path();
        if (project.empty()) status.add(agent_error("E_UNAVAILABLE", "publish: save the project first; its map info is kept beside it", {}));
        Result<ui::PublishInfo> read = ui::read_publish_info(project);
        if (!read.has_value()) return Status(std::vector<Diagnostic>(read.diagnostics().begin(), read.diagnostics().end()));
        ui::PublishInfo info = read.value();
        for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
            const std::string& key = fields.keys()[i];
            const Json&        v = fields.items()[i];
            if (key == "auto_bump") {
                if (!v.is_bool()) status.add(agent_error("E_FIELD_TYPE", "publish: auto_bump is true or false", {}));
                else info.auto_bump = v.as_bool();
                continue;
            }
            std::string* text = key == "title" ? &info.title : key == "author" ? &info.author : key == "version" ? &info.version
                              : key == "description" ? &info.description : nullptr;
            if (text == nullptr && key != "tags") {
                status.add(agent_error("E_FIELD_UNKNOWN", "publish: no writable field " + key +
                                                              "; the fields are title, author, version, description, tags and auto_bump", {}));
            } else if (!v.is_string()) {
                status.add(agent_error("E_FIELD_TYPE", "publish: " + key + " is text", {}));
            } else if (text != nullptr) {
                *text = v.as_string();
            } else {
                info.tags = ui::parse_tags(v.as_string());
            }
        }
        for (const ui::PublishNote& n : ui::publish_notes(info, true)) {
            if (n.blocking) status.add(agent_error("E_FIELD_RANGE", "publish: " + n.text, {}));
        }
        if (!status.ok() || ctx.dry_run) return status;   // not a document edit: the batch's rollback cannot revert it
        return ui::write_publish_info(project, info);
    }
    std::vector<std::string_view> written_labels() const override {
        return {"title", "author", "version", "description", "tags", "auto_bump"};
    }
};

Result<OpResult> run_publish_thumbnail(OpContext& ctx, const Json& args) {
    const fs::path project = ctx.shell.session().project_path();
    if (project.empty()) return failed("E_UNAVAILABLE", "publish.thumbnail: save the project first; the picture is kept beside it");
    const bool from_view = args["from"].as_string() == "view";
    if (!from_view && !args["file"].is_string()) return failed("E_ARGS", "publish.thumbnail takes {from: \"view\"} or {file: \"<png path>\"}");
    if (!from_view) {
        if (const auto local = checked_local_path(args["file"].as_string(), "file"); !local.ok()) return failed_from(local);
    }
    if (ctx.dry_run) return OpResult{};
    Status set;
    if (from_view) {
        const std::function<Status()>& capture = ui::publish_view_capture();
        if (!capture) return failed("E_UNAVAILABLE", "publish.thumbnail: no viewport here; pass {file} with a PNG instead");
        set = capture();
    } else {
        set = ui::set_thumbnail_from_file(project, fs::path(std::u8string(args["file"].as_string().begin(), args["file"].as_string().end())));
    }
    OpResult result;
    result.value_json = R"({"thumbnail":true})";
    return settle(set, std::move(result));
}

const bool registered = [] {
    register_entity_adapter(std::make_unique<PublishAdapter>());
    OpDef op;
    op.name = "publish.thumbnail";
    op.signature = "publish.thumbnail {from:\"view\"}|{file}";
    op.summary = "Sets the map's picture (Map info > Use this view, Choose a picture): the viewport's camera as the game draws "
                 "it, or a PNG file (at most 2048 x 2048, 4 MB) copied beside the project. Every Export ships it as thumbnail.png.";
    op.examples = {R"({"op":"publish.thumbnail","from":"view"})"};
    op.undoable = false;
    op.run = run_publish_thumbnail;
    register_op(std::move(op));
    return true;
}();

}  // namespace
}  // namespace echo::agent
