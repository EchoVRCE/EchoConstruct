#include <ui/names.hpp>
#include <ui/number_flush_hold.hpp>

#include <ui/game_names.hpp>
#include <ui/id_name_snapshot.hpp>
#include <ui/session.hpp>
#include <ui/open_documents.hpp>

#include <echo/document-model/document.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/key_text.hpp>
#include <echo/foundation/planted_text.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/scoped_key_names.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace echo::ui {
namespace {

// "0x0008C4DA8D842133<TAB>ambient.clothirradianceintensity"
bool parse_row(const std::string& line, u64& hash, std::string& name) {
    const std::size_t tab = line.find('\t');
    if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) return false;
    const std::string key = line.substr(0, tab);
    if (key.size() < 3 || key[0] != '0' || (key[1] != 'x' && key[1] != 'X')) return false;
    char* end = nullptr;
    hash = std::strtoull(key.c_str() + 2, &end, 16);
    if (end == nullptr || *end != '\0') return false;
    name = line.substr(tab + 1);
    while (!name.empty() && (name.back() == '\r' || name.back() == '\n')) name.pop_back();
    return !name.empty();
}

// Reads the 16 hex digits after "0x" at `at`, or returns false.
bool parse_hash_at(const std::string& text, std::size_t at, u64& hash) {
    if (at + 18 > text.size()) return false;
    if (text[at] != '0' || (text[at + 1] != 'x' && text[at + 1] != 'X')) return false;
    const char* digits = text.data() + at + 2;
    const auto [stop, error] = std::from_chars(digits, digits + 16, hash, 16);
    return error == std::errc{} && stop == digits + 16;
}

}  // namespace

namespace {

std::vector<MapKeyNamer>& map_key_namers() {
    static std::vector<MapKeyNamer> namers;
    return namers;
}

std::function<DisplayRefs()>& display_source() {
    static std::function<DisplayRefs()> source;
    return source;
}

std::atomic<u64>         g_structure_revision{0};
std::atomic<u64>         g_naming_generation{0};
std::atomic<u64>         g_name_table_epoch{0};
std::atomic<int>         g_number_flush_holds{0};

void names_changed() noexcept {
    if (!perf::mutant("ux2-cached-name-frozen")) g_naming_generation.fetch_add(1, std::memory_order_acq_rel);
}
std::atomic<std::size_t> g_document_walks{0};

std::string map_key_name(const model::Document& doc, u64 hash) {
    for (MapKeyNamer namer : map_key_namers())
        if (std::string name = namer(doc, hash); !name.empty()) return name;
    return {};
}

enum class UnnamedKind : u8 { Actor, ComponentType, Component, Reference, Resource, Id, SigningKey };
constexpr std::array<std::string_view, 7> kUnnamedKindWords{"actor", "component type", "component", "reference",
                                                            "resource", "id", "signing key"};

struct UnnamedNumber {
    UnnamedKind kind{};
    u32         number{};   // from 1
};

template <class T>
bool parse_decimal(std::string_view text, T& out) {
    const auto [stop, error] = std::from_chars(text.data(), text.data() + text.size(), out);
    return !text.empty() && error == std::errc{} && stop == text.data() + text.size();
}

// The kind and number an "unnamed <kind> #<n>" handle spells, whether or not that number was assigned.
std::optional<UnnamedNumber> parse_handle(std::string_view handle) {
    while (!handle.empty() && handle.front() == ' ') handle.remove_prefix(1);
    while (!handle.empty() && handle.back() == ' ') handle.remove_suffix(1);
    constexpr std::string_view kPrefix   = "unnamed ";
    const std::size_t          hash_mark = handle.rfind(" #");
    if (!handle.starts_with(kPrefix) || hash_mark == std::string_view::npos || hash_mark < kPrefix.size())
        return std::nullopt;
    const std::string_view word   = handle.substr(kPrefix.size(), hash_mark - kPrefix.size());
    u32                    number = 0;
    if (!parse_decimal(handle.substr(hash_mark + 2), number) || number == 0) return std::nullopt;
    const auto kind_at = std::find(kUnnamedKindWords.begin(), kUnnamedKindWords.end(), word);
    if (kind_at == kUnnamedKindWords.end()) return std::nullopt;
    return UnnamedNumber{static_cast<UnnamedKind>(kind_at - kUnnamedKindWords.begin()), number};
}

// A name shows only when it reads neither as an id nor as a handle: a table row, a namer's output or an actor's own
// name that is hex, or that reads "unnamed actor #3" (another object's handle), falls through to its own number.
bool showable(std::string_view name) {
    return !name.empty() && (perf::mutant("ux2-trust-names") || (!has_id_token(name) && !parse_handle(name)));
}

bool named_by_table(const NameTable& names, u64 hash) { return showable(names.lookup(hash)); }

std::string known_symbol(const NameTable& names, u64 hash) {
    const std::string_view name = names.lookup(hash);
    if (!showable(name)) return {};
    return names.unconfirmed(hash) ? "~" + std::string(name) : std::string(name);
}

const model::Document* open_document_for(const NameTable& names) {
    const DisplayRefs refs = display_refs();
    return refs.names == &names ? refs.document : nullptr;
}

std::string unnamed_text(UnnamedNumber held) {
    return "unnamed " + std::string(kUnnamedKindWords[static_cast<std::size_t>(held.kind)]) + " #"
         + std::to_string(held.number);
}

// A hash whose number is not on disk yet: it shows with none until the flush that writes it (FWR-97).
std::string unnamed_text(UnnamedKind kind) {
    return "unnamed " + std::string(kUnnamedKindWords[static_cast<std::size_t>(kind)]);
}

// FWR-85: what the project defines (its actors, components and resources) is numbered in the project's table; the
// game's ids (component types, references, and ids the document does not hold: materials, palette types, levels) in
// one per-user table keyed by the id, so a game id reads the same in every project. The kind names the table.
bool game_kind(UnnamedKind kind) {
    if (perf::mutant("ux2-game-ids-per-project")) return false;
    return kind == UnnamedKind::ComponentType || kind == UnnamedKind::Reference || kind == UnnamedKind::Id
           || kind == UnnamedKind::SigningKey;
}

// FWR-85: naming reads the live document and assigns numbers, so it is main-thread only; worker code is handed names
// made there. This file's static initialisation runs on the main thread, and so does an EditorSession built during
// another file's (the app's Shell), which may run first: whichever asks first takes the thread.
std::thread::id naming_thread() {
    static const std::thread::id main_thread = std::this_thread::get_id();
    return main_thread;
}
[[maybe_unused]] const std::thread::id g_naming_thread_taken = naming_thread();
void (*g_off_thread_hook)(std::string_view) = nullptr;

void expect_naming_thread(std::string_view call) {
    const bool on_naming_thread = std::this_thread::get_id() == naming_thread() || perf::mutant("ux2-naming-any-thread");
    if (!on_naming_thread && g_off_thread_hook != nullptr) return g_off_thread_hook(call);
    assert(on_naming_thread && "ui naming is main-thread only (FWR-85)");
}

constexpr std::string_view kNumbersHeader = "echo unnamed numbers 1";

std::atomic<std::size_t> g_number_file_writes{0};

// An exclusive lock on "<table>.lock", for a table other editors write too. It is taken inside one flush and let go
// before that flush returns, and it never waits past kLockWait, so a stalled editor cannot freeze this one (FWR-97).
// The OS drops it when its process ends.
class TableFileLock {
public:
    TableFileLock() = default;
    TableFileLock(const TableFileLock&)            = delete;
    TableFileLock& operator=(const TableFileLock&) = delete;
    ~TableFileLock() { release(); }

    bool held() const noexcept { return handle_ != nullptr; }

    // False when another editor holds it past the bound, or the lock file cannot be opened.
    bool try_acquire(const std::filesystem::path& table) {
        if (held() || table.empty() || perf::mutant("ux2-no-lock")) return true;
#ifdef _WIN32
        std::filesystem::path path = table;
        path += ".lock";
        std::error_code ignored;
        if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ignored);
        HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        const DWORD flags = perf::mutant("ux2-lock-wait") ? LOCKFILE_EXCLUSIVE_LOCK
                                                           : LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY;
        const auto deadline = std::chrono::steady_clock::now() + kLockWait;
        for (;;) {
            OVERLAPPED first_byte{};
            if (::LockFileEx(file, flags, 0, 1, 0, &first_byte)) {
                handle_ = file;
                return true;
            }
            if (::GetLastError() != ERROR_LOCK_VIOLATION || std::chrono::steady_clock::now() >= deadline) break;
            ::Sleep(0);
        }
        ::CloseHandle(file);
        return false;
#else
        return true;
#endif
    }

