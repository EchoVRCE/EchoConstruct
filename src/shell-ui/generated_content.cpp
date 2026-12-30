#include <ui/app_jobs.hpp>
#include <ui/generated_content.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <echo/foundation/primitives.hpp>
#include <echo/distribution/owned_dir.hpp>
#include <echo/document-model/kit.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <ui/level_verdicts.hpp>
#include <ui/map_templates.hpp>
#include <ui/session.hpp>

namespace echo::ui {

namespace fs = std::filesystem;

namespace {

constexpr const wchar_t* kGenerators[] = {L"make_kits.exe", L"make_templates.exe"};
// make_kits imports every stock level for its spawn census; on a slow disk that is minutes, never an hour.
constexpr DWORD kGeneratorTimeoutMs = 60 * 60 * 1000;
constexpr int   kTemplateParts = 3;   // make_templates runs at once, about 400 MB each
constexpr float kKitsShare = 0.2f;    // of the time a pass takes; the templates are the rest

struct Job {
    std::mutex             mutex;
    GeneratedContentInputs requested;
    bool                   has_request{};
    bool                   running{};
    GeneratedContentStatus status;
};

Job& job() {
    static Job j;
    return j;
}

std::string read_bytes(const fs::path& path, bool& ok) {
    std::ifstream in(path, std::ios::binary);
    ok = static_cast<bool>(in);
    return ok ? std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()) : std::string();
}

std::string sha256_text(std::string_view bytes) {
    const Result<model::Sha256> sha = persist::sha256(std::span<const u8>(reinterpret_cast<const u8*>(bytes.data()), bytes.size()));
    return sha.ok() ? persist::sha256_hex(sha.value()) : std::string();
}

fs::path app_dir_of(const GeneratedContentInputs& in) { return in.app_dir.empty() ? executable_dir() : in.app_dir; }

fs::path cache_root_of(const GeneratedContentInputs& in) {
    if (!in.cache_root.empty()) return in.cache_root;
    const fs::path root = app_data_root();
    return root.empty() ? fs::path() : root / L"generated";
}

std::vector<fs::path> files_under(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code       ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) files.push_back(it->path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::vector<std::string> roster_levels(const std::string& roster) {
    std::vector<std::string> levels;
    std::size_t              at = 0;
    while (at < roster.size()) {
        std::size_t end = roster.find('\n', at);
        if (end == std::string::npos) end = roster.size();
        const std::string_view line(roster.data() + at, end - at);
        at = end + 1;
        if (line.empty() || line.front() == '#') continue;
        const std::size_t first = line.find('\t');
        if (first == std::string_view::npos) continue;
        const std::size_t second = line.find('\t', first + 1);
        levels.emplace_back(line.substr(first + 1, second == std::string_view::npos ? std::string_view::npos : second - first - 1));
    }
    return levels;
}

// Path, size and write time of each file: equal stamps mean the files were not replaced since the last hash.
std::string files_stamp(const std::vector<fs::path>& files) {
    std::string     stamp;
    std::error_code ec;
    for (const fs::path& file : files) {
        const std::uintmax_t size = fs::file_size(file, ec);
        if (ec) return {};
        const auto written = fs::last_write_time(file, ec);
        if (ec) return {};
        stamp += echo::generic_path_utf8(file) + '\t' + std::to_string(size) + '\t' + std::to_string(written.time_since_epoch().count()) + '\n';
    }
    return sha256_text(stamp);
}

// Hashing every stock level reads about 1 GB, so each launch reuses the hash of a level whose files keep the
// stamp recorded last time (<cache root>/level_hashes.tsv: stamp<TAB>sha256).
// Set once, when the editor closes.
HANDLE stop_event() {
    static const HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    return event;
}
bool stopping() { return WaitForSingleObject(stop_event(), 0) == WAIT_OBJECT_0; }

constexpr const char* kEditorClosed = "the editor was closed; they are made at the next start";

std::string level_hashes(const fs::path& corpus, const std::vector<std::string>& levels, const fs::path& root) {
    const fs::path memo_path = root / "level_hashes.tsv";
    std::unordered_map<std::string, std::string> memo;
    {
        std::ifstream in(memo_path, std::ios::binary);
        for (std::string line; std::getline(in, line);) {
            const std::size_t tab = line.find('\t');
            if (tab != std::string::npos) memo.emplace(line.substr(0, tab), line.substr(tab + 1));
        }
    }
    std::string listing, kept;
    for (const std::string& level : levels) {
        const std::string stamp = files_stamp(stock_level_files(corpus, level));
        std::string       sha;
        if (const auto found = memo.find(stamp); !stamp.empty() && found != memo.end()) sha = found->second;
        else if (!stopping()) sha = stock_level_sha256(corpus, level);   // the next start goes on from the ones kept
        if (!stamp.empty() && !sha.empty()) kept += stamp + '\t' + sha + '\n';
        listing += level + '\t' + sha + '\n';
    }
    std::error_code ec;
    fs::create_directories(root, ec);
    const fs::path temp = root / ("level_hashes.tsv." + std::to_string(GetCurrentProcessId()));
    {
        std::ofstream out(temp, std::ios::binary);
        out << kept;
    }
    fs::rename(temp, memo_path, ec);   // best effort: without it the next launch hashes the levels again
    if (ec) fs::remove(temp, ec);
    return listing;
}

// Everything a pass reads, hashed: a changed game file, recipe or generator gives a new cache folder.
std::string content_key(const GeneratedContentInputs& in, const fs::path& app, const fs::path& root, std::string& error) {
    std::string listing = "generated content v" + std::to_string(kGeneratedContentVersion) + "\n";
    bool        ok = false;
    for (const wchar_t* name : kGenerators) {
        const std::string bytes = read_bytes(app / name, ok);
        if (!ok) {
            error = echo::path_utf8(fs::path(name)) + " is not beside the editor; the installation is incomplete";
            return {};
        }
        listing += echo::path_utf8(fs::path(name)) + '\t' + sha256_text(bytes) + '\n';
    }
    for (const char* folder : {"kits", "modes"}) {
        const fs::path dir = app / "data" / folder;
        for (const fs::path& file : files_under(dir)) {
            const std::string bytes = read_bytes(file, ok);
            listing += echo::generic_path_utf8(fs::relative(file, app)) + '\t' + sha256_text(bytes) + '\n';
        }
    }
    const std::string roster = read_bytes(in.roster, ok);
    if (!ok) {
        error = "the level roster " + echo::path_utf8(in.roster) + " cannot be read";
        return {};
    }
    listing += "roster\t" + sha256_text(roster) + '\n';
    listing += level_hashes(in.corpus, roster_levels(roster), root);
    if (stopping()) {
        error = kEditorClosed;
        return {};
    }
    return sha256_text(listing);
}

std::wstring environment_with(const std::wstring& name, const std::wstring& value) {
    std::wstring block;
    if (wchar_t* env = GetEnvironmentStringsW()) {
        for (const wchar_t* entry = env; *entry != L'\0'; entry += wcslen(entry) + 1) {
            const std::wstring_view text(entry);
            if (text.size() > name.size() && text[name.size()] == L'='
                && CompareStringOrdinal(text.data(), static_cast<int>(name.size()), name.c_str(), static_cast<int>(name.size()), TRUE) == CSTR_EQUAL) {
                continue;
            }
            block.append(text).push_back(L'\0');
        }
        FreeEnvironmentStringsW(env);
    }
    block.append(name).append(L"=").append(value).push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

void append_argument(std::wstring& cmd, const std::wstring& arg) {
    cmd += L" \"";
    std::size_t slashes = 0;
    for (const wchar_t ch : arg) {
        if (ch == L'\\') {
            ++slashes;
            continue;
        }
        cmd.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        cmd += ch;
    }
    cmd.append(slashes * 2, L'\\');
    cmd += L'"';
}

// The last FAIL line of a generator's log, else its last line: what the status shows.
std::string log_reason(const fs::path& log) {
    std::ifstream in(log, std::ios::binary);
    std::string   last, last_fail;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        last = line;
        if (line.starts_with("FAIL")) last_fail = line;
    }
    return last_fail.empty() ? last : last_fail;
}

// Runs one generator hidden, its output in `log`, inside a job object that ends it if the editor exits first. Below
// normal priority, not idle: a new user waits for it. Empty on exit code 0, else why not.
std::string run_generator(const fs::path& exe, const std::vector<fs::path>& args, const fs::path& log, const std::wstring& environment) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) return "cannot write " + echo::path_utf8(log);
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    for (const fs::path& arg : args) append_argument(cmd, arg.wstring());

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::wstring        env = environment;
    const BOOL started = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                        CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
                                        env.empty() ? nullptr : env.data(), nullptr, &si, &pi);
    const DWORD start_error = GetLastError();
    CloseHandle(out);
    if (!started) return "could not start " + echo::path_utf8(exe.filename()) + " (error " + std::to_string(start_error) + ")";

    HANDLE                                  kill_on_close = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION    limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (kill_on_close != nullptr) {
        SetInformationJobObject(kill_on_close, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        AssignProcessToJobObject(kill_on_close, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    const HANDLE ends[] = {pi.hProcess, stop_event()};
    const DWORD  ended = WaitForMultipleObjects(2, ends, FALSE, kGeneratorTimeoutMs);
    const bool   finished = ended == WAIT_OBJECT_0;
    DWORD      code = 1;
    if (finished) GetExitCodeProcess(pi.hProcess, &code);
    else if (TerminateProcess(pi.hProcess, 1)) WaitForSingleObject(pi.hProcess, 5000);   // its files are free again after that
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (kill_on_close != nullptr) CloseHandle(kill_on_close);
    if (ended == WAIT_OBJECT_0 + 1) return kEditorClosed;
    if (!finished) return echo::path_utf8(exe.filename()) + " did not finish within " + std::to_string(kGeneratorTimeoutMs / 60000) + " minutes";
    if (code != 0) return echo::path_utf8(exe.filename()) + " failed: " + log_reason(log);
    return {};
}

GeneratedContentStatus failed(std::string why) {
    GeneratedContentStatus s;
    s.state = GeneratedState::Failed;
    s.message = "Kits and map templates could not be made from your game files: " + why
                + ". Kit and template features stay unavailable until this is fixed.";
    return s;
}

bool every_kit_reads(const fs::path& kits) {
    return std::ranges::all_of(kits::read_kits(kits), [](const Result<kits::Kit>& kit) { return kit.has_value(); });
}

// Own kits: the ones a user saved or was sent. They live in <app data>/kits, which no update touches, and the generated
// folder holds copies. Editors up to 0.2.1 wrote them only into the generated folder of that day.
fs::path own_kits_of(const fs::path& cache_root) { return cache_root.empty() ? fs::path() : cache_root.parent_path() / "kits"; }

bool is_own_kit(const fs::path& kits, const fs::path& name) {
    std::error_code ec;
    return name.extension() == ".tsv" && name != "frames.tsv" && name != "singletons.tsv" && !fs::exists(kits / "recipes" / name, ec);
}

std::vector<fs::path> own_kits_in(const fs::path& kits) {
    std::vector<fs::path> files;
    std::error_code       ec;
    for (fs::directory_iterator it(kits, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code unread;
        if (it->is_regular_file(unread) && is_own_kit(kits, it->path().filename())) files.push_back(it->path());
    }
    std::ranges::sort(files);
    return files;
}

// Every folder that may hold own kits: the finished generated ones, newest first, then the editor's own, where a kit
// landed when it was saved before the first pass had ended.
std::vector<fs::path> kit_folders(const fs::path& cache_root, const fs::path& app) {
    std::vector<std::pair<fs::file_time_type, fs::path>> finished;
    std::error_code                                      ec;
    for (fs::directory_iterator it(cache_root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code missing;
        const auto      made = fs::last_write_time(it->path() / "complete", missing);
        if (!missing) finished.emplace_back(made, it->path() / "kits");
    }
    std::ranges::sort(finished, std::greater{});
    std::vector<fs::path> folders;
    for (auto& [made, kits] : finished) folders.push_back(std::move(kits));
    folders.push_back(app / "data" / "kits");
    return folders;
}

std::optional<kits::Kit> readable_kit(const std::string& text, const std::string& key) {
    Result<kits::Kit> kit = kits::parse_kit(text);
    if (!kit.has_value() || kit.value().key != key) return std::nullopt;
    return std::move(kit.value());
}

// Moves a damaged file out of the way under another ending; it is never deleted.
bool set_aside(const fs::path& file) {
    std::error_code ec;
    for (int n = 1; n < 1000; ++n) {
        fs::path aside = file;
        aside += n == 1 ? ".damaged" : ".damaged" + std::to_string(n);
        if (fs::exists(aside, ec)) continue;
        fs::rename(file, aside, ec);
        return !ec;
    }
    return false;
}

// Copies a kit into `to`. Another kit with that name stays, and this one gets the next free number.
bool copy_kit(const fs::path& file, const fs::path& to) {
    bool              ok = false;
    const std::string text = read_bytes(file, ok);
    if (!ok) return false;
    const std::string        stem = echo::path_utf8(file.stem());
    std::optional<kits::Kit> kit = readable_kit(text, stem);
    for (int n = 1; n < 1000; ++n) {
        const std::string key = n == 1 ? stem : stem + "_" + std::to_string(n);
        std::string       bytes = text;
        if (n > 1) {
            if (!kit) return true;   // damaged, and a good one has its name: it stays where it is
            kit->key = key;
            std::ostringstream out;
            kits::write_kit(out, *kit);
            bytes = std::move(out).str();
        }
        fs::path        target = to / echo::path_from_utf8(key);
        std::error_code ec;
        target += ".tsv";
        if (fs::exists(target, ec)) {
            const std::string there = read_bytes(target, ok);
            if (ok && there == bytes) return true;
            if (!ok || !kit || readable_kit(there, key)) continue;
            if (!set_aside(target)) return false;
        }
        fs::path part = target;
        part += ".part-" + std::to_string(GetCurrentProcessId());
        {
            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            out << bytes;
            if (!out.flush()) ec = std::make_error_code(std::errc::io_error);
        }
        if (!ec) fs::rename(part, target, ec);
        if (!ec) return true;
        std::error_code ignored;
        fs::remove(part, ignored);
        return false;
    }
    return false;
}

// Brings every own kit an earlier editor left in a generated folder into `own`. False when one could not be copied.
bool gather_own_kits(const std::vector<fs::path>& folders, const fs::path& own, std::vector<std::string>& notes) {
    bool all = true;
    for (const fs::path& folder : folders) {
        for (const fs::path& file : own_kits_in(folder)) {
            std::error_code ec;
            fs::create_directories(own, ec);
            if (copy_kit(file, own)) continue;
            notes.push_back("Your piece " + echo::path_utf8(file) + " could not be copied to " + echo::path_utf8(own) + ". It stays where it is; check that the disk has room.");
            all = false;
        }
    }
    return all;
}

// A damaged own kit is named and left in `own`; the Library shows the others.
void show_own_kits(const fs::path& own, const fs::path& kits, std::vector<std::string>& notes) {
    for (const fs::path& file : own_kits_in(own)) {
        bool              ok = false;
        const std::string text = read_bytes(file, ok);
        if (ok && readable_kit(text, echo::path_utf8(file.stem()))) {
            if (!copy_kit(file, kits)) notes.push_back("Your piece " + echo::path_utf8(file) + " could not be copied into the Library's folder. Check that the disk has room, then restart the editor.");
            continue;
        }
        notes.push_back("Your piece " + echo::path_utf8(file) + " is damaged, so the Library leaves it out. The file is kept; your other pieces are not affected.");
        const fs::path shown = kits / file.filename();
        if (is_own_kit(kits, file.filename()) && read_bytes(shown, ok) == text && ok) (void)set_aside(shown);
    }
}

GeneratedContentStatus ready(const fs::path& dir) {
    GeneratedContentStatus s;
    s.state = GeneratedState::Ready;
    s.message = "Kits and map templates are ready.";
    s.kits = dir / "kits";
    s.templates = dir / "templates";
    return s;
}

std::string missing_output(const fs::path& work, const fs::path& app) {
    for (const fs::path& recipe : files_under(app / "data" / "kits" / "recipes")) {
        if (recipe.extension() == ".tsv" && !fs::is_regular_file(work / "kits" / recipe.filename()))
            return "make_kits wrote no " + echo::path_utf8(recipe.filename());
    }
    for (const fs::path& file : files_under(work / "templates"))
        if (file.extension() == ".tsv") return {};
    return "make_templates wrote no template";
}

// Of the starting maps make_templates has to write, the ones that are there.
float templates_written(const fs::path& folder) {
    const auto total = template_recipes().size() + starter_recipes().size();
    const auto made = std::ranges::count_if(files_under(folder), [](const fs::path& file) { return file.extension() == ".tsv"; });
    return std::min(1.f, static_cast<float>(made) / static_cast<float>(std::max<std::size_t>(total, 1)));
}

GeneratedContentStatus generate(const GeneratedContentInputs& in, const std::function<void(const std::string&, float share)>& progress) {
    if (in.corpus.empty()) {
        GeneratedContentStatus s;
        s.message = "Kits and map templates are made from your game's own levels once the game data folder is set.";
        return s;
    }
    const fs::path app = app_dir_of(in);
    if (const fs::path shipped = shipped_kits_dir(app); !shipped.empty()) {
        GeneratedContentStatus s = ready(app);
        s.kits = shipped;
        return s;
    }
    const fs::path root = cache_root_of(in);
    if (root.empty()) return failed("LOCALAPPDATA is not set, so there is no folder to keep them in");
    const fs::path           own = own_kits_of(root);
    std::vector<std::string> notes;
    const bool               gathered = gather_own_kits(kit_folders(root, app), own, notes);
    const auto               with_own_kits = [&](GeneratedContentStatus s) {
        show_own_kits(own, s.kits, notes);
        s.notes = std::move(notes);
        return s;
    };

    progress("Checking your game files for kits and map templates...", -1.f);
    std::string error;
    const std::string key = content_key(in, app, root, error);
    if (key.empty()) return failed(error.empty() ? "the game files could not be hashed" : error);
    const fs::path dir = root / key.substr(0, 32);
    std::error_code ec;
    bool            ok = false;
    bool            remade = false;
    if (read_bytes(dir / "complete", ok) == key && ok) {
        // Own kits are shown first: a damaged one is set aside there, so what still fails below is one of the editor's.
        const GeneratedContentStatus kept = with_own_kits(ready(dir));
        if (detail::g_trust_damaged_cache || !gathered || every_kit_reads(dir / "kits")) return kept;
        // a damaged kit in the cache would refuse (KIT.GRAMMAR.*) on every start, so the pass makes them all again
        remade = true;
    }

    constexpr const char* kMaking = "Making kits and map templates from your game files. This runs once per game version and takes a few "
                                    "minutes; kit and template features become available when it ends.";
    progress(kMaking, -1.f);   // nothing to count until the templates are written
    const fs::path work = root / (key.substr(0, 32) + ".work-" + std::to_string(GetCurrentProcessId()));
    // Only a folder this pass marked as its own is ever removed (INCIDENT delete-safety).
    if (Status cleared = dist::remove_owned_dir(work); !cleared.ok()) return failed(cleared.diagnostics().front().message);
    if (Status made = dist::make_owned_dir(work); !made.ok()) return failed(made.diagnostics().front().message);
    fs::copy(app / "data" / "kits", work / "kits", fs::copy_options::recursive, ec);
    if (!ec) fs::copy(app / "data" / "modes", work / "modes", fs::copy_options::recursive, ec);
    if (ec) {
        (void)dist::remove_owned_dir(work);
        return failed("the shipped recipes could not be copied into " + echo::path_utf8(work));
    }
    std::string why = run_generator(app / kGenerators[0],
                                    {"--corpus", in.corpus, "--roster", in.roster, "--kits", work / "kits", "--modes", work / "modes",
                                     "--recipes", work / "kits" / "recipes"},
                                    work / "make_kits.log", {});
    if (why.empty()) {
        const std::wstring environment = environment_with(L"ECHO_KITS_DIR", (work / "kits").wstring());
        std::vector<std::future<std::string>> parts;
        for (int part = 1; part <= kTemplateParts; ++part) {
            parts.push_back(ui::app_async([&, part] {
                return run_generator(app / kGenerators[1],
                                     {"--corpus", in.corpus, "--out", work / "templates", "--kits", work / "kits", "--roster", in.roster,
                                      "--symbol-pool", in.symbol_pool, "--level-names", in.level_names,
                                      "--part", std::to_string(part) + "/" + std::to_string(kTemplateParts)},
                                     work / ("make_templates_" + std::to_string(part) + ".log"), environment);
            }));
        }
        for (std::future<std::string>& part : parts) {
            while (part.wait_for(std::chrono::milliseconds(500)) != std::future_status::ready)
                progress(kMaking, kKitsShare + (1.f - kKitsShare) * templates_written(work / "templates"));
            if (std::string failure = part.get(); why.empty()) why = std::move(failure);
        }
    }
    if (stopping()) {
        (void)dist::remove_owned_dir(work);
        return failed(kEditorClosed);
    }
    if (why.empty()) why = missing_output(work, app);
    if (!why.empty()) return failed(why + " (logs in " + echo::path_utf8(work) + ")");

    {
        std::ofstream marker(work / "complete", std::ios::binary);
        marker << key;
        if (!marker) return failed("cannot write " + echo::path_utf8(work / "complete"));
    }
    if (remade) {
        if (Status cleared = dist::remove_owned_dir(dir); !cleared.ok()) return failed(cleared.diagnostics().front().message);
    }
    fs::rename(work, dir, ec);
    if (ec) {
        // Another editor finished the same pass first: its folder is as good as ours.
        if (read_bytes(dir / "complete", ok) == key && ok) {
            (void)dist::remove_owned_dir(work);
            return with_own_kits(ready(dir));
        }
        return failed("cannot move " + echo::path_utf8(work) + " to " + echo::path_utf8(dir));
    }
    GeneratedContentStatus made = with_own_kits(ready(dir));
    if (remade) made.message = "A kit kept from an earlier start was damaged, so kits and map templates were made again. " + made.message;
    return made;
}

}  // namespace

fs::path shipped_kits_dir(const fs::path& app_dir) {
    const fs::path dir = app_dir / "data" / "kits";
    bool           any = false;
    for (const fs::path& recipe : files_under(dir / "recipes")) {
        if (recipe.extension() != ".tsv") continue;
        if (!fs::is_regular_file(dir / recipe.filename())) return {};
        any = true;
    }
    return any ? dir : fs::path();
}

// Fixed for the process: a build tree either ships its kits or it does not.
const fs::path& own_shipped_kits() {
    static const fs::path dir = shipped_kits_dir(executable_dir());
    return dir;
}

GeneratedContentStatus generate_content(const GeneratedContentInputs& in) {
    return generate(in, [](const std::string&, float) {});
}

std::string generated_content_key(const GeneratedContentInputs& in, std::string& error) {
    return content_key(in, app_dir_of(in), cache_root_of(in), error);
}

void request_generated_content(const GeneratedContentInputs& in) {
    Job& j = job();
    {
        const std::lock_guard lock(j.mutex);
        if (j.has_request && j.requested == in) return;
        j.requested = in;
        j.has_request = true;
        if (j.running) return;
        j.running = true;
        j.status = {GeneratedState::Working, "Checking your game files for kits and map templates...", {}, {}};
    }
    ui::app_detach([&j] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // kit and template generation yields to the UI
        for (;;) {
            GeneratedContentInputs snapshot;
            {
                const std::lock_guard lock(j.mutex);
                snapshot = j.requested;
            }
            GeneratedContentStatus result;
            try {
                result = generate(snapshot, [&](const std::string& message, float share) {
                    const std::lock_guard lock(j.mutex);
                    if (j.requested == snapshot) j.status = {.state = GeneratedState::Working, .message = message, .share = share};
                });
            } catch (const std::exception& error) {
                result = failed(std::string("an unexpected error stopped the work: ") + error.what());
            }
            const std::lock_guard lock(j.mutex);
            if (j.requested == snapshot || stopping()) {
                j.status = std::move(result);
                j.running = false;
                return;
            }
        }
    });
}

void stop_generated_content() { SetEvent(stop_event()); }

GeneratedContentStatus generated_content_status() {
    const std::lock_guard lock(job().mutex);
    return job().status;
}

fs::path available_kits_dir() {
    if (const char* env = std::getenv("ECHO_KITS_DIR"); env != nullptr && *env != '\0') return env;
    if (GeneratedContentStatus s = generated_content_status(); s.state == GeneratedState::Ready) return s.kits;
    return own_shipped_kits();
}

fs::path kits_save_dir() {
    if (fs::path dir = available_kits_dir(); !dir.empty()) return dir;
    const fs::path own = own_kits_of(cache_root_of({}));
    if (own.empty()) return executable_dir() / "data" / "kits";
    std::error_code ec;
    fs::create_directories(own, ec);
    return own;
}

Status delete_own_kit(std::string_view key) {
    fs::path name = echo::path_from_utf8(key);
    name += ".tsv";
    std::vector<fs::path> folders{available_kits_dir()};
    // A copy left in any generated folder would bring the kit back on the next start.
    if (std::getenv("ECHO_KITS_DIR") == nullptr && own_shipped_kits().empty()) {
        const fs::path root = cache_root_of({});
        folders = kit_folders(root, executable_dir());
        folders.push_back(own_kits_of(root));
    }
    for (const fs::path& folder : folders) {
        std::error_code ec;
        if (folder.empty() || !is_own_kit(folder, name)) continue;
        fs::remove(folder / name, ec);
        if (ec) return Status({{Severity::Blocking, "KIT.DELETE", echo::path_utf8(folder / name) + " could not be deleted: " + ec.message(), {}, {}}});
    }
    return {};
}

fs::path available_templates_dir() {
    if (GeneratedContentStatus s = generated_content_status(); s.state == GeneratedState::Ready) return s.templates;
    return own_shipped_kits().empty() ? fs::path() : executable_dir() / "templates";
}

}  // namespace echo::ui
