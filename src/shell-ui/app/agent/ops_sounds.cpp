// The project's own sounds for the assistant: import a WAV, change its settings, delete it. Outside undo, as the
// File menu's imports are (ui/controller.hpp); the sound then plays wherever a game sound's event id is taken.
// Regenerating clashing ids is the one undo step here.
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <ui/controller.hpp>
#include <ui/custom_sounds.hpp>
#include "content.hpp"
#include "json_util.hpp"
#include "op_registry.hpp"
#include "texture_files.hpp"

namespace echo::agent {
namespace {

// The Quest data folder the GUI uses: imports also avoid the Quest stock ids, and Regenerate needs it.
std::filesystem::path quest_data() {
    const ContentServices& services = content_services();
    return services.quest_data ? services.quest_data() : std::filesystem::path{};
}

struct SoundSettings {
    std::optional<f32>  volume_db;
    std::optional<bool> positional_3d;
    std::optional<f32>  max_distance_m;
    std::optional<bool> loop;
};

Result<SoundSettings> settings_of(const Json& args, const std::string& op) {
    const auto refused = [&](const std::string& what) {
        return Result<SoundSettings>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": " + what)});
    };
    SoundSettings s;
    if (args.find("volume_db")) {
        if (!args["volume_db"].is_number()) return refused("`volume_db` is a number of dB, -48 to 12");
        s.volume_db = static_cast<f32>(args["volume_db"].as_number());
    }
    if (args.find("mode")) {
        const std::string mode = args["mode"].is_string() ? args["mode"].as_string() : std::string();
        if (mode != "2d" && mode != "3d") return refused("`mode` is \"2d\" (heard the same everywhere) or \"3d\" (from where it plays)");
        s.positional_3d = mode == "3d";
    }
    if (args.find("max_distance")) {
        if (!args["max_distance"].is_number()) return refused("`max_distance` is metres, 1 to 500");
        s.max_distance_m = static_cast<f32>(args["max_distance"].as_number());
    }
    if (args.find("loop")) {
        if (!args["loop"].is_bool()) return refused("`loop` is true or false");
        s.loop = args["loop"].as_bool();
    }
    return s;
}

Result<std::string> name_of(const Json& args, const std::string& op) {
    if (!args["name"].is_string() || args["name"].as_string().empty()) {
        return Result<std::string>(std::vector<Diagnostic>{agent_error("E_ARGS", op + ": `name` is the project sound's name")});
    }
    return args["name"].as_string();
}

OpResult sound_value(const ui::CustomSound& s) {
    Json value = Json::object();
    value.set("name", s.name);
    value.set("event", s.name);
    set_id(value, "event_id", HexKey(s.ids.event, foundation::k0xHex8), IdKind::Sound);
    value.set("volume_db", static_cast<double>(s.volume_db));
    value.set("mode", s.positional_3d ? "3d" : "2d");
    value.set("max_distance", static_cast<double>(s.max_distance_m));
    value.set("loop", s.loop);
    OpResult result;
    result.value_json = value.dump();
    return result;
}

// sound.import {file, name?, volume_db?, mode?, max_distance?, loop?}
Result<OpResult> run_import(OpContext& ctx, const Json& args) {
    if (!args["file"].is_string()) return failed("E_ARGS", "sound.import: `file` is the full path of a .wav file");
    Result<SoundSettings> settings = settings_of(args, "sound.import");
    if (!settings.has_value()) return failed_from(settings);
    const std::string name = args["name"].is_string() ? args["name"].as_string() : std::string();
    const Result<std::filesystem::path> file = checked_local_path(args["file"].as_string(), "file");
    if (!file.ok()) return failed_from(file);
    if (ctx.dry_run) return OpResult{};
    Result<const ui::CustomSound*> imported = ctx.shell.import_custom_sound(file.value(), name, quest_data());
    if (!imported.has_value()) return failed_from(imported);
    const SoundSettings& s = settings.value();
    const std::string made = imported.value()->name;
    if (s.volume_db || s.positional_3d || s.max_distance_m || s.loop) {
        Result<bool> set = ctx.shell.set_custom_sound(made, s.volume_db, s.positional_3d, s.max_distance_m, s.loop);
        if (!set.has_value()) {
            // The import is kept out of a half-applied state: the settings were refused, so the sound goes too.
            (void)ctx.shell.delete_custom_sound(made);
            return failed_from(set);
        }
    }
    return sound_value(*ctx.shell.session().custom_sounds().find(made));
}

// sound.set {name, volume_db?, mode?, max_distance?, loop?}
Result<OpResult> run_set(OpContext& ctx, const Json& args) {
    Result<std::string> name = name_of(args, "sound.set");
    if (!name.has_value()) return failed_from(name);
    Result<SoundSettings> settings = settings_of(args, "sound.set");
    if (!settings.has_value()) return failed_from(settings);
    const ui::CustomSound* sound = ctx.shell.session().custom_sounds().find(name.value());
    if (sound == nullptr) return failed("E_TARGET_UNKNOWN", "sound.set: this project has no sound named '" + name.value() + "'");
    if (ctx.dry_run) return sound_value(*sound);
    const SoundSettings& s = settings.value();
    Result<bool> set = ctx.shell.set_custom_sound(name.value(), s.volume_db, s.positional_3d, s.max_distance_m, s.loop);
    if (!set.has_value()) return failed_from(set);
    return sound_value(*ctx.shell.session().custom_sounds().find(name.value()));
}