    void release() noexcept {
#ifdef _WIN32
        if (handle_ == nullptr) return;
        OVERLAPPED first_byte{};
        ::UnlockFileEx(handle_, 0, 1, 0, &first_byte);
        ::CloseHandle(handle_);
        handle_ = nullptr;
#endif
    }

private:
    // Another editor holds it only for its own flush, a read and an append, so a few ms covers a live one.
    static constexpr std::chrono::milliseconds kLockWait{3};

    void* handle_ = nullptr;
};

std::filesystem::path numbers_path(const std::filesystem::path& project) {
    std::filesystem::path path = project;
    path += ".unnamed";
    return path;
}

// How a warning names a project's numbers file: by the project's name, never its path, which may be a user folder.
std::string numbers_shown(const std::filesystem::path& project) {
    return "the unnamed-numbers file of project '" + echo::path_utf8(project.stem()) + "'";
}

// The per-user table of game ids, in the app's per-user folder; empty when there is none.
std::filesystem::path default_game_numbers_file() {
    const std::filesystem::path root = app_data_root();
    return root.empty() ? root : root / "unnamed_ids.txt";
}

// One table of numbers and the file that keeps it. A number is assigned once and never reused or shifted (FWR-79).
// Nothing is erased, so a deleted object's number stays retired and a stale handle names that object, never another.
// A hash that needs a number waits as pending until a flush assigns it and writes its row; only then is it found, so a
// number never shows before it is on disk (FWR-97), and neither an unsaved session nor a crash renumbers anything.
// Rows are "<kind>\t<number>\t<hash>"; the hash is decimal, as the file is data, not display.
class NumberTable {
public:
    const UnnamedNumber* find(u64 hash) const {
        const auto it = numbers_.find(hash);
        return it == numbers_.end() ? nullptr : &it->second;
    }

    std::optional<u64> hash_of(UnnamedNumber handle) const {
        const auto it = hashes_.find(handle_key(handle));
        if (it == hashes_.end()) return std::nullopt;
        return it->second;
    }

    bool pending(u64 hash) const { return pending_hashes_.contains(hash); }
    std::size_t pending_count() const { return pending_.size(); }

    // Queues `hash` for the next flush; until then it has no number.
    void request(u64 hash, UnnamedKind kind) {
        if (!numbers_.contains(hash) && pending_hashes_.insert(hash).second) pending_.emplace_back(hash, kind);
    }

    void clear() {
        numbers_.clear();
        hashes_.clear();
        last_.fill(0);
        pending_.clear();
        pending_hashes_.clear();
        file_.clear();
        has_header_ = false;
        rewrite_    = false;
        known_size_ = 0;
        lock_.release();
    }

    // Replaces the numbers with `file`'s and keeps new ones in it; an empty path keeps them in memory only. `shown` is
    // how a warning names the file and `where` is the warning's path.
    Status load(const std::filesystem::path& file, const std::string& shown, const std::string& where);

    // Numbers the pending hashes and writes their rows in one append; only then are they found. A shared table does it
    // all inside one short hold of its lock, after reading the rows other editors wrote, and lets the lock go before it
    // returns. When the lock stays busy past its bound, or the write fails, they stay pending for the next flush.
    void flush();
    void share() noexcept { shared_ = true; }

    // Replaces `file` with every number (removes it when there are none) and keeps new ones in it.
    std::error_code write(const std::filesystem::path& file);

private:
    static u64 handle_key(UnnamedNumber held) { return static_cast<u64>(held.kind) << 32 | held.number; }

    static void append_row(std::string& out, u64 hash, UnnamedNumber held) {
        out += kUnnamedKindWords[static_cast<std::size_t>(held.kind)];
        out += '\t';
        out += std::to_string(held.number);
        out += '\t';
        out += std::to_string(hash);
        out += '\n';
    }

    // False when the row is malformed or its hash or its number is held already.
    bool restore_row(std::string_view row);
    Status read_file(const std::string& shown, const std::string& where, bool locked);
    // Numbers every pending hash that holds none yet, adds its row to `rows`, and returns the hashes it numbered.
    std::vector<u64> assign_pending(std::string& rows);
    void unassign(const std::vector<u64>& fresh, const std::array<u32, kUnnamedKindWords.size()>& last_before);
    bool persist(const std::string& rows);
    void sync();
    void note_file_size();

    std::unordered_map<u64, UnnamedNumber>    numbers_;
    std::unordered_map<u64, u64>              hashes_;   // handle_key -> hash
    std::array<u32, kUnnamedKindWords.size()> last_{};   // the highest number each kind has used
    std::vector<std::pair<u64, UnnamedKind>>  pending_;   // in the order they were first needed
    std::unordered_set<u64>                   pending_hashes_;
    std::filesystem::path                     file_;
    bool                                      has_header_ = false;
    bool                                      rewrite_    = false;   // replace the file whole, do not append to it
    bool                                      shared_     = false;   // other editors write the file too
    std::uintmax_t                            known_size_ = 0;       // the file's size when this one last read or wrote it
    TableFileLock                             lock_;
};

bool NumberTable::restore_row(std::string_view row) {
    const std::size_t first  = row.find('\t');
    const std::size_t second = first == std::string_view::npos ? first : row.find('\t', first + 1);
    if (second == std::string_view::npos) return false;
    const auto    kind_at = std::find(kUnnamedKindWords.begin(), kUnnamedKindWords.end(), row.substr(0, first));
    UnnamedNumber held{};
    u64           hash = 0;
    if (kind_at == kUnnamedKindWords.end() || !parse_decimal(row.substr(first + 1, second - first - 1), held.number)
        || !parse_decimal(row.substr(second + 1), hash) || held.number == 0)
        return false;
    held.kind = static_cast<UnnamedKind>(kind_at - kUnnamedKindWords.begin());
    if (numbers_.contains(hash) || hashes_.contains(handle_key(held))) return false;
    numbers_.emplace(hash, held);
    hashes_.emplace(handle_key(held), hash);
    u32& last = last_[static_cast<std::size_t>(held.kind)];
    last      = std::max(last, held.number);
    return true;
}

Status NumberTable::load(const std::filesystem::path& file, const std::string& shown, const std::string& where) {
    clear();
    file_ = file;
    if (file.empty()) return {};
    // Held while the file is read, so the torn-row rewrite cannot drop another editor's rows; busy, the rewrite waits
    // for a flush that holds it.
    const bool locked = !shared_ || lock_.try_acquire(file);
    Status     s      = read_file(shown, where, locked);
    lock_.release();
    return s;
}

Status NumberTable::read_file(const std::string& shown, const std::string& where, bool locked) {
    Status s;
    std::ifstream in(file_, std::ios::binary);
    if (!in) return s;   // nothing numbered yet, or a project saved before FWR-79
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    known_size_ = text.size();
    if (text.empty()) return s;
    std::string_view rest = text;
    // The next whole line. A last line with no newline is a row a crash cut short, and it stays in `rest`.
    const auto next_line = [&rest](std::string_view& out) {
        const std::size_t end = rest.find('\n');
        if (end == std::string_view::npos) return false;
        out = rest.substr(0, end);
        if (!out.empty() && out.back() == '\r') out.remove_suffix(1);
        rest.remove_prefix(end + 1);
        return true;
    };
    std::string_view line;
    if (!next_line(line) || line != kNumbersHeader) {
        rewrite_ = true;
        s.add({Severity::Warning, "UI.NAMES.UNNAMED_FORMAT",
               shown + " is not an unnamed-numbers file; objects without a name are numbered afresh", where, {}});
        return s;
    }
    has_header_         = true;
    std::size_t refused = 0;
    while (next_line(line))
        if (!line.empty() && !restore_row(line)) ++refused;
    if (!rest.empty()) {
        // The next append would complete it into a wrong row ("actor 3 12" of "actor 3 1234"), so the file is
        // replaced without it. Its number was never shown: a number is found only once its row is written.
        if (perf::mutant("ux2-accept-torn")) {
            (void)restore_row(rest);
        } else {
            ++refused;
            rewrite_ = true;
            if (locked) flush();
        }
    }
    if (refused != 0)
        s.add({Severity::Warning, "UI.NAMES.UNNAMED_ROWS",
               std::to_string(refused) + " row(s) of " + shown + " were not read; those objects take new numbers", where, {}});
    return s;
}

