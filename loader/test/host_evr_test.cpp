// EvrMapLoader.dll through evr_host.h, hosted by this program instead of echovr.exe. The DLL starts once per process,
// so every case is a child process. The game is a block of memory: all zero (a foreign image), or with every byte and
// pointer the loader checks planted at its place (a stand-in for the pinned build). EchoConstructTestStart.dll is
// started the same way.

#include "host_evr_test.hpp"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <echo/distribution/nevr_layout.hpp>

#include "../plugin/evr_host.h"
#include "echo_pin.hpp"
#include "hook_sites.hpp"
#include "host_maploader_test.hpp"
#include "map_loader_pins.hpp"
#include "offline_launch.hpp"

namespace {

namespace fs = std::filesystem;
namespace ml = echo::maploader;
using echo::loader::HookSite;
using echo::loader::SiteUse;

constexpr std::size_t   kImageBytes = 0x2100000;
constexpr std::uint32_t kPeHeader = 0x80;
constexpr std::size_t   kStubBytes = 14;

int                      g_failures = 0;
int                      g_checks = 0;
std::vector<std::string> g_log;
std::vector<std::string> g_switches;

void expect(bool ok, const std::string& what) {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::printf("FAIL  evr: %s\n", what.c_str());
}

void record(int, const char* line) { g_log.emplace_back(line); }
void throwing_log(int, const char*) { throw std::runtime_error("host log"); }

bool logged(const char* needle) {
    for (const std::string& line : g_log) {
        if (line.find(needle) != std::string::npos) return true;
    }
    return false;
}

void __fastcall add_switch(void*, const char* name, std::uint64_t, std::uint64_t, int) { g_switches.emplace_back(name); }
void __fastcall add_help(void*, const char*, const char*) {}

struct Image {
    std::uint8_t* bytes = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kImageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));

    template <class T>
    void put(std::uint32_t rva, const T& value) { std::memcpy(bytes + rva, &value, sizeof value); }
    void** slot(std::size_t index) { return reinterpret_cast<void**>(bytes + ml::kRvaGameVtable) + index; }
    bool   slots_stock() {
        return *slot(ml::kSlotCliApply) == bytes + ml::kRvaCliApply && *slot(ml::kSlotBuildArgSyntax) == bytes + ml::kRvaBuildArgSyntax;
    }
    std::vector<std::uint8_t> copy() const { return {bytes, bytes + kImageBytes}; }
    bool same(const std::vector<std::uint8_t>& before) const { return std::memcmp(bytes, before.data(), kImageBytes) == 0; }

    void plant_pinned_build() {
        for (const HookSite& site : echo::loader::kHookSites) std::memcpy(bytes + site.rva, site.bytes.data(), site.len);
        IMAGE_DOS_HEADER dos{};
        dos.e_magic = IMAGE_DOS_SIGNATURE;
        dos.e_lfanew = kPeHeader;
        put(0, dos);
        IMAGE_NT_HEADERS64 nt{};
        nt.FileHeader.TimeDateStamp = echo::loader::kPinnedTimeDateStamp;
        put(kPeHeader, nt);
        *slot(ml::kSlotCliApply) = bytes + ml::kRvaCliApply;
        *slot(ml::kSlotBuildArgSyntax) = bytes + ml::kRvaBuildArgSyntax;
        put(ml::kRvaCliApply, std::uint32_t{0x00C3C031});   // xor eax, eax / ret
        put(ml::kRvaBuildArgSyntax, std::uint8_t{0xC3});    // ret
    }

    // jmp [rip+0] to `target`
    void plant_jump(std::uint32_t rva, void* target) {
        put(rva, std::uint16_t{0x25FF});
        put(rva + 2, std::uint32_t{0});
        put(rva + 6, target);
    }
};

struct Loader {
    EvrMapLoaderStartFn   start = nullptr;
    EvrMapLoaderVersionFn version = nullptr;

