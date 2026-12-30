#include "material_sidecar.hpp"

#include <echo/foundation/outside_name.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/persistence/blob_ref.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::ui::mated {
namespace fs = std::filesystem;
namespace {

constexpr std::string_view kStoreSuffix = ".materials.d";
constexpr std::string_view kBakeSuffix = ".bake";
constexpr std::size_t      kListedFailures = 8;
constexpr std::size_t      kHashChunk = std::size_t{4} << 20;   // Quit now waits for at most one chunk's read

fs::path normal(const fs::path& p) {
    std::error_code ec;
    fs::path n = fs::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : n;
}

std::wstring lower(std::wstring text) {
    for (wchar_t& ch : text) ch = static_cast<wchar_t>(std::towlower(ch));
    return text;
}

// Windows paths compare without case.
std::wstring key(const fs::path& p) { return lower(normal(p).native()); }

bool inside_or_same(const fs::path& path, const fs::path& folder) {
    auto at = path.begin();
    for (const fs::path& part : folder) {
        if (part.empty()) continue;
        if (at == path.end() || lower(at->native()) != lower(part.native())) return false;
        ++at;
    }
    return true;
}

// Other software owns %TEMP% and may write over a file there in place (secure-delete cleaners do), so a store under it
// never shares a file with another store by a hard link. When the folder cannot be told, it counts as under it.
bool in_temp(const fs::path& store) {
    if (g_mutant_links_from_temp) return false;
    std::error_code ec;
    const fs::path  temp = fs::temp_directory_path(ec);
    return ec || inside_or_same(normal(store), normal(temp));
}

bool ends_with(const std::wstring& lowered, std::string_view suffix) {
    return lowered.size() >= suffix.size() && std::equal(suffix.rbegin(), suffix.rend(), lowered.rbegin(), [](char a, wchar_t b) { return wchar_t(a) == b; });
}

std::string owner_of(const fs::path& folder, std::string_view suffix) {
    const std::string name = echo::path_utf8(folder.filename());
    return name.substr(0, name.size() - suffix.size());
}

std::string nesting_refusal(const fs::path& from, const fs::path& to) {
    if (g_mutant_save_into_store) return {};
    const fs::path a = normal(from), b = normal(to);
    if (inside_or_same(b, a))
        return echo::path_utf8(b) + " lies inside " + echo::path_utf8(a) + ", and a folder cannot be copied into itself.";
    if (inside_or_same(a, b))
        return echo::path_utf8(a) + " lies inside " + echo::path_utf8(b) + ", and a folder cannot be copied into a folder inside it.";
    return {};
}

std::string ticks(fs::file_time_type t) { return std::to_string(t.time_since_epoch().count()); }

struct Marker {
    fs::path           from;    // the source store folder
    fs::file_time_type since;   // when the Save As began; also the carry's identity
};

fs::path marker_path(const fs::path& store) { return store / "carrying-from"; }
fs::path journal_path(const fs::path& store) { return store / "carried-library"; }
fs::path verified_path(const fs::path& store) { return store / "verified-src"; }

// The carry's own files in a store, never carried or copied into a template.
bool bookkeeping(const fs::path& relative) {
    const fs::path name = relative.filename();
    return relative.extension() == ".tmp" || (relative == name && (name == "carrying-from" || name == "carried-library" || name == "verified-src"));
}

std::optional<Marker> read_marker(const fs::path& store) {
    std::ifstream in(marker_path(store), std::ios::binary);
    std::string   from, since;
    if (!in || !std::getline(in, from) || !std::getline(in, since) || from.empty()) return std::nullopt;
    fs::file_time_type::rep count{};
    if (std::from_chars(since.data(), since.data() + since.size(), count).ec != std::errc{}) return std::nullopt;
    // A project from somebody else may bring a marker of its own; only a copy started on this PC is resumed.
    fs::path folder = echo::path_from_utf8(from);
    if (!is_chosen_file(folder)) return std::nullopt;
    return Marker{std::move(folder), fs::file_time_type(fs::file_time_type::duration(count))};
}

bool write_marker(const fs::path& store, const Marker& m) {
    note_chosen_files({&m.from, 1});
    const fs::path path = marker_path(store);
    fs::path       temp = path;
    temp += ".tmp";
    std::error_code ec;
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out << echo::path_utf8(m.from) << '\n' << ticks(m.since) << '\n';
        if (!out.flush()) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    fs::rename(temp, path, ec);
    if (ec) fs::remove(temp, ec);
    return !ec;
}

std::wstring journal_key(const fs::path& relative) { return lower(relative.lexically_normal().generic_wstring()); }

// The library entries the carry `since` must not bring: the ones it already landed, and the ones deleted from the new
// project since. It stays with the marker, so a resumed carry honours it too.
std::set<std::wstring> read_journal(const fs::path& store, fs::file_time_type since) {
    std::set<std::wstring> names;
    std::ifstream          in(journal_path(store), std::ios::binary);
    std::string            line;
    if (!in || !std::getline(in, line) || line != ticks(since)) return names;
    while (std::getline(in, line))
        if (!line.empty()) names.insert(journal_key(echo::path_from_utf8(line)));
    return names;
}

void reset_journal(const fs::path& store, fs::file_time_type since) {
    std::ofstream(journal_path(store), std::ios::binary | std::ios::trunc) << ticks(since) << '\n';
}

// Only into the journal of the same carry: a line from a superseded carry would hide an entry from the newer one.
void journal_add(const fs::path& store, fs::file_time_type since, const fs::path& relative) {
    {
        std::ifstream in(journal_path(store), std::ios::binary);
        std::string   head;
        if (!in || !std::getline(in, head) || head != ticks(since)) return;
    }
    std::ofstream(journal_path(store), std::ios::binary | std::ios::app) << echo::path_utf8(fs::path(relative.lexically_normal().generic_wstring())) << '\n';
}

struct Job {
    fs::path           from, to;
    std::wstring       to_key;
    fs::file_time_type since;
};

struct Arriving {
    fs::path           from;
    std::wstring       from_key;
    fs::file_time_type since;
};

struct Carries {
    std::mutex                                 mutex;
    std::recursive_mutex                       library;   // a library save or delete, and the carry landing an entry
    std::condition_variable_any                changed;
    std::deque<Job>                            queue;
    std::map<std::wstring, fs::file_time_type> latest;     // target store -> its newest queued or running carry
    std::map<std::wstring, Arriving>           arriving;   // target store -> the store its files still come from
    std::vector<Diagnostic>                    reports;
    std::optional<Job>                         running;
    std::stop_source                           running_stop;
    fs::file_time_type                         last_since{};
    std::atomic<std::size_t>                   done{0}, total{0};
    std::jthread                               worker;   // last: stops and joins before the rest is destroyed
};

Carries& carries() {
    static Carries c;
    return c;
}

struct Fallback {
    std::vector<fs::path> stores;   // nearest first
    fs::file_time_type    since;    // the identity of the carry into the store asked about
};

std::optional<Fallback> fallback_of_store(const fs::path& store) {
    Carries& c = carries();
    {
        const std::lock_guard lock(c.mutex);
        if (c.arriving.empty()) return std::nullopt;
    }
    std::wstring          at = key(store);
    const std::lock_guard lock(c.mutex);
    const auto            first = c.arriving.find(at);
    if (first == c.arriving.end()) return std::nullopt;
    Fallback f{{}, first->second.since};
    while (f.stores.size() < c.arriving.size()) {
        const auto it = c.arriving.find(at);
        if (it == c.arriving.end()) break;
        f.stores.push_back(it->second.from);
        at = it->second.from_key;
    }
    return f;
}

// The file's sha256, read in chunks so a stop takes effect within one. Nothing when unreadable or stopped.
std::optional<std::string> file_sha(const fs::path& file, std::stop_token stop) {
    ++g_store_carry_hashes;
    std::ifstream      in(file, std::ios::binary);
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!in || !BCRYPT_SUCCESS(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0))) return std::nullopt;
    std::vector<char> chunk(kHashChunk);
    std::uintmax_t    read = 0;
    bool              ok = true;
    for (;;) {
        if (stop.stop_requested() && !g_mutant_carry_hash_unstoppable) {
            ok = false;
            break;
        }
        in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto n = static_cast<std::size_t>(in.gcount());
        read += n;
        ok = BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(chunk.data()), static_cast<ULONG>(n), 0));
        if (g_store_carry_hash_hook) g_store_carry_hash_hook(read);
        if (!ok || !in) {
            ok = ok && in.eof() && !in.bad();
            break;
        }
    }
    model::Sha256 digest{};
    ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0));
    BCryptDestroyHash(hash);
    if (!ok) return std::nullopt;
    return persist::sha256_hex(digest);
}