void NumberTable::flush() {
    if (pending_.empty() && !rewrite_) return;
    if (shared_ && !lock_.try_acquire(file_)) {
        std::string unwritten;
        if (perf::mutant("ux2-number-before-write")) (void)assign_pending(unwritten);
        return;
    }
    if (shared_) sync();
    const auto             last_before = last_;
    std::string            rows;
    const std::vector<u64> fresh = assign_pending(rows);
    if (persist(rows)) {
        names_changed();   // the pending ids show their numbers from now on
    } else {
        unassign(fresh, last_before);
    }
    lock_.release();
}

std::vector<u64> NumberTable::assign_pending(std::string& rows) {
    std::vector<u64> fresh;
    fresh.reserve(pending_.size());
    for (const auto& [hash, kind] : pending_) {
        if (numbers_.contains(hash)) continue;   // another editor numbered it, read by sync()
        const UnnamedNumber held{kind, ++last_[static_cast<std::size_t>(kind)]};
        numbers_.emplace(hash, held);
        hashes_.emplace(handle_key(held), hash);
        append_row(rows, hash, held);
        fresh.push_back(hash);
    }
    pending_.clear();
    pending_hashes_.clear();
    return fresh;
}

// A write failed: the numbers it carried were never on disk, so they were never shown; they wait for the next flush.
void NumberTable::unassign(const std::vector<u64>& fresh, const std::array<u32, kUnnamedKindWords.size()>& last_before) {
    for (const u64 hash : fresh) {
        const auto it = numbers_.find(hash);
        const UnnamedKind kind = it->second.kind;
        hashes_.erase(handle_key(it->second));
        numbers_.erase(it);
        request(hash, kind);
    }
    last_ = last_before;
}

bool NumberTable::persist(const std::string& rows) {
    if (file_.empty() || perf::mutant("ux2-append-off")) return true;
    if (rewrite_) return !write(file_);
    if (rows.empty()) return true;
    g_number_file_writes.fetch_add(1, std::memory_order_relaxed);
    std::ofstream out(file_, std::ios::binary | std::ios::app);
    if (!has_header_) out << kNumbersHeader << '\n';
    out << rows;
    out.close();
    if (!out) {
        rewrite_ = true;   // a failed append may have left a torn row
        return false;
    }
    has_header_ = true;
    note_file_size();
    return true;
}

void NumberTable::note_file_size() {
    std::error_code error;
    const std::uintmax_t size = std::filesystem::file_size(file_, error);
    known_size_               = error ? 0 : size;
}

// Under the lock, before numbering: reads the rows other editors wrote since this one last read or wrote the file, so
// it never hands out a number they hold, and a hash they numbered keeps their number.
void NumberTable::sync() {
    if (file_.empty() || perf::mutant("ux2-no-merge")) return;
    std::error_code      error;
    const std::uintmax_t size = std::filesystem::file_size(file_, error);
    if (error || size == known_size_) return;
    std::ifstream in(file_, std::ios::binary);
    if (!in) return;
    const bool appended = size > known_size_;   // else another editor replaced the file whole: read all of it
    if (appended) {
        in.seekg(static_cast<std::streamoff>(known_size_));
    } else {
        has_header_ = false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string_view  rest = text;
    for (std::size_t end = rest.find('\n'); end != std::string_view::npos; end = rest.find('\n')) {
        std::string_view line = rest.substr(0, end);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line == kNumbersHeader) {
            has_header_ = true;
        } else if (!line.empty()) {
            (void)restore_row(line);   // a row this one holds already is the same row, read back
        }
        rest.remove_prefix(end + 1);
    }
    if (!rest.empty()) rewrite_ = true;   // another editor's crash cut its last row short: this flush drops it
    known_size_ = size;
}

std::error_code NumberTable::write(const std::filesystem::path& file) {
    file_ = file;
    std::error_code error;
    if (numbers_.empty()) {
        std::filesystem::remove(file, error);
    } else {
        std::vector<std::pair<u64, UnnamedNumber>> rows(numbers_.begin(), numbers_.end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return std::pair(a.second.kind, a.second.number) < std::pair(b.second.kind, b.second.number);
        });
        std::string text(kNumbersHeader);
        text += '\n';
        for (const auto& [hash, held] : rows) append_row(text, hash, held);
        if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path(), error);
        error.clear();
        std::filesystem::path temp = file;
        temp += ".tmp";
        g_number_file_writes.fetch_add(1, std::memory_order_relaxed);
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            out << text;
            out.close();
            if (!out) error = std::make_error_code(std::errc::io_error);
        }
        if (!error) std::filesystem::rename(temp, file, error);
        if (error) {
            std::error_code ignored;
            std::filesystem::remove(temp, ignored);
        }
    }
    rewrite_ = static_cast<bool>(error);
    if (!error) {
        has_header_ = !numbers_.empty();
        note_file_size();
    }
    return error;
}

// The project's table and the per-user one. The mutex lets resolve_unnamed() read from any thread; all else is on the
// main thread.
class UnnamedNumbers {
public:
    UnnamedNumbers() { game_.share(); }

    std::optional<UnnamedNumber> find(u64 hash) {
        const std::scoped_lock lock(mutex_);
        if (const UnnamedNumber* held = project_.find(hash)) return *held;
        if (const UnnamedNumber* held = game().find(hash)) return *held;
        return std::nullopt;
    }

    std::optional<u64> hash_of(UnnamedNumber handle) {
        const std::scoped_lock lock(mutex_);
        return (game_kind(handle.kind) ? game() : project_).hash_of(handle);
    }

    // Empty until the flush after the first call has written the number.
    std::optional<UnnamedNumber> assign(u64 hash, UnnamedKind kind) {
        const std::scoped_lock             lock(mutex_);
        const std::optional<UnnamedNumber> held = assign_locked(hash, kind);
        if (perf::mutant("ux2-flush-per-number")) flush_locked();
        return held;
    }

    // Runs walk(assign) under one lock. What it queued is numbered and written by the next flush.
    template <class Walk>
    void assign_all(Walk walk) {
        const std::scoped_lock lock(mutex_);
        walk([this](u64 hash, UnnamedKind kind) { (void)assign_locked(hash, kind); });
        if (perf::mutant("ux2-flush-per-number")) flush_locked();
    }

    void flush() {
        const std::scoped_lock lock(mutex_);
        flush_locked();
    }

    std::size_t pending_count() {
        const std::scoped_lock lock(mutex_);
        return project_.pending_count() + (game_loaded_ ? game_.pending_count() : 0);
    }

    void use_user_file() {
        const std::scoped_lock lock(mutex_);
        opted_in_ = true;
    }

    bool game_in_user_folder() {
        const std::scoped_lock lock(mutex_);
        return !chosen_game_file().empty();
    }

    Status load_project(const std::filesystem::path& project) {
        const std::scoped_lock lock(mutex_);
        project_.flush();   // what is pending, before the table is replaced
        if (project.empty()) return project_.load({}, {}, {});
        return project_.load(numbers_path(project), numbers_shown(project), {});
    }

    std::error_code save_project(const std::filesystem::path& project) {
        const std::scoped_lock lock(mutex_);
        return project_.write(numbers_path(project));
    }

    Status load_game(const std::filesystem::path& file) {
        const std::scoped_lock lock(mutex_);
        if (game_loaded_) game_.flush();
        game_loaded_ = true;
        game_status_ = Status{};
        return game_.load(file, kGameTable, {});
    }

    // The per-user table's load warnings, once; it is read now if it was not yet.
    Status take_game_status() {
        const std::scoped_lock lock(mutex_);
        (void)game();
        Status taken = std::move(game_status_);
        game_status_ = Status{};
        return taken;
    }

    void clear_project() {
        const std::scoped_lock lock(mutex_);
        project_.clear();
    }

    // Writes what is pending, then forgets every number, the per-user table's too, and keeps new ones in memory only.
    void clear() {
        const std::scoped_lock lock(mutex_);
        flush_locked();
        project_.clear();
        game_.clear();
        game_loaded_ = true;
        game_status_ = Status{};
    }

private:
    static constexpr const char* kGameTable = "the per-user table of unnamed ids";   // never its path: a user folder

    NumberTable& game() {
        if (!game_loaded_) {
            game_loaded_ = true;
            game_status_ = game_.load(chosen_game_file(), kGameTable, {});
        }
        return game_;
    }

