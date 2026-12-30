#include <echo/publish/git_tree.hpp>

#include <windows.h>

#include <atomic>
#include <cctype>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <echo/foundation/work_counters.hpp>

namespace echo::publish {
namespace fs = std::filesystem;

namespace detail {
std::atomic<unsigned long long> g_git_head_reads{0};
// Test counter for GIT-CACHE: how many times a HEAD file has been opened and read.
unsigned long long git_head_reads() noexcept { return g_git_head_reads.load(); }
}  // namespace detail

namespace {

enum class Presence { Missing, File, Directory, Error };

struct Probe {
    Presence presence = Presence::Missing;
    FILETIME written{};
};

bool absent_error(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_INVALID_NAME ||
           error == ERROR_BAD_NETPATH || error == ERROR_BAD_NET_NAME || error == ERROR_NOT_READY ||
           error == ERROR_DIRECTORY;
}

Probe probe(const fs::path& path) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
        return {absent_error(GetLastError()) ? Presence::Missing : Presence::Error, {}};
    return {(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? Presence::Directory : Presence::File, data.ftLastWriteTime};
}

enum class ReadState { Ok, Missing, Error };

// Small control files only (HEAD, commondir, a gitfile); git itself reads at most a few hundred bytes of HEAD.
ReadState read_small(const fs::path& path, std::string& out) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return absent_error(GetLastError()) ? ReadState::Missing : ReadState::Error;
    char  buffer[4096];
    DWORD got = 0;
    const BOOL read = ReadFile(file, buffer, sizeof buffer, &got, nullptr);
    CloseHandle(file);
    if (!read) return ReadState::Error;
    out.assign(buffer, got);
    return ReadState::Ok;
}

void trim_trailing(std::string& text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.pop_back();
}

bool hex_prefix(std::string_view text, std::size_t length) {
    if (text.size() < length) return false;
    for (std::size_t i = 0; i < length; ++i)
        if (!std::isxdigit(static_cast<unsigned char>(text[i]))) return false;
    return true;
}

// git's validate_headref: "ref:" then optional spaces then "refs/", or a 40/64 hex object id at the start.
bool valid_headref(std::string_view head) {
    if (head.starts_with("ref:")) {
        std::string_view ref = head.substr(4);
        while (!ref.empty() && std::isspace(static_cast<unsigned char>(ref.front()))) ref.remove_prefix(1);
        if (ref.starts_with("refs/")) return true;
    }
    return hex_prefix(head, 64) || hex_prefix(head, 40);
}

fs::path resolve_from(const fs::path& base, std::string text) {
    trim_trailing(text);
    fs::path target(std::u8string(text.begin(), text.end()));
    return (target.is_absolute() ? target : base / target).lexically_normal();
}

enum class Verdict { NotRepo, Repo };

struct Stamps {
    FILETIME entry{}, head{}, commondir{}, common{};
    bool operator==(const Stamps& o) const {
        const auto same = [](const FILETIME& a, const FILETIME& b) {
            return a.dwLowDateTime == b.dwLowDateTime && a.dwHighDateTime == b.dwHighDateTime;
        };
        return same(entry, o.entry) && same(head, o.head) && same(commondir, o.commondir) && same(common, o.common);
    }
};

// The stamps say whether the inputs of a verdict may have changed, without reading any file.
Stamps stamps_of(const fs::path& entry, const fs::path& gitdir, const fs::path& common) {
    return {probe(entry).written, probe(gitdir / L"HEAD").written, probe(gitdir / L"commondir").written, probe(common).written};
}

struct Common {
    ReadState state = ReadState::Ok;
    fs::path  dir;
};

// The common dir: the path in G/commondir (relative to G), else G itself.
Common common_dir_of(const fs::path& gitdir) {
    if (perf::mutant("git-no-commondir")) return {ReadState::Ok, gitdir};
    std::string text;
    switch (read_small(gitdir / L"commondir", text)) {
    case ReadState::Missing: return {ReadState::Ok, gitdir};
    case ReadState::Error: return {ReadState::Error, gitdir};
    case ReadState::Ok: break;
    }
    return {ReadState::Ok, resolve_from(gitdir, std::move(text))};
}

// git's is_git_directory(G): a valid HEAD in G, and objects and refs in the common dir.
Verdict test_gitdir(const fs::path& gitdir, const Common& common) {
    std::string head;
    ++detail::g_git_head_reads;
    switch (read_small(gitdir / L"HEAD", head)) {
    case ReadState::Missing: return Verdict::NotRepo;
    case ReadState::Error: return Verdict::Repo;
    case ReadState::Ok: break;
    }
    if (!valid_headref(head)) return Verdict::NotRepo;
    if (common.state == ReadState::Error) return Verdict::Repo;
    for (const wchar_t* required : {L"objects", L"refs"}) {
        const Presence p = probe(common.dir / required).presence;
        if (p == Presence::Error) return Verdict::Repo;
        if (p == Presence::Missing) return Verdict::NotRepo;
    }
    return Verdict::Repo;
}

struct CacheEntry {
    Verdict  verdict = Verdict::NotRepo;
    fs::path gitdir, common;
    Stamps   stamps;
};

constexpr std::size_t kCacheLimit = 256;
std::mutex                                   g_cache_mutex;
std::unordered_map<std::wstring, CacheEntry> g_cache;

std::optional<CacheEntry> cached(const fs::path& entry) {
    std::lock_guard lock(g_cache_mutex);
    const auto it = g_cache.find(entry.native());
    if (it == g_cache.end()) return std::nullopt;
    return it->second;
}

bool still_valid(const fs::path& entry, const std::optional<CacheEntry>& hit) {
    return hit && hit->stamps == stamps_of(entry, hit->gitdir, hit->common);
}

void remember(const fs::path& entry, CacheEntry value) {
    std::lock_guard lock(g_cache_mutex);
    if (g_cache.size() >= kCacheLimit) g_cache.clear();
    g_cache[entry.native()] = std::move(value);
}

void forget(const fs::path& entry) {
    std::lock_guard lock(g_cache_mutex);
    g_cache.erase(entry.native());
}

unsigned long long ticks(const FILETIME& t) { return (static_cast<unsigned long long>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

// Racy stamps (git's "racily clean" problem): a write within the clock's granularity of the last one can leave a
// directory's time unchanged, so a verdict whose inputs changed in the last 2 s is not cached.
bool racy(const Stamps& s) {
    FILETIME now_time;
    GetSystemTimeAsFileTime(&now_time);
    const unsigned long long window = 2ull * 10'000'000ull, now = ticks(now_time);
    for (const FILETIME* t : {&s.entry, &s.head, &s.commondir, &s.common})
        if (ticks(*t) + window > now) return true;
    return false;
}

// Stamps are taken before the test, so a change made while testing shows up as a stale entry on the next call.
CacheEntry evaluate(const fs::path& entry, const fs::path& gitdir) {
    const Common common = common_dir_of(gitdir);
    const Stamps stamps = stamps_of(entry, gitdir, common.dir);
    return {test_gitdir(gitdir, common), gitdir, common.dir, stamps};
}

// A `.git` directory: positive and negative verdicts are cached.
Verdict test_git_directory(const fs::path& entry) {
    if (const auto hit = cached(entry); still_valid(entry, hit)) return hit->verdict;
    CacheEntry fresh = evaluate(entry, entry);
    const Verdict verdict = fresh.verdict;
    if (!racy(fresh.stamps)) remember(entry, std::move(fresh));
    return verdict;
}

// A `.git` file: "gitdir: <path>". Only positive verdicts are cached: its target can appear later without the file
// changing, and a cached "no" would then hide a real repository (Rev 2, m3).
Verdict test_git_file(const fs::path& entry) {
    if (const auto hit = cached(entry); still_valid(entry, hit)) return hit->verdict;
    forget(entry);
    std::string text;
    switch (read_small(entry, text)) {
    case ReadState::Missing: return Verdict::NotRepo;
    case ReadState::Error: return Verdict::Repo;
    case ReadState::Ok: break;
    }
    constexpr std::string_view kPrefix = "gitdir: ";
    if (!text.starts_with(kPrefix)) return Verdict::NotRepo;
    const fs::path gitdir = resolve_from(entry.parent_path(), text.substr(kPrefix.size()));
    const Probe target = probe(gitdir);
    if (target.presence == Presence::Error) return Verdict::Repo;
    if (target.presence != Presence::Directory) return Verdict::NotRepo;
    CacheEntry fresh = evaluate(entry, gitdir);
    const Verdict verdict = fresh.verdict;
    if (verdict == Verdict::Repo && !racy(fresh.stamps)) remember(entry, std::move(fresh));
    return verdict;
}

}  // namespace

std::optional<fs::path> git_work_tree_of(const fs::path& file) {
    std::error_code ec;
    fs::path        full = fs::absolute(file, ec);
    if (fs::path resolved = fs::weakly_canonical(full, ec); !ec) full = std::move(resolved);
    for (fs::path dir = full.parent_path(); !dir.empty(); dir = dir.parent_path()) {
        const fs::path entry = dir / L".git";
        const Presence presence = probe(entry).presence;
        if (presence == Presence::Error) return dir;
        if (presence != Presence::Missing) {
            if (perf::mutant("git-any-dot-git")) return dir;
            const Verdict verdict = presence == Presence::Directory ? test_git_directory(entry) : test_git_file(entry);
            if (verdict == Verdict::Repo) return dir;
        }
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

}  // namespace echo::publish