// The src files of a store already hashed whole: name, size and last-write time as seen. FAT32 and exFAT keep a
// coarser time than NTFS, so there a finished copy never matches its source's time; without this list every later
// Save As would hash it again. A file replaced since has another time or size, so it is hashed again.
class VerifiedSources {
public:
    explicit VerifiedSources(const fs::path& store) : file_(verified_path(store)) {}

    bool contains(const fs::path& relative, std::uintmax_t size, fs::file_time_type written) {
        if (g_mutant_carry_forgets_verified) return false;
        load();
        return entries_.contains(entry(relative, size, written));
    }

    void add(const fs::path& relative, std::uintmax_t size, fs::file_time_type written) {
        load();
        std::string line = entry(relative, size, written);
        if (!entries_.insert(line).second) return;
        static std::mutex appends;   // the worker's carry and a first save on the UI thread can add to one store's list
        const std::lock_guard lock(appends);
        std::ofstream out(file_, std::ios::binary | std::ios::app);
        // A kill mid-append leaves a last line with no newline: it never matches, and the next line starts afresh.
        out << (torn_ ? "\n" : "") << line << '\n';
        out.flush();
        torn_ = !out;
    }

private:
    static std::string entry(const fs::path& relative, std::uintmax_t size, fs::file_time_type written) {
        std::string line = echo::path_utf8(fs::path(relative.lexically_normal().generic_wstring())) + '\t' + std::to_string(size);
        if (!g_mutant_carry_verified_by_size) line += '\t' + ticks(written);
        return line;
    }

