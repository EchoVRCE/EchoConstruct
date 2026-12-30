#pragma once
// The Library's starred props and the last ten placed, per project. View state: never in the document or the
// export, never an undo step. Kept beside the project as <project>.library.tsv, as user prefabs keep
// <project>.prefabs.tsv; prefabs and materials keep their own files and are not copied here.
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <echo/foundation/primitives.hpp>

namespace echo::ui {

// A prop by its level and ids, stable across sessions. The file and the agent spell it <level>/<actor>/<model>, each
// id 16 lower hex digits; nothing else spells it.
struct PropKey {
    std::string level;
    u64         actor{}, model{};
    bool operator==(const PropKey&) const = default;
};
struct PropKeyHash {
    std::size_t operator()(const PropKey& k) const noexcept;
};
std::ostream&          operator<<(std::ostream& out, const PropKey& key);
std::optional<PropKey> parse_prop_key(std::string_view text);   // nullopt: not <level>/<16 hex>/<16 hex>

struct LibraryPick {
    PropKey     key;
    std::string label;   // its name when it was picked, so a list reads without the Content index
};

class PropFavourites {
public:
    static constexpr std::size_t kRecentKept = 10;

    bool                         is_favourite(const PropKey& key) const noexcept;
    bool                         set_favourite(const PropKey& key, std::string_view label, bool on);   // false: no change
    void                         note_used(const PropKey& key, std::string_view label);   // to the front of recent
    std::span<const LibraryPick> favourites() const noexcept { return favourites_; }   // in the order starred
    std::span<const LibraryPick> recent() const noexcept { return recent_; }           // most recent first
    bool empty() const noexcept { return favourites_.empty() && recent_.empty(); }

    void                  write_tsv(std::ostream& out) const;
    static PropFavourites parse(std::string_view tsv);   // unknown or malformed rows are skipped

private:
    std::vector<LibraryPick> favourites_, recent_;
};

std::filesystem::path prop_favourites_path(const std::filesystem::path& project);   // empty for an unsaved project

// The lists of `project`, the open project's path ("" while unsaved). A project seen for the first time is read
// from its file. Every change below is written at once while the project has a path, so the lists survive a crash
// as well as a save and reopen.
const PropFavourites& library_lists(const std::filesystem::path& project);
// The shell, each frame: an unsaved map's lists move to the path it is first saved as (same document generation);
// opening another project instead reads that project's own.
void follow_library_project(const std::filesystem::path& project, u64 document_generation);
bool                  set_favourite(const std::filesystem::path& project, const PropKey& key, std::string_view label, bool on);
void                  note_prop_used(const std::filesystem::path& project, const PropKey& key, std::string_view label);
// Bumped by every change, so a cached view of the lists knows to rebuild.
u64 library_lists_revision() noexcept;

// Must-fail (--library-mutant fav-not-saved): changes stay in memory and the file is never written.
inline bool g_mutant_favourites_not_saved = false;

}  // namespace echo::ui
