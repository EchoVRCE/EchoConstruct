// The private copy of the game that Play starts. The player's game folder is only read.
#include "evr_internal.hpp"

#include <windows.h>

#include <algorithm>

#include <echo/evr/test_copy_marker.hpp>

namespace echo::evr {

using namespace detail;

namespace {

// The runtime's own settings in the copy: count no failed starts, fetch no maps, look for no updates.
constexpr std::string_view kCopyConfig = "{\n  \"dev\": true,\n  \"cdn\": false,\n  \"feed\": \"http://127.0.0.1:9/none\"\n}\n";

// A release that carries this would start it in place of our map loader.
constexpr std::string_view kOtherMapLoader = "echo_editor_loader.dll";

fs::path copy_bin(const fs::path& root) { return root / L"bin" / L"win10"; }
fs::path marker_of(const fs::path& root) { return copy_bin(root) / kTestCopyMarkerName; }

bool same_path(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const fs::path x = fs::weakly_canonical(a, ec), y = fs::weakly_canonical(b, ec);
    return !x.empty() && _wcsicmp(x.c_str(), y.c_str()) == 0;
}

// Directly in our playtest folder, and no link on the way: nothing outside can be reached through it.
bool is_our_place(const fs::path& root, const Seams& seams) {
    if (seams.playtest_dir.empty() || !seams.playtest_dir.is_absolute() || !root.has_filename()) return false;
    if (root.lexically_normal() != root || !same_path(root.parent_path(), seams.playtest_dir)) return false;
    return !is_link(root) && !is_link(root / L"bin") && !is_link(copy_bin(root));
}

bool has_marker(const fs::path& root) { return read_file(marker_of(root), 4096) == std::string(kTestCopyMarkerText); }

bool holds_files(const fs::path& dir) {
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (is_link(it->path()) || !it->is_directory(ec) || holds_files(it->path())) return true;
    }
    return false;
}

bool is_program_file(const fs::path& file) {
    const std::string name = lowered(path_utf8(file.filename()));
    if (name == "hid.dll" || name == "dbgcore.dll") return false;   // a mod's way in
    static constexpr std::string_view kKinds[] = {".exe", ".dll", ".json", ".ini", ".cfg", ".dat", ".bin"};
    return std::find(std::begin(kKinds), std::end(kKinds), lowered(path_utf8(file.extension()))) != std::end(kKinds);
}

struct Item { fs::path from, to; std::uint64_t size = 0; };

bool is_current(const Item& item) {
    std::error_code a, b, c, d;
    return fs::file_size(item.to, a) == item.size && !a && fs::last_write_time(item.from, b) == fs::last_write_time(item.to, c) && !b && !c;
}

Problem link_data(const fs::path& link, const fs::path& target) {
    if (is_link(link)) {
        if (same_path(link, target)) return {};
        if (!delete_link(link)) return problem(Reason::LinkFailed, link);
    }
    return make_junction(link, target) ? Problem{} : problem(Reason::LinkFailed, link, "Windows error " + std::to_string(GetLastError()));
}

// Versions of an earlier Play: the runtime reads only the one state.json names.
void drop_other_versions(const fs::path& bin, const std::string& version) {
    std::vector<fs::path> old;
    std::error_code ec;
    for (fs::directory_iterator it(plugins_dir(bin) / L"versions", ec), end; !ec && it != end; it.increment(ec)) {
        if (path_utf8(it->path().filename()) != version) old.push_back(it->path());
    }
    for (const fs::path& dir : old) delete_tree(dir);
}

}  // namespace

