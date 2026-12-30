// MATED P4: the Project and User material libraries (design section 4.4). Listing, stamps and reads run on the
// index's own thread; the UI thread only sets a flag and swaps finished results in.
#include <ui/material_file.hpp>
#include <ui/session.hpp>
#include "material_file_internal.hpp"
#include "material_sidecar.hpp"

#include <echo/foundation/app_data.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>

namespace echo::ui {
namespace fs = std::filesystem;
using namespace ecmat_detail;

namespace ecmat_detail {
std::atomic<std::thread::id> g_last_scan_thread{};
// Test hook: the thread that ran the most recent library scan.
std::thread::id last_library_scan_thread() { return g_last_scan_thread.load(); }
}  // namespace ecmat_detail

namespace {

template <class T>
Result<T> fail(std::string code, std::string message, std::string subject = {}) {
    return Result<T>(std::vector<Diagnostic>{diag(Severity::Blocking, std::move(code), std::move(message), std::move(subject))});
}
std::string first_message(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags)
        if (d.severity == Severity::Blocking) return d.message;
    return diags.empty() ? std::string("it failed") : diags.front().message;
}

fs::path environment_path(const wchar_t* name) {
    wchar_t* value = nullptr;
    std::size_t length = 0;
    if (_wdupenv_s(&value, &length, name) != 0 || value == nullptr) return {};
    fs::path out = value[0] != L'\0' ? fs::path(value) : fs::path();
    std::free(value);
    return out;
}

bool is_ecmat(const fs::path& file) {
    std::string ext = path_utf8(file.extension());
    std::ranges::transform(ext, ext.begin(), [](char ch) { return static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); });
    return ext == ".ecmat";
}

// [A-Za-z0-9 _-.], 1-64 characters, no leading or trailing dot or space, never a Windows device name.
std::string sanitize_name(std::string_view name) {
    std::string out;
    for (const char ch : name) {
        const bool keep = std::isalnum(static_cast<unsigned char>(ch)) || ch == ' ' || ch == '_' || ch == '-' || ch == '.';
        out.push_back(keep ? ch : '_');
        if (out.size() == 64) break;
    }
    const auto edge = [](char ch) { return ch == ' ' || ch == '.'; };
    while (!out.empty() && edge(out.back())) out.pop_back();
    while (!out.empty() && edge(out.front())) out.erase(out.begin());
    if (out.find_first_not_of('_') == std::string::npos) return {};
    std::string upper = out.substr(0, out.find('.'));
    std::ranges::transform(upper, upper.begin(), [](char ch) { return static_cast<char>(std::toupper(static_cast<unsigned char>(ch))); });
    constexpr std::string_view kDevices[] = {"CON", "PRN", "AUX", "NUL"};
    const bool numbered = upper.size() == 4 && (upper.starts_with("COM") || upper.starts_with("LPT")) && upper[3] >= '1' && upper[3] <= '9';
    if (numbered || std::ranges::find(kDevices, upper) != std::end(kDevices)) out.insert(out.begin(), '_');
    return out;
}

bool same_folder(const fs::path& a, const fs::path& b) {
    if (a.empty() || b.empty()) return false;
    std::error_code ea, eb;
    const fs::path ca = fs::weakly_canonical(a, ea), cb = fs::weakly_canonical(b, eb);
    return !ea && !eb && ca == cb;
}

}  // namespace

fs::path library_dir(const EditorController& c, LibraryScope scope) {
    if (scope == LibraryScope::Project) {
        const fs::path& project = c.session().project_path();
        if (project.empty()) return {};
        fs::path dir = project;
        dir += ".materials.d";
        return dir / "library";
    }
    if (fs::path override_dir = environment_path(L"ECHO_MATERIAL_LIBRARY"); !override_dir.empty()) return override_dir;
    const fs::path app_data = environment_path(L"APPDATA");
    return app_data_place("materials", app_data.empty() ? fs::path() : app_data / "EchoConstruct" / "materials");
}