    void load() {
        if (loaded_) return;
        loaded_ = true;
        std::ifstream     in(file_, std::ios::binary);
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        torn_ = !text.empty() && text.back() != '\n';
        for (std::size_t at = 0, end; (end = text.find('\n', at)) != std::string::npos; at = end + 1)
            if (end > at) entries_.insert(text.substr(at, end - at));
    }

    fs::path              file_;
    std::set<std::string> entries_;
    bool                  loaded_{}, torn_{};
};

// A content-named file is whole when it is the source itself (a hard link), a finished copy of it, one its store has
// verified, or its size and hash match its name.
bool whole(const fs::path& source, const fs::path& target, const fs::path& relative, VerifiedSources& verified, std::stop_token stop) {
    if (g_mutant_carry_trusts_names) return true;
    std::error_code ec, source_ec;
    if (fs::equivalent(source, target, ec)) return true;
    const std::uintmax_t size = fs::file_size(target, ec);
    if (ec || size != fs::file_size(source, source_ec) || source_ec) return false;
    const fs::file_time_type written = fs::last_write_time(target, ec);
    const bool               timed = !ec;
    // A copy keeps the source's last-write time and lands by rename; a torn copy has the time it was cut short.
    if (timed && !g_mutant_carry_rehashes) {
        if (written == fs::last_write_time(source, source_ec) && !source_ec) return true;
        if (verified.contains(relative, size, written)) return true;
    }
    const std::optional<std::string> sha = file_sha(target, stop);
    if (!sha || *sha != echo::path_utf8(target.stem())) return false;
    if (timed) verified.add(relative, size, written);
    return true;
}

// CopyFileExW polls `cancel` between chunks, so a stop takes effect inside one large file too.
bool copy_stoppable(const fs::path& from, const fs::path& to, std::stop_token stop) {
    static_assert(sizeof(BOOL) == sizeof(LONG));
    BOOL                     cancel = FALSE;
    const std::stop_callback on_stop(stop, [&cancel] { InterlockedExchange(reinterpret_cast<volatile LONG*>(&cancel), TRUE); });
    return CopyFileExW(from.c_str(), to.c_str(), nullptr, nullptr, &cancel, 0) != FALSE;
}

// Not the writers' `<name>.tmp`: a store writer may be putting the same file there at the same moment. A first save on
// the UI thread may land a file the worker's carry is landing too, so each lander has its own.
constexpr std::string_view kCarryTemp = ".carry.tmp", kFirstSaveTemp = ".saved.tmp";

fs::path carry_temp(const fs::path& target) {
    fs::path temp = target;
    temp += kCarryTemp;
    return temp;
}

enum class Landing { Kept, Linked, Copied, Failed };

