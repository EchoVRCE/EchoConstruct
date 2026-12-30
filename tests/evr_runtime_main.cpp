// evr_runtime_tests: the signed release, install, undo, remove and the test copy of src/evr, on made-up game folders and a
// made-up release signed with a test key. Nothing reaches the network, except with --live, which reads the public
// release manifest once and checks it with the real key.

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <string>

#include <windows.h>

#include <echo/evr/test_copy_marker.hpp>
#include <echo/evr/test_start.hpp>

#include "evr_fixture.hpp"
#include "scratch_dir.hpp"

using namespace echo::evr;
using namespace echo::evr::detail;
using namespace evr_fixture;

namespace {

int g_failed = 0, g_passed = 0;

void check(bool ok, const std::string& what) {
    (ok ? g_passed : g_failed)++;
    if (!ok) std::cout << "  FAIL " << what << std::endl;
}
void check_reason(const Problem& got, Reason want, const std::string& what) {
    check(got.reason == want, what + " (reason " + std::to_string(static_cast<int>(got.reason)) + ", " + got.subject + " " + got.detail + ")");
}

struct Stop {};

// Answers like GitHub: the file's address leads to the storage address, which has the bytes.
struct FakeHub {
    std::map<std::string, std::string> bodies;
    std::string envelope = signed_by(kTestKey, manifest_text());
    int  requests = 0;
    bool cut_off = false, hide_length = false;
    std::string redirect_to = kStorage;

    FakeHub() {
        for (const auto& [path, bytes] : release_files()) bodies["pc__" + std::to_string(bytes.size())] = bytes;
        bodies["hid.dll"] = kLoaderBytes;
    }
    HttpReply answer(std::string_view url, std::uint64_t max_bytes) {
        ++requests;
        HttpReply reply;
        const std::string name(url.substr(url.rfind('/') + 1));
        if (!url.starts_with(kStorage)) {
            reply.status = 302;
            reply.location = redirect_to + name;
            return reply;
        }
        const std::string body = name == "manifest.signed.json" ? envelope : bodies.contains(name) ? bodies[name] : std::string();
        reply.status = body.empty() ? 404 : 200;
        reply.body.assign(body.begin(), body.end());
        if (!hide_length) reply.announced = body.size();
        if (cut_off) reply.body.resize(body.size() / 2);
        if (reply.body.size() > max_bytes) reply.problem = problem(Reason::TooLarge, std::string(url));
        return reply;
    }
};

struct World {
    echo::test::ScratchDir scratch{"evr"};
    FakeHub  hub;
    Seams    seams;
    Progress progress;
    fs::path game = scratch.path() / L"Echo VR \x0141", bin = game / "bin" / "win10";
    int      writes = 0, stop_at = -1;