Result<fs::path> save_to_library(const EditorController& c, ResourceId id, LibraryScope scope, std::string_view name, bool overwrite,
                                 std::span<const u8> thumb_rgba) {
    const fs::path dir = library_dir(c, scope);
    if (dir.empty())
        return fail<fs::path>("MAT.LIB.IO", scope == LibraryScope::Project ? "Save the map first: its material library sits beside the map's file."
                                                                           : "There is no user folder to keep the material library in.");
    const std::string stem = sanitize_name(name);
    if (stem.empty()) return fail<fs::path>("MAT.LIB.NAME", "Give the material a name with at least one letter or digit.");
    const fs::path target = dir / (stem + ".ecmat");
    std::error_code ec;
    // Held to the rename: a carry landing an entry of the same name meanwhile would replace this one unseen.
    std::unique_lock<std::recursive_mutex> landing;
    if (scope == LibraryScope::Project) landing = mated::lock_store_libraries();
    const bool taken = scope == LibraryScope::Project ? !mated::find_library_file(c.session().project_path(), target.filename()).empty()
                                                      : fs::exists(target, ec);
    if (!overwrite && taken)
        return fail<fs::path>("MAT.LIB.EXISTS", "The library already has a material called '" + stem + "'. Pick another name, or replace it.", path_utf8(target));

    Result<EcmatPackage> package = package_material(c, id, thumb_rgba);
    if (!package.has_value()) return Result<fs::path>(std::vector<Diagnostic>(package.diagnostics().begin(), package.diagnostics().end()));
    if (!name.empty()) package.value().name = std::string(name);
    Result<std::vector<u8>> bytes = write_ecmat(package.value());
    if (!bytes.has_value()) return Result<fs::path>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));

    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) return fail<fs::path>("MAT.LIB.IO", "Cannot create the library folder " + path_utf8(dir) + ".", path_utf8(dir));
    fs::path temp = target;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.value().data()), static_cast<std::streamsize>(bytes.value().size()));
        if (!out) {
            out.close();
            fs::remove(temp, ec);
            return fail<fs::path>("MAT.LIB.IO", "Cannot write into the library folder " + path_utf8(dir) + ".", path_utf8(dir));
        }
    }
    fs::rename(temp, target, ec);
    if (ec) {
        std::error_code ignore;
        fs::remove(temp, ignore);
        return fail<fs::path>("MAT.LIB.IO", "Cannot save " + path_utf8(target) + " (" + ec.message() + ").", path_utf8(target));
    }
    Result<fs::path> out(target);
    for (const Diagnostic& d : package.diagnostics()) out.add(d);
    return out;
}

Status remove_from_library(const EditorController& c, const fs::path& file) {
    const fs::path& project = c.session().project_path();
    bool in_project = is_ecmat(file) && same_folder(file.parent_path(), library_dir(c, LibraryScope::Project));
    if (is_ecmat(file))
        for (const fs::path& store : mated::arriving_stores(project)) in_project = in_project || same_folder(file.parent_path(), store / "library");
    const bool inside = in_project || (is_ecmat(file) && same_folder(file.parent_path(), library_dir(c, LibraryScope::User)));
    if (!inside)
        return Status(std::vector<Diagnostic>{diag(Severity::Blocking, "MAT.LIB.OUTSIDE", "Only a material file inside a library folder can be removed here.", path_utf8(file))});
    std::error_code ec;
    if (in_project) {
        if (mated::remove_library_entry(project, file.filename(), ec)) return {};
        return Status(std::vector<Diagnostic>{
            diag(Severity::Blocking, "MAT.LIB.IO", "Cannot remove " + path_utf8(file) + (ec ? " (" + ec.message() + ")." : ": it is not there."), path_utf8(file))});
    }
    if (!fs::remove(file, ec) || ec)
        return Status(std::vector<Diagnostic>{
            diag(Severity::Blocking, "MAT.LIB.IO", "Cannot remove " + path_utf8(file) + (ec ? " (" + ec.message() + ")." : ": it is not there."), path_utf8(file))});
    return {};
}

struct MaterialLibraryIndex::State {
    struct Stamp {
        std::size_t count{};
        i64 newest{};
        std::size_t where{};   // the files' paths: an entry still arriving moves from the source store into the project's
        bool operator==(const Stamp&) const = default;
    };
    struct Folder {
        fs::path dir;
        Stamp stamp;
        bool scanned{};
        std::vector<LibraryEntry> entries;
    };

    std::mutex mutex;
    std::condition_variable wake;
    bool requested{}, quit{};
    std::array<fs::path, 2> request_dirs;
    fs::path request_project;
    std::shared_ptr<const importers::ResourceCatalog> request_catalog;
    std::vector<LibraryEntry> finished;
    std::atomic<bool> ready{};

    // Scan thread only.
    std::array<Folder, 2> folders;
    std::shared_ptr<const importers::ResourceCatalog> catalog;

    // UI thread only.
    std::vector<LibraryEntry> entries;
};

namespace {

using IndexState = MaterialLibraryIndex::State;

std::vector<fs::path> ecmat_files(const fs::path& dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return files;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        if (it->is_regular_file(entry_ec) && is_ecmat(it->path())) files.push_back(it->path());
    }
    return files;
}