// Puts content-named `source` at `target` whole: a target already whole stays; otherwise the file is hard-linked (when
// `may_link`) or copied beside it as `<name><temp_suffix>` and renamed into place, so a kill never leaves a torn file
// under its name. A file landed here is whole by construction and goes on the verified list at once: on FAT32 or exFAT
// its time never matches the source's, and no later save should hash it.
Landing land_source(const fs::path& source, const fs::path& target, const fs::path& relative, VerifiedSources& verified,
                    bool may_link, std::string_view temp_suffix, std::stop_token stop) {
    std::error_code ec, ignored;
    if (fs::exists(target, ec) && whole(source, target, relative, verified, stop)) return Landing::Kept;
    if (stop.stop_requested()) return Landing::Failed;
    fs::create_directories(target.parent_path(), ignored);
    fs::path temp = target;
    temp += temp_suffix;
    fs::remove(temp, ignored);
    bool linked = false;
    if (may_link && !g_force_store_copy) {
        fs::create_hard_link(source, temp, ec);
        linked = !ec;
    }
    if (!linked && !copy_stoppable(source, temp, stop)) {
        fs::remove(temp, ignored);
        return Landing::Failed;
    }
    if (g_store_source_land_hook) g_store_source_land_hook(target, temp);
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ignored);
        return whole(source, target, relative, verified, stop) ? Landing::Kept : Landing::Failed;
    }
    if (!g_mutant_carry_lands_unrecorded) {
        const std::uintmax_t     size = fs::file_size(target, ec);
        const fs::file_time_type written = ec ? fs::file_time_type{} : fs::last_write_time(target, ec);
        if (!ec) verified.add(relative, size, written);
    }
    return linked ? Landing::Linked : Landing::Copied;
}

struct Item {
    fs::path source, store, relative;
    bool     library{}, may_link{};
};

// The source and the stores it was itself still receiving from, nearest first.
std::vector<fs::path> source_chain(const fs::path& from, const fs::path& to) {
    std::vector<fs::path>  chain{from};
    std::set<std::wstring> seen{key(from), key(to)};
    std::error_code        ec;
    for (std::optional<Marker> m = read_marker(from); m && chain.size() < 16 && seen.insert(key(m->from)).second; m = read_marker(m->from)) {
        if (!fs::is_directory(m->from, ec)) break;
        chain.push_back(m->from);
    }
    return chain;
}

void note_failed(StoreCarryResult& r, const fs::path& relative, const fs::path& store) {
    r.failed.push_back(relative);
    if (std::ranges::find(r.kept_in, store) == r.kept_in.end()) r.kept_in.push_back(store);
}

std::vector<Item> plan_items(const std::vector<fs::path>& chain, const fs::path& to, const std::set<std::wstring>& handled, StoreCarryResult& r) {
    // library first: its entries are small, and until they land the Project library lists them from the source.
    constexpr std::array<std::string_view, 2> kOrder = {"library", "src"};
    std::vector<Item>  items;
    std::set<fs::path> seen;
    std::vector<bool>  may_link;
    const bool         to_in_temp = in_temp(to);
    for (const fs::path& store : chain) may_link.push_back(!to_in_temp && !in_temp(store));
    for (const std::string_view sub : kOrder) {
        for (std::size_t s = 0; s < chain.size(); ++s) {
            const fs::path& store = chain[s];
            const fs::path  dir = store / sub;
            std::error_code ec;
            if (!fs::is_directory(dir, ec)) continue;
            for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code kind;
                if (!it->is_regular_file(kind) || (it->path().extension() == ".tmp" && !g_mutant_carry_trusts_names)) continue;
                fs::path   relative = it->path().lexically_relative(store);
                const bool library = sub == "library";
                if (library && !g_mutant_carry_resurrects && handled.contains(journal_key(relative))) continue;
                if (seen.insert(relative).second) items.push_back({it->path(), store, std::move(relative), library, may_link[s]});
            }
            if (ec) note_failed(r, dir.lexically_relative(store), store);
        }
    }
    return items;
}

bool carry_source(const Item& item, const fs::path& to, VerifiedSources& verified, std::stop_token stop, StoreCarryResult& r) {
    const Landing landed = land_source(item.source, to / item.relative, item.relative, verified, item.may_link, kCarryTemp, stop);
    if (landed == Landing::Linked) ++r.linked;
    if (landed == Landing::Copied) ++r.copied;
    return landed != Landing::Failed;
}

bool newer_than(const fs::path& file, fs::file_time_type since) {
    std::error_code          ec;
    const fs::file_time_type written = fs::last_write_time(file, ec);
    return !ec && written > since;
}