    // The user's file once the app opts in; until then none, so tests and tools never touch the user's table.
    std::filesystem::path chosen_game_file() const {
        if (!opted_in_ && !perf::mutant("ux2-user-table-default")) return {};
        return default_game_numbers_file();
    }

    // The number held, or empty with the hash queued for the next flush. A project kind numbers in the project's table
    // even when the game's holds the hash (a reference seen before the actor it names); a game kind takes the number
    // the hash already holds, or waits for, in either.
    std::optional<UnnamedNumber> assign_locked(u64 hash, UnnamedKind kind) {
        if (const UnnamedNumber* held = project_.find(hash)) return *held;
        if (!game_kind(kind)) {
            project_.request(hash, kind);
            return std::nullopt;
        }
        if (project_.pending(hash)) return std::nullopt;
        NumberTable& table = game();
        if (const UnnamedNumber* held = table.find(hash)) return *held;
        table.request(hash, kind);
        return std::nullopt;
    }

    void flush_locked() {
        project_.flush();
        if (game_loaded_) game_.flush();
    }

    std::mutex  mutex_;
    NumberTable project_;
    NumberTable game_;
    bool        game_loaded_ = false;
    bool        opted_in_    = false;
    Status      game_status_;
};

UnnamedNumbers& unnamed_numbers() {
    static UnnamedNumbers numbers;
    return numbers;
}

std::filesystem::path g_numbers_project;   // the project the numbers were loaded from or saved to; main thread only

// Where each hash the numbering walks saw appears, by their precedence (the lowest kind), so a hash numbered later
// takes its kind, and so its table, in O(1) and with no document walk (R2-M1). It never shrinks: a removed object's
// kind is still its kind. A hash no walk saw is an "id". Main thread only.
std::unordered_map<u64, UnnamedKind> g_kinds;

void note_kind(u64 hash, UnnamedKind kind) {
    const auto [it, added] = g_kinds.try_emplace(hash, kind);
    if (!added && kind < it->second) it->second = kind;
}

UnnamedKind kind_of(u64 hash) {
    const auto it = g_kinds.find(hash);
    return it == g_kinds.end() ? UnnamedKind::Id : it->second;
}

// visit(hash, kind, own name) for the ids of the actor's components: system, instance name, Symbol64 field values.
template <class Visit>
void visit_components(const model::Actor& actor, const Visit& visit) {
    for (const model::ComponentInstance* component : model::components_in_canonical_order(actor)) {
        visit(static_cast<u64>(component->system), UnnamedKind::ComponentType, std::string_view{});
        visit(static_cast<u64>(component->instance_name), UnnamedKind::Component, std::string_view{});
        for (const auto& [field, value] : model::fields_in_canonical_order(*component))
            if (const Symbol64* symbol = std::get_if<Symbol64>(&value->v))
                visit(static_cast<u64>(*symbol), UnnamedKind::Reference, std::string_view{});
    }
}

template <class Visit>
void visit_resources(const model::Document& doc, const Visit& visit) {
    for (const model::Resource* resource : model::resources_in_canonical_order(doc))
        visit(static_cast<u64>(resource->name), UnnamedKind::Resource, std::string_view{});
}

// Every id the document holds, in canonical order: actor nodeids, then each actor's components, then the resources.
// Counted, so the fw_ux_2 rows see every walk of a whole document.
template <class Visit>
void walk_document(const model::Document& doc, const Visit& visit) {
    g_document_walks.fetch_add(1, std::memory_order_relaxed);
    const std::vector<const model::Actor*> actors = model::actors_in_canonical_order(doc);
    for (const model::Actor* actor : actors)
        visit(static_cast<u64>(actor->nodeid), UnnamedKind::Actor, std::string_view(actor->name));
    for (const model::Actor* actor : actors) visit_components(*actor, visit);
    visit_resources(doc, visit);
}

// The visit that numbers: every id is indexed, and one with no name (no table row, no showable own name) is numbered.
template <class Assign>
auto numbering(const NameTable& names, const Assign& assign) {
    return [&names, &assign](u64 hash, UnnamedKind kind, std::string_view own_name) {
        note_kind(hash, kind);
        if (!named_by_table(names, hash) && !showable(own_name)) assign(hash, kind);
    };
}

// The names that cost a scan to find (a map-key namer's, an actor's own), kept until the next structure edit, so a
// frame that draws the same token again, or each frame of a gizmo drag, does not rescan the document.
class NameCache {
public:
    std::string lookup(const model::Document& doc, u64 hash) {
        const Key key = key_of(doc);
        {
            const std::scoped_lock lock(mutex_);
            refresh(doc, key);
            if (const auto it = names_.find(hash); it != names_.end()) return it->second;
        }
        std::string name = map_key_name(doc, hash);   // unlocked: a namer may display symbols of its own
        const std::scoped_lock lock(mutex_);
        if (!(key_ == key)) return name;
        if (!showable(name))
            if (const auto it = own_.find(hash); it != own_.end()) name = it->second;
        names_.emplace(hash, name);
        return name;
    }

private:
    // The revision moves on every controller structure edit; the vector spans catch a document edited outside it.
    struct Key {
        const model::Document* doc{};
        u64                    revision{};
        const void*            actors{};
        std::size_t            actor_count{};
        const void*            resources{};
        std::size_t            resource_count{};
        bool operator==(const Key&) const = default;
    };

    static Key key_of(const model::Document& doc) {
        return {&doc,           g_structure_revision.load(std::memory_order_acquire), doc.actors.data(), doc.actors.size(),
                doc.resources.data(), doc.resources.size()};
    }

    void refresh(const model::Document& doc, const Key& key) {
        if (built_ && key_ == key) return;
        names_.clear();
        own_.clear();
        for (const model::Actor& actor : doc.actors)
            if (!actor.name.empty()) own_.emplace(static_cast<u64>(actor.nodeid), actor.name);
        key_   = key;
        built_ = true;
    }

    std::mutex                           mutex_;
    Key                                  key_;
    bool                                 built_ = false;
    std::unordered_map<u64, std::string> names_;
    std::unordered_map<u64, std::string> own_;   // actor nodeid -> its own name
};

NameCache& name_cache() {
    static NameCache cache;
    return cache;
}

}  // namespace

bool NameTable::admit(u64 hash, std::string name, bool replace) {
    // The pool stores the hash beside the plaintext, so every entry is self-verifying. A row that
    // does not reproduce under our own rad_hash is not a name we may show.
    if (name.empty() || static_cast<u64>(rad_hash(name)) != hash) {
        ++rejected_;
        return false;
    }
    if (replace) by_hash_.insert_or_assign(hash, std::move(name));
    else by_hash_.try_emplace(hash, std::move(name));
    return true;
}

Status NameTable::load(const std::filesystem::path& path) {
    by_hash_.clear();
    rejected_ = 0;
    from_roster_ = 0;
    roster_.clear();
    from_recovered_ = 0;
    fallback_text_.clear();
    fallback_.clear();
    source_ = path;

    std::ifstream in(path);
    if (!in) {
        Status s;
        s.add({Severity::Warning, "UI.NAMES.MISSING",
               "no symbol pool at '" + echo::path_utf8(path)
                   + "'; objects without a name show as \"unnamed <kind> #n\"",
               echo::path_utf8(path), {}});
        return s;
    }

    std::string line;
    u64         hash = 0;
    std::string name;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        if (!parse_row(line, hash, name)) {
            ++rejected_;
            continue;
        }
        admit(hash, std::move(name));
    }

    Status s;
    if (by_hash_.empty()) {
        s.add({Severity::Warning, "UI.NAMES.EMPTY",
               "the symbol pool at '" + echo::path_utf8(path) + "' verified no rows", echo::path_utf8(path), {}});
    }
    return s;
}

