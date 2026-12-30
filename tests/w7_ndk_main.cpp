// W7-NDK (PF-08): the Android build tools install, on fixture archives only. Nothing is fetched from a network and
// nothing outside <scratch> is read or written: LOCALAPPDATA is pointed into the scratch folder first, so the
// "editor's own folder" of every check is <scratch>/local/EchoConstruct/ndk.
//
//   w7_ndk_tests <scratch> [--mutant ndk-checksum-skipped | ndk-cancel-leaves-temp | ndk-zip-slip |
//                                    ndk-remove-unmarked | ndk-skip-editor-owned |
//                                    ndk-editor-copy-first | ndk-save-skips-version]
// Each mutant switches one rule off in the product (ECHO_TOOLCHAIN_MUTANT), so the check named for it prints FAIL.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include <echo/scripting/build.hpp>
#include <echo/scripting/toolchain_install.hpp>

#include <miniz.h>
#include <windows.h>

#include "../src/shell-ui/app/agent/entity_registry.hpp"
#include "scratch_guard.hpp"

namespace fs = std::filesystem;
namespace es = echo::script;
using echo::Result;
using echo::Status;

namespace echo::quest {
Result<std::unique_ptr<es::Archive>> open_zip_archive(const fs::path& zip);
}
namespace echo::agent {
Status set_android_tools_fields(const mcp::Json& fields, bool dry_run);
}

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s %s\n", ok ? "  ok" : "FAIL", what.c_str());
    if (!ok) ++g_failures;
}

void write_file(const fs::path& p, std::string_view bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void fake_ndk(const fs::path& root, std::string_view revision) {
    write_file(root / "toolchains" / "llvm" / "prebuilt" / "windows-x86_64" / "bin" / "clang++.exe", "fake");
    write_file(root / "source.properties", "Pkg.Revision = " + std::string(revision) + "\n");
}

std::vector<std::string> names_in(const fs::path& folder) {
    std::vector<std::string> names;
    std::error_code          ec;
    for (const auto& e : fs::directory_iterator(folder, ec)) names.push_back(e.path().filename().string());
    std::sort(names.begin(), names.end());
    return names;
}

std::string zip_of(const std::vector<std::pair<std::string, std::string>>& entries) {
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    mz_zip_writer_init_heap(&zip, 0, 0);
    for (const auto& [name, bytes] : entries) mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), static_cast<mz_uint>(MZ_BEST_SPEED));
    void*       data = nullptr;
    std::size_t size = 0;
    mz_zip_writer_finalize_heap_archive(&zip, &data, &size);
    std::string out(static_cast<const char*>(data), size);
    mz_zip_writer_end(&zip);
    mz_free(data);
    return out;
}

constexpr std::string_view kTop = "android-ndk-test";