// A library entry the new project got after the Save As began is the user's and stays, and so does a deletion.
bool carry_library_entry(const Item& item, const fs::path& to, fs::file_time_type since, std::stop_token stop, StoreCarryResult& r) {
    Carries&        c = carries();
    const fs::path  target = to / item.relative;
    std::error_code ec, ignored;
    if (newer_than(target, since)) {
        const std::lock_guard lock(c.library);
        journal_add(to, since, item.relative);
        return true;
    }
    fs::create_directories(target.parent_path(), ignored);
    const fs::path temp = carry_temp(target);
    fs::remove(temp, ignored);
    if (!copy_stoppable(item.source, temp, stop)) {
        fs::remove(temp, ignored);
        return false;
    }
    if (g_store_carry_land_hook) g_store_carry_land_hook(item.relative);
    const std::lock_guard lock(c.library);
    // Again under the lock a library save or delete holds: either may have happened while the copy ran.
    const bool saved_meanwhile = !g_mutant_carry_lands_blind && newer_than(target, since);
    const bool deleted_meanwhile = !g_mutant_carry_resurrects && read_journal(to, since).contains(journal_key(item.relative));
    if (saved_meanwhile || deleted_meanwhile) {
        fs::remove(temp, ignored);
        journal_add(to, since, item.relative);
        return true;
    }
    fs::rename(temp, target, ec);
    if (ec) {
        fs::remove(temp, ignored);
        return false;
    }
    journal_add(to, since, item.relative);
    ++r.copied;
    return true;
}

std::string files(std::size_t n) { return std::to_string(n) + (n == 1 ? " file" : " files"); }

std::string listed(const std::vector<fs::path>& names) {
    std::string list;
    for (std::size_t i = 0; i < names.size() && i < kListedFailures; ++i) list += (i ? ", " : "") + echo::path_utf8(names[i]);
    if (names.size() > kListedFailures) list += " and " + std::to_string(names.size() - kListedFailures) + " more";
    return list;
}

bool any_under(const std::vector<fs::path>& names, std::string_view folder) {
    return std::ranges::any_of(names, [&](const fs::path& p) { return !p.empty() && echo::path_utf8(*p.begin()) == folder; });
}

std::string cannot_copy(const fs::path& from, const fs::path& to) {
    return "the original maps of its made materials and its Project material library could not be copied from " + echo::path_utf8(from) + " to "
           + echo::path_utf8(to) + ", so editing a made material's layers starts from its current map. Copy that folder beside the new project to keep them.";
}

std::string report_of(const Job& job, const StoreCarryResult& r) {
    const std::string project = owner_of(job.to, kStoreSuffix);
    if (!r.refused.empty()) return "The material store of " + project + " was not copied: " + r.refused;
    std::string text = "Copying the material store of " + project + " from " + echo::path_utf8(job.from) + " to " + echo::path_utf8(job.to) + " missed ";
    if (!r.failed.empty()) {
        std::string where;
        for (std::size_t i = 0; i < r.kept_in.size(); ++i) where += (i ? " and " : "") + echo::path_utf8(r.kept_in[i]);
        const bool one = r.failed.size() == 1;
        text += files(r.failed.size()) + ": " + listed(r.failed) + (one ? ". It is still in " : ". They are still in ") + where
                + (one ? ": until it arrives the editor reads it from there" : ": until they arrive the editor reads them from there")
                + ", and the copy runs again when " + project + " next opens.";
    }
    if (!r.gone.empty()) {
        const bool library = any_under(r.gone, "library"), maps = any_under(r.gone, "src");
        text += std::string(r.failed.empty() ? "" : " It also missed ") + files(r.gone.size()) + " that had gone from the folder it was copying from: "
                + listed(r.gone) + ", so " + project + (r.gone.size() == 1 ? " does not have it" : " does not have them");
        if (library) text += "; a missing library entry is not in its Project library";
        if (maps) text += "; a layer edit over a missing original map starts from the current map";
        text += ".";
    }
    return text;
}

void forget_carry(Carries& c, const fs::path& to, const std::wstring& to_key, fs::file_time_type since, const fs::path& from) {
    const std::optional<Marker> m = read_marker(to);
    std::error_code             ec;
    if (m && (g_mutant_carry_no_identity ? key(m->from) == key(from) : m->since == since)) {
        fs::remove(marker_path(to), ec);
        fs::remove(journal_path(to), ec);
    }
    const auto it = c.arriving.find(to_key);
    if (it != c.arriving.end() && (g_mutant_carry_no_identity ? it->second.from_key == key(from) : it->second.since == since)) c.arriving.erase(it);
}