    explicit Loader(const wchar_t* dll) {
        const HMODULE module = LoadLibraryW(dll);
        if (module == nullptr) return;
        start = reinterpret_cast<EvrMapLoaderStartFn>(GetProcAddress(module, "EvrMapLoaderStart"));
        version = reinterpret_cast<EvrMapLoaderVersionFn>(GetProcAddress(module, "EvrMapLoaderVersion"));
    }
};

EvrMapLoaderHost host_for(const Image& image, const wchar_t* root) {
    return {sizeof(EvrMapLoaderHost), EVR_MAP_LOADER_ABI, reinterpret_cast<std::uintptr_t>(image.bytes), root, 0, record, nullptr};
}

void child_refusals(const Loader& dll, const std::wstring& root, EvrMapLoaderLogFn last_log) {
    Image image;
    const std::vector<std::uint8_t> before = image.copy();
    expect(!fs::exists(root + L"\\EchoMapLoader.log"), "LoadLibrary does no work");
    expect(dll.start(nullptr) == 0, "a null host returns 0");

    EvrMapLoaderHost host = host_for(image, root.c_str());
    host.size -= 8;
    expect(dll.start(&host) == 0, "another struct size returns 0");
    host = host_for(image, root.c_str());
    host.abi = 1;
    expect(dll.start(&host) == 0, "another ABI returns 0");
    expect(g_log.empty(), "a struct of another version is not read past abi");
    host = host_for(image, nullptr);
    expect(dll.start(&host) == 0 && logged("loader.root.refused"), "a null root returns 0 and says why");
    host = host_for(image, L"\\");
    expect(dll.start(&host) == 0, "an empty root returns 0");

    host = host_for(image, root.c_str());
    host.log = last_log;
    expect(dll.start(&host) == 0, "a foreign image returns 0");
    expect(image.same(before), "and not one byte of it changed");
}

// The engine's part of a start: it builds its switch table, then applies the command line.
void drive_offline_start(Image& image) {
    const std::uint32_t stubs[] = {ml::kRvaAddArgSyntax, ml::kRvaAddArgHelpString};
    std::uint8_t        pinned[2][kStubBytes];
    for (int i = 0; i < 2; ++i) std::memcpy(pinned[i], image.bytes + stubs[i], kStubBytes);
    image.plant_jump(stubs[0], reinterpret_cast<void*>(&add_switch));
    image.plant_jump(stubs[1], reinterpret_cast<void*>(&add_help));
    std::vector<std::uint8_t> game(ml::kGameFlagsOff + 8);
    reinterpret_cast<void(__fastcall*)(void*, void*)>(*image.slot(ml::kSlotBuildArgSyntax))(game.data(), nullptr);
    for (int i = 0; i < 2; ++i) std::memcpy(image.bytes + stubs[i], pinned[i], kStubBytes);
    expect(g_switches == std::vector<std::string>{"-offline", "-windowed"}, "the engine learns -offline and -windowed");

    reinterpret_cast<std::int64_t(__fastcall*)(void*)>(*image.slot(ml::kSlotCliApply))(game.data());
    std::uint64_t flags = 0;
    std::memcpy(&flags, game.data() + ml::kGameFlagsOff, sizeof flags);
    expect(flags == ml::kNotInVrBit, "-windowed starts without a headset");
}

int offline_sites_written(const Image& image) {
    int patched = 0;
    for (const HookSite& site : echo::loader::kHookSites) {
        if (site.has_patched) patched += std::memcmp(image.bytes + site.rva, site.patched.data(), site.len) == 0;
    }
    return patched;
}

int g_mounts = 0;
std::int64_t __fastcall count_mount(void*, std::uint64_t, std::uint64_t, void*, void*, void*) {
    ++g_mounts;
    return 0;
}

