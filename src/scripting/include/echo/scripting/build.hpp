#pragma once

// The emit path, and the three ways it is allowed to end: a DLL, or one of the refusals s8 requires.
//
// > A missing toolchain, an unsupported node, or a failed compile FAILS LOUDLY and blocks the build
// > with a precise message naming the actor, the graph, the node, and the reason.
//
// This is the direct fix for the old editor's worst bug. It compiled a stub DELAY DLL for every
// scripted actor when the toolchain was missing: the map loaded, the behaviour was simply gone, and
// nothing said so. The three control classes of gate `no-silent-degradation` -- missing-toolchain,
// unsupported-node, failed-compile -- are the three Blocking codes below, and `emit_script_dll` is
// the ONLY function that can produce a module: `GraphBackend::emit` is protected and friends exactly
// this one caller, so the seam cannot be stepped around in the language. An earlier revision left `emit` public and
// claimed the same property, which was true of the function and false of the seam.
//
// ★ THE FROZEN CONTRACT'S `ScriptBackend` SEAM CANNOT BE USED FOR THIS. It is
//   `Result<Dll> emit(const GraphIR&)`, and `GraphIR` cannot represent a stock graph: 564 of the
//   566 this tree assembles are refused by `to_contract_ir`, and the 2 that convert are the
//   node-less ABI-floor scripts -- so it converts every graph that has nothing in it and no graph
//   that has anything. (An earlier revision of this paragraph said 566 of 566. The two are in the
//   harness's frozen_contract census and the shorter claim was wrong.) A backend fed through that
//   seam would be compiling a graph that had already lost its node identities and all five data
//   edge kinds. `GraphBackend` below is the same seam over the model that can hold one; widening
//   the frozen contract to match is a design change and is escalated, not taken here.

#include <echo/foundation/keys.hpp>
#include <echo/scripting/graph.hpp>
#include <echo/scripting/ledger.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

// ── The script toolchain ────────────────────────────────────────────────────────────────────────
//
// A script module is a freestanding PE32+ DLL: no CRT, no Windows SDK, no imports, and one export,
// `setup_bindings`. The 567 stock modules have exactly that shape. The engine loads
// `<exe>/scripts/%016llx.dll` and calls `setup_bindings` without checking anything, so `pe_validate`
// is the only gate between a malformed module and the game.
//
// The compiler is pinned to MSVC 14.38 because the 567/567 stock differential was measured on it.
// Being freestanding means only cl.exe and link.exe run. The install still adds the Windows SDK
// component (design decision: everything a clean machine might need is installed).

inline constexpr std::string_view kScriptToolsetVersion = "14.38";
inline constexpr std::string_view kScriptToolsetComponent =
    "Microsoft.VisualStudio.Component.VC.14.38.17.8.x86.x64";
// Installed with the compiler: on a clean machine link.exe may need the SDK's kernel32 and UCRT
// import libraries, and 17.8 (the oldest Build Tools the install accepts) ships this SDK component.
inline constexpr std::string_view kWindowsSdkComponent = "Microsoft.VisualStudio.Component.Windows11SDK.22621";

struct MsvcToolset {
    std::filesystem::path bin;      // ...\VC\Tools\MSVC\14.38.<build>\bin\Hostx64\x64
    std::string           version;  // "14.38.33130"
    std::filesystem::path cl() const { return bin / "cl.exe"; }
    std::filesystem::path link() const { return bin / "link.exe"; }
};

struct ToolsetQuery {
    // Empty means vswhere's fixed location, which every Visual Studio 2017+ product installs:
    // %ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe.
    std::filesystem::path vswhere;
    std::string version{kScriptToolsetVersion};
    // Test seam: taken as vswhere's `-nologo -format text` output instead of running vswhere.
    std::optional<std::string> vswhere_output;
    // Test seam: the Windows Kits 10 folder to look for the SDK in. Unset means the registry's KitsRoot10,
    // else %ProgramFiles(x86)%\Windows Kits\10.
    std::optional<std::filesystem::path> windows_kits_root;
};

// Why exactly 14.38 and not "14.38 or newer": each MSVC minor version optimises differently, so
// the same generated C++ becomes different machine code. The stock differential (567/567 modules
// matching the game's own) was measured on 14.38 output, and the DLL cache keys on the toolset
// version, so a newer compiler would ship code nobody compared against stock. Any build number
// of 14.38 (14.38.33130, 14.38.33135, ...) is accepted; the newest one installed is used.
// The Windows SDK is required as well (design decision): 14.38 without it is NoWindowsSdk, never Ready.
enum class ToolchainState { Ready, WrongVersion, NoCompiler, NoVisualStudio, NoWindowsSdk, CheckFailed };