IndexState::Stamp stamp_of(const std::vector<fs::path>& files) {
    IndexState::Stamp stamp;
    stamp.count = files.size();
    for (const fs::path& file : files) {
        std::error_code ec;
        stamp.newest = std::max<i64>(stamp.newest, fs::last_write_time(file, ec).time_since_epoch().count());
        stamp.where += std::hash<std::wstring>{}(file.native());
    }
    return stamp;
}

LibraryEntry read_entry(LibraryScope scope, const fs::path& file, const importers::ResourceCatalog* catalog) {
    LibraryEntry e;
    e.scope = scope;
    e.file = file;
    e.name = path_utf8(file.stem());
    Result<ReadPackage> read = read_package_file(file, true);
    if (!read.has_value()) {
        e.why = first_message(read.diagnostics());
        return e;
    }
    const EcmatPackage& p = read.value().package;
    if (!p.name.empty()) e.name = p.name;
    e.pass = p.pass;
    e.caps = read.value().caps;
    for (const auto& [name, data] : p.files)
        if (name == "thumb.png") e.thumb_rgba = decode_thumb_png(data);
    e.fits = catalog == nullptr || catalog->material(p.base) != nullptr;
    if (!e.fits) {
        const std::string label = p.base_label.empty() ? std::string("an unnamed game material") : p.base_label;
        e.why = "This material is built on '" + label + "', which this game version doesn't have.";
    }
    return e;
}

void scan_loop(const std::shared_ptr<IndexState>& state) {
    IndexState& s = *state;
    for (;;) {
        std::array<fs::path, 2> dirs;
        fs::path project;
        std::shared_ptr<const importers::ResourceCatalog> catalog;
        {
            std::unique_lock lock(s.mutex);
            s.wake.wait(lock, [&] { return s.requested || s.quit; });
            if (s.quit) return;
            s.requested = false;
            dirs = s.request_dirs;
            project = s.request_project;
            catalog = s.request_catalog;
        }
        g_last_scan_thread.store(std::this_thread::get_id());
        const bool catalog_changed = catalog != s.catalog;
        s.catalog = catalog;
        bool changed = false;
        for (std::size_t i = 0; i < s.folders.size(); ++i) {
            IndexState::Folder& folder = s.folders[i];
            std::vector<fs::path> files = ecmat_files(dirs[i]);
            if (i == static_cast<std::size_t>(LibraryScope::Project) && !project.empty()) {
                files = mated::library_files(project);
                std::erase_if(files, [](const fs::path& file) { return !is_ecmat(file); });
            }
            const IndexState::Stamp stamp = stamp_of(files);
            if (folder.scanned && folder.dir == dirs[i] && folder.stamp == stamp && !catalog_changed) continue;
            std::ranges::sort(files);
            std::vector<LibraryEntry> entries;
            entries.reserve(files.size());
            for (const fs::path& file : files) entries.push_back(read_entry(static_cast<LibraryScope>(i), file, catalog.get()));
            std::ranges::stable_sort(entries, [](const LibraryEntry& a, const LibraryEntry& b) { return a.name < b.name; });
            folder = {dirs[i], stamp, true, std::move(entries)};
            changed = true;
        }
        if (!changed) continue;
        std::vector<LibraryEntry> all;
        for (const IndexState::Folder& folder : s.folders) all.insert(all.end(), folder.entries.begin(), folder.entries.end());
        std::lock_guard lock(s.mutex);
        s.finished = std::move(all);
        s.ready.store(true, std::memory_order_release);
    }
}

}  // namespace

MaterialLibraryIndex::MaterialLibraryIndex() : s_(std::make_shared<State>()) {
    std::thread([state = s_] { scan_loop(state); }).detach();
}

// Never joins: a scan of a slow network folder must not hold up closing the window. The thread owns the state too.
MaterialLibraryIndex::~MaterialLibraryIndex() {
    std::lock_guard lock(s_->mutex);
    s_->quit = true;
    s_->wake.notify_one();
}

void MaterialLibraryIndex::request_scan(const EditorController& c) {
    std::array<fs::path, 2> dirs{library_dir(c, LibraryScope::Project), library_dir(c, LibraryScope::User)};
    std::shared_ptr<const importers::ResourceCatalog> catalog = c.resource_catalog();
    std::lock_guard lock(s_->mutex);
    s_->request_dirs = std::move(dirs);
    s_->request_project = c.session().project_path();
    s_->request_catalog = std::move(catalog);
    s_->requested = true;
    s_->wake.notify_one();
}

bool MaterialLibraryIndex::poll() {
    if (!s_->ready.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(s_->mutex);
    s_->entries.swap(s_->finished);
    s_->ready.store(false, std::memory_order_relaxed);
    return true;
}

std::span<const LibraryEntry> MaterialLibraryIndex::entries() const noexcept { return s_->entries; }

}  // namespace echo::ui