// The engine loads beta's level, a new one, through the hooked function. Returns how many packages that mounted.
int load_beta_level(Image& image) {
    static std::vector<std::uint8_t> resource_manager(0x10000);
    image.put(echo::loader::kRvaAggregator, resource_manager.data());
    image.plant_jump(echo::loader::kRvaAddManifestPackage, reinterpret_cast<void*>(&count_mount));
    image.put(ml::kRvaIsResident, std::uint32_t{0x00C3C031});   // xor eax, eax / ret
    // Behind the bytes the hook moved: they need no undoing before a return.
    image.put(static_cast<std::uint32_t>(echo::loader::kRvaLevelLoad + echo::loader::kLevelLoadPatch.relocate), std::uint32_t{0x00C3C031});
    g_mounts = 0;
    int space = 0;
    reinterpret_cast<std::int64_t(__fastcall*)(void*, std::uint64_t, void*, void*)>(image.bytes + echo::loader::kRvaLevelLoad)(
        &space, kFixtureBetaLevel, nullptr, nullptr);
    return g_mounts;
}

void child_stand_in(const Loader& dll, const std::wstring& root, const std::wstring& mode) {
    Image image;
    image.plant_pinned_build();
    if (mode == L"flipped") image.bytes[0x17F0B1] ^= 0xFF;
    const std::vector<std::uint8_t> before = image.copy();
    EvrMapLoaderHost host = host_for(image, root.c_str());
    host.testmap = mode == L"variable" || mode == L"normal" ? 0 : 1;
    const int  started = dll.start(&host);
    const bool test_mode = logged("(testmap)");

    if (mode == L"flipped") {
        expect(started == 0 && image.same(before), "a test launch with one foreign byte returns 0 and changes nothing");
        expect(logged("loader.offline.refused offline-host-branch"), "and names the place");
        return;
    }
    expect(started == 1, "the stand-in build starts");
    expect(dll.start(&host) == 0 && logged("already started"), "a second start does nothing");
    expect(logged("loader.testmap.ignored") == (mode == L"online"), "a test start that is not offline is logged, and only that");
    if (!host.testmap || mode == L"online") {
        expect(!test_mode && image.slots_stock(), "a normal start reads maps\\ and leaves the offline start alone");
        expect(load_beta_level(image) == 1, "and mounts an installed map without waiting for an offline start");
        return;
    }
    expect(test_mode && !image.slots_stock(), "test mode reads maps\\.testmap and takes the start over");
    expect(load_beta_level(image) == 0 && logged("loader.offline.late"), "no map loads before the offline start has reported");
    if (mode == L"late-failure") {
        image.bytes[0x17F0B1] ^= 0xFF;
        drive_offline_start(image);
        expect(false, "a place that changed after the hooks went in closes the game");
        expect(load_beta_level(image) == 0, "and no map loads");
        return;
    }
    drive_offline_start(image);
    expect(offline_sites_written(image) == 4, "all four offline sites are written");
    expect(load_beta_level(image) == 1, "the map loads once the game is offline");
}

// Twice the image, shared with the parent process: the image, and a copy from before the start. The parent compares them
// after the game has been closed.
std::uint8_t* shared_images(std::wstring name) {
    std::replace(name.begin(), name.end(), L'\\', L'/');
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_EXECUTE_READWRITE, 0, 2 * kImageBytes, (L"Local\\" + name).c_str());
    return static_cast<std::uint8_t*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS | FILE_MAP_EXECUTE, 0, 0, 0));
}

// EchoConstructTestStart.dll takes the process's own image for the game, as it is there.
int start_as_game(int (*start)(), Image& image) {
    void** const process_image = reinterpret_cast<void**>(__readgsqword(0x60) + 0x10);   // PEB.ImageBaseAddress
    void* const  own = std::exchange(*process_image, image.bytes);
    const int    result = start();
    *process_image = own;
    return result;
}