struct VsInstance {
    std::filesystem::path    path;
    std::string              product;   // "Microsoft.VisualStudio.Product.BuildTools"
    std::string              version;   // "17.8.34330.188"
    std::vector<std::string> msvc;      // the toolsets with cl.exe and link.exe, "14.44.35207"
};

struct ToolchainReport {
    ToolchainState             state{ToolchainState::CheckFailed};
    std::optional<MsvcToolset> toolset;     // set when Ready
    std::filesystem::path      pinned_without_sdk;   // NoWindowsSdk: the 14.38 install that lacks only the SDK
    std::vector<VsInstance>    instances;   // every product vswhere reported
    std::string                problem;     // CheckFailed: what went wrong running vswhere
};

ToolchainReport detect_script_toolchain(const ToolsetQuery& = {});

// While it lives, a tool this thread waits for is ended as soon as `cancel` is true, as if its time were up.
class ScopedToolCancel {
public:
    explicit ScopedToolCancel(const std::atomic<bool>& cancel);
    ~ScopedToolCancel();
    ScopedToolCancel(const ScopedToolCancel&) = delete;
    ScopedToolCancel& operator=(const ScopedToolCancel&) = delete;

private:
    const std::atomic<bool>* before_;
};
// True when the scope this thread is in was cancelled.
bool tool_cancelled() noexcept;

// While one lives, somebody waits for the scripts: compilers and linkers run just below normal priority, the running ones
// too. Without it they are idle, and other programs can keep them from working for minutes.
class ScopedToolsAwaited {
public:
    ScopedToolsAwaited();
    ~ScopedToolsAwaited();
    ScopedToolsAwaited(const ScopedToolsAwaited&) = delete;
    ScopedToolsAwaited& operator=(const ScopedToolsAwaited&) = delete;
};
// How far the scripts are that an export builds now, for its progress text. Read from any thread.
struct ScriptsBuilt {
    std::size_t done{}, total{};
};
void         begin_scripts(std::size_t total);
void         script_built();
ScriptsBuilt scripts_built();

// How long one run of a compiler or linker may take. One that was still running then is started once more, because a
// busy PC slows it a lot.
inline constexpr std::chrono::seconds kCompilerTimeLimit{600};

// A compiler or linker was still running at its time limit. The script may be fine: the next export can build it.
inline constexpr std::string_view kScriptTimedOut = "SCR.BUILD.TIMED_OUT";
// The same for a module another copy of the editor was still building.
inline constexpr std::string_view kScriptLocked = "SCR.CACHE.LOCKED";
bool script_ran_out_of_time(std::span<const Diagnostic>) noexcept;
// One plain sentence for the status bar and the settings page.
std::string toolchain_headline(const ToolchainReport&, std::string_view version = kScriptToolsetVersion);
// What is missing exactly, and what the editor looked at.
std::string toolchain_details(const ToolchainReport&, std::string_view version = kScriptToolsetVersion);

// Finds the pinned toolset in any Visual Studio instance vswhere knows about. When it is missing,
// this refuses with SCR.TOOLCHAIN.MISSING, and the message says what is missing and how to install it.
Result<MsvcToolset> find_script_toolset(const ToolsetQuery& = {});

// The plain-language install steps, shown wherever the missing toolchain blocks a build.
std::string script_toolchain_install_help();
// Only the manual steps, written to be copied: docs/SCRIPT_COMPILER.md holds the same text.
std::string script_toolchain_manual_steps();

// `%016llx.dll`, the name the engine builds from a scriptasset hash.
std::string script_dll_file_name(Symbol64 asset);

// Refuses anything that is not a PE32+ x64 DLL with no imports (normal or delay-load) and exactly
// one export, `setup_bindings`, that points at code.
Status pe_validate(std::span<const u8> image, std::string_view subject);

struct BuiltScriptModule {
    std::filesystem::path dll;   // <work_dir>/<%016llx>.dll
    std::filesystem::path pdb;   // beside it, for probes and the differential
};

// Compiles `cpp` freestanding with the pinned toolset and links a DLL named after the map-scoped
// asset key (A4: the key comes from `echo::keys::map_scoped`, never a bare hash). The result has
// passed `pe_validate`. A failed compile or link refuses with the tool's own output.
Result<BuiltScriptModule> build_script_dll(const MsvcToolset&, std::string_view cpp,
                                           const keys::MapScopedKey& asset,
                                           const std::filesystem::path& work_dir);