std::vector<std::pair<std::string, std::string>> good_entries() {
    const std::string top(kTop);
    return {{top + "/", ""},
            {top + "/source.properties", "Pkg.Revision = 99.0.1\n"},
            {top + "/toolchains/llvm/prebuilt/windows-x86_64/bin/clang++.exe", "fake compiler"},
            {top + "/sysroot/usr/include/readme.txt", std::string(200'000, 'x')}};
}

bool has_code(const Status& s, std::string_view code) {
    return std::ranges::any_of(s.diagnostics(), [&](const echo::Diagnostic& d) { return d.code == code; });
}

// What the user would read, printed under the check it belongs to.
const Status& said(const Status& s) {
    for (const echo::Diagnostic& d : s.diagnostics()) std::printf("     %s: %s\n", d.code.c_str(), d.message.c_str());
    return s;
}

struct Download {
    fs::path    source;
    std::size_t cut_at = std::string::npos;      // write only this many bytes
    bool        cancel_midway = false;
    int         calls = 0;
};

es::AndroidToolsSeams seams_for(Download& d) {
    es::AndroidToolsSeams seams;
    seams.open_archive = echo::quest::open_zip_archive;
    seams.download = [&d](const es::AndroidToolsPackage&, const fs::path& to, es::InstallProgress& progress) -> Status {
        ++d.calls;
        std::string bytes = read_file(d.source);
        if (d.cut_at < bytes.size()) bytes.resize(d.cut_at);
        std::ofstream out(to, std::ios::binary | std::ios::trunc);
        const std::size_t half = bytes.size() / 2;
        out.write(bytes.data(), static_cast<std::streamsize>(half));
        progress.downloaded = half;
        if (d.cancel_midway) {
            progress.cancel = true;
            return Status({echo::Diagnostic{echo::Severity::Blocking, "SCR.TOOLCHAIN.DOWNLOAD_FAILED", "it was cancelled.", {}, {}}});
        }
        out.write(bytes.data() + half, static_cast<std::streamsize>(bytes.size() - half));
        progress.downloaded = bytes.size();
        return {};
    };
    return seams;
}

bool make_junction(const fs::path& link, const fs::path& target) {
    std::wstring command = L"cmd.exe /c mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\"";
    STARTUPINFOW        start{};
    PROCESS_INFORMATION process{};
    start.cb = sizeof(start);
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &start, &process)) return false;
    WaitForSingleObject(process.hProcess, 20'000);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    const DWORD attributes = GetFileAttributesW(link.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

std::string field(std::string_view label) {
    const echo::agent::EntityAdapter* adapter = echo::agent::find_entity_adapter("android_tools");
    if (!adapter) return "<no adapter>";
    echo::agent::FieldDescriptor d;
    d.label = std::string(label);
    const echo::agent::FieldRead r = adapter->read(echo::agent::EntityScope{}, echo::agent::Entity{}, d);
    return r.value.is_bool() ? (r.value.as_bool() ? "true" : "false") : r.value.as_string();
}

std::string u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

}  // namespace

int main(int argc, char** argv) {
    const char* const kUsage = "usage: w7_ndk_tests <scratch> [--mutant <arm>]";
    if (argc != 2 && !(argc == 4 && std::string_view(argv[2]) == "--mutant")) {
        std::printf("%s\n", kUsage);
        return 2;
    }
    const fs::path scratch = fs::absolute(argv[1]);
    if (!echo::test::claim_scratch(scratch)) return 2;
    _wputenv_s(L"LOCALAPPDATA", (scratch / "local").c_str());
    _wputenv_s(L"ECHO_APP_DATA", L"");
    for (const wchar_t* name : {L"ANDROID_NDK_ROOT", L"ANDROID_NDK_HOME", L"ANDROID_NDK", L"ANDROID_HOME", L"ANDROID_SDK_ROOT"}) _wputenv_s(name, L"");
    for (const wchar_t* name : {L"APPDATA", L"ProgramFiles", L"ProgramW6432"}) _wputenv_s(name, (scratch / "none").c_str());   // no Unity
    if (argc == 4) _putenv_s("ECHO_TOOLCHAIN_MUTANT", argv[3]);
    const fs::path home = es::android_tools_home();
    check(home == scratch / "local" / "EchoConstruct" / "ndk", "setup: the editor's own folder is inside the scratch folder");
    if (g_failures) return 1;

    // The fixture archive and its package.
    const fs::path    fixture = scratch / "fixture.zip";
    const std::string good_zip = zip_of(good_entries());
    write_file(fixture, good_zip);
    write_file(scratch / "abc.txt", "abc");
    const Result<std::string> abc = es::sha256_of_file(scratch / "abc.txt");
    check(abc.has_value() && abc.value() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
          "checksum: SHA-256 of \"abc\" is the published test vector");
    es::AndroidToolsPackage by_sha1{};
    by_sha1.sha1 = "a9993e364706816aba3e25717850c26c9cd0d89d";
    const Result<es::ArchiveChecksum> abc_sha1 = es::archive_checksum(by_sha1, scratch / "abc.txt"), other_sha1 = es::archive_checksum(by_sha1, fixture);
    check(abc_sha1.has_value() && abc_sha1.value().matches() && other_sha1.has_value() && !other_sha1.value().matches(),
          "checksum: a package whose vendor publishes only SHA-1 is checked by it");
    const std::string good_hash = es::sha256_of_file(fixture).value();
    es::AndroidToolsPackage package{"Android NDK test", "r-test", "https://example.invalid/ndk.zip", "https://example.invalid/terms",
                                    kTop, good_zip.size(), 1'000'000, good_hash};
    check(es::android_tools_pinned(package), "setup: the fixture package is pinned");

    {   // The shipped constants: no guessed checksum can install anything.
        Download          d{fixture};
        es::InstallProgress progress;
        if (!es::android_tools_pinned(es::kAndroidTools)) {
            const es::AndroidToolsOutcome out = es::install_android_tools(es::kAndroidTools, home, progress, seams_for(d));
            check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_NOT_PINNED") && d.calls == 0 && names_in(home).empty(),
                  "pin: the shipped package has no checksum yet, so the install refuses before any download");
        } else {
            check(es::kAndroidTools.url.starts_with("https://dl.google.com/"), "pin: the shipped package downloads from Google over https");
        }
    }

    {   // Nothing installed: the offer, not a bare refusal.
        const Result<es::NdkToolset> none = es::find_ndk_toolset();
        const es::AndroidToolsState  state = es::android_tools_state(package);
        check(!none.has_value() && !state.found &&
                  state.headline.find("Custom scripts on Quest need the Android build tools (") != std::string::npos &&
                  state.headline.find("MB to download). Get them now") != std::string::npos,
              "offer: with no tools the status line offers the download with its size");
    }

    {   // Wrong checksum.
        Download            d{fixture};
        es::AndroidToolsPackage wrong = package;
        const std::string   other(64, 'a');
        wrong.sha256 = other;
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(wrong, home, progress, seams_for(d));
        check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_CHECKSUM") && d.calls == 1 && !es::find_ndk_toolset().has_value(),
              "checksum: an archive with the wrong SHA-256 is refused and not unpacked");
        check(names_in(home).empty(), "checksum: a refused archive leaves nothing behind");
        std::error_code ec;
        fs::remove_all(home / "r-test", ec);   // only a mutant gets here with something installed
    }

    {   // Truncated download.
        Download d{fixture};
        d.cut_at = good_zip.size() - 10;
        check(d.cut_at < good_zip.size(), "setup: the truncated fixture is shorter than the archive");
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(package, home, progress, seams_for(d));
        check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_CHECKSUM") && names_in(home).empty(),
              "truncated: a download cut short is refused and leaves nothing behind");
    }

    {   // Cancelled half way through the download.
        Download d{fixture};
        d.cancel_midway = true;
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(package, home, progress, seams_for(d));
        check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_CANCELLED"), "cancel: a cancelled download says so");
        check(names_in(home).empty(), "cancel: a cancelled download leaves nothing behind");
        std::error_code ec;
        fs::remove_all(home / "installing-r-test", ec);
    }

    {   // Disk too small.
        Download              d{fixture};
        es::AndroidToolsSeams seams = seams_for(d);
        seams.free_bytes = [](const fs::path&) { return 10ull; };
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(package, home, progress, seams);
        check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_DISK") && d.calls == 0 && names_in(home).empty() &&
                  out.status.diagnostics().front().message.find("You can still install the Android NDK yourself") != std::string::npos,
              "disk: too little free space is refused before any download, with the by-hand way offered");
    }

    {   // Zip slip.
        auto entries = good_entries();
        entries.push_back({std::string(kTop) + "/../../evil.txt", "escaped"});
        const fs::path    slip = scratch / "slip.zip";
        const std::string slip_zip = zip_of(entries);
        write_file(slip, slip_zip);
        es::AndroidToolsPackage slipping = package;
        const std::string       slip_hash = es::sha256_of_file(slip).value();
        slipping.sha256 = slip_hash;
        slipping.download_bytes = slip_zip.size();
        Download            d{slip};
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(slipping, home, progress, seams_for(d));
        std::error_code ec;
        check(has_code(said(out.status), "SCR.TOOLCHAIN.ANDROID_ARCHIVE") && !fs::exists(home / "evil.txt", ec) && names_in(home).empty(),
              "zip slip: an archive with an entry that climbs out of the install folder is refused and nothing is written");
        fs::remove(home / "evil.txt", ec);
        fs::remove_all(home / "r-test", ec);

        const auto refused = [](std::string_view name) { return !es::archive_entry_path(name, kTop).has_value(); };
        check(refused("/abs.txt") && refused("C:/x.txt") && refused("android-ndk-test\\..\\x") && refused("android-ndk-test/.. /x") &&
                  refused("android-ndk-test/./x") && refused("other/x.txt") && refused("android-ndk-test//x") && refused(""),
              "zip slip: absolute, drive, backslash, dot and foreign-folder entry names are refused");
        const Result<fs::path> inside = es::archive_entry_path("android-ndk-test/a/b.txt", kTop);
        check(inside.has_value() && inside.value() == fs::path("a") / "b.txt", "zip slip: an ordinary entry lands under the install folder");
    }

    const fs::path own = home / "r-test";
    {   // The good archive.
        Download            d{fixture};
        es::InstallProgress progress;
        const es::AndroidToolsOutcome out = es::install_android_tools(package, home, progress, seams_for(d));
        check(out.status.ok() && out.folder == own && es::android_tools_marked(own) &&
                  read_file(own / "sysroot" / "usr" / "include" / "readme.txt").size() == 200'000 &&
                  progress.phase == static_cast<int>(es::InstallPhase::Finished),
              "install: a good archive is unpacked into the editor's own folder, with its marker");
        check(names_in(home) == std::vector<std::string>{"r-test"}, "install: only the finished folder is left, no working folder");
        const Result<es::NdkToolset> found = es::find_ndk_toolset();
        check(found.has_value() && found.value().root == own && found.value().version == "99.0.1" &&
                  es::ndk_source(found.value().root, home) == es::NdkSource::EditorOwned,
              "detect: the script build path finds the editor's own copy with no setting at all");
        Download again{fixture};
        const es::AndroidToolsOutcome twice = es::install_android_tools(package, home, progress, seams_for(again));
        check(twice.status.ok() && again.calls == 0, "install: a second install finds the tools in place and downloads nothing");
    }

    const fs::path user_ndk = scratch / "user" / "android-ndk-r50";
    fake_ndk(user_ndk, "50.0.0");
    {   // The search order, and the chosen folder.
        const Result<fs::path> saved = es::save_chosen_ndk_folder(home, scratch / "user");
        check(saved.has_value() && saved.value() == user_ndk && es::chosen_ndk_folder(home) == user_ndk,
              "chosen folder: the folder above an unpacked NDK is accepted and the NDK inside it is kept");
        const Result<fs::path> bad = es::save_chosen_ndk_folder(home, scratch / "local");
        check(!bad.has_value() && bad.diagnostics().front().code == "SCR.TOOLCHAIN.NDK_FOLDER" && es::chosen_ndk_folder(home) == user_ndk,
              "chosen folder: a folder with no compiler is refused and the earlier choice stays");
        fake_ndk(scratch / "old" / "android-ndk-r21", "21.4.7075529");
        const Result<fs::path> old = es::save_chosen_ndk_folder(home, scratch / "old");
        check(!old.has_value() && old.diagnostics().front().code == "SCR.TOOLCHAIN.NDK_FOLDER" &&
                  old.diagnostics().front().message.find("is NDK 21.4.7075529, older than r22") != std::string::npos &&
                  es::chosen_ndk_folder(home) == user_ndk,
              "chosen folder: an NDK older than r22 is refused when saved, saying why, and the earlier choice stays");
        fake_ndk(scratch / "env-ndk", "30.0.0");
        _wputenv_s(L"ANDROID_NDK_ROOT", (scratch / "env-ndk").c_str());
        const Result<es::NdkToolset> first = es::find_ndk_toolset();
        check(first.has_value() && first.value().root == user_ndk && first.value().found_by == "the folder chosen in Settings" &&
                  es::ndk_source(first.value().root, home) == es::NdkSource::Chosen,
              "order: the chosen folder is used before the editor's own copy");
    }

    {   // The assistant sees what the status line shows, and can only ask.
        const es::AndroidToolsState state = es::android_tools_state(package);
        check(field("ready") == "true" && field("folder") == u8(state.folder) && field("source") == "the folder you chose" &&
                  field("editor_copy") == u8(own) && field("chosen_folder") == u8(user_ndk) && field("status") == es::android_tools_state().headline,
              "parity: the android_tools entity reads the state the Settings status line shows");
        const auto set = [](const char* json, bool dry_run) { return echo::agent::set_android_tools_fields(*echo::mcp::Json::parse(json), dry_run); };
        const std::vector<std::string> before = names_in(home);
        es::take_android_tools_offer();
        check(set(R"({"ask_user":"install"})", true).ok() && !es::take_android_tools_offer(), "parity: a dry run asks for nothing");
        check(set(R"({"ask_user":"install"})", false).ok() && es::take_android_tools_offer() && !es::take_android_tools_offer() &&
                  names_in(home) == before,
              "parity: the assistant's install request only raises the editor's own dialog; it downloads nothing");
        check(set(R"({"ask_user":"remove"})", false).ok() && es::take_android_tools_removal() && fs::exists(own),
              "parity: the assistant's remove request only raises the editor's confirmation; it deletes nothing");
        check(!set(R"({"ask_user":"download-now"})", false).ok() && !set(R"({"ready":true})", false).ok() &&
                  !set(R"({"chosen_folder":"Z:\\no\\such\\folder"})", false).ok() && es::chosen_ndk_folder(home) == user_ndk,
              "parity: an unknown request, a read-only field and a folder with no compiler are refused");
        std::string old_folder = u8(scratch / "old");
        std::ranges::replace(old_folder, '\\', '/');
        const std::string old_json = R"({"chosen_folder":")" + old_folder + R"("})";
        check(!set(old_json.c_str(), true).ok() && !set(old_json.c_str(), false).ok() && es::chosen_ndk_folder(home) == user_ndk,
              "parity: the assistant's dry run and its set both refuse an NDK older than r22");
    }

    {   // Remove: hostile cases first.
        std::error_code ec;
        check(!es::remove_android_tools(home, user_ndk).ok() && fs::exists(user_ndk / "source.properties", ec),
              "remove: a folder outside the editor's own folder is refused");
        check(!es::remove_android_tools(home, own / "toolchains").ok() && !es::remove_android_tools(home, own / "..").ok() &&
                  !es::remove_android_tools(home, home / ".." / "ndk").ok() && !es::remove_android_tools(home, {}).ok() &&
                  !es::remove_android_tools({}, own).ok() && fs::exists(own / "source.properties", ec),
              "remove: a folder deeper inside, the folder itself, and empty paths are refused");

        const fs::path impostor = home / "impostor";
        fake_ndk(impostor, "1.0.0");
        const bool no_marker = !es::remove_android_tools(home, impostor).ok();
        write_file(impostor / es::kAndroidToolsMarker, "someone else's file\n");
        const bool wrong_marker = !es::remove_android_tools(home, impostor).ok();
        check(no_marker && wrong_marker && fs::exists(impostor / "source.properties", ec),
              "remove: a folder without the editor's marker, or with another marker, is refused");
        fs::remove_all(impostor, ec);

        const fs::path precious = scratch / "precious";
        write_file(precious / "keep.txt", "keep me");
        const fs::path linked = home / "linked";
        fake_ndk(linked, "2.0.0");
        write_file(linked / es::kAndroidToolsMarker, std::string(es::kAndroidToolsMarkerText) + "\n");
        check(make_junction(linked / "zz-link", precious), "setup: a junction inside a marked folder was created");
        const Status through = es::remove_android_tools(home, linked);
        check(!through.ok() && fs::exists(precious / "keep.txt", ec) && fs::exists(linked / "source.properties", ec) &&
                  through.diagnostics().front().message.find("link") != std::string::npos,
              "remove: a marked folder holding a junction is refused whole; the junction's target is untouched");
        RemoveDirectoryW((linked / "zz-link").c_str());
        fs::remove_all(linked, ec);

        SetFileAttributesW((own / "source.properties").c_str(), FILE_ATTRIBUTE_READONLY);
        const Status removed = es::remove_android_tools(home, own);
        check(removed.ok() && !fs::exists(own, ec), "remove: the editor's own copy is removed, read-only files included");
        check(names_in(home) == std::vector<std::string>{"your-ndk-folder.txt"} && fs::exists(user_ndk / "source.properties", ec) &&
                  fs::exists(precious / "keep.txt", ec),
              "remove: nothing but that folder was deleted");
    }

    {   // After Remove: the chosen folder, then this computer's own, then the offer again.
        const Result<es::NdkToolset> chosen = es::find_ndk_toolset();
        check(chosen.has_value() && chosen.value().root == user_ndk && es::ndk_source(user_ndk, home) == es::NdkSource::Chosen,
              "order: without the editor's copy the chosen folder is used, before ANDROID_NDK_ROOT");
        es::save_chosen_ndk_folder(home, {});
        const Result<es::NdkToolset> env = es::find_ndk_toolset();
        check(env.has_value() && env.value().root == scratch / "env-ndk", "order: with no choice, the computer's own NDK is used");
        _wputenv_s(L"ANDROID_NDK_ROOT", L"");
        check(!es::find_ndk_toolset().has_value() && !es::android_tools_state(package).found &&
                  field("ready") == "false" && field("status").find("Custom scripts on Quest need the Android build tools") != std::string::npos,
              "offer: with nothing left the status line and the assistant both get the offer again");
    }

    std::printf("%s (%d failed)\n", g_failures == 0 ? "W7-NDK-OK" : "W7-NDK-FAILED", g_failures);
    return g_failures == 0 ? 0 : 1;
}