void child_test_start(const std::wstring& dll, const std::wstring& root, const std::wstring& mode) {
    const HMODULE module = LoadLibraryW(dll.c_str());
    const auto    start = module != nullptr ? reinterpret_cast<int (*)()>(GetProcAddress(module, "EvrPluginStart")) : nullptr;
    expect(start != nullptr, "EchoConstructTestStart.dll exports EvrPluginStart");
    if (start == nullptr) return;

    const bool refused = mode == L"play-other-version" || mode == L"play-hooked";
    Image      image = refused ? Image{shared_images(root)} : Image{};
    image.plant_pinned_build();
    if (mode == L"play-other-version") image.bytes[kPeHeader + offsetof(IMAGE_NT_HEADERS64, FileHeader.TimeDateStamp)] ^= 1;
    if (mode == L"play-hooked") image.put(0xFDE0E, std::uint8_t{0xE9});
    if (mode == L"play-launcher") {
        image.put(0x17F77B, std::uint8_t{0x75});
        image.put(0x17F817, std::uint16_t{0x1E74});
        image.put(0x17F823, std::uint16_t{0x1274});
    }
    if (refused) std::memcpy(image.bytes + kImageBytes, image.bytes, kImageBytes);
    const std::vector<std::uint8_t> before = image.copy();
    expect(start_as_game(start, image) == 0, "EvrPluginStart returns 0");

    if (mode == L"play-left-behind" || mode == L"play-online") {
        expect(image.same(before), "a start that is not Play's changes nothing");
        expect(!fs::exists(root + L"\\EchoConstructTestStart.log"), "and writes no log");
        return;
    }
    expect(!refused, "a game that can't start offline is closed");
    expect(!image.slots_stock() && start_as_game(start, image) == 0, "Play's start is taken over, once");
    if (mode == L"play-late-failure") image.bytes[0x17F0B1] ^= 0xFF;
    drive_offline_start(image);
    expect(mode != L"play-late-failure", "a place that changed after the hooks went in closes the game");
    expect(offline_sites_written(image) == 4, "all four offline sites are written");
}

std::string read_file(const std::wstring& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

void run_child(const std::wstring& exe, const std::wstring& dll, const std::wstring& root, const std::wstring& mode, bool variable,
               const std::string& what) {
    const std::wstring out = root + L"\\" + mode + L".txt";
    std::wstring command = L"\"" + exe + L"\" --evr-child \"" + dll + L"\" \"" + root + L"\" " + mode + L" \"" + out + L"\" -headless -windowed";
    if (mode != L"normal" && !mode.ends_with(L"online")) command += L" -region usc -offline -level beta";
    const std::wstring name(echo::nevr_layout::kTestMapEnvVar);
    SetEnvironmentVariableW(name.c_str(), variable ? L"1" : nullptr);
    STARTUPINFOW        startup{sizeof startup};
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process);
    SetEnvironmentVariableW(name.c_str(), nullptr);
    DWORD code = 0xDEAD;
    if (created) {
        if (WaitForSingleObject(process.hProcess, 30000) != WAIT_OBJECT_0) TerminateProcess(process.hProcess, code);
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
    expect(code == 0, what + ": child exit " + std::to_string(code) + "\n" + read_file(out));
}

// EchoConstructTestStart.dll, in a folder of its own per case because it writes its log beside itself.
void test_start_dll(const std::wstring& exe, const std::wstring& base) {
    const auto run = [&](const std::wstring& mode, bool variable, const std::string& what) {
        const std::wstring root = base + L"\\" + mode;
        const std::wstring dll = root + L"\\EchoConstructTestStart.dll";
        fs::create_directories(root);
        std::error_code ec;
        fs::copy_file(fs::path(exe).replace_filename(L"EchoConstructTestStart.dll"), dll, ec);
        expect(!ec, "EchoConstructTestStart.dll is beside this test");
        run_child(exe, dll, root, mode, variable, what);
        return read_file(root + L"\\EchoConstructTestStart.log");
    };
    const std::string closed = "loader.offline.refused the game could not start offline, so it is closed: ";
    expect(run(L"play", true, "Play's start").find("loader.offline.applied 4 sites") != std::string::npos, "Play's start is logged as offline");
    // The five bytes the EVR launcher changes in echovr.exe: another file hash, the same game.
    expect(run(L"play-launcher", true, "Play's start of a game the EVR launcher changed").find("loader.offline.applied 4 sites") !=
               std::string::npos,
           "the launcher's changes don't stop an offline start");
    run(L"play-left-behind", false, "the DLL without Play's variable");
    run(L"play-online", true, "Play's variable on a normal line");
    expect(run(L"play-late-failure", true, "Play's start that fails late").find(closed + "offline-host-branch") != std::string::npos,
           "the log says why it closed the game");
    for (const wchar_t* mode : {L"play-other-version", L"play-hooked"}) {
        const std::uint8_t* const images = shared_images(base + L"\\" + mode);
        expect(run(mode, true, "Play's start of a game it doesn't fit").find(closed) != std::string::npos, "the log says it closed the game");
        expect(images[0] == 'M' && std::memcmp(images, images + kImageBytes, kImageBytes) == 0, "and not one byte of the game changed");
    }
}

}  // namespace