    World() {
        seams.fetch = [this](std::string_view url, std::uint64_t max_bytes, Progress&) { return hub.answer(url, max_bytes); };
        seams.game_running = [] { return false; };
        seams.before_write = [this] { if (writes++ == stop_at) throw Stop{}; };
        seams.key = kTestKey.open;
        seams.loader = {kUrls + "hid.dll", sha256_bytes(kLoaderBytes), kLoaderBytes.size(), 1};
        seams.now = std::chrono::system_clock::time_point(std::chrono::seconds(kNow));
        seams.work_dir = scratch.path() / "work";
        seams.playtest_dir = scratch.path() / "playtest";
        put(bin / "echovr.exe", "MZ game");
        put(bin / "BugSplat64.dll", "MZ stock");
        put(bin / "notes.i64", "not a program file");
        put(game / "_data" / "5932408047" / "package", "the game's data");
        put(game / "_local" / "config.json", "a login");
    }
    static void put(const fs::path& path, const std::string& bytes) {
        fs::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << bytes;
    }
    // Another mod, the player's own settings and maps beside where the runtime goes.
    void add_neighbours() {
        put(bin / "plugins" / "SomeMod.dll", "MZ mod");
        put(bin / "plugins" / "config.json", "{\"maps\": true}");
        put(bin / "plugins" / "echomaps" / "maps" / "mine.kfclvl", "a map");
    }
    Release release() {
        const ReleaseCheck check = fetch_release(seams, progress);
        if (!check.release) {
            check_reason(check.problem, Reason::None, "the made-up release is accepted");
            std::exit(1);
        }
        return *check.release;
    }
    ChangeResult install() { return run_install(bin, release(), seams, progress); }
    bool ready() { return inspect(bin, true, seams).state == State::Ready; }
};

void test_manifest() {
    World w;
    const auto verify = [&](const std::string& envelope) { return verify_release(envelope, w.seams).problem; };
    const auto with = [&](auto&& change) {
        Options o;
        change(o);
        return verify(signed_by(kTestKey, manifest_text(o)));
    };
    const std::string good = signed_by(kTestKey, manifest_text());
    check_reason(verify(good), Reason::None, "a good release");
    check_reason(verify(signed_by(kOtherKey, manifest_text())), Reason::BadSignature, "signed by another key under the RELEASE name");
    check_reason(verify(signed_by(kTestKey, manifest_text(), "DEV")), Reason::NotReleaseKey, "the DEV name");
    std::string changed = good;
    changed[changed.find("evr-runtime.dll")] = 'f';
    check_reason(verify(changed), Reason::BadSignature, "one changed byte");
    Seams real = w.seams;
    real.key = release_key();
    check_reason(verify_release(good, real).problem, Reason::BadSignature, "the real key does not take the test key's work");
    check_reason(verify("{"), Reason::Malformed, "not JSON");
    check_reason(verify(std::string(kMaxManifestBytes + 1, ' ')), Reason::TooLarge, "a huge manifest");
    check_reason(with([](Options& o) { o.expires = kNow; }), Reason::Expired, "expired");
    check_reason(with([](Options& o) { o.channel = "beta"; }), Reason::WrongChannel, "beta");
    check_reason(with([](Options& o) { o.abi = 2; }), Reason::NeedsOtherLoader, "another loader");
    check_reason(with([](Options& o) { o.schema = 2; }), Reason::UnsupportedFormat, "another format");
    check_reason(with([](Options& o) { o.version = "1.0.0"; }), Reason::OlderThanInstalled, "an old release served again");
    check_reason(with([](Options& o) { o.version = "../1"; }), Reason::Malformed, "a version that is a path");
    for (const char* path : {"..\\x", "../x", "a/../x", "/x", "C:/x", "a//x", "a.", "nul.dll", "EVR-Runtime.dll", "manifest.signed.json", "a b"}) {
        check_reason(with([&](Options& o) { o.extra_path = path; }), Reason::UnsafePath, std::string("the path ") + path);
    }
    for (const char* url : {"http://github.com/echo-vrce/EVR-Runtime/releases/download/v1/x", "https://github.com/other/EVR-Runtime/releases/download/v1/x",
                            "https://github.com.evil.example/x", "https://github.com/echo-vrce/EVR-Runtime/releases/download/../../../../o/x"}) {
        check_reason(with([&](Options& o) { o.extra_path = "x"; o.extra_url = url; }), Reason::ForeignHost, url);
    }
    check_reason(with([](Options& o) { o.extra_path = "x"; o.extra_size = kMaxFileBytes + 1; }), Reason::TooLarge, "a huge file");
}

void test_download() {
    const auto refused = [](auto&& change, Reason want, const std::string& what) {
        World w;
        const Release release = w.release();
        const Tree before = tree_of(w.game);
        change(w);
        check_reason(run_install(w.bin, release, w.seams, w.progress).problem, want, what);
        check(tree_of(w.game) == before, what + ": nothing changed in the game folder");
    };
    refused([](World& w) { w.hub.bodies["hid.dll"][5] ^= 1; }, Reason::WrongHash, "hid.dll with one changed byte");
    refused([](World& w) { w.hub.bodies["pc__10"][5] ^= 1; }, Reason::WrongHash, "a signed file with one changed byte");
    refused([](World& w) { w.hub.bodies["pc__10"] += "more"; }, Reason::TooLarge, "a file that is too large");
    refused([](World& w) { w.hub.cut_off = true; }, Reason::CutOff, "a cut-off download");
    refused([](World& w) { w.hub.cut_off = w.hub.hide_length = true; }, Reason::WrongSize, "a cut-off download without a length");
    refused([](World& w) { w.hub.bodies.erase("pc__10"); }, Reason::HttpStatus, "a missing file");
    refused([](World& w) { w.hub.redirect_to = "https://example.com/"; }, Reason::ForeignHost, "a redirect elsewhere");
    refused([](World& w) { w.hub.redirect_to = "http://release-assets.githubusercontent.com/"; }, Reason::ForeignHost, "a redirect to http");
    refused([](World& w) { w.progress.cancel = true; }, Reason::Cancelled, "cancelled");
    refused([](World& w) { w.seams.free_bytes = [](const fs::path&) { return 1000ull; }; }, Reason::NoSpace, "no space");
}

void test_install_and_undo() {
    World w;
    w.add_neighbours();
    const Tree before = tree_of(w.game);
    check(inspect(w.bin, true, w.seams).state == State::None, "nothing installed at first");
    const InstallPlan plan = plan_install(w.bin, w.release(), w.seams);
    check(plan.refusal.ok() && plan.files.size() == 8 && plan.files.back().path.filename() == kLoaderDll, "the plan lists eight files, hid.dll last");
    check(tree_of(w.game) == before, "looking and planning write nothing");

    const ChangeResult installed = w.install();
    check_reason(installed.problem, Reason::None, "install");
    const Installed found = inspect(w.bin, true, w.seams);
    check(found.state == State::Ready && found.version == "1.2.0" && found.loader_known && found.channel == "stable", "installed and complete");
    check(fs::exists(found.release_dir / "LICENSE") && fs::exists(found.release_dir / "NOTICE"), "EVR-Runtime's licence and notice lie beside its files");
    Tree after = tree_of(w.game);
    for (const PlannedFile& file : plan.files) check(after.erase(echo::path_utf8(file.path.lexically_relative(w.game))) == 1, "written: " + echo::path_utf8(file.path));
    for (const char* dir : {"bin\\win10\\plugins\\versions", "bin\\win10\\plugins\\versions\\1.2.0", "bin\\win10\\plugins\\versions\\1.2.0\\content",
                            "bin\\win10\\plugins\\versions\\1.2.0\\content\\echocombat"}) after.erase(dir);
    check(after == before, "only what the plan listed was added");

    const int requests = w.hub.requests;
    check(w.install().journal.empty() && w.hub.requests == requests + 2, "a second install finds nothing to do");
    World::put(w.bin / "plugins" / "state.json", "{\"installed\":\"1.2.0\",\"pending\":null,\"boot_fails\":1,\"bad\":[]}");
    check_reason(undo_last(w.bin, w.seams).problem, Reason::None, "undo, after a start of the game");
    check(tree_of(w.game) == before, "undo leaves the folder as it was");
    check_reason(undo_last(w.bin, w.seams).problem, Reason::NothingToUndo, "a second undo");
}

void test_refusals() {
    const auto refused = [](auto&& change, Reason want, State state, const std::string& what) {
        World w;
        change(w);
        const Tree before = tree_of(w.game);
        check_reason(w.install().problem, want, what);
        check(tree_of(w.game) == before, what + ": nothing changed");
        check(inspect(w.bin, false, w.seams).state == state, what + ": the state");
    };
    refused([](World& w) { World::put(w.bin / "hid.dll", "MZ another mod"); }, Reason::ForeignHidDll, State::ForeignHid, "a hid.dll of another mod");
    refused([](World& w) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        fs::copy_file(self, w.bin / "BugSplat64.dll", fs::copy_options::overwrite_existing);
    }, Reason::NevrPresent, State::OldRuntime, "nEVR");
    refused([](World& w) { w.seams.game_running = [] { return true; }; }, Reason::GameRunning, State::None, "a running game");
    refused([](World& w) { fs::remove(w.bin / "echovr.exe"); }, Reason::NotAGameFolder, State::None, "no game");
    refused([](World& w) {
        fs::create_directories(w.scratch.path() / "elsewhere");
        make_junction(w.bin / "plugins", w.scratch.path() / "elsewhere");
    }, Reason::LinkedFolder, State::None, "a plugins folder that is a link");
}

