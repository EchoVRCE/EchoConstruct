#pragma once
#include <filesystem>
#include <optional>

// CDN_FINAL_AUDIT F2: is a key file inside a git work tree (CDN_UPLOAD_DESIGN §5.5)?
namespace echo::publish {

// The nearest ancestor of `file` that git would call a work tree. Its `.git` is either a directory G, or a file
// "gitdir: <p>" (p relative to the file's folder) naming G. G passes git's is_git_directory: HEAD in G is valid
// ("ref: refs/..." or 40/64 hex, validate_headref), AND `objects/` and `refs` exist in the COMMON dir C, where C =
// the path in G/commondir (relative to G) when that file exists, else G (Rev 2, B1: linked worktrees,
// .git/worktrees/x, and submodules, .git/modules/x, are refused). A `.git` that fails the test is skipped and the walk
// continues upward, as git does. An I/O error while testing (HEAD or commondir unreadable, access denied) counts as a
// repo: fail closed. Reads only; never creates, modifies or deletes anything. Cache: positive and negative verdicts
// for `.git` DIRECTORIES, revalidated by the .git entry's, HEAD's and C's last_write_time; for `.git` FILES only
// positive verdicts are cached (a missing target can appear later without touching the file; Rev 2, m3).
std::optional<std::filesystem::path> git_work_tree_of(const std::filesystem::path& file);

}  // namespace echo::publish