// Everything besides the TU text, the toolset and the module's file name that decides the DLL's
// bytes: the compile and link arguments and the freestanding runtime source. Part of the I5 cache key.
std::string script_build_recipe();
// The whole environment block cl and link run with (PATH, SystemRoot, TEMP, TMP), NUL-separated.
std::wstring script_build_environment(const MsvcToolset&);
// Bumped with any change to build_script_dll's steps that the recipe and environment do not show, so a
// store keyed on them (mod_load --dll-store) rebuilds every module.
inline constexpr int kScriptBuildRevision = 1;

// How many times build_script_dll has started cl.exe in this process.
u64 script_compiler_invocations() noexcept;

// ── Android (Quest) target ──────────────────────────────────────────────────────────────────────
// The Quest build of the game loads the same scripts as arm64 ELF shared objects: it dlopen()s
// `lib<hash>.so` from the APK's native library folder and dlsym()s `setup_bindings`. The emitted
// source is the same TU the Windows build compiles; only the toolchain and the container differ.

struct NdkToolset {
    std::filesystem::path root;      // the NDK folder; its source.properties names the version
    std::filesystem::path clangxx;   // <root>/toolchains/llvm/prebuilt/<host>/bin/clang++(.exe)
    std::string           version;   // Pkg.Revision, "27.2.12479018"
    int                   api{29};   // the --target API level the module is linked against
    std::string           found_by;  // plain words for where it was found: "ANDROID_NDK_HOME", "Unity 2022.3.2f1"
    std::chrono::seconds  time_limit = kCompilerTimeLimit;
};

// The oldest NDK the script build accepts: its -std=c++20 needs clang 10, and r21 ships clang 9.
inline constexpr unsigned kMinNdkMajor = 22;

// An NDK somewhere on this computer that the editor did not install and was not told about.
struct NdkCandidate {
    std::filesystem::path root;
    std::string           found_by;
};
// In search order: ANDROID_NDK_HOME, ANDROID_NDK_ROOT, ANDROID_NDK; then for each Android SDK (ANDROID_HOME,
// ANDROID_SDK_ROOT, %LOCALAPPDATA%/Android/Sdk) its ndk/<version> folders newest first, then ndk-bundle; then the
// NDK bundled with each Unity editor (Unity Hub's editors in its install location and under Program Files, and a
// plain Program Files/Unity install). Nothing is checked here: find_ndk_toolset validates.
std::vector<NdkCandidate> computer_ndk_candidates();

// Empty when `root` holds the aarch64 clang++ and names a version of at least kMinNdkMajor; otherwise why not.
std::string ndk_unusable(const std::filesystem::path& root);

// `root` when given and nothing else. Otherwise the folder the user chose, then the copy EchoConstruct installed for
// itself (newest first); failing those, the newest usable computer_ndk_candidates() entry (the earlier on a tie).
// Refuses with SCR.TOOLCHAIN.NDK_MISSING, which names the places looked at but no folder.
Result<NdkToolset> find_ndk_toolset(const std::filesystem::path& root = {});

// The one folder EchoConstruct keeps Android build tools in: %LOCALAPPDATA%\EchoConstruct\ndk. Each copy it installed
// is a child folder holding kAndroidToolsMarker. Empty when Windows names no local app data folder.
std::filesystem::path android_tools_home();
inline constexpr std::string_view kAndroidToolsMarker = "echoconstruct-android-tools.txt";
inline constexpr std::string_view kAndroidToolsMarkerText = "EchoConstruct Android build tools";
// True when `folder` holds the marker file with the marker text: the only folders the editor installs into or removes.
bool android_tools_marked(const std::filesystem::path& folder);
// The marked copies under `home` that hold a compiler, newest version first.
std::vector<std::filesystem::path> editor_owned_ndks(const std::filesystem::path& home);

// The NDK folder the user chose (kept in `home`, outside any project). `folder` may also be the folder one level
// above the NDK, as an unpacked download is; the NDK inside it is what is saved. Empty clears the choice. A folder
// that usable_ndk_folder_in refuses is refused with SCR.TOOLCHAIN.NDK_FOLDER and nothing is saved.
// `folder` when it is an NDK, or the one NDK directly inside it.
Result<std::filesystem::path> ndk_folder_in(const std::filesystem::path& folder);
// ndk_folder_in, refusing an NDK that find_ndk_toolset would not use (ndk_unusable: older than kMinNdkMajor, no version).
Result<std::filesystem::path> usable_ndk_folder_in(const std::filesystem::path& folder);
Result<std::filesystem::path> save_chosen_ndk_folder(const std::filesystem::path& home, const std::filesystem::path& folder);
std::filesystem::path         chosen_ndk_folder(const std::filesystem::path& home);