void test_interrupted(const std::string& what, const std::function<void(World&)>& prepare, const std::function<ChangeResult(World&)>& change,
                      const std::function<bool(World&)>& finished) {
    int stops = 0;
    for (bool again : {false, true}) {
        for (int step = 0;; ++step) {
            World w;
            w.add_neighbours();
            prepare(w);
            const Tree before = tree_of(w.game);
            w.writes = 0;
            w.stop_at = step;
            bool stopped = false;
            try {
                check_reason(change(w).problem, Reason::None, what);
            } catch (const Stop&) {
                stopped = true;
            }
            w.stop_at = -1;
            const std::string where = what + ", stopped at " + std::to_string(step);
            if (!stopped) {
                check(finished(w), what + " finishes");
                break;
            }
            ++stops;
            check(was_interrupted(w.bin, w.seams), where + ": is noticed");
            if (again) {
                check_reason(change(w).problem, Reason::None, where + ": again");
                check(finished(w), where + ": the second try finishes");
            } else {
                check_reason(undo_last(w.bin, w.seams).problem, Reason::None, where + ": undo");
                check(tree_of(w.game) == before, where + ": the folder is as before");
            }
        }
    }
    std::cout << "  " << what << ": stopped at " << stops / 2 << " places" << std::endl;
}