Status NameTable::add_recovered(const std::filesystem::path& path) {
    Status s;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        s.add({Severity::Warning, "UI.NAMES.NORECOVERED",
               "no recovered-name ledger at '" + echo::path_utf8(path) + "'; objects without an engine name keep generated labels",
               echo::path_utf8(path), {}});
        return s;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // Every entry is an object two levels down whose key is its hash; its "name" and "status" are
    // plain string values. Strings are walked with their escapes so a brace inside one is not a
    // brace, and an entry's buckets array holds no string that follows a ':'.
    int         depth = 0;
    std::string last_string, key, name, status;
    u64         entry_hash = 0;
    bool        in_entry = false, after_colon = false;
    for (std::size_t at = 0; at < text.size(); ++at) {
        const char c = text[at];
        if (c == '"') {
            std::string value;
            for (++at; at < text.size() && text[at] != '"'; ++at) {
                if (text[at] == '\\' && at + 1 < text.size()) ++at;
                value += text[at];
            }
            if (in_entry && after_colon) {
                if (key == "name") name = value;
                else if (key == "status") status = value;
            }
            last_string = std::move(value);
            after_colon = false;
        } else if (c == ':') {
            key = last_string;
            after_colon = true;
        } else if (c == '{') {
            ++depth;
            after_colon = false;
            in_entry = depth == 3 && last_string.size() == 18 && parse_hash_at(last_string, 0, entry_hash);
            name.clear();
            status.clear();
        } else if (c == '}') {
            if (in_entry && depth == 3 && (status == "KNOWN" || status == "RECOVERED")
                && admit(entry_hash, std::move(name), false)) {
                ++from_recovered_;
            }
            in_entry = false;
            --depth;
        } else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            after_colon = false;
        }
    }
    if (from_recovered_ == 0) {
        s.add({Severity::Warning, "UI.NAMES.RECOVEREDEMPTY",
               "the recovered-name ledger at '" + echo::path_utf8(path) + "' verified no approved names", echo::path_utf8(path), {}});
    }
    return s;
}

Status NameTable::add_roster(const std::filesystem::path& path) {
    Status s;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        s.add({Severity::Warning, "UI.NAMES.NOROSTER",
               "no recovered-level roster at '" + echo::path_utf8(path)
                   + "'; the 18 levels whose names are not engine symbols cannot be opened",
               echo::path_utf8(path), {}});
        return s;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    // Walk key/value pairs: the most recent "0x…" string is the hash a following "name" belongs to.
    // `"parent_name"` cannot be mistaken for `"name"` because the search token carries its opening
    // quote, and any mis-pairing is rejected by the hash check regardless.
    u64 pending = 0;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t quote = text.find('"', at);
        if (quote == std::string::npos) break;
        const std::size_t close = text.find('"', quote + 1);
        if (close == std::string::npos) break;
        const std::string token = text.substr(quote + 1, close - quote - 1);
        if (token.size() == 18) {
            u64 hash = 0;
            if (parse_hash_at(token, 0, hash)) pending = hash;
        } else if (token == "name" && pending != 0) {
            const std::size_t value_open = text.find('"', close + 1);
            const std::size_t value_close =
                value_open == std::string::npos ? std::string::npos : text.find('"', value_open + 1);
            if (value_close != std::string::npos) {
                if (admit(pending, text.substr(value_open + 1, value_close - value_open - 1))) {
                    ++from_roster_;
                    roster_.insert(pending);
                }
                pending = 0;
            }
        }
        at = close + 1;
    }

    if (from_roster_ == 0) {
        s.add({Severity::Warning, "UI.NAMES.ROSTEREMPTY",
               "the roster at '" + echo::path_utf8(path) + "' verified no names", echo::path_utf8(path), {}});
    }
    return s;
}

std::vector<u64> NameTable::roster_levels() const {
    std::vector<u64> levels(roster_.begin(), roster_.end());
    std::sort(levels.begin(), levels.end());
    return levels;
}

Status NameTable::add_echo_symbols(const std::filesystem::path& path) {
    fallback_text_.clear();
    fallback_.clear();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        Status s;
        s.add({Severity::Warning, "UI.NAMES.ECHO_SYMBOLS_MISSING",
               "no echo-symbols name table at '" + echo::path_utf8(path) + "'; objects only it names show as \"unnamed <kind> #n\"",
               echo::path_utf8(path), {}});
        return s;
    }
    in.seekg(0, std::ios::end);
    fallback_text_.resize(static_cast<std::size_t>(std::max<std::streamoff>(in.tellg(), 0)));
    in.seekg(0, std::ios::beg);
    in.read(fallback_text_.data(), static_cast<std::streamsize>(fallback_text_.size()));
    fallback_text_.resize(static_cast<std::size_t>(in.gcount()));

    // "0x<16 hex>\t<name>\t<flag>\n", flag "~" for an UNCONFIRMED spelling.
    const std::string_view text(fallback_text_);
    std::size_t line_start = 0;
    while (line_start < text.size()) {
        std::size_t line_end = text.find('\n', line_start);
        if (line_end == std::string_view::npos) line_end = text.size();
        std::string_view line = text.substr(line_start, line_end - line_start);
        const std::size_t offset = line_start;
        line_start = line_end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;

        u64 hash = 0;
        const std::size_t name_tab = line.find('\t');
        const std::size_t flag_tab = name_tab == std::string_view::npos ? name_tab : line.find('\t', name_tab + 1);
        if (name_tab != 18 || flag_tab == std::string_view::npos || flag_tab == name_tab + 1 || line[0] != '0'
            || line[1] != 'x' || std::from_chars(line.data() + 2, line.data() + 18, hash, 16).ptr != line.data() + 18) {
            ++rejected_;
            continue;
        }
        const std::string_view name = line.substr(name_tab + 1, flag_tab - name_tab - 1);
        if (static_cast<u64>(rad_hash(name)) != hash) {
            ++rejected_;
            continue;
        }
        fallback_.push_back({hash, static_cast<u32>(offset + name_tab + 1), static_cast<u32>(name.size()),
                             line.substr(flag_tab + 1) == "~"});
    }
    std::sort(fallback_.begin(), fallback_.end(), [](const FallbackName& a, const FallbackName& b) { return a.hash < b.hash; });

    Status s;
    if (fallback_.empty()) {
        s.add({Severity::Warning, "UI.NAMES.ECHO_SYMBOLS_EMPTY",
               "the echo-symbols name table at '" + echo::path_utf8(path) + "' verified no rows", echo::path_utf8(path), {}});
    }
    return s;
}

const NameTable::FallbackName* NameTable::find_fallback(u64 hash) const noexcept {
    const auto it = std::lower_bound(fallback_.begin(), fallback_.end(), hash,
                                     [](const FallbackName& row, u64 key) { return row.hash < key; });
    return it != fallback_.end() && it->hash == hash ? &*it : nullptr;
}

std::string_view NameTable::lookup(u64 hash) const noexcept {
    if (const auto it = by_hash_.find(hash); it != by_hash_.end()) return it->second;
    const FallbackName* row = find_fallback(hash);
    return row ? std::string_view(fallback_text_).substr(row->offset, row->length) : std::string_view{};
}

bool NameTable::unconfirmed(u64 hash) const noexcept {
    if (by_hash_.contains(hash)) return false;
    const FallbackName* row = find_fallback(hash);
    return row && row->unconfirmed;
}

std::vector<u64> NameTable::with_prefix(std::string_view prefix) const {
    std::vector<std::pair<std::string_view, u64>> found;
    for (const auto& [hash, name] : by_hash_)
        if (name.starts_with(prefix)) found.emplace_back(name, hash);
    for (const FallbackName& f : fallback_) {
        const std::string_view name(fallback_text_.data() + f.offset, f.length);
        if (name.starts_with(prefix) && !by_hash_.contains(f.hash)) found.emplace_back(name, f.hash);
    }
    std::ranges::sort(found);
    std::vector<u64> hashes;
    hashes.reserve(found.size());
    for (const auto& entry : found) hashes.push_back(entry.second);
    return hashes;
}

bool on_naming_thread() noexcept { return std::this_thread::get_id() == naming_thread(); }

void note_document_edited() noexcept { g_structure_revision.fetch_add(1, std::memory_order_acq_rel); }

u64 structure_revision() noexcept { return g_structure_revision.load(std::memory_order_acquire); }

void shown_names_changed() noexcept { names_changed(); }
u64 naming_generation() noexcept { return g_naming_generation.load(std::memory_order_acquire); }

void set_display_source(std::function<DisplayRefs()> source) { display_source() = std::move(source); }

namespace {

// The open EditorSessions built on the naming thread, oldest first: a host's own session before any temporary one.
struct OpenSessions {
    std::mutex                        lock;   // a session may be destroyed on a worker
    std::vector<const EditorSession*> open;
    bool                              installed_namer = false;
};

OpenSessions& open_sessions() {
    static OpenSessions sessions;
    return sessions;
}

const EditorSession* oldest_open_session() {
    OpenSessions&          o = open_sessions();
    const std::scoped_lock hold(o.lock);
    return o.open.empty() ? nullptr : o.open.front();
}

foundation::IdNamerSources open_session_sources() {
    const EditorSession* session = oldest_open_session();
    if (session == nullptr) return {};
    return {snapshot_id_names(session->document(), session->names()), game_name_source(session->names_shared())};
}

}  // namespace