void finish(Carries& c, const Job& job, const StoreCarryResult& r) {
    const auto latest = c.latest.find(job.to_key);
    const bool newest = latest != c.latest.end() && latest->second == job.since;
    if (!newest && !g_mutant_carry_no_identity) return;   // superseded: the newer carry owns the marker and the fallback
    if (latest != c.latest.end()) c.latest.erase(latest);
    if (r.stopped) return;   // the marker stays: the carry resumes when the project opens
    if (r.failed.empty()) forget_carry(c, job.to, job.to_key, job.since, job.from);   // a retry could bring nothing more
    if (!r.refused.empty() || !r.failed.empty() || !r.gone.empty()) c.reports.push_back({Severity::Warning, "UI.SAVE.MATERIALSTORE", report_of(job, r), {}, {}});
}

void work(std::stop_token stop) {
    Carries&         c = carries();
    std::unique_lock lock(c.mutex);
    while (c.changed.wait(lock, stop, [&] { return !c.queue.empty(); })) {
        c.running = std::move(c.queue.front());
        c.queue.pop_front();
        c.running_stop = std::stop_source();
        const Job                job = *c.running;
        const std::stop_token    job_stop = c.running_stop.get_token();
        const std::stop_callback forward(stop, [source = c.running_stop]() mutable { source.request_stop(); });
        lock.unlock();
        StoreCarryResult r;
        try {
            r = carry_store(job.from, job.to, job.since, job_stop);
        } catch (const std::exception& e) {
            r.refused = e.what();
        }
        lock.lock();
        finish(c, job, r);
        c.running.reset();
        c.changed.notify_all();
    }
}

fs::file_time_type next_since() {
    Carries&              c = carries();
    const std::lock_guard lock(c.mutex);
    c.last_since = std::max(fs::file_time_type::clock::now(), c.last_since + fs::file_time_type::duration(1));
    return c.last_since;
}

std::optional<Diagnostic> queue_carry(const fs::path& from, const fs::path& to, fs::file_time_type since, bool fresh, std::string_view lead) {
    std::error_code ec;
    fs::create_directories(to, ec);
    if (ec || !fs::is_directory(to, ec) || !write_marker(to, {from, since}))
        return Diagnostic{Severity::Warning, "UI.SAVE.MATERIALSTORE", std::string(lead) + cannot_copy(from, to), {}, {}};
    Carries& c = carries();
    if (fresh) {
        const std::lock_guard library(c.library);
        reset_journal(to, since);
    }
    const std::wstring    to_key = key(to), from_key = key(from);
    const std::lock_guard lock(c.mutex);
    if (!g_mutant_carry_no_identity) {
        // The newest Save As onto a target says what it holds, so an older carry into it is dropped or stopped.
        std::erase_if(c.queue, [&](const Job& j) { return j.to_key == to_key; });
        if (c.running && c.running->to_key == to_key) c.running_stop.request_stop();
    }
    c.latest[to_key] = since;
    c.arriving[to_key] = {from, from_key, since};
    c.queue.push_back({from, to, to_key, since});
    if (!c.worker.joinable()) c.worker = std::jthread([](std::stop_token stop) { work(stop); });
    c.changed.notify_all();
    return std::nullopt;
}

}  // namespace

std::string save_target_refusal(const fs::path& target) {
    if (g_mutant_save_into_store) return {};
    const fs::path folder = normal(target).parent_path();
    for (fs::path at = folder; at.has_relative_path(); at = at.parent_path()) {
        const std::wstring name = lower(at.filename().native());
        const std::string  where = "Cannot save " + echo::path_utf8(target.filename()) + " in " + echo::path_utf8(folder) + ": ";
        if (ends_with(name, kStoreSuffix))
            return where + echo::path_utf8(at) + " is the material store of " + owner_of(at, kStoreSuffix)
                   + ", and a project saved inside it would be copied into itself. Choose a folder outside it.";
        std::error_code ec;
        if (ends_with(name, kBakeSuffix) && fs::is_regular_file(at.parent_path() / path_from_utf8(owner_of(at, kBakeSuffix)), ec))
            return where + echo::path_utf8(at) + " is the bake cache of " + owner_of(at, kBakeSuffix)
                   + ", which the editor manages. Choose a folder outside it.";
    }
    return {};
}