void test_all_interruptions() {
    const auto install = [](World& w) { return w.install(); };
    test_interrupted("install", [](World&) {}, install, [](World& w) { return w.ready(); });
    test_interrupted("repair", [](World& w) {
        w.install();
        World::put(w.bin / "plugins" / "versions" / "1.2.0" / "evr-runtime.dll", "MZ damaged");
        fs::remove(w.bin / "hid.dll");
        World::put(w.bin / "plugins" / "state.json", "{\"installed\":\"1.1.0\",\"pending\":\"1.2.0\",\"boot_fails\":2,\"bad\":[],\"ok\":[\"1.1.0\"]}");
    }, install, [](World& w) { return w.ready(); });
    test_interrupted("remove", [](World& w) { w.install(); }, [](World& w) { return remove_runtime(w.bin, w.seams); }, [](World& w) {
        const Tree tree = tree_of(w.bin);
        return !tree.contains("hid.dll") && !tree.contains("plugins\\versions") && !tree.contains("plugins\\state.json") &&
               tree.contains("plugins\\SomeMod.dll") && tree.contains("plugins\\config.json") && tree.contains("plugins\\echomaps\\maps\\mine.kfclvl");
    });
}

void test_later_changes() {
    {
        World w;
        w.install();
        World::put(w.bin / "plugins" / "versions" / "1.3.0" / "evr-runtime.dll", "MZ newer");
        World::put(w.bin / "plugins" / "state.json", "{\"installed\":\"1.3.0\",\"pending\":null,\"last_good\":\"1.2.0\",\"boot_fails\":0,\"bad\":[]}");
        const ChangeResult undone = undo_last(w.bin, w.seams);
        check_reason(undone.problem, Reason::None, "undo after the runtime updated itself");
        check(undone.kept.size() == 1 && !fs::exists(w.bin / "hid.dll") && !fs::exists(w.bin / "plugins" / "versions" / "1.2.0") &&
                  fs::exists(w.bin / "plugins" / "versions" / "1.3.0" / "evr-runtime.dll"),
              "our files are gone, the newer version stays");
    }
    {
        World w;
        w.install();
        World::put(w.bin / "hid.dll", "MZ another mod");
        const Tree before = tree_of(w.game);
        check_reason(undo_last(w.bin, w.seams).problem, Reason::ChangedSince, "undo with someone else's hid.dll");
        check(tree_of(w.game) == before, "and it changes nothing");
    }
    {
        World w;
        w.install();
        const fs::path runtime = w.bin / "plugins" / "versions" / "1.2.0" / "evr-runtime.dll";
        World::put(runtime, "MZ runtimE");   // the same size
        check(inspect(w.bin, false, w.seams).state == State::Ready && inspect(w.bin, true, w.seams).fault == Fault::FilesChanged, "a changed byte is found by hashing");
        const fs::path manifest = runtime.parent_path() / kManifestFile;
        World::put(manifest, signed_by(kOtherKey, manifest_text()));
        check(inspect(w.bin, false, w.seams).fault == Fault::Unsigned, "a wrong signature is no own build");
        fs::remove(manifest);
        const Installed own = inspect(w.bin, false, w.seams);
        check(own.state == State::OwnBuild && own.fault == Fault::None && !own.own_build.empty(), "without a manifest it is an own build");
        w.seams.accepted_build = [&own] { return own.own_build; };
        check(inspect(w.bin, true, w.seams).state == State::Ready, "an own build the user accepted is ready");
        check(w.install().problem.ok() && inspect(w.bin, true, w.seams).own_build.empty() && inspect(w.bin, true, w.seams).state == State::Ready,
              "Install puts the official release in place of an own build");
        fs::remove(manifest);
        World::put(runtime, "MZ runtimF");
        check(inspect(w.bin, false, w.seams).state == State::OwnBuild, "another own build asks again");
        fs::remove(runtime);
        const Installed found = inspect(w.bin, false, w.seams);
        check(found.fault == Fault::FilesMissing && found.fault_files == std::vector<std::string>{"evr-runtime.dll"}, "a missing file is named");
        World::put(w.bin / "plugins" / "state.json", "not json");
        check(inspect(w.bin, false, w.seams).fault == Fault::NoActiveVersion, "a damaged state.json");
        World::put(w.bin / "plugins" / "state.json", "{\"installed\":null,\"bad\":[\"1.2.0\"]}");
        check_reason(w.install().problem, Reason::FailedToStartBefore, "a version the runtime gave up on");
    }
}