int run_evr_child(wchar_t** argv) {
    const std::wstring root = argv[3];
    const std::wstring mode = argv[4];
    FILE*              out = nullptr;
    if (_wfreopen_s(&out, argv[5], L"w", stdout) != 0) return 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (mode.starts_with(L"play")) {
        child_test_start(argv[2], root, mode);
        return g_failures == 0 ? 0 : 1;
    }
    const Loader dll(argv[2]);
    expect(dll.start != nullptr && dll.version != nullptr && *dll.version() != '\0', "both exports are there");
    if (g_failures != 0) return 1;
    if (mode == L"refusals") child_refusals(dll, root, record);
    else if (mode == L"null-log") child_refusals(dll, root, nullptr);
    else if (mode == L"throwing-log") child_refusals(dll, root, throwing_log);
    else child_stand_in(dll, root, mode);
    if (g_failures != 0) {
        for (const std::string& line : g_log) std::printf("    | %s\n", line.c_str());
    }
    return g_failures == 0 ? 0 : 1;
}

int test_evr_host(int& checks, const std::wstring& base) {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const std::wstring dll = fs::path(exe).replace_filename(L"EvrMapLoader.dll").wstring();

    // A root per case: the loader's log and cache belong to one start.
    const auto root_for = [&](const std::wstring& mode, bool maps) {
        const std::wstring root = base + L"\\evr-" + mode;
        fs::create_directories(root + L"\\maps\\.testmap");
        if (maps) {
            expect(write_fixture_maps(root), "fixture maps written");
            fs::copy_file(root + L"\\maps\\beta.kfclvl", root + L"\\maps\\.testmap\\beta.kfclvl");
        }
        return root;
    };
    for (const wchar_t* mode : {L"refusals", L"null-log", L"throwing-log"}) {
        run_child(exe, dll, root_for(mode, true), mode, false, "refused hosts and a foreign image");
    }
    run_child(exe, dll, root_for(L"normal", true), L"normal", false, "a player's start");
    run_child(exe, dll, root_for(L"test", true), L"test", false, "a test start");
    run_child(exe, dll, root_for(L"late-failure", true), L"late-failure", false, "a test start whose offline step fails after the hooks");
    expect(read_file(base + L"\\evr-late-failure\\EchoMapLoader.log").find("so it is closed: offline-host-branch") !=
               std::string::npos,
           "and the loader's log says why it closed the game");
    run_child(exe, dll, root_for(L"flipped", true), L"flipped", false, "a test start on another build");
    run_child(exe, dll, root_for(L"online", true), L"online", true, "test mode asked for, but the start is online");
    run_child(exe, dll, root_for(L"variable", true), L"variable", true, "the variable alone, without the host's request");
    test_start_dll(exe, base);
    checks += g_checks;
    return g_failures;
}