enum class NdkSource : u8 { EditorOwned, Chosen, Computer };
NdkSource ndk_source(const std::filesystem::path& root, const std::filesystem::path& home);

// `lib%016llx.so`, the name the Quest build loads for a scriptasset hash.
std::string script_so_file_name(Symbol64 asset);

// Refuses anything that is not an ELF64 little-endian AArch64 shared object that exports exactly
// one function, `setup_bindings`, pointing into an executable section, needs only libc / libm /
// libdl, and has no text relocations.
Status elf_validate(std::span<const u8> image, std::string_view subject);

// The same without the rule on further exports: a changed copy of one of the game's modules exports what the game's does.
Status elf_loads(std::span<const u8> image, std::string_view subject);

struct BuiltScriptSo {
    std::filesystem::path so;   // <work_dir>/lib<%016llx>.so
};

// Compiles `cpp` with the NDK's clang for aarch64-linux-android and links `lib<hash>.so`. The
// emitted `__declspec` spellings are mapped to their ELF equivalents by a forced-include header,
// so the TU is not edited. The result has passed `elf_validate`.
Result<BuiltScriptSo> build_script_so(const NdkToolset&, std::string_view cpp,
                                      const keys::MapScopedKey& asset,
                                      const std::filesystem::path& work_dir);

// The clang arguments and the forced-include header, as script_build_recipe is for the DLL.
std::string script_so_build_recipe();

class GraphBackend {
public:
    virtual ~GraphBackend() = default;

    // "codegen". Recorded in the project and in the build log: backend selection is explicit and
    // never silent, because a silent fallback is how the old system disconnected itself.
    virtual std::string_view name() const = 0;

    // False fills `why_not` with a precise, actionable reason and BLOCKS the build. It must never
    // return true on the strength of a plan.
    virtual bool available(std::string& why_not) const = 0;

protected:
    // ★ PROTECTED, AND THAT IS THE POINT. This was a public virtual, and an audit demonstrated the
    //   hole on the shipped corpus: a four-line backend deriving GraphBackend handed back a module
    //   for 564 graphs that `emit_script_dll` refuses -- skipping the toolchain check, `validate`
    //   and the coverage-ledger gate, with zero diagnostics. The header claimed "there is no fourth
    //   path out of `emit_script_dll` that produces a module", which was true of the FUNCTION and
    //   false of the SEAM.
    //
    //   Now the only caller is `emit_script_dll`, enforced by the compiler rather than by a text
    //   scan over an allow-list. RESIDUAL, stated: a holder of a CONCRETE backend type that
    //   re-declares `emit` public can still call it directly; C++ cannot prevent that, and the
    //   `no-silent-degradation` checker's producer allow-list is the belt over this brace.
    virtual Result<Dll> emit(const ScriptGraph&) const = 0;

    friend Result<Dll> emit_script_dll(const GraphBackend&, const CoverageLedger&,
                                       const ScriptGraph&, std::string_view);
};

// The shipping backend (06 s5): graph -> C++ -> MSVC -> DLL. `available()` checks the toolchain
// first, so a user without MSVC 14.38 is told what to install before anything else. The generator's front half now EXISTS,
// in `codegen.hpp`: it emits the per-type `<CLASS>::Bind` glue and `next_node`, both verified by
// round trip through the readers that were validated on the 567 shipped scripts. It is still not
// enough to RUN -- the node bodies and the `setup_bindings` slot layout are unmeasured -- so
// `available()` still blocks the build and now names exactly what is missing rather than quoting an
// engineer-week estimate. A backend that emitted a module anyway would produce one that loads,
// binds, and does nothing: precisely the stub DELAY DLL.
class CodegenBackend final : public GraphBackend {
public:
    CodegenBackend() = default;
    // Lets a control point discovery at a machine state other than this one's.
    explicit CodegenBackend(ToolsetQuery toolset) : toolset_(std::move(toolset)) {}

    std::string_view name() const override { return "codegen"; }
    bool available(std::string& why_not) const override;

protected:
    Result<Dll> emit(const ScriptGraph&) const override;

private:
    ToolsetQuery toolset_;
};

// The one way a graph becomes a module. Every failure is Blocking and names the actor, the graph,
// the backend and -- where the defect is a node -- the node and its type.
Result<Dll> emit_script_dll(const GraphBackend&, const CoverageLedger&, const ScriptGraph&,
                            std::string_view actor);

}  // namespace echo::script
