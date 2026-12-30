#pragma once

// The editor's consented install of the script compiler. The user clicks Install, reads what will be
// downloaded and accepts Microsoft's licence; only then does install_script_toolchain download
// Microsoft's own Build Tools bootstrapper, check that Microsoft signed it, and run it with the one
// component scripts need. Microsoft's installer shows its own progress window (--passive) and asks
// for administrator rights itself. Nothing is redistributed and no system setting is touched by the
// editor.

#include <echo/scripting/build.hpp>

#include <atomic>
#include <filesystem>
#include <span>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

inline constexpr std::string_view kBuildToolsBootstrapperUrl = "https://aka.ms/vs/17/release/vs_BuildTools.exe";
inline constexpr std::string_view kBuildToolsLicenceUrl = "https://visualstudio.microsoft.com/license-terms/";
inline constexpr std::string_view kBuildToolsComponentName = "MSVC v143 - VS 2022 C++ x64/x86 build tools (v14.38-17.8)";

struct InstallStep {
    std::string               what;        // "Add MSVC 14.38 to Build Tools at C:\..."
    std::vector<std::wstring> arguments;   // for the bootstrapper
};

// A VS 2022 Build Tools instance gets the components added (after an update when it predates 17.8,
// which has no 14.38 component); otherwise a new Build Tools instance is installed with them. The
// Windows SDK goes in with the compiler by design decision ("everything needed needs to be installed"),
// although today's build gives cl and link no INCLUDE or LIB and so reads nothing from it.
std::vector<InstallStep> plan_toolchain_install(const ToolchainReport&);

// The file's Authenticode signature must verify against a trusted root, its signer's chain must end in one of
// Microsoft's own roots (CERT_CHAIN_POLICY_MICROSOFT_ROOT), and its signer must be "Microsoft Corporation".
// Refuses with SCR.TOOLCHAIN.INSTALLER_UNTRUSTED.
Status verify_microsoft_signature(const std::filesystem::path& file);
// The signer half of that check on one DER certificate, its chain built by Windows: what a certificate that
// only calls itself Microsoft Corporation meets.
Status verify_microsoft_signer_certificate(std::span<const unsigned char> der);

enum class InstallPhase : int { Detecting, Downloading, Verifying, Installing, Checking, Finished };

struct InstallProgress {
    std::atomic<int>                phase{static_cast<int>(InstallPhase::Detecting)};
    std::atomic<unsigned long long> downloaded{}, download_size{};   // bytes; size 0 = not known
    std::atomic<int>                step{}, steps{};
    std::atomic<bool>               cancel{};   // set by the editor when it closes
};

struct InstallSeams {
    std::function<ToolchainReport()> detect;   // default: detect_script_toolchain()
    std::function<Status(std::string_view url, const std::filesystem::path& to, InstallProgress&)> download;
    // Runs the bootstrapper and waits; returns its exit code. Default: ShellExecuteEx, so Windows
    // asks the user for administrator rights.
    std::function<Result<unsigned long>(const std::filesystem::path& exe, const std::vector<std::wstring>& arguments,
                                        InstallProgress&)>
        run;
};

struct InstallOutcome {
    Status          status;   // ok: the pinned toolset is present afterwards
    ToolchainReport after;
    bool            restart_suggested{};   // the installer asked for a Windows restart (3010)
};

// Call only after the user confirmed. Blocks; the editor runs it on a worker thread.
InstallOutcome install_script_toolchain(InstallProgress&, const InstallSeams& = {});

// ── Android build tools (the NDK scripts for Quest are compiled with) ──────────────────────────────
// Google's NDK archive, fetched from Google by the user's click and unpacked into a folder under
// android_tools_home() that carries kAndroidToolsMarker. Nothing outside that folder is written: no installer runs,
// no PATH, environment or registry change, no administrator rights. The archive must have the pinned size and
// checksum before one file of it is unpacked.

struct AndroidToolsPackage {
    std::string_view   name;             // what the user reads: "Android NDK r28c"
    std::string_view   folder;           // its folder under android_tools_home()
    std::string_view   url;              // https, the vendor's own host
    std::string_view   licence_url;
    std::string_view   top_folder;       // the one folder every archive entry sits in; left out when unpacking
    unsigned long long download_bytes{};
    unsigned long long unpacked_bytes{};
    std::string_view   sha256;           // 64 lowercase hex digits of the archive; empty: the vendor publishes only `sha1`
    std::string_view   sha1{};           // 40
};
// Sizes and checksums as Google publishes them (dl.google.com/android/repository/repository2-3.xml), which is SHA-1 only.
inline constexpr AndroidToolsPackage kAndroidTools{
    "Android NDK r28c", "r28c", "https://dl.google.com/android/repository/android-ndk-r28c-windows.zip",
    "https://developer.android.com/ndk/downloads", "android-ndk-r28c", 748118221, 2278490572,
    "", "086bba43ff2f5eb0e387b15c8278bb4e0d89ba1d"};