TestCopy prepare_test_copy(const fs::path& game_bin, const fs::path& our_map_loader, const Seams& seams_in, Progress& progress) {
    const Seams seams = with_defaults(seams_in);
    TestCopy copy;
    const auto refuse = [&](Problem why) {
        copy.problem = std::move(why);
        return copy;
    };
    std::error_code ec;
    const fs::path source = fs::canonical(game_bin, ec);
    if (ec || !file_exists(source / kGameExe)) return refuse(problem(Reason::NotAGameFolder, game_bin));
    const fs::path data = source.parent_path().parent_path() / L"_data";
    if (!fs::is_directory(data, ec)) return refuse(problem(Reason::NotAGameFolder, data));
    if (seams.game_running()) return refuse(problem(Reason::GameRunning, kGameExe));

    const Installed installed = inspect(source, false, seams);
    // nEVR sits in one of the game's own files, so it would come along into the copy.
    if (installed.state == State::OldRuntime || installed.state == State::Both) return refuse(problem(Reason::NevrPresent, source));
    const std::string loader_bytes = read_file(our_map_loader, kMaxFileBytes).value_or("");
    if (!loader_bytes.starts_with("MZ") || !contains_name(loader_bytes, "EvrMapLoaderStart")) return refuse(problem(Reason::BadMapLoader, our_map_loader));

    const fs::path root = seams.playtest_dir / sha256_bytes(lowered(path_utf8(source))).substr(0, 16);
    fs::create_directories(seams.playtest_dir, ec);
    if (!is_our_place(root, seams) || (!has_marker(root) && holds_files(root))) return refuse(problem(Reason::NotOurFolder, root));
    copy.root = root;
    copy.bin = copy_bin(root);

    ReleaseCheck runtime;
    fs::path runtime_files = installed.release_dir, runtime_loader = source / kLoaderDll;
    if (installed.state == State::Ready) runtime = verify_release_folder(runtime_files, seams);
    if (!runtime.release) {
        runtime = own_release(seams, progress);
        if (!runtime.release) return refuse(runtime.problem);
        const fs::path downloads = download_dir(seams.work_dir, runtime.release->version);
        runtime_files = downloads / L"files";
        runtime_loader = downloads / kLoaderDll;
    }
    const fs::path version = version_dir(copy.bin, runtime.release->version);
    for (const fs::path& dir : {plugins_dir(copy.bin), plugins_dir(copy.bin) / L"versions", version}) {
        if (is_link(dir)) return refuse(problem(Reason::NotOurFolder, dir));   // writing through it could reach a real game
    }
    copy.game_exe = copy.bin / kGameExe;
    copy.maps_dir = plugins_dir(copy.bin) / L"echomaps" / L"maps";
    copy.runtime_log = plugins_dir(copy.bin) / L"evr-runtime.log";

    std::vector<Item> items;
    for (fs::directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        if (it->is_regular_file(ignored) && is_program_file(it->path())) items.push_back({it->path(), copy.bin / it->path().filename(), it->file_size(ignored)});
        else copy.left_out.push_back(path_utf8(it->path().filename()));
    }
    if (ec) return refuse(problem(Reason::NotAGameFolder, source, ec.message()));
    for (const ReleaseFile& file : runtime.release->files) {
        if (file.path == kMapLoaderFile || file.path == kOtherMapLoader) continue;
        items.push_back({runtime_files / path_from_utf8(file.path), version / path_from_utf8(file.path), file.size});
    }
    items.push_back({our_map_loader, version / path_from_utf8(kMapLoaderFile), loader_bytes.size()});
    items.push_back({runtime_loader, copy.bin / kLoaderDll, fs::file_size(runtime_loader, ec)});
    std::erase_if(items, is_current);

    progress.done = 0;
    progress.total = 0;
    for (const Item& item : items) progress.total += item.size;
    copy.needed_bytes = progress.total + kSpaceMargin;
    if (seams.free_bytes(seams.playtest_dir) < copy.needed_bytes) return refuse(problem(Reason::NoSpace, seams.playtest_dir));

    // The marker comes first, so a copy that is cut short is still known as ours.
    if (Problem marked = write_file(marker_of(root), kTestCopyMarkerText); !marked.ok()) return refuse(marked);
    if (Problem linked = link_data(root / L"_data", data); !linked.ok()) return refuse(linked);
    drop_other_versions(copy.bin, runtime.release->version);
    for (const Item& item : items) {
        if (progress.cancel) return refuse(problem(Reason::Cancelled, root));
        if (Problem copied = copy_checked(item.from, item.to, {}); !copied.ok()) return refuse(copied);
        progress.done += item.size;
    }
    fs::create_directories(root / L"_local", ec);
    fs::create_directories(copy.maps_dir, ec);
    if (Problem state = write_file(plugins_dir(copy.bin) / L"state.json", new_state(runtime.release->version)); !state.ok()) return refuse(state);
    for (const LicenceFile& licence : licences_missing_from(*runtime.release)) {
        if (Problem written = write_file(version / licence.name, licence.text); !written.ok()) return refuse(written);
    }
    if (Problem config = write_file(plugins_dir(copy.bin) / L"config.json", kCopyConfig); !config.ok()) return refuse(config);
    return copy;
}

Problem remove_test_copy(const fs::path& root, const Seams& seams_in) {
    const Seams seams = with_defaults(seams_in);
    if (!is_our_place(root, seams)) return problem(Reason::NotOurFolder, root);
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    if (!has_marker(root)) return problem(Reason::NotOurFolder, root);
    if (seams.game_running()) return problem(Reason::GameRunning, kGameExe);

    const fs::path data = root / L"_data";
    if (is_link(data) && !delete_link(data)) return problem(Reason::LinkFailed, data);
    // The marker goes last: a removal that stops halfway leaves a folder still known as ours.
    if (!delete_tree(root, marker_of(root)) || !delete_file(marker_of(root)) || !delete_tree(root)) return problem(Reason::WriteFailed, root);
    return {};
}

}  // namespace echo::evr
