// The `android_tools` entity: the Android build tools scripts for Quest are compiled with, as the script compiler
// page of Settings shows them. The assistant reads the state and sets the chosen folder; a download or a removal it
// can only ask for, and the editor's own dialog, with the user's click, does it.
#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include <echo/scripting/build.hpp>
#include <echo/scripting/toolchain_install.hpp>

#include "agent/entity_registry.hpp"
#include "agent/json_util.hpp"
#include "agent/op_registry.hpp"

namespace echo::agent {

Status set_android_tools_fields(const Json& fields, bool dry_run);

namespace {

struct ToolsField {
    std::string_view label;
    FieldType        type;
    bool             editable;
};
constexpr std::array<ToolsField, 13> kFields{{
    {"ready", FieldType::Bool, false},
    {"status", FieldType::Text, false},
    {"folder", FieldType::Text, false},
    {"version", FieldType::Text, false},
    {"source", FieldType::Text, false},
    {"editor_copy", FieldType::Text, false},
    {"chosen_folder", FieldType::Text, true},
    {"download", FieldType::Text, false},
    {"download_mb", FieldType::Number, false},
    {"download_from", FieldType::Text, false},
    {"licence", FieldType::Text, false},
    {"installs_to", FieldType::Text, false},
    {"ask_user", FieldType::Text, true},
}};

std::string text(const std::filesystem::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::filesystem::path folder_of(const std::string& utf8) { return std::filesystem::path(std::u8string(utf8.begin(), utf8.end())); }

class AndroidToolsAdapter final : public EntityAdapter {
public:
    std::string_view kind() const override { return "android_tools"; }
    std::string_view summary() const override {
        return "The Android build tools (Google's NDK) that scripts for Quest are compiled with (one entity, id "
               "android_tools), as Settings > Game, Script tools shows them. ready, status, folder, version and "
               "source (EchoConstruct's own copy, the folder you chose, or found on this computer) say what a Quest "
               "export would use; editor_copy is the copy EchoConstruct installed and may remove. chosen_folder is "
               "settable: the folder of an NDK the user already has (checked; \"\" clears it). download, download_mb, "
               "download_from, licence and installs_to say what the editor would fetch and where it would go; "
               "download_mb 0 means this version cannot download yet. You cannot download or delete anything "
               "yourself: set ask_user to \"install\" or \"remove\" and the editor shows the user its own dialog, "
               "which they confirm or cancel. Not part of the map.";
    }
    std::vector<FieldDescriptor> kind_fields() const override {
        std::vector<FieldDescriptor> out;
        for (const ToolsField& f : kFields) {
            FieldDescriptor d;
            d.label = std::string(f.label);
            d.type = f.type;
            d.editable = f.editable;
            out.push_back(std::move(d));
        }
        return out;
    }
    void enumerate(const EntityScope& scope, const std::function<bool(Entity&&)>& emit) const override {
        if (!scope.unscoped) return;
        Entity e;
        e.id = "android_tools";
        emit(std::move(e));
    }
    FieldRead read(const EntityScope&, const Entity&, const FieldDescriptor& d) const override {
        const script::AndroidToolsPackage& package = script::kAndroidTools;
        const script::AndroidToolsState    state = script::android_tools_state();
        const bool                         pinned = script::android_tools_pinned(package);
        FieldRead                          r;
        if (d.label == "ready") r.value = Json(state.found);
        else if (d.label == "status") r.value = Json(state.headline);
        else if (d.label == "folder") r.value = Json(text(state.folder));
        else if (d.label == "version") r.value = Json(state.version);
        else if (d.label == "source") r.value = Json(state.found ? std::string(script::ndk_source_name(state.source)) : std::string());
        else if (d.label == "editor_copy") r.value = Json(text(state.editor_copy));
        else if (d.label == "chosen_folder") r.value = Json(text(state.chosen_folder));
        else if (d.label == "download") r.value = Json(std::string(package.name));
        else if (d.label == "download_mb") r.value = Json(pinned ? static_cast<double>(package.download_bytes / 1'000'000ull) : 0.0);
        else if (d.label == "download_from") r.value = Json(std::string(package.url));
        else if (d.label == "licence") r.value = Json(std::string(package.licence_url));
        else if (d.label == "installs_to") r.value = Json(text(script::android_tools_home() / package.folder));
        else if (d.label == "ask_user") r.value = Json(std::string());
        return r;
    }
    Status write(OpContext& ctx, const Entity&, const Json& fields) const override {
        return set_android_tools_fields(fields, ctx.dry_run);
    }
    std::vector<std::string_view> written_labels() const override { return {"chosen_folder", "ask_user"}; }
};

const bool registered = [] {
    register_entity_adapter(std::make_unique<AndroidToolsAdapter>());
    return true;
}();

}  // namespace

// Not a document edit: the batch's rollback cannot revert it, so a dry run changes nothing.
Status set_android_tools_fields(const Json& fields, bool dry_run) {
    Status status;
    const std::filesystem::path home = script::android_tools_home();
    for (std::size_t i = 0; fields.is_object() && i < fields.keys().size(); ++i) {
        const std::string& label = fields.keys()[i];
        const Json&        v = fields.items()[i];
        if (label == "chosen_folder") {
            if (!v.is_string()) {
                status.add(agent_error("E_FIELD_TYPE", "android_tools: chosen_folder is a folder path, or \"\" to clear it", {}));
            } else if (!v.as_string().empty()) {
                // The same check the save makes, so a dry run never passes a folder the real set then refuses.
                if (const Result<std::filesystem::path> usable = script::usable_ndk_folder_in(folder_of(v.as_string())); !usable.has_value()) {
                    status.add(agent_error("E_FIELD_RANGE", "android_tools: " + usable.diagnostics().front().message,
                                           "Give the folder that holds source.properties of an Android NDK r" +
                                               std::to_string(script::kMinNdkMajor) + " or newer."));
                }
            }
        } else if (label == "ask_user") {
            if (!v.is_string() || (v.as_string() != "install" && v.as_string() != "remove")) {
                status.add(agent_error("E_FIELD_RANGE", "android_tools: ask_user is \"install\" or \"remove\"", {}));
            } else if (v.as_string() == "remove" && script::android_tools_state().editor_copy.empty()) {
                status.add(agent_error("E_FIELD_RANGE", "android_tools: there is no copy installed by EchoConstruct to remove",
                                       "Tools found elsewhere on the computer are the user's own; the editor never deletes them."));
            }
        } else {
            const bool known = std::ranges::any_of(kFields, [&](const ToolsField& f) { return f.label == label; });
            status.add(known ? agent_error("E_FIELD_READ_ONLY", "android_tools: " + label + " is read only; the settable fields are chosen_folder and ask_user", {})
                             : agent_error("E_FIELD_UNKNOWN", "android_tools: no field " + label + "; describe {kind:\"android_tools\"} lists them", {}));
        }
    }
    if (!status.ok() || dry_run || !fields.is_object()) return status;
    for (std::size_t i = 0; i < fields.keys().size(); ++i) {
        const std::string& label = fields.keys()[i];
        const std::string& value = fields.items()[i].as_string();
        if (label == "chosen_folder") {
            const Result<std::filesystem::path> saved = script::save_chosen_ndk_folder(home, folder_of(value));
            for (const Diagnostic& d : saved.diagnostics()) status.add(agent_error("E_FIELD_RANGE", "android_tools: " + d.message, {}));
        } else if (value == "install") {
            script::request_android_tools_offer();
        } else {
            script::request_android_tools_removal();
        }
    }
    return status;
}

}  // namespace echo::agent
