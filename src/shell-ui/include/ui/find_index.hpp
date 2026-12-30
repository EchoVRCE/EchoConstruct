#pragma once
// W4-FIND (LY-16): one index over every name a user can look for (object names, model names, material names, event
// names), built when Find and replace opens and rebuilt only when the document, the labels, the event registry or
// the view state change. A query is a plain-text, case-insensitive substring scan over it: O(entries), on a
// keystroke, never per frame. Hidden and locked objects are indexed too, tagged.
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::ui {

class EditorController;

enum class FindKind : u8 { Name, Model, Material, Event };
enum class FindScope : u8 { All, Names, Models, Materials, Events };

std::string_view find_kind_noun(FindKind) noexcept;   // "Name", "Model", "Material", "Event"
std::string_view find_scope_noun(FindScope) noexcept;
bool             scope_takes(FindScope, FindKind) noexcept;

struct FindEntry {
    FindKind    kind{FindKind::Name};
    ActorId     actor{};
    u32         slot{};       // a material's slot on the actor's model
    std::string text;         // the name as the editor shows it
    std::string folded;       // `text` in lower case
    std::string object;       // the ObjectRef label of the object the name belongs to
    std::string field;        // where on the object: "Name", "Model", "Material slot 2", "Enter event"
    std::string why_not;      // non-empty: find only, and why
    bool        hidden{}, locked{};
};

struct FindIndex {
    struct Key {
        const void* document{};
        std::size_t publishes{}, resets{};
        u64         labels{}, view{};
        std::size_t events{};
        bool operator==(const Key&) const = default;
    };
    Key                    key;
    std::vector<FindEntry> entries;
};

struct FindHit {
    const FindEntry* entry{};
    bool             replaceable() const noexcept { return entry != nullptr && entry->why_not.empty(); }
};

FindIndex build_find_index(const EditorController&);
// The index for the controller's current state: rebuilt only when its key moved.
const FindIndex& find_index(const EditorController&);
u64              find_index_builds() noexcept;   // how many times find_index built, for find.no_rebuild_without_edit

// Hits in index order (level order, then kind). An empty or all-space query has none. Plain text: `*`, `.` and
// brackets match themselves.
std::vector<FindHit> query(const FindIndex&, std::string_view text, FindScope);

// `text` with every case-insensitive occurrence of `find` replaced by `with`.
std::string replace_plain(std::string_view text, std::string_view find, std::string_view with);

// Batch rename: `pattern` with its run of '#' replaced by the number, zero-padded to the run's length ("Crate ##"
// gives "Crate 01"); a pattern with no '#' gets " <n>" appended. Numbers follow the Scene list order of `ids`.
std::vector<std::pair<ActorId, std::string>> numbered_names(const EditorController&, std::span<const ActorId> ids,
                                                            std::string_view pattern, u32 start);
// The actors of `ids` in the Scene list's order (the Hierarchy tree, depth first); unknown ids are dropped.
std::vector<ActorId> in_scene_order(const EditorController&, std::span<const ActorId> ids);

enum class FindMutant : u8 { None, SkipHidden, PerCallRebuild };
void set_find_mutant(FindMutant) noexcept;

}  // namespace echo::ui
