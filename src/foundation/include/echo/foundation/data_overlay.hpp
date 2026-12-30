#pragma once
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <echo/foundation/primitives.hpp>

namespace echo {

// A sparse data folder in the corpus's own layout (a Quest level's stage) laid over the corpus. While one is set,
// a read of `corpus_root / <type> / <file>` through data_file resolves like this: the level's own files (keyed by
// level_hash) come from files_root only, so a type the stage lacks reads as missing instead of as the PC twin's
// file; any other file comes from files_root when it is there, else from the corpus. Other corpora are untouched.
struct DataOverlay {
    std::filesystem::path corpus_root;
    std::filesystem::path files_root;
    u64                   level_hash{};
    bool operator==(const DataOverlay&) const = default;
};

// Replaces the overlay (nullopt removes it) and zeroes data_overlay_reads.
void                       set_data_overlay(std::optional<DataOverlay>);
std::optional<DataOverlay> data_overlay();

// <root>/<type>/<name>.bin when it exists, else 0x<HASH>.bin, else the file whose name hashes to `hash` (Setup keeps
// some game files under their names, so an empty `name` finds them too), with the root chosen by the overlay rule
// above. With none of them there, the 0x<HASH>.bin path is returned.
std::filesystem::path data_file(const std::filesystem::path& corpus, std::string_view type_folder, std::string_view name, u64 hash);
// Every .bin file of <corpus>/<type>, an overlay file replacing the corpus file of the same name; sorted.
std::vector<std::filesystem::path> data_folder_files(const std::filesystem::path& corpus, std::string_view type_folder);
// The key a corpus file or folder is named by: a 0x<16 hex digits> stem is the hash itself, any other stem is rad_hash'd.
u64 data_name_key(std::string_view stem);
// Every file of `dir` (<corpus>/<folder>) by the data_name_key of its stem, the first of two same-keyed files kept. While
// the overlay lies over that corpus, the files_root folders of the same key (a stage names a hex corpus folder by its
// type name) are laid over it as data_folder_files does: their files replace the corpus's and the level's own file
// comes from them only. `named` counts the files keyed by a hashed name.
std::unordered_map<u64, std::filesystem::path> data_folder_index(const std::filesystem::path& dir, std::size_t* named = nullptr);

// One opener's hold on the overlay. install lays an overlay over the process's reads and remembers the one it
// replaced; release, and the destructor, put that one back unless another holder has replaced the overlay since.
// So opening a second level (the unedited copy a bake compares against) never strips the open level's overlay.
class DataOverlayClaim {
public:
    DataOverlayClaim() = default;
    DataOverlayClaim(DataOverlayClaim&& other) noexcept;
    DataOverlayClaim& operator=(DataOverlayClaim&& other) noexcept;
    ~DataOverlayClaim();

    void                              install(DataOverlay overlay);
    void                              release();
    const std::optional<DataOverlay>& installed() const noexcept { return mine_; }

private:
    std::optional<DataOverlay> mine_;
    std::optional<DataOverlay> before_;
};

// Per type folder, how many resolutions went to the overlay's files_root since it was set.
std::map<std::string, std::size_t, std::less<>> data_overlay_reads();

}  // namespace echo