DisplayRefs display_refs() {
    if (display_source()) return display_source()();
    const EditorSession* session = oldest_open_session();
    return session != nullptr ? DisplayRefs{&session->names(), &session->document()} : DisplayRefs{};
}

namespace {

bool holds(const model::Document* doc, const model::Actor& actor) {
    return doc != nullptr && !doc->actors.empty() && &actor >= doc->actors.data() && &actor < doc->actors.data() + doc->actors.size();
}

}  // namespace

const model::Document* open_document_holding(const NameTable& names, const model::Actor& actor) {
    if (const DisplayRefs shown = display_refs(); shown.names == &names && holds(shown.document, actor)) return shown.document;
    OpenSessions&          o = open_sessions();
    const std::scoped_lock hold(o.lock);
    for (const EditorSession* session : o.open) {
        if (&session->names() == &names && holds(&session->document(), actor)) return &session->document();
    }
    return nullptr;
}

namespace {

struct SessionEditor {
    const EditorSession*    session{};
    const EditorController* editor{};
    std::thread::id         thread;
};

struct SessionEditors {
    std::mutex                 lock;
    std::vector<SessionEditor> open;
};

SessionEditors& session_editors() {
    static SessionEditors editors;
    return editors;
}

}  // namespace

void detail::session_edited_by(const EditorSession& session, const EditorController& editor) {
    SessionEditors&        e = session_editors();
    const std::scoped_lock hold(e.lock);
    e.open.push_back({&session, &editor, std::this_thread::get_id()});
}

DocumentEditor document_editor(const model::Document& doc) {
    SessionEditors&        e = session_editors();
    const std::scoped_lock hold(e.lock);
    for (const SessionEditor& s : e.open) {
        if (&s.session->document() == &doc) return {s.thread == std::this_thread::get_id() ? s.editor : nullptr, true};
    }
    return {};
}

void detail::session_opened(const EditorSession& session) {
    if (std::this_thread::get_id() != naming_thread()) return;   // a worker's session names through its job's scope
    OpenSessions& o = open_sessions();
    {
        const std::scoped_lock hold(o.lock);
        o.open.push_back(&session);
    }
    // Touching display_source() here also builds it before a static session, so it outlives that session's close.
    if (foundation::id_namer() != nullptr || display_source()) return;   // the host names ids its own way
    foundation::set_id_namer(app_id_name);
    foundation::set_main_thread_namer_sources(open_session_sources);
    o.installed_namer = true;
}

void detail::session_closed(const EditorSession& session) noexcept {
    {
        SessionEditors&        e = session_editors();
        const std::scoped_lock hold(e.lock);
        std::erase_if(e.open, [&session](const SessionEditor& s) { return s.session == &session; });
    }
    OpenSessions&          o = open_sessions();
    const std::scoped_lock hold(o.lock);
    std::erase(o.open, &session);
    if (!o.open.empty() || !o.installed_namer || std::this_thread::get_id() != naming_thread()) return;
    o.installed_namer = false;
    if (foundation::id_namer() != app_id_name || display_source()) return;   // the host has taken naming over
    foundation::set_id_namer(nullptr);
    foundation::set_main_thread_namer_sources({});
}

void number_unnamed(const NameTable& names, const model::Document& doc) {
    expect_naming_thread("number_unnamed");
    if (perf::mutant("ux2-session-order")) return;
    if (perf::mutant("ux2-renumber")) unnamed_numbers().clear_project();
    g_kinds.clear();
    unnamed_numbers().assign_all([&](const auto& assign) { walk_document(doc, numbering(names, assign)); });
}

void number_unnamed(const NameTable& names, const model::Actor& actor) {
    expect_naming_thread("number_unnamed");
    unnamed_numbers().assign_all([&](const auto& assign) {
        const auto number = numbering(names, assign);
        number(static_cast<u64>(actor.nodeid), UnnamedKind::Actor, std::string_view(actor.name));
        visit_components(actor, number);
    });
}

void number_unnamed_resources(const NameTable& names, const model::Document& doc) {
    expect_naming_thread("number_unnamed");
    unnamed_numbers().assign_all([&](const auto& assign) { visit_resources(doc, numbering(names, assign)); });
}

namespace detail {
std::size_t document_walks() noexcept { return g_document_walks.load(std::memory_order_relaxed); }
void        set_off_thread_hook(void (*hook)(std::string_view call)) noexcept { g_off_thread_hook = hook; }
std::size_t number_file_writes() noexcept { return g_number_file_writes.load(std::memory_order_relaxed); }
bool        game_numbers_in_user_folder() { return unnamed_numbers().game_in_user_folder(); }
}  // namespace detail

std::string unnamed_symbol(const NameTable& names, u64 hash) { return unnamed_symbol(names, nullptr, hash); }

std::string unnamed_symbol(const NameTable& names, const model::Document* doc, u64 hash) {
    expect_naming_thread("unnamed_symbol");
    if (doc == nullptr) doc = open_document_for(names);
    if (doc != nullptr && perf::mutant("ux2-walk-per-display")) number_unnamed(names, *doc);
    UnnamedNumbers& numbers = unnamed_numbers();
    if (const std::optional<UnnamedNumber> held = numbers.find(hash)) return unnamed_text(*held);
    // A hash the walks did not number: one the document does not hold (a material, a palette type, a roster level),
    // or one the walks saw named. Its kind comes from the index, never from a walk of the document.
    if (doc != nullptr && perf::mutant("ux2-kind-walk"))
        walk_document(*doc, [](u64 seen, UnnamedKind kind, std::string_view) { note_kind(seen, kind); });
    const UnnamedKind kind = kind_of(hash);
    if (const std::optional<UnnamedNumber> held = numbers.assign(hash, kind)) return unnamed_text(*held);
    return unnamed_text(kind);
}

std::string unnamed_symbol(const NameTable& names, const model::Document* doc, u64 hash, foundation::IdKind kind) {
    expect_naming_thread("unnamed_symbol");
    if (doc == nullptr) doc = open_document_for(names);
    UnnamedNumbers& numbers = unnamed_numbers();
    if (const std::optional<UnnamedNumber> held = numbers.find(hash)) return unnamed_text(*held);
    // The index's kind wins; an id it never saw (a stale actor, an id from a file) takes the caller's. Only an actor
    // is numbered in the project's table: any other id the document does not hold is a game id (FWR-85).
    const auto        indexed = g_kinds.find(hash);
    const UnnamedKind table   = indexed != g_kinds.end() ? indexed->second
                              : kind == foundation::IdKind::Actor || kind == foundation::IdKind::Object ? UnnamedKind::Actor
                                                                                                        : UnnamedKind::Id;
    if (const std::optional<UnnamedNumber> held = numbers.assign(hash, table)) return unnamed_text(*held);
    return unnamed_text(table);
}

std::string unnamed_signing_key(u64 key_id) {
    expect_naming_thread("unnamed_signing_key");
    UnnamedNumbers& numbers = unnamed_numbers();
    if (const std::optional<UnnamedNumber> held = numbers.find(key_id)) return unnamed_text(*held);
    if (const std::optional<UnnamedNumber> held = numbers.assign(key_id, UnnamedKind::SigningKey)) return unnamed_text(*held);
    return unnamed_text(UnnamedKind::SigningKey);
}

std::optional<u64> resolve_unnamed(std::string_view handle) {
    if (perf::mutant("ux2-handle-refused")) return std::nullopt;
    const std::optional<UnnamedNumber> parsed = parse_handle(handle);
    if (!parsed) return std::nullopt;
    return unnamed_numbers().hash_of(*parsed);
}

Status load_unnamed_numbers(const std::filesystem::path& project) {
    g_numbers_project = project;
    names_changed();
    g_name_table_epoch.fetch_add(1, std::memory_order_acq_rel);
    Status s = unnamed_numbers().load_project(project);
    for (const Diagnostic& d : unnamed_numbers().take_game_status().diagnostics()) s.add(d);
    return s;
}

Status follow_project_numbers(const std::filesystem::path& project) {
    if (project == g_numbers_project) return {};
    return load_unnamed_numbers(project);
}