// adb, which copies a map to the headset. Installed by quest::install_headset_tools.
inline constexpr AndroidToolsPackage kHeadsetTools{
    "Android platform tools 37.0.4", "platform-tools", "https://dl.google.com/android/repository/platform-tools_r37.0.4-win.zip",
    "https://developer.android.com/tools/releases/platform-tools", "platform-tools", 8186951, 17530834,
    "", "1f41bf0a29e264e62226a9800c7e5b7c0f2b39e8"};
bool android_tools_pinned(const AndroidToolsPackage&);
// The default download of install_android_tools: https only, stopped at the package's size or by progress.cancel.
Status download_android_tools(const AndroidToolsPackage&, const std::filesystem::path& to, InstallProgress&);

struct ArchiveEntry {
    std::string        name;   // as the archive spells it, '/' separated
    bool               folder{};
    unsigned long long size{};
};
// The scripting module links no zip code: the reader is handed in (quest::open_zip_archive).
class Archive {
public:
    virtual ~Archive() = default;
    virtual const std::vector<ArchiveEntry>& entries() const = 0;
    // Writes entry `index` to the new file `to`; an existing file is an error, never replaced.
    virtual Status extract(std::size_t index, const std::filesystem::path& to) = 0;
};

struct AndroidToolsSeams {
    std::function<Result<std::unique_ptr<Archive>>(const std::filesystem::path& zip)> open_archive;   // required
    // Default: WinINet over https only, stopped at the package's size.
    std::function<Status(const AndroidToolsPackage&, const std::filesystem::path& to, InstallProgress&)> download;
    std::function<unsigned long long(const std::filesystem::path&)> free_bytes;   // default: the volume's free space
};

struct AndroidToolsOutcome {
    Status                status;   // ok: `folder` holds the tools and find_ndk_toolset() finds them
    std::filesystem::path folder;
};
// Call only after the user confirmed. Blocks; the editor runs it on a worker thread. Downloads into a marked working
// folder inside `home`, checks size and SHA-256, unpacks beside it and renames the result into place; on any refusal,
// failure or cancel the working folder is removed and nothing else was touched. progress.cancel stops it.
AndroidToolsOutcome install_android_tools(const AndroidToolsPackage&, const std::filesystem::path& home, InstallProgress&,
                                          const AndroidToolsSeams&);

// Deletes `folder` and nothing else. Refused (SCR.TOOLCHAIN.ANDROID_REMOVE) unless it is a real folder directly inside
// `home`, carries the marker, and holds no link or junction anywhere inside.
Status remove_android_tools(const std::filesystem::path& home, const std::filesystem::path& folder);

// Where an archive entry lands under the install folder, or a refusal (SCR.TOOLCHAIN.ANDROID_ARCHIVE) for a name
// that could leave it. An empty path is the top folder itself.
Result<std::filesystem::path> archive_entry_path(std::string_view name, std::string_view top_folder);
Result<std::string>           sha256_of_file(const std::filesystem::path&, const std::atomic<bool>* cancel = nullptr);
// The archive's checksum of the kind the package is pinned by, and whether it is the pinned one.
struct ArchiveChecksum {
    std::string_view kind;   // "SHA-256" or "SHA-1"
    std::string      found, expected;
    bool             matches() const { return found == expected; }
};
Result<ArchiveChecksum> archive_checksum(const AndroidToolsPackage&, const std::filesystem::path& zip, const std::atomic<bool>* cancel = nullptr);

struct AndroidToolsState {
    bool                  found{};
    NdkSource             source{};       // meaningful when found
    std::filesystem::path folder;         // the NDK scripts build with
    std::string           version;
    std::filesystem::path editor_copy;    // the copy the editor installed and may remove; empty: none
    std::filesystem::path chosen_folder;
    std::string           headline;       // one plain sentence for the status line
};
AndroidToolsState android_tools_state(const AndroidToolsPackage& = kAndroidTools);
// android_tools_state() for the UI thread: the search runs on a worker and is kept. A new search starts when the
// kept one is 30 s old or forget_android_tools_state() was called; until it finishes the kept one is returned.
// Empty only before the first search finishes. Never blocks.
std::optional<AndroidToolsState> latest_android_tools_state();
void                             forget_android_tools_state();
void                             stop_android_tools_search();   // before exit(): waits for a running search, starts no other
std::string_view  ndk_source_name(NdkSource);
// "Custom scripts on Quest need the Android build tools (N MB). ..." and where to get them.
std::string android_tools_offer(const AndroidToolsPackage& = kAndroidTools);
std::string megabytes(unsigned long long bytes);

// Anything that wants the tools (the export's fix, the assistant) asks; only the editor's dialog, with the user's
// click, starts a download.
void request_android_tools_offer();
bool take_android_tools_offer();
void request_android_tools_removal();
bool take_android_tools_removal();

}  // namespace echo::script