StoreCarryResult carry_store(const fs::path& from, const fs::path& to, fs::file_time_type since, std::stop_token stop) {
    StoreCarryResult r;
    Carries&         c = carries();
    c.done = 0;
    c.total = 0;
    std::error_code ec;
    if (!fs::is_directory(from, ec)) {
        r.refused = echo::path_utf8(from) + " is no longer there.";
        return r;
    }
    if (fs::equivalent(from, to, ec)) return r;
    if (r.refused = nesting_refusal(from, to); !r.refused.empty()) return r;
    std::set<std::wstring> handled;
    {
        const std::lock_guard library(c.library);
        handled = read_journal(to, since);
    }
    const std::vector<Item> items = plan_items(source_chain(from, to), to, handled, r);
    VerifiedSources         verified(to);
    c.total = items.size();
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (stop.stop_requested()) {
            r.stopped = true;
            break;
        }
        if (g_store_carry_step_hook) g_store_carry_step_hook(i);
        const Item& item = items[i];
        const bool  landed = item.library ? carry_library_entry(item, to, since, stop, r) : carry_source(item, to, verified, stop, r);
        if (!landed) {
            if (stop.stop_requested()) {   // a cancelled copy is not a failure: the carry resumes on the next open
                r.stopped = true;
                break;
            }
            std::error_code there;
            if (fs::exists(item.source, there)) note_failed(r, item.relative, item.store);
            else r.gone.push_back(item.relative);
            if (g_mutant_carry_stops_at_error) break;
        }
        c.done = i + 1;
    }
    return r;
}

bool land_store_sources(const std::vector<fs::path>& sources, const fs::path& project) {
    const fs::path  store = store_folder(project);
    VerifiedSources verified(store);
    bool            all = true;
    for (const fs::path& source : sources) {
        const fs::path relative = fs::path("src") / source.filename();
        // The untitled store is in %TEMP% and belongs to no saved project: always a copy.
        all = land_source(source, store / relative, relative, verified, g_mutant_links_from_temp, kFirstSaveTemp, {}) != Landing::Failed && all;
    }
    return all;
}

std::optional<Diagnostic> start_store_carry(const fs::path& from_project, const fs::path& to_project) {
    if (from_project.empty() || from_project == to_project || g_mutant_skip_carry_store) return std::nullopt;
    const fs::path  from = store_folder(from_project), to = store_folder(to_project);
    std::error_code ec;
    if (!fs::is_directory(from, ec) || fs::equivalent(from, to, ec)) return std::nullopt;
    if (const std::string refused = nesting_refusal(from, to); !refused.empty())
        return Diagnostic{Severity::Warning, "UI.SAVE.MATERIALSTORE", "The project saved, but its material store was not copied: " + refused, {}, {}};
    return queue_carry(from, to, next_since(), true, "The project saved, but ");
}

std::optional<Diagnostic> resume_store_carry(const fs::path& project) {
    if (project.empty()) return std::nullopt;
    const fs::path              to = store_folder(project);
    const std::optional<Marker> m = read_marker(to);
    if (!m) return std::nullopt;
    const std::wstring to_key = key(to);
    Carries&           c = carries();
    {
        const std::lock_guard lock(c.mutex);
        if (c.latest.contains(to_key)) return std::nullopt;
    }
    std::error_code ec;
    if (!fs::is_directory(m->from, ec)) {
        {
            const std::lock_guard lock(c.mutex);
            forget_carry(c, to, to_key, m->since, m->from);
        }
        return Diagnostic{Severity::Warning, "UI.SAVE.MATERIALSTORE",
                          "Copying the material store into " + echo::path_utf8(to) + " did not finish, and " + echo::path_utf8(m->from)
                              + ", which it was copied from, is gone, so editing a made material's layers may start from its current map.",
                          {}, {}};
    }
    return queue_carry(m->from, to, m->since, false, "The project opened, but ");
}

std::vector<fs::path> arriving_stores(const fs::path& project) {
    if (project.empty()) return {};
    std::optional<Fallback> f = fallback_of_store(store_folder(project));
    return f ? std::move(f->stores) : std::vector<fs::path>{};
}

std::vector<fs::path> arriving_sources(const fs::path& project) {
    if (g_mutant_carry_no_fallback) return {};
    std::vector<fs::path> out = arriving_stores(project);
    for (fs::path& store : out) store /= "src";
    return out;
}