void test_copy() {
    World w;
    w.add_neighbours();
    const fs::path ours = w.scratch.path() / "ours" / "EvrMapLoader.dll";
    World::put(ours, kOurMapLoader);
    w.install();
    const Tree before = tree_of(w.game);

    const TestCopy copy = prepare_test_copy(w.bin, ours, w.seams, w.progress);
    check_reason(copy.problem, Reason::None, "the test copy");
    const auto text = [](const fs::path& p) { return read_file(p, 1 << 20).value_or(""); };
    check(text(copy.game_exe) == "MZ game" && text(copy.bin / "hid.dll") == kLoaderBytes, "the game and hid.dll are copied");
    check(text(version_dir(copy.bin, "1.2.0") / "EvrMapLoader.dll") == kOurMapLoader, "our map loader is in place of theirs");
    check(fs::exists(version_dir(copy.bin, "1.2.0") / "LICENSE") && fs::exists(version_dir(copy.bin, "1.2.0") / "NOTICE"), "their licence and notice are in the copy");
    check(text(copy.root / "_data" / "5932408047" / "package") == "the game's data" && is_link(copy.root / "_data"), "_data is linked");
    check(fs::is_empty(copy.root / "_local") && !fs::exists(copy.bin / "notes.i64") && !fs::exists(copy.bin / "plugins" / "SomeMod.dll"), "no login, no mods, nothing else");
    check(text(copy.bin / kTestCopyMarkerName) == kTestCopyMarkerText && !fs::exists(w.bin / kTestCopyMarkerName), "the marker is in the copy only");
    check(parse_state(text(copy.bin / "plugins" / "state.json"))->installed == "1.2.0", "the copy starts the same version");

    World::put(copy.maps_dir / "test.kfclvl", "a map");
    World::put(copy.bin / "echovr.exe", "damaged");
    check_reason(prepare_test_copy(w.bin, ours, w.seams, w.progress).problem, Reason::None, "a second Play");
    check(w.progress.total == 7 && text(copy.game_exe) == "MZ game" && fs::exists(copy.maps_dir / "test.kfclvl"), "copies only what changed and keeps the maps");
    check(tree_of(w.game) == before, "the game folder is untouched");

    // Links to things that are not ours, at the places a delete would walk through.
    const fs::path precious = w.scratch.path() / "precious";
    World::put(precious / "file", "keep me");
    make_junction(copy.maps_dir / "linked", precious);
    World::put(w.seams.playtest_dir / "stranger" / "file", "keep me");
    check_reason(remove_test_copy(w.game, w.seams), Reason::NotOurFolder, "the game folder is not a test copy");
    check_reason(remove_test_copy(w.seams.playtest_dir / "stranger", w.seams), Reason::NotOurFolder, "a folder without our marker");
    check_reason(remove_test_copy(copy.root / ".." / "stranger", w.seams), Reason::NotOurFolder, "a roundabout path");
    check_reason(remove_test_copy(w.seams.playtest_dir, w.seams), Reason::NotOurFolder, "the playtest folder itself");
    check_reason(remove_test_copy(copy.root, w.seams), Reason::None, "removing the copy");
    check(!fs::exists(copy.root) && tree_of(w.game) == before, "the copy is gone, the game's data is not");
    check(text(precious / "file") == "keep me", "what a link pointed to is not");
    check(fs::exists(w.seams.playtest_dir / "stranger" / "file"), "nor the folder beside it");
}

