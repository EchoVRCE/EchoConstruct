#include <ui/inherited_list.hpp>

#include <echo/importers/carry.hpp>

namespace echo::ui {
namespace {

std::string count_of(std::size_t n, const char* one, const char* many) {
    return std::to_string(n) + " " + (n == 1 ? one : many);
}

constexpr std::string_view kTemplatePrefix = "template:";

}  // namespace

InheritedList inherited_list(const EditorSession& session, std::span<const kits::Kit> kits, std::span<const u64> sound_owners) {
    InheritedList out;
    const std::string& lighting = session.lighting_source();
    out.source = lighting.starts_with(kTemplatePrefix)
                     ? "the source level of the " + lighting.substr(kTemplatePrefix.size()) + " template"
                     : lighting;
    if (out.source.empty()) out.source = session.settings().level_name;

    const model::Document&        doc = session.document();
    const persist::KitMembership  members = persist::kit_membership(doc, kits);
    out.unresolved_kits = members.unresolved;
    const persist::InheritedSound kinds[] = {persist::InheritedSound::Emitters, persist::InheritedSound::Ambient};
    for (std::size_t i = 0; i < out.sounds.size(); ++i) {
        const persist::SoundRows rows = persist::sound_rows(doc, members, kinds[i], sound_owners);
        out.sounds[i] = {kinds[i], rows.inherited.size(), rows.from_kits, rows.needed_by_game};
    }
    out.sound_volumes = persist::sound_volume_count(doc);
    for (const model::CarriedFile& f : session.carried().files) {
        const model::CarriedRole role = importers::carried_rule(f.type_name).role;
        if (role == model::CarriedRole::Navigation) ++out.navigation_files;
        if (role == model::CarriedRole::ObjectSettings) ++out.object_settings_tables;
    }
    return out;
}

std::string inherited_heading(const InheritedList& list) { return "Inherited from " + list.source; }

std::string sound_sentence(const InheritedSoundCount& c) {
    const bool emitters = c.which == persist::InheritedSound::Emitters;
    std::string s = emitters ? count_of(c.inherited, "sound emitter", "sound emitters")
                             : count_of(c.inherited, "ambient sound", "ambient sounds");
    s += " came with the level you started from.";
    if (c.from_kits != 0) s += " " + std::to_string(c.from_kits) + " more belong to kits you added and stay.";
    if (c.needed_by_game != 0) {
        s += " " + std::to_string(c.needed_by_game) + " more stay because the game needs them to load the level.";
    }
    return s;
}

std::string volumes_sentence(const InheritedList& list) {
    if (!list.sound_volumes) return "The sound volumes could not be counted because the level's scene file could not be read.";
    return count_of(*list.sound_volumes, "sound volume", "sound volumes") + " came with the level you started from.";
}

std::string navigation_sentence(const InheritedList& list) {
    return "Bot navigation: " + count_of(list.navigation_files, "file", "files")
           + " came with the level you started from. Bots keep its routes, also where you moved walls.";
}

std::string object_settings_sentence(const InheritedList& list) {
    return "Object settings: " + count_of(list.object_settings_tables, "table", "tables")
           + ". They stay as the source level made them; the editor does not change them.";
}

std::string unresolved_kits_sentence(const InheritedList& list) {
    if (list.unresolved_kits.empty()) return {};
    std::string keys;
    for (const std::string& k : list.unresolved_kits) keys += (keys.empty() ? "" : ", ") + k;
    return "The kit file for " + keys + " could not be read, so its sounds cannot be told apart from the inherited ones "
           "and Remove is off. Put the kit file back in the kits folder and reopen the level.";
}

InheritedPanelState::Stamp InheritedPanelState::stamp_of(const EditorController& c) {
    return {c.session().generation(), c.counters().publishes};
}

InheritedPanelState::RefusalStamp InheritedPanelState::refusal_stamp_of(const EditorController& c) {
    return {stamp_of(c), c.counters().side_edits};
}

const InheritedList& InheritedPanelState::list(const EditorController& c, std::span<const kits::Kit> kits) {
    const Stamp now = stamp_of(c);
    if (built_ != now || built_with_ != kits.data()) {
        list_ = inherited_list(c.session(), kits, c.sound_owners());
        built_ = now;
        built_with_ = kits.data();
        ++builds_;
    }
    return list_;
}

void InheritedPanelState::remember(const Status& status, const EditorController& c) {
    refusal_.clear();
    for (const Diagnostic& d : status.diagnostics()) {
        if (d.severity == Severity::Blocking) refusal_ = d.message;
    }
    refusal_stamp_ = refusal_stamp_of(c);
}

const std::string& InheritedPanelState::refusal(const EditorController& c) {
    if (!refusal_.empty() && refusal_stamp_of(c) != refusal_stamp_) refusal_.clear();
    return refusal_;
}

}  // namespace echo::ui