Status save_unnamed_numbers(const std::filesystem::path& project) {
    g_numbers_project = project;
    Status s;
    if (perf::mutant("ux2-numbers-unsaved")) return s;
    if (const std::error_code error = unnamed_numbers().save_project(project)) {
        s.add({Severity::Warning, "UI.SAVE.UNNAMED",
               "could not write " + numbers_shown(project) + " (" + error.message()
                   + "); the numbers of objects without a name are written again with the next new number",
               {}, {}});
    }
    return s;
}

Status load_game_numbers(const std::filesystem::path& file) {
    names_changed();
    g_name_table_epoch.fetch_add(1, std::memory_order_acq_rel);
    return unnamed_numbers().load_game(file);
}

void use_user_game_numbers() { unnamed_numbers().use_user_file(); }

void flush_unnamed_numbers() {
    if (g_number_flush_holds.load(std::memory_order_acquire) > 0 && !perf::mutant("of6-flush-during-naming")) return;
    unnamed_numbers().flush();
}

NumberFlushHold::NumberFlushHold() noexcept { g_number_flush_holds.fetch_add(1, std::memory_order_acq_rel); }
NumberFlushHold::~NumberFlushHold() { g_number_flush_holds.fetch_sub(1, std::memory_order_acq_rel); }

std::size_t pending_unnamed_numbers() { return unnamed_numbers().pending_count(); }

void clear_unnamed_numbers() {
    unnamed_numbers().clear();
    names_changed();
    g_name_table_epoch.fetch_add(1, std::memory_order_acq_rel);
    g_numbers_project.clear();
    g_kinds.clear();
}

MapKeyNamerRegistration::MapKeyNamerRegistration(MapKeyNamer namer) { map_key_namers().push_back(namer); }

std::string display_symbol(const NameTable& names, u64 hash) { return display_symbol(names, nullptr, hash); }

namespace {

// display_symbol's rule; the kind, when the caller knows it, numbers an id no walk has seen under that kind.
std::string shown_symbol_as(const NameTable& names, const model::Document* doc, u64 hash,
                            std::optional<foundation::IdKind> kind) {
    if (std::string known = known_symbol(names, hash); !known.empty()) return known;
    if (perf::mutant("ux2-hex-fallback")) return foundation::planted_text("ux2-hex-fallback", {.value = hash});
    if (doc == nullptr) doc = open_document_for(names);
    if (doc != nullptr)
        if (std::string name = name_cache().lookup(*doc, hash); showable(name)) return name;
    if (std::optional<std::string> local = foundation::map_scoped_name(hash)) return std::move(*local);
    if (std::optional<std::string> game = foundation::deployed_game_name(hash)) return std::move(*game);
    return kind ? unnamed_symbol(names, doc, hash, *kind) : unnamed_symbol(names, doc, hash);
}

// The real name display_symbol would show for `hash`, or empty where it would fall back to an unnamed form.
std::string known_name(const NameTable& names, const model::Document* doc, u64 hash) {
    if (std::string known = known_symbol(names, hash); !known.empty()) return known;
    if (doc == nullptr) doc = open_document_for(names);
    if (doc != nullptr)
        if (std::string name = name_cache().lookup(*doc, hash); showable(name)) return name;
    if (std::optional<std::string> local = foundation::map_scoped_name(hash)) return std::move(*local);
    if (std::optional<std::string> game = foundation::deployed_game_name(hash)) return std::move(*game);
    return {};
}

// The ids a snapshot names, sorted by id; find() is a binary search over immutable rows, so any thread may read it.
class SnapshotNames final : public foundation::IdNameSource {
public:
    explicit SnapshotNames(std::vector<std::pair<u64, std::string>> rows) noexcept : rows_(std::move(rows)) {}

    std::optional<std::string_view> find(u64 id) const noexcept override {
        const auto it = std::lower_bound(rows_.begin(), rows_.end(), id, [](const auto& row, u64 v) { return row.first < v; });
        if (it == rows_.end() || it->first != id) return std::nullopt;
        return std::string_view(it->second);
    }

private:
    std::vector<std::pair<u64, std::string>> rows_;
};

void sort_unique(std::vector<u64>& ids) {
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
}

}  // namespace

std::string display_symbol(const NameTable& names, const model::Document* doc, u64 hash) {
    expect_naming_thread("display_symbol");
    return shown_symbol_as(names, doc, hash, std::nullopt);
}

std::string app_id_name(u64 id, foundation::IdKind kind) {
    expect_naming_thread("app_id_name");
    const DisplayRefs refs = display_refs();
    if (refs.names == nullptr) {
        if (std::optional<std::string> local = foundation::map_scoped_name(id)) return std::move(*local);
        if (std::optional<std::string> game = foundation::deployed_game_name(id)) return std::move(*game);
        return unnamed_text(kind == foundation::IdKind::Actor || kind == foundation::IdKind::Object ? UnnamedKind::Actor
                                                                                                    : UnnamedKind::Id);
    }
    return shown_symbol_as(*refs.names, refs.document, id, kind);
}

std::shared_ptr<const foundation::IdNameSource> snapshot_id_names(const model::Document& doc, const NameTable& names,
                                                                  std::span<const u64> extra) {
    std::vector<u64> ids = document_ids(doc);
    if (!extra.empty()) {
        ids.insert(ids.end(), extra.begin(), extra.end());
        sort_unique(ids);
    }
    return IdNameSteps(std::move(ids)).next(doc, names, std::chrono::steady_clock::time_point::max());
}

std::vector<u64> document_ids(const model::Document& doc) {
    std::vector<u64> ids;
    walk_document(doc, [&ids](u64 hash, UnnamedKind, std::string_view) { ids.push_back(hash); });
    sort_unique(ids);
    return ids;
}

IdNameSteps::IdNameSteps(std::vector<u64> ids) : ids_(std::move(ids)) { rows_.reserve(ids_.size()); }

std::shared_ptr<const foundation::IdNameSource> IdNameSteps::next(const model::Document& doc, const NameTable& names,
                                                                  std::chrono::steady_clock::time_point until) {
    expect_naming_thread("snapshot_id_names");
    // display_symbol numbers a referenced unnamed id here, at launch, so no worker ever needs a number.
    while (rows_.size() < ids_.size()) {
        const u64 id = ids_[rows_.size()];
        rows_.emplace_back(id, display_symbol(names, &doc, id));
        if (std::chrono::steady_clock::now() >= until) return nullptr;
    }
    return std::make_shared<const SnapshotNames>(std::move(rows_));
}