// A newcomer presses Play: no runtime in the game folder.
void test_copy_without_runtime() {
    World w;
    const fs::path ours = w.scratch.path() / "ours" / "EvrMapLoader.dll";
    World::put(ours, kOurMapLoader);
    const Tree before = tree_of(w.game);
    const auto play = [&] { return prepare_test_copy(w.bin, ours, w.seams, w.progress); };
    const auto starts = [&](const TestCopy& copy) {
        return copy.problem.ok() && read_file(copy.bin / "hid.dll", 1 << 20) == kLoaderBytes
               && read_file(version_dir(copy.bin, "1.2.0") / "evr-runtime.dll", 1 << 20) == "MZ runtime";
    };
    const auto online = w.seams.fetch;
    w.seams.fetch = [](std::string_view, std::uint64_t, Progress&) { return HttpReply{.problem = problem(Reason::Offline, "github.com")}; };
    const auto offline = w.seams.fetch;
    check_reason(play().problem, Reason::Offline, "the first Play needs GitHub once");
    w.seams.fetch = online;
    check(starts(play()), "the first Play gets the runtime itself");
    w.seams.fetch = offline;
    check(starts(play()), "the next one needs no network");

    w.seams.now += std::chrono::hours(1);   // the release is no longer offered
    check(starts(play()), "an expired release still plays without network");
    const int asked = w.hub.requests;
    w.seams.fetch = online;
    w.hub.envelope = signed_by(kTestKey, manifest_text({.expires = kNow + 100'000}));
    check(starts(play()) && w.hub.requests > asked, "with network it is replaced by the newest");
    w.seams.fetch = offline;
    World::put(download_dir(w.seams.work_dir, "1.2.0") / "files" / "evr-runtime.dll", "MZ runtimf");
    check_reason(play().problem, Reason::Offline, "a changed file in our download folder is never used");
    check(tree_of(w.game) == before, "the game folder is untouched");
}

// begin_test_start and what takes it back: the game folder ends byte for byte as it was.
struct TestStartWorld : World {
    fs::path our_dll = scratch.path() / "editor" / kTestStartDll;
    fs::path plugins = bin / "plugins", config = plugins / "config.json", dll = plugins / "local" / kTestStartDll;

    TestStartWorld() {
        put(our_dll, "MZ our test start");
        check(install().problem.ok(), "the made-up runtime installs");
    }
    std::string config_now() { return read_file(config, 1 << 20).value_or(""); }
    Problem begin() { return begin_test_start(bin, our_dll, seams); }
    Problem end() { return end_test_start(bin, seams); }
};

void test_test_start() {
    const std::string players = "{\n  \"maps\": true, \"later\": {\"x\": [1, 2.50]}\n}";
    for (const std::string& before : {std::string(), players, std::string("{\"dev\":false,\"cdn\":true}"), std::string("{\"dev\": true, \"cdn\": true}")}) {
        TestStartWorld w;
        fs::remove(w.config);
        if (!before.empty()) World::put(w.config, before);
        const Tree tree = tree_of(w.game);
        check_reason(w.begin(), Reason::None, "a test start with config '" + before + "'");
        check(w.config_now().find("\"dev\": true") != std::string::npos, "dev is on: " + w.config_now());
        check(before != players || w.config_now().find("\"later\"") != std::string::npos, "an unknown setting is kept");
        check(read_file(w.dll, 100) == "MZ our test start", "our plugin is there");
        World::put(test_start_log(w.bin), "a log");
        check_reason(w.end(), Reason::None, "it goes back");
        check(tree_of(w.game) == tree, "the game folder is as before with config '" + before + "'");
        check_reason(w.end(), Reason::None, "nothing is left to take back");
        check(tree_of(w.game) == tree, "a second end changes nothing");
    }

    {   // the runtime or the player wrote the config during the test
        TestStartWorld w;
        World::put(w.config, players);
        check_reason(w.begin(), Reason::None, "a test start");
        World::put(w.config, "{\"maps\": false, \"dev\": true, \"new\": 1}");
        check_reason(w.end(), Reason::None, "it goes back");
        check(w.config_now().find("dev") == std::string::npos && w.config_now().find("\"new\": 1") != std::string::npos &&
                  w.config_now().find("\"maps\": false") != std::string::npos, "only dev goes back: " + w.config_now());
    }
    {   // our plugin's name with other bytes, put there during the test
        TestStartWorld w;
        check_reason(w.begin(), Reason::None, "a test start");
        World::put(w.dll, "MZ somebody else's");
        check_reason(w.end(), Reason::None, "it goes back");
        check(read_file(w.dll, 100) == "MZ somebody else's", "a plugin that isn't ours stays");
        const Tree tree = tree_of(w.game);
        check_reason(w.begin(), Reason::NameTaken, "no test start over it");
        check(tree_of(w.game) == tree, "that refusal changes nothing");
    }
    const auto refused = [](Reason want, const std::string& what, auto&& arrange) {
        TestStartWorld w;
        arrange(w);
        const Tree tree = tree_of(w.game);
        check_reason(w.begin(), want, what);
        check(tree_of(w.game) == tree, what + ": nothing changed");
    };
    refused(Reason::OtherPlugins, "dev is off and another plugin is waiting", [](auto& w) { World::put(w.plugins / "local" / "Other.DLL", "MZ"); });
    refused(Reason::BadConfig, "a config that can't be read", [](auto& w) { World::put(w.config, "{\"maps\": tr"); });
    refused(Reason::GameRunning, "a game runs", [](auto& w) { w.seams.game_running = [] { return true; }; });
    refused(Reason::BadMapLoader, "our plugin is missing in the editor", [](auto& w) { fs::remove(w.our_dll); });
    refused(Reason::NotInstalled, "no runtime", [](auto& w) { remove_runtime(w.bin, w.seams); });
    refused(Reason::RuntimeDamaged, "a damaged runtime", [](auto& w) { fs::remove(inspect(w.bin, false, w.seams).release_dir / "evr-runtime.dll"); });
    {   // the player's own dev setting and plugin
        TestStartWorld w;
        World::put(w.config, "{\"dev\": true}");
        World::put(w.plugins / "local" / "Mine.dll", "MZ mine");
        const Tree tree = tree_of(w.game);
        check_reason(w.begin(), Reason::None, "dev is on already, so his plugin loads anyway");
        check_reason(w.end(), Reason::None, "it goes back");
        check(tree_of(w.game) == tree, "his setting and plugin stay");
    }
    {   // the game still runs when the editor starts again
        TestStartWorld w;
        const Tree tree = tree_of(w.game);
        w.begin();
        w.seams.game_running = [] { return true; };
        check_reason(end_left_over_test_starts(w.seams), Reason::GameRunning, "not while the game runs");
        w.seams.game_running = [] { return false; };
        check_reason(end_left_over_test_starts(w.seams), Reason::None, "the next try finishes it");
        check(tree_of(w.game) == tree, "nothing is left");
    }
    {   // the game's drive is off while the editor cleans up
        TestStartWorld w;
        const Tree tree = tree_of(w.game);
        w.begin();
        const fs::path away = w.scratch.path() / "drive_off";
        fs::rename(w.game, away);
        check_reason(end_left_over_test_starts(w.seams), Reason::NotAGameFolder, "a folder that isn't there isn't clean");
        fs::rename(away, w.game);
        check_reason(end_left_over_test_starts(w.seams), Reason::None, "with the drive back it is put back");
        check(tree_of(w.game) == tree, "nothing is left in the folder that was away");
    }
    for (const bool players_plugin : {false, true}) {   // a bad shutdown damaged the note
        TestStartWorld w;
        World::put(w.config, players);
        w.begin();
        for (const fs::directory_entry& note : fs::directory_iterator(w.seams.work_dir)) {
            if (note.path().filename().string().starts_with("test-start-")) World::put(note.path(), "");
        }
        if (players_plugin) World::put(w.plugins / "local" / "Mine.dll", "MZ mine");
        check_reason(mend_test_start(w.bin, w.our_dll, w.seams), Reason::None, "a damaged note is mended");
        check(!fs::exists(w.dll), "our plugin is out without the note");
        check((w.config_now().find("\"dev\"") != std::string::npos) == players_plugin, "dev goes unless the player's plugin needs it");
        check(w.config_now().find("\"later\"") != std::string::npos, "his other settings stay");
        check(fs::exists(w.plugins / "local" / "Mine.dll") == players_plugin, "and so does his plugin");
        check(std::ranges::none_of(fs::directory_iterator(w.seams.work_dir),
                                   [](const fs::directory_entry& file) { return file.path().filename().string().starts_with("test-start-"); }),
              "no copy of config.json stays behind");
        check_reason(end_left_over_test_starts(w.seams), Reason::None, "the damaged note blocks nothing");
        check_reason(w.begin(), Reason::None, "Play starts again");
    }
    {   // a second editor starts while the first one is between begin_test_start and the game's start
        TestStartWorld w;
        const Tree before = tree_of(w.game);
        w.begin();
        const Tree during = tree_of(w.game);

        wchar_t own_exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, own_exe, MAX_PATH);
        STARTUPINFOW startup{sizeof startup};
        PROCESS_INFORMATION other{};
        check(CreateProcessW(own_exe, nullptr, nullptr, nullptr, FALSE, CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &other), "the first editor runs");
        FILETIME start{}, unused{};
        GetProcessTimes(other.hProcess, &start, &unused, &unused, &unused);
        const auto set = [](std::string& json, std::string_view key, std::uint64_t value) {
            const std::size_t at = json.find(key) + key.size(), end = json.find_first_of(",\n", at);
            json.replace(at, end - at, std::to_string(value));
        };
        for (const fs::directory_entry& note : fs::directory_iterator(w.seams.work_dir)) {
            if (!note.path().filename().string().starts_with("test-start-")) continue;
            std::string json = read_file(note.path(), 1 << 20).value_or("");
            set(json, "\"editor_pid\": ", other.dwProcessId);
            set(json, "\"editor_started\": ", (static_cast<std::uint64_t>(start.dwHighDateTime) << 32) | start.dwLowDateTime);
            World::put(note.path(), json);
        }
        check_reason(end_left_over_test_starts(w.seams), Reason::GameRunning, "not while the editor that began it runs");
        check_reason(w.begin(), Reason::GameRunning, "no second test start either");
        check(tree_of(w.game) == during, "the first editor's test start stays as it is");
        TerminateProcess(other.hProcess, 0);
        WaitForSingleObject(other.hProcess, 10000);
        CloseHandle(other.hThread);
        CloseHandle(other.hProcess);
        check_reason(end_left_over_test_starts(w.seams), Reason::None, "once that editor is gone it goes back");
        check(tree_of(w.game) == before, "nothing is left of it");
    }
}

// The editor dies before any of the changes of a start or its end: the editor's next start puts everything back.
void test_test_start_cut_short() {
    bool more = true;
    int cuts = 0;
    for (int stop_at = 0; more; ++stop_at) {
        TestStartWorld w;
        World::put(w.config, "{\"maps\": true}");
        const Tree tree = tree_of(w.game);
        w.writes = 0;
        w.stop_at = stop_at;
        try {
            w.begin();
            w.end();
            more = false;
        } catch (const Stop&) { ++cuts; }
        w.stop_at = -1;
        check_reason(end_left_over_test_starts(w.seams), Reason::None, "put back after a stop at change " + std::to_string(stop_at));
        check(tree_of(w.game) == tree, "as before after a stop at change " + std::to_string(stop_at));
    }
    check(cuts == 6, "every change was cut once (" + std::to_string(cuts) + ")");
}

// `folder`, when given, must not exist: the real release is installed into a made-up game there, and undone.
int live(const fs::path& folder) {
    Seams seams;
    Progress progress;
    const ReleaseCheck check = fetch_release(seams, progress);
    std::cout << "live: reason " << static_cast<int>(check.problem.reason) << " " << check.problem.subject << " " << check.problem.detail << std::endl;
    if (!check.release) return 1;
    std::cout << "live: " << check.release->version << " " << check.release->channel << ", " << check.release->files.size() << " files, "
              << check.release->total_bytes << " bytes, commit " << check.release->commit << std::endl;
    std::string changed = check.release->envelope;
    changed[changed.find("evr-runtime.dll")] = 'f';
    const bool refused = verify_release(changed, seams).problem.reason == Reason::BadSignature;
    std::cout << "live: one changed byte is " << (refused ? "refused" : "ACCEPTED") << std::endl;
    if (!refused || folder.empty()) return refused ? 0 : 1;
    if (fs::exists(folder)) return 2;

    const fs::path bin = folder / "game" / "bin" / "win10";
    World::put(bin / "echovr.exe", "MZ made up");
    seams.work_dir = folder / "work";
    const Tree before = tree_of(folder / "game");
    const ChangeResult installed = run_install(bin, *check.release, seams, progress);
    const Installed found = inspect(bin, true, seams);
    std::cout << "live: install reason " << static_cast<int>(installed.problem.reason) << " " << installed.problem.subject << ", state "
              << static_cast<int>(found.state) << ", version " << found.version << ", hid.dll known " << found.loader_known << std::endl;
    const Problem undone = undo_last(bin, seams).problem;
    const bool as_before = tree_of(folder / "game") == before;
    std::cout << "live: undo reason " << static_cast<int>(undone.reason) << ", folder as before " << as_before << std::endl;
    return installed.problem.ok() && found.state == State::Ready && undone.ok() && as_before ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "--live") return live(argc > 2 ? argv[2] : "");
    SetEnvironmentVariableA(kNoNetworkVariable.data(), "1");
    test_manifest();
    test_download();
    test_install_and_undo();
    test_refusals();
    test_all_interruptions();
    test_later_changes();
    test_copy();
    test_copy_without_runtime();
    test_test_start();
    test_test_start_cut_short();
    std::cout << "evr_runtime_tests: " << g_passed << " passed, " << g_failed << " failures" << std::endl;
    return g_failed == 0 ? 0 : 1;
}
