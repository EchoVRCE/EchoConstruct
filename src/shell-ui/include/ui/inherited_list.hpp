#pragma once
// FROMSCRATCH IH (FROMSCRATCH_PLAN §10.7): what the open level carries from the level it was made from,
// as the Level Rules panel lists it. Kept out of the panel so a test reads the same sentences.
#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <echo/document-model/kit.hpp>
#include <echo/persistence/inherited.hpp>
#include <ui/controller.hpp>
#include <ui/session.hpp>

namespace echo::ui {

struct InheritedSoundCount {
    persist::InheritedSound which{};
    std::size_t             inherited{};
    std::size_t             from_kits{};
    std::size_t             needed_by_game{};
};

struct InheritedList {
    std::string                        source;              // "mpl_arena_a", or how a template names it
    std::array<InheritedSoundCount, 2> sounds{};            // emitters, ambient
    std::optional<u32>                 sound_volumes;       // nullopt: the scene file could not be read
    std::vector<std::string>           unresolved_kits;     // kit keys on the level with no readable kit
    std::size_t                        navigation_files{};
    std::size_t                        object_settings_tables{};
};

InheritedList inherited_list(const EditorSession&, std::span<const kits::Kit>, std::span<const u64> sound_owners);

// The panel's sentences, one per row, in the order it shows them.
std::string inherited_heading(const InheritedList&);
std::string sound_sentence(const InheritedSoundCount&);
std::string volumes_sentence(const InheritedList&);
std::string navigation_sentence(const InheritedList&);
std::string object_settings_sentence(const InheritedList&);
// Empty when every kit on the level could be read.
std::string unresolved_kits_sentence(const InheritedList&);

// What the panel keeps between frames. Building the list decodes the stored scene, so it is rebuilt only
// after an edit, undo, redo or level change; a refusal is shown until the next of those.
class InheritedPanelState {
public:
    const InheritedList& list(const EditorController&, std::span<const kits::Kit>);
    void                 remember(const Status&, const EditorController&);
    const std::string&   refusal(const EditorController&);
    std::size_t          builds() const noexcept { return builds_; }

private:
    struct Stamp {
        u64         level{};
        std::size_t publishes{};
        bool operator==(const Stamp&) const = default;
    };
    // The list depends only on the Document, so rule and label edits leave it built; they still end a refusal.
    struct RefusalStamp {
        Stamp       document;
        std::size_t side_edits{};
        bool operator==(const RefusalStamp&) const = default;
    };
    static Stamp        stamp_of(const EditorController&);
    static RefusalStamp refusal_stamp_of(const EditorController&);

    InheritedList        list_;
    std::optional<Stamp> built_;
    const kits::Kit*     built_with_{};   // the kits can be made while the level is open
    std::string          refusal_;
    RefusalStamp         refusal_stamp_;
    std::size_t          builds_{};
};

}  // namespace echo::ui