std::vector<fs::path> library_files(const fs::path& project) {
    if (project.empty()) return {};
    const fs::path         store = store_folder(project);
    std::vector<fs::path>  out;
    std::set<std::wstring> names;
    const auto             add_folder = [&](const fs::path& dir, const std::set<std::wstring>* handled) {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code kind;
            if (!it->is_regular_file(kind) || it->path().extension() == ".tmp") continue;
            const fs::path name = it->path().filename();
            if (handled != nullptr && handled->contains(journal_key(fs::path("library") / name))) continue;
            if (names.insert(lower(name.native())).second) out.push_back(it->path());
        }
    };
    add_folder(store / "library", nullptr);
    if (g_mutant_carry_no_library_fallback) return out;
    const std::optional<Fallback> f = fallback_of_store(store);
    if (!f) return out;
    std::set<std::wstring> handled;
    {
        const std::lock_guard library(carries().library);
        handled = read_journal(store, f->since);
    }
    for (const fs::path& from : f->stores) add_folder(from / "library", &handled);
    return out;
}

fs::path find_library_file(const fs::path& project, const fs::path& name) {
    const std::wstring wanted = lower(name.filename().native());
    for (fs::path& file : library_files(project))
        if (lower(file.filename().native()) == wanted) return std::move(file);
    return {};
}

std::unique_lock<std::recursive_mutex> lock_store_libraries() { return std::unique_lock(carries().library); }

bool remove_library_entry(const fs::path& project, const fs::path& name, std::error_code& ec) {
    ec.clear();
    if (project.empty()) return false;
    const fs::path                store = store_folder(project), relative = fs::path("library") / name.filename();
    const std::optional<Fallback> f = fallback_of_store(store);
    const std::lock_guard         lock(carries().library);
    const bool                    arriving = f && !find_library_file(project, name).empty() && !fs::exists(store / relative, ec);
    const bool                    removed = fs::remove(store / relative, ec);
    if (ec) return false;
    if (f) journal_add(store, f->since, relative);
    return removed || arriving;
}

bool copy_store(const fs::path& from, const fs::path& to) {
    std::set<std::wstring> copied;
    bool                   ok = true;
    const auto             copy_tree = [&](const fs::path& store, const std::set<std::wstring>* handled) {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(store, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code kind;
            if (!it->is_regular_file(kind)) continue;
            const fs::path relative = it->path().lexically_relative(store);
            if (bookkeeping(relative)) continue;
            if (handled != nullptr) {
                const std::string top = echo::path_utf8(*relative.begin());
                if (top != "src" && top != "library") continue;
                if (top == "library" && handled->contains(journal_key(relative))) continue;
            }
            if (!copied.insert(journal_key(relative)).second) continue;
            std::error_code write;
            fs::create_directories((to / relative).parent_path(), write);
            fs::copy_file(it->path(), to / relative, fs::copy_options::overwrite_existing, write);
            ok = ok && !write;
        }
        ok = ok && !ec;
    };
    copy_tree(from, nullptr);
    if (const std::optional<Fallback> f = fallback_of_store(from)) {
        std::set<std::wstring> handled;
        {
            const std::lock_guard library(carries().library);
            handled = read_journal(from, f->since);
        }
        for (const fs::path& store : f->stores) copy_tree(store, &handled);
    }
    return ok;
}

std::optional<StoreCarryProgress> store_carry_progress() {
    Carries&              c = carries();
    const std::lock_guard lock(c.mutex);
    if (!c.running) return std::nullopt;
    return StoreCarryProgress{c.done.load(), c.total.load(), c.running->to};
}

bool store_carry_stopping() {
    Carries&              c = carries();
    const std::lock_guard lock(c.mutex);
    return c.running.has_value() && c.running_stop.stop_requested();
}

bool store_carries_pending() {
    Carries&              c = carries();
    const std::lock_guard lock(c.mutex);
    return c.running.has_value() || !c.queue.empty();
}

std::vector<Diagnostic> take_store_carry_reports() {
    Carries&              c = carries();
    const std::lock_guard lock(c.mutex);
    return std::exchange(c.reports, {});
}

std::vector<Diagnostic> wait_store_carries() {
    Carries&         c = carries();
    std::unique_lock lock(c.mutex);
    c.changed.wait(lock, [&] { return c.queue.empty() && !c.running; });
    return std::exchange(c.reports, {});
}

void stop_store_carries() {
    Carries&     c = carries();
    std::jthread worker;
    {
        const std::lock_guard lock(c.mutex);
        worker = std::move(c.worker);
        c.queue.clear();
        c.latest.clear();
    }
    worker.request_stop();
}   // joins here, outside the lock the worker's finish takes

}  // namespace echo::ui::mated