// sound.delete {name}
Result<OpResult> run_delete(OpContext& ctx, const Json& args) {
    Result<std::string> name = name_of(args, "sound.delete");
    if (!name.has_value()) return failed_from(name);
    if (ctx.shell.session().custom_sounds().find(name.value()) == nullptr) {
        return failed("E_TARGET_UNKNOWN", "sound.delete: this project has no sound named '" + name.value() + "'");
    }
    if (!ctx.dry_run) {
        Result<bool> deleted = ctx.shell.delete_custom_sound(name.value());
        if (!deleted.has_value()) return failed_from(deleted);
    }
    Json value = Json::object();
    value.set("deleted", name.value());
    OpResult result;
    result.value_json = value.dump();
    return result;
}

// sounds.regenerate_ids {name?}
Result<OpResult> run_regenerate_ids(OpContext& ctx, const Json& args) {
    std::optional<std::string> name;
    if (args.find("name")) {
        Result<std::string> given = name_of(args, "sounds.regenerate_ids");
        if (!given.has_value()) return failed_from(given);
        if (ctx.shell.session().custom_sounds().find(given.value()) == nullptr) {
            return failed("E_TARGET_UNKNOWN", "sounds.regenerate_ids: this project has no sound named '" + given.value() + "'");
        }
        name = given.value();
    }
    if (ctx.dry_run) return OpResult{};
    Result<ui::SoundIdRegen> regen = ctx.shell.regenerate_custom_sound_ids(name, quest_data());
    if (!regen.has_value()) return failed_from(regen);
    Json changes = Json::array();
    for (const ui::SoundIdChange& c : regen.value().changes) {
        Json change = Json::object();
        change.set("sound", c.sound);
        change.set("role", c.role);
        change.set("changed", true);
        changes.push(std::move(change));
    }
    Json references = Json::array();
    for (const ui::SoundRefChange& r : regen.value().references) {
        Json reference = Json::object();
        reference.set("where", r.where);
        reference.set("sound", r.sound);
        references.push(std::move(reference));
    }
    Json value = Json::object();
    value.set("changes", std::move(changes));
    value.set("references", std::move(references));
    OpResult result;
    result.value_json = value.dump();
    return result;
}

void add_op(std::string name, std::string signature, std::string summary, std::string example,
            Result<OpResult> (*run)(OpContext&, const Json&), bool undoable = false) {
    OpDef op;
    op.name      = std::move(name);
    op.signature = std::move(signature);
    op.summary   = std::move(summary);
    op.examples  = {std::move(example)};
    op.undoable  = undoable;
    op.run       = run;
    register_op(std::move(op));
}

const bool registered = [] {
    add_op("sound.import", R"(sound.import {file, name?, volume_db?, mode?:"2d"|"3d", max_distance?, loop?})",
           "Imports a WAV file (up to 60 s) as a sound of this project, copied beside the saved project; it exports in the map's "
           "own sound bank. The name (letters, digits, _; default the file name) is its event everywhere a game sound's is: "
           "ambient sounds, Play Sound script nodes. volume_db -48..12 (0), mode 2d|3d (2d), max_distance 1..500 m when 3d (30), "
           "loop (false). Not an undo step. Returns {name, event, event_id}.",
           R"({"op":"sound.import","file":"C:/scream.wav","name":"scream","mode":"3d","max_distance":40})", run_import);
    add_op("sound.set", R"(sound.set {name, volume_db?, mode?:"2d"|"3d", max_distance?, loop?})",
           "Changes a project sound's settings; what is not given stays. Not an undo step.",
           R"({"op":"sound.set","name":"scream","volume_db":-6,"loop":false})", run_set);
    add_op("sound.delete", "sound.delete {name}",
           "Deletes a project sound; objects that play it then play nothing and are flagged. Its WAV copy goes at the next save. "
           "Not an undo step.",
           R"({"op":"sound.delete","name":"scream"})", run_delete);
    add_op("sounds.regenerate_ids", "sounds.regenerate_ids {name?}",
           "Gives the project sound `name` (every project sound when omitted) new ids for each id that clashes with a PC or Quest "
           "game bank's, and the project's bank a new id if it clashes; every ambient sound, script sound setting and script that "
           "plays a changed sound is updated with it, in one undo step (not undoable after the project is saved and reopened). Needs "
           "the Quest data folder. The Quest export stops on a clash and names this op. A sound already clear changes nothing. "
           "Returns {changes:[{sound, role, changed}], references:[{where, sound}]}.",
           R"({"op":"sounds.regenerate_ids","name":"scream"})", run_regenerate_ids, true);
    return true;
}();

}  // namespace
}  // namespace echo::agent