namespace {

bool is_alnum(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_hex(char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool is_hex_letter(char c) noexcept { return (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
bool is_x(char c) noexcept { return c == 'x' || c == 'X'; }

constexpr std::size_t kKeyDigits   = 16;
constexpr std::size_t kMinIdDigits = 8;
constexpr std::size_t kMinGluedRun = 2 + kMinIdDigits;   // "0x" and 8 digits, the shortest glued token

// text[at, at + size) is drawn; `digits` are its hex digits without the 0x.
struct IdToken {
    std::size_t      at;
    std::size_t      size;
    std::string_view digits;
    bool             prefixed;
};

std::size_t hex_run_end(std::string_view text, std::size_t at, std::size_t end) noexcept {
    while (at < end && is_hex(text[at])) ++at;
    return at;
}

// A whole alphanumeric run text[at, end) is a token when it is 0x + 1-16 hex digits, 8-16 hex digits with a letter
// among them, or exactly 16 hex digits. So `deadbee`, `12345678` and words stay text.
std::optional<IdToken> bounded_id(std::string_view text, std::size_t at, std::size_t end) noexcept {
    const std::string_view run      = text.substr(at, end - at);
    const bool             prefixed = run.size() > 2 && run[0] == '0' && is_x(run[1]);
    const std::string_view digits   = prefixed ? run.substr(2) : run;
    if (digits.empty() || digits.size() > kKeyDigits || hex_run_end(digits, 0, digits.size()) != digits.size())
        return std::nullopt;
    if (!prefixed && digits.size() != kKeyDigits
        && (digits.size() < kMinIdDigits || std::none_of(digits.begin(), digits.end(), is_hex_letter)))
        return std::nullopt;
    return IdToken{at, run.size(), digits, prefixed};
}

// text[zero] is the 0 of a 0x followed by 8 or more hex digits.
bool opens_prefixed_id(std::string_view text, std::size_t zero, std::size_t end) noexcept {
    return text[zero] == '0' && zero + 1 < end && is_x(text[zero + 1])
        && hex_run_end(text, zero + 2, end) - (zero + 2) >= kMinIdDigits;
}

// Hex glued to other characters inside the alphanumeric run text[begin, end) (FWR-145): 0x + 8 or more hex digits
// wherever it sits, ending at the first non-hex character, and a hex run of 16 or more digits whatever touches it.
// Returns false once on_token stops the walk.
template <class OnToken>
bool for_each_glued_id(std::string_view text, std::size_t begin, std::size_t end, OnToken& on_token) {
    for (std::size_t at = begin; at < end;) {
        if (!is_hex(text[at])) {
            ++at;
            continue;
        }
        const std::size_t hex_end    = hex_run_end(text, at, end);
        const bool        prefixed   = opens_prefixed_id(text, hex_end - 1, end);
        std::size_t       digits_end = prefixed ? hex_run_end(text, hex_end + 1, end) : hex_end;
        if (prefixed && digits_end - hex_end - 1 > kMinIdDigits && opens_prefixed_id(text, digits_end - 1, end))
            --digits_end;   // `0x<key>0x<key>`: the last 0 opens the next token
        const std::size_t bare_end = prefixed ? hex_end - 1 : hex_end;   // the 0 of 0x opens the prefixed token
        if (bare_end - at >= kKeyDigits && !on_token(IdToken{at, bare_end - at, text.substr(at, bare_end - at), false}))
            return false;
        if (prefixed
            && !on_token(IdToken{bare_end, digits_end - bare_end, text.substr(hex_end + 1, digits_end - hex_end - 1), true}))
            return false;
        at = digits_end;
    }
    return true;
}

// Calls on_token(IdToken) for each id token in `text`, in order, until on_token returns false.
template <class OnToken>
void for_each_id_token(std::string_view text, OnToken on_token) {
    const std::size_t drawn = perf::mutant("ux2-hash-hash-exempt") ? std::min(text.find("##"), text.size()) : text.size();
    for (std::size_t at = 0; at < drawn;) {
        if (!is_alnum(text[at])) {
            ++at;
            continue;
        }
        std::size_t stop = at;
        while (stop < drawn && is_alnum(text[stop])) ++stop;
        if (const std::optional<IdToken> token = bounded_id(text, at, stop)) {
            if (!on_token(*token)) return;
        } else if (stop - at >= kMinGluedRun && !for_each_glued_id(text, at, stop, on_token)) {
            return;
        }
        at = stop;
    }
}

// `digits` holds 1-16 hex digits.
u64 id_token_value(std::string_view digits) noexcept {
    u64 value = 0;
    std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
    return value;
}

// Over 16 digits with no known key, shown as consecutive 16-digit keys. With `lead` (letters touch the run's left, as
// in `"id" + key`) the leftover digits lead and, under 8 of them, stay text as any 7-digit run does. Otherwise a short
// leftover trails and is dropped, so it never runs into an unnamed number. A leftover of 8 or more is a key of its own.
void append_positional_names(std::string& out, std::string_view digits, bool lead, const NameTable& names,
                             const model::Document* doc) {
    std::size_t at         = 0;
    const auto  append_key = [&](std::size_t size) {
        out += display_symbol(names, doc, id_token_value(digits.substr(at, size)));
        at += size;
    };
    const std::size_t leftover = digits.size() % kKeyDigits;
    if (leftover != 0 && lead) {
        if (leftover >= kMinIdDigits) {
            append_key(leftover);
        } else {
            out.append(digits.substr(0, leftover));
            at = leftover;
        }
    }
    while (digits.size() - at >= kKeyDigits) append_key(kKeyDigits);
    if (digits.size() - at >= kMinIdDigits) append_key(digits.size() - at);
}

// Digits beside a known key: under 8 stay text, 8 to 16 are a key of their own, more follow the positional rule.
void append_digit_piece(std::string& out, std::string_view piece, bool lead, const NameTable& names,
                        const model::Document* doc) {
    if (piece.size() < kMinIdDigits)
        out.append(piece);
    else if (piece.size() <= kKeyDigits)
        out += display_symbol(names, doc, id_token_value(piece));
    else
        append_positional_names(out, piece, lead, names, doc);
}

// A token too long for one u64 shows every 16-digit window the namer knows, leftmost first, so a count or a word glued
// on either side (`"{}{:x}", 3, key`, `"level_01" + key`) stays beside the real name (FWR-146). Only a run with no
// known window falls back to the positional split. Text without an over-long run never reaches the window search.
void append_token_names(std::string& out, std::string_view text, const IdToken& token, const NameTable& names,
                        const model::Document* doc) {
    const std::string_view digits = token.digits;
    if (digits.size() <= kKeyDigits) {
        out += display_symbol(names, doc, id_token_value(digits));
        return;
    }
    const bool  lead  = !token.prefixed && token.at > 0 && is_alnum(text[token.at - 1]);
    std::size_t shown = 0;
    for (std::size_t at = 0; at + kKeyDigits <= digits.size(); ++at) {
        std::string name = known_name(names, doc, id_token_value(digits.substr(at, kKeyDigits)));
        if (name.empty()) continue;
        append_digit_piece(out, digits.substr(shown, at - shown), shown == 0 ? lead : true, names, doc);
        out += name;
        shown = at + kKeyDigits;
        at    = shown - 1;
    }
    if (shown == 0)
        append_positional_names(out, digits, lead, names, doc);
    else
        append_digit_piece(out, digits.substr(shown), true, names, doc);
}

std::string rewrite_ids(std::string_view text, const NameTable& names, const model::Document* doc) {
    std::string out;
    std::size_t copied = 0;
    for_each_id_token(text, [&](const IdToken& token) {
        out.append(text.substr(copied, token.at - copied));
        append_token_names(out, text, token, names, doc);
        copied = token.at + token.size;
        return true;
    });
    out.append(text.substr(copied));
    return out;
}

}  // namespace

bool has_id_token(std::string_view text) noexcept {
    if (perf::mutant("ux2-gate-pass")) return false;
    bool found = false;
    for_each_id_token(text, [&](const IdToken&) {
        found = true;
        return false;
    });
    return found;
}

u64 name_table_epoch() noexcept { return g_name_table_epoch.load(std::memory_order_acquire); }

std::optional<UserText> token_free_text(std::string_view text) {
    if (has_id_token(text)) return std::nullopt;
    return UserText(std::string(text));
}

UserText user_text(std::string_view text, const NameTable& names, const model::Document* doc) {
    expect_naming_thread("user_text");
    return UserText(has_id_token(text) ? rewrite_ids(text, names, doc) : std::string(text));
}

UserText user_text(const char* text, const NameTable& names, const model::Document* doc) {
    expect_naming_thread("user_text");
    if (text == nullptr) return UserText(UserText::Borrow{}, "");
    if (!has_id_token(text)) return UserText(UserText::Borrow{}, text);
    return UserText(rewrite_ids(text, names, doc));
}

namespace {
const NameTable& shown_table(const DisplayRefs& refs) {
    static const NameTable none;
    return refs.names != nullptr ? *refs.names : none;
}
}  // namespace

UserText shown_text(std::string_view text) {
    const DisplayRefs refs = display_refs();
    return user_text(text, shown_table(refs), refs.document);
}

UserText shown_text(const char* text) {
    if (text == nullptr) return UserText(nullptr);
    const DisplayRefs refs = display_refs();
    return user_text(text, shown_table(refs), refs.document);
}

std::string shown_key_text(const foundation::KeyText& key, const NameTable& names, const model::Document* doc) {
    std::string shown;
    key.for_each_part([&](const foundation::KeyText::Part& p) {
        if (p.is_key) shown += foundation::id_name(p.value, p.kind);
        else shown += user_text(p.text, names, doc).view();
    });
    return shown;
}

UserLabel user_label(const char* label, const NameTable& names, const model::Document* doc) {
    expect_naming_thread("user_label");
    if (label == nullptr) return UserLabel(UserLabel::Borrow{}, "", 0);
    const std::string_view whole(label);
    const std::string_view shown = whole.substr(0, std::min(whole.find("##"), whole.size()));
    if (!has_id_token(shown)) return UserLabel(UserLabel::Borrow{}, label, shown.size());
    std::string       imgui      = rewrite_ids(shown, names, doc);
    const std::size_t shown_size = imgui.size();
    imgui += "###";
    imgui += whole;
    return UserLabel(std::move(imgui), shown_size);
}

}  // namespace echo::ui
