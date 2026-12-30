#include <echo/scripting/toolchain_install.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <shellapi.h>
#include <softpub.h>
#include <wininet.h>
#include <wintrust.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace echo::script {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kBuildToolsProduct = "Microsoft.VisualStudio.Product.BuildTools";
constexpr unsigned long long kMaxBootstrapperBytes = 64ull << 20;   // the real one is a few MB

Diagnostic block(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = "script compiler";
    d.message = std::move(message);
    return d;
}

Status refusal(std::string code, std::string message) {
    Status s;
    s.add(block(std::move(code), std::move(message)));
    return s;
}

std::string utf8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::wstring widen(std::string_view ascii) { return std::wstring(ascii.begin(), ascii.end()); }

std::string hex(unsigned long code) {
    char text[16];
    std::snprintf(text, sizeof text, "0x%08lX", code);
    return text;
}

// "17.7.34031.279" -> (17, 7)
std::pair<int, int> major_minor(std::string_view version) {
    int major = 0, minor = 0;
    const char* end = version.data() + version.size();
    auto [p, ec] = std::from_chars(version.data(), end, major);
    if (ec == std::errc() && p < end && *p == '.') std::from_chars(p + 1, end, minor);
    return {major, minor};
}

struct InternetHandle {
    HINTERNET h{};
    ~InternetHandle() {
        if (h) InternetCloseHandle(h);
    }
};

struct DownloadOf {
    std::string        thing;    // "Microsoft's Build Tools installer"
    std::string        server;   // "Microsoft's server"
    unsigned long long most{};   // bytes; more than this is stopped
    std::string        too_much;
    bool               https_only{};
};

Status download_with_wininet(std::string_view url, const fs::path& to, InstallProgress& progress, const DownloadOf& what) {
    const std::string failed = "Could not download " + what.thing + ": ";
    if (what.https_only && !url.starts_with("https://")) {
        return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "its address is not a secure (https) one, so it was not fetched.");
    }
    InternetHandle net{InternetOpenW(L"EchoConstruct", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0)};
    if (!net.h) return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "Windows' internet functions did not start (error " +
                                                                     std::to_string(GetLastError()) + ").");
    // A stalled read would otherwise block the cancel check below forever.
    DWORD timeout_ms = 30'000;
    InternetSetOptionW(net.h, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout_ms, sizeof(timeout_ms));
    InternetSetOptionW(net.h, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout_ms, sizeof(timeout_ms));
    InternetHandle request{InternetOpenUrlW(net.h, widen(url).c_str(), nullptr, 0,
                                            INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_UI |
                                                INTERNET_FLAG_NO_COOKIES | (what.https_only ? INTERNET_FLAG_SECURE : 0u),
                                            0)};
    if (!request.h) {
        return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED",
                       failed + "the server could not be reached (error " + std::to_string(GetLastError()) +
                           "). Check the internet connection, and any proxy or firewall, then try again.");
    }
    DWORD status = 0, size = sizeof(status);
    HttpQueryInfoW(request.h, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status, &size, nullptr);
    if (status != 200) {
        return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED",
                       failed + what.server + " answered with status " + std::to_string(status) + ". Try again later.");
    }
    unsigned long long length = 0;
    size = sizeof(length);
    if (HttpQueryInfoW(request.h, HTTP_QUERY_CONTENT_LENGTH | HTTP_QUERY_FLAG_NUMBER64, &length, &size, nullptr)) {
        progress.download_size = length;
    }

    std::ofstream out(to, std::ios::binary | std::ios::trunc);
    if (!out) return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "could not write " + utf8(to) + ".");
    char buf[64 * 1024];
    unsigned long long total = 0;
    for (;;) {
        if (progress.cancel) return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "it was cancelled.");
        DWORD got = 0;
        if (!InternetReadFile(request.h, buf, sizeof buf, &got)) {
            return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "the connection broke off (error " +
                                                                 std::to_string(GetLastError()) + "). Try again.");
        }
        if (got == 0) break;
        total += got;
        if (total > what.most) return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + what.too_much);
        out.write(buf, got);
        progress.downloaded = total;
    }
    out.close();
    if (!out) return refusal("SCR.TOOLCHAIN.DOWNLOAD_FAILED", failed + "could not write " + utf8(to) + ".");
    return {};
}

bool name_only_mutant() {
    static const bool planted = [] {
        char*       value = nullptr;
        std::size_t length = 0;
        if (_dupenv_s(&value, &length, "ECHO_TOOLCHAIN_MUTANT") != 0 || !value) return false;
        const bool on = std::string_view(value) == "name-only";
        std::free(value);
        return on;
    }();
    return planted;
}

// The signer's certificate must name Microsoft Corporation, and its chain must end in one of Microsoft's own roots
// (including the 2011 application root its code-signing PCAs hang from), not merely in some trusted root.
Status microsoft_signer(const CERT_CHAIN_CONTEXT* chain, const CERT_CONTEXT* leaf) {
    const std::string untrusted = "The downloaded installer was NOT run: ";
    std::wstring signer;
    if (leaf) {
        wchar_t name[256] = {};
        CertGetNameStringW(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name, 256);
        signer = name;
    }
    if (signer != L"Microsoft Corporation") {
        std::string who(static_cast<std::size_t>(signer.size()) * 3, '\0');
        who.resize(static_cast<std::size_t>(WideCharToMultiByte(CP_UTF8, 0, signer.data(), static_cast<int>(signer.size()),
                                                                who.data(), static_cast<int>(who.size()), nullptr, nullptr)));
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED",
                       untrusted + "it is signed by \"" + who + "\", not by Microsoft Corporation. Nothing was installed.");
    }
    if (!name_only_mutant()) {
        CERT_CHAIN_POLICY_PARA para{};
        para.cbSize = sizeof(para);
        para.dwFlags = MICROSOFT_ROOT_CERT_CHAIN_POLICY_CHECK_APPLICATION_ROOT_FLAG;
        CERT_CHAIN_POLICY_STATUS status{};
        status.cbSize = sizeof(status);
        if (!chain || !CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_MICROSOFT_ROOT, chain, &para, &status) || status.dwError != 0) {
            return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED",
                           untrusted + "its signing certificate does not lead back to a Microsoft root certificate (" +
                               hex(chain ? status.dwError : static_cast<unsigned long>(CERT_E_CHAINING)) +
                               "), so it is not Microsoft's, whatever name it carries. Nothing was installed.");
        }
    }
    return {};
}

// `file` is open with writes denied, so what is checked here is what runs afterwards.
Status verify_open_file(const fs::path& path, HANDLE file) {
    const std::string untrusted = "The downloaded installer was NOT run: ";
    WINTRUST_FILE_INFO info{};
    info.cbStruct = sizeof(info);
    info.pcwszFilePath = path.c_str();
    info.hFile = file;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &info;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const LONG trust = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

    Status signer;
    if (trust == ERROR_SUCCESS) {
        CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
        CRYPT_PROVIDER_SGNR* sgnr = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        CRYPT_PROVIDER_CERT* cert = sgnr ? WTHelperGetProvCertFromChain(sgnr, 0) : nullptr;
        signer = microsoft_signer(sgnr ? sgnr->pChainContext : nullptr, cert ? cert->pCert : nullptr);
    }
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);

    switch (static_cast<unsigned long>(trust)) {
    case ERROR_SUCCESS: break;
    case static_cast<unsigned long>(TRUST_E_NOSIGNATURE):
    case static_cast<unsigned long>(TRUST_E_SUBJECT_FORM_UNKNOWN):
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED", untrusted + "it carries no digital signature, so it cannot be "
                                                                      "Microsoft's. Nothing was installed.");
    case static_cast<unsigned long>(TRUST_E_BAD_DIGEST):
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED", untrusted + "its contents do not match its signature, so it was "
                                                                      "changed after it was signed. Nothing was installed.");
    case static_cast<unsigned long>(CERT_E_REVOCATION_FAILURE):
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED",
                       untrusted + "Windows could not check whether its signing certificate was revoked. Check the "
                                   "internet connection and try again. Nothing was installed.");
    default:
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED", untrusted + "Windows rejected its signature (" +
                                                                      hex(static_cast<unsigned long>(trust)) +
                                                                      "). Nothing was installed.");
    }
    return signer;
}

std::wstring join_arguments(const std::vector<std::wstring>& arguments) {
    std::wstring line;
    for (const std::wstring& a : arguments) {
        if (!line.empty()) line += L' ';
        if (a.find(L' ') == std::wstring::npos) {
            line += a;
        } else {
            line += L'"' + a + L'"';
        }
    }
    return line;
}

// ShellExecuteEx rather than CreateProcess: the bootstrapper needs administrator rights, and only
// the shell shows the user Windows' own prompt for them.
Result<unsigned long> run_with_shell(const fs::path& exe, const std::vector<std::wstring>& arguments, InstallProgress& progress) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const std::wstring parameters = join_arguments(arguments);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    info.lpFile = exe.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_SHOWNORMAL;
    const BOOL started = ShellExecuteExW(&info);
    const DWORD error = GetLastError();
    if (SUCCEEDED(com)) CoUninitialize();

    Result<unsigned long> out;
    if (!started || !info.hProcess) {
        out.add(block("SCR.TOOLCHAIN.INSTALL_FAILED",
                      error == ERROR_CANCELLED
                          ? "Windows asked for administrator permission and it was declined, so nothing was installed."
                          : "Microsoft's installer could not be started (Windows error " + std::to_string(error) +
                                "). Nothing was installed."));
        return out;
    }
    while (WaitForSingleObject(info.hProcess, 250) == WAIT_TIMEOUT) {
        if (progress.cancel) {
            CloseHandle(info.hProcess);
            out.add(block("SCR.TOOLCHAIN.INSTALL_FAILED",
                          "The editor stopped waiting for Microsoft's installer, which keeps running in its own window."));
            return out;
        }
    }
    DWORD code = 0;
    GetExitCodeProcess(info.hProcess, &code);
    CloseHandle(info.hProcess);
    return static_cast<unsigned long>(code);
}

std::string installer_exit_text(unsigned long code) {
    switch (code) {
    case 1602:
    case 5004: return "The install was cancelled in Microsoft's installer. Nothing more was changed.";
    case 1618: return "Another installation is running. Wait for it to finish, then click Install again.";
    case 8006: return "Visual Studio or one of its tools is open. Close it, then click Install again.";
    case 5007: return "This computer's policy blocks the Visual Studio installer. Ask whoever manages the computer.";
    case 740:
    case ERROR_CANCELLED: return "The installer needs administrator permission and did not get it. Nothing was installed.";
    default:
        return "Microsoft's installer stopped with code " + std::to_string(code) +
               ". Its logs are the dd_*.log files in your temporary folder (type %TEMP% in Explorer's address bar).";
    }
}

}  // namespace

std::vector<InstallStep> plan_toolchain_install(const ToolchainReport& report) {
    const std::vector<std::wstring> common{L"--passive", L"--wait", L"--norestart", L"--nocache"};
    const std::wstring component = widen(kScriptToolsetComponent);
    const std::wstring sdk = widen(kWindowsSdkComponent);
    const auto with_common = [&](std::vector<std::wstring> args) {
        args.insert(args.end(), common.begin(), common.end());
        return args;
    };

    if (report.state == ToolchainState::NoWindowsSdk && !report.pinned_without_sdk.empty()) {
        return {{"Add the Windows SDK to the Visual Studio at " + utf8(report.pinned_without_sdk) + ", which already has MSVC " +
                     std::string(kScriptToolsetVersion),
                 with_common({L"modify", L"--installPath", report.pinned_without_sdk.wstring(), L"--add", sdk})}};
    }
    const VsInstance* tools = nullptr;
    for (const VsInstance& vs : report.instances) {
        if (vs.product == kBuildToolsProduct && major_minor(vs.version).first == 17) {
            tools = &vs;
            break;
        }
    }
    if (!tools) {
        return {{"Install Visual Studio 2022 Build Tools with " + std::string(kBuildToolsComponentName) + " and the Windows SDK",
                 with_common({L"--add", component, L"--add", sdk})}};
    }
    std::vector<InstallStep> steps;
    const std::string where = utf8(tools->path);
    if (major_minor(tools->version) < std::pair{17, 8}) {
        steps.push_back({"Update Build Tools " + tools->version + " at " + where + " (versions before 17.8 cannot add MSVC 14.38)",
                         with_common({L"update", L"--installPath", tools->path.wstring()})});
    }
    steps.push_back({"Add " + std::string(kBuildToolsComponentName) + " and the Windows SDK to Build Tools at " + where,
                     with_common({L"modify", L"--installPath", tools->path.wstring(), L"--add", component, L"--add", sdk})});
    return steps;
}

Status verify_microsoft_signer_certificate(std::span<const unsigned char> der) {
    const CERT_CONTEXT* leaf = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size()));
    if (!leaf) {
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED", "The signing certificate could not be read (error " + std::to_string(GetLastError()) + ").");
    }
    CERT_CHAIN_PARA para{};
    para.cbSize = sizeof(para);
    const CERT_CHAIN_CONTEXT* chain = nullptr;
    // Local stores only: an unknown root would otherwise send Windows to fetch root updates over the network.
    CertGetCertificateChain(nullptr, leaf, nullptr, nullptr, &para, CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL | CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE,
                            nullptr, &chain);
    Status s = microsoft_signer(chain, leaf);
    if (chain) CertFreeCertificateChain(chain);
    CertFreeCertificateContext(leaf);
    return s;
}

Status verify_microsoft_signature(const fs::path& file) {
    const HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED", "Could not open " + utf8(file) + " to check its signature (error " +
                                                                std::to_string(GetLastError()) + ").");
    }
    Status s = verify_open_file(file, h);
    CloseHandle(h);
    return s;
}

InstallOutcome install_script_toolchain(InstallProgress& progress, const InstallSeams& seams) {
    const auto set_phase = [&](InstallPhase p) { progress.phase = static_cast<int>(p); };
    const std::function<ToolchainReport()> detect = seams.detect ? seams.detect : [] { return detect_script_toolchain(); };
    const auto download = seams.download ? seams.download : [](std::string_view url, const fs::path& to, InstallProgress& p) {
        return download_with_wininet(url, to, p,
                                     {"Microsoft's Build Tools installer", "Microsoft's server", kMaxBootstrapperBytes,
                                      "the server sent far more than the installer's few megabytes, so it was stopped.", false});
    };
    const auto run = seams.run ? seams.run : run_with_shell;
    InstallOutcome out;

    set_phase(InstallPhase::Detecting);
    ToolchainReport before = detect();
    if (before.state == ToolchainState::Ready || before.state == ToolchainState::CheckFailed) {
        if (before.state == ToolchainState::CheckFailed) {
            out.status = refusal("SCR.TOOLCHAIN.CHECK_FAILED",
                                 toolchain_headline(before) + " Without knowing what is installed the editor will not run "
                                                              "the installer. Use the manual steps instead.");
        }
        out.after = std::move(before);
        set_phase(InstallPhase::Finished);
        return out;
    }
    const std::vector<InstallStep> plan = plan_toolchain_install(before);

    std::error_code ec;
    const fs::path folder = fs::temp_directory_path(ec) / ("EchoConstruct-BuildTools-" + std::to_string(GetCurrentProcessId()) +
                                                           "-" + std::to_string(GetTickCount64()));
    fs::create_directories(folder, ec);
    const fs::path exe = folder / "vs_BuildTools.exe";

    set_phase(InstallPhase::Downloading);
    out.status = download(kBuildToolsBootstrapperUrl, exe, progress);
    HANDLE pinned = INVALID_HANDLE_VALUE;
    if (out.status.ok()) {
        set_phase(InstallPhase::Verifying);
        pinned = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        out.status = pinned == INVALID_HANDLE_VALUE
                         ? refusal("SCR.TOOLCHAIN.INSTALLER_UNTRUSTED",
                                   "The downloaded installer could not be opened to check it (error " +
                                       std::to_string(GetLastError()) + "). Nothing was installed.")
                         : verify_open_file(exe, pinned);
    }
    if (out.status.ok()) {
        set_phase(InstallPhase::Installing);
        progress.steps = static_cast<int>(plan.size());
        for (std::size_t i = 0; i < plan.size(); ++i) {
            progress.step = static_cast<int>(i + 1);
            const Result<unsigned long> code = run(exe, plan[i].arguments, progress);
            if (!code.has_value()) {
                out.status = Status(std::vector<Diagnostic>(code.diagnostics().begin(), code.diagnostics().end()));
                break;
            }
            if (code.value() == ERROR_SUCCESS_REBOOT_REQUIRED) {
                out.restart_suggested = true;
            } else if (code.value() != 0) {
                out.status = refusal("SCR.TOOLCHAIN.INSTALL_FAILED", plan[i].what + ": " + installer_exit_text(code.value()));
                break;
            }
        }
    }
    if (pinned != INVALID_HANDLE_VALUE) CloseHandle(pinned);
    fs::remove_all(folder, ec);

    set_phase(InstallPhase::Checking);
    out.after = detect();
    if (out.status.ok() && out.after.state != ToolchainState::Ready) {
        out.status = refusal("SCR.TOOLCHAIN.INSTALL_FAILED",
                             "Microsoft's installer finished, but the compiler is still not found. " + toolchain_headline(out.after));
    }
    set_phase(InstallPhase::Finished);
    return out;
}

// ── Android build tools ─────────────────────────────────────────────────────────────────────────────

namespace {

const std::string kByHand = " You can still install the Android NDK yourself and choose its folder.";

bool android_mutant(const wchar_t* name) {
    wchar_t     value[64];
    const DWORD n = GetEnvironmentVariableW(L"ECHO_TOOLCHAIN_MUTANT", value, 64);
    return n > 0 && n < 64 && std::wstring_view(value, n) == name;
}

std::wstring folded(const fs::path& p) {
    std::wstring s = p.lexically_normal().make_preferred().wstring();
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();
    if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

// The NDK's deepest files pass MAX_PATH under a long user name.
std::wstring long_path(const fs::path& p) {
    std::wstring s = p.lexically_normal().make_preferred().wstring();
    return s.rfind(L"\\\\", 0) == 0 || !p.is_absolute() ? s : L"\\\\?\\" + s;
}

struct TreeFault {
    std::wstring path;
    bool         link{};
};

// Depth first, never through a link or junction; with `erase`, deletes everything but `keep` on the way.
bool walk_tree(const std::wstring& folder, bool erase, const std::wstring& keep, TreeFault& fault) {
    WIN32_FIND_DATAW item;
    const HANDLE     find = FindFirstFileW((folder + L"\\*").c_str(), &item);
    if (find == INVALID_HANDLE_VALUE) {
        fault = {folder, false};
        return false;
    }
    bool ok = true;
    do {
        const std::wstring_view name = item.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring path = folder + L'\\' + item.cFileName;
        if (item.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            fault = {path, true};
            ok = false;
        } else if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ok = walk_tree(path, erase, keep, fault);
            if (ok && erase && !RemoveDirectoryW(path.c_str())) {
                fault = {path, false};
                ok = false;
            }
        } else if (erase && path != keep) {
            if (item.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!DeleteFileW(path.c_str())) {
                fault = {path, false};
                ok = false;
            }
        }
    } while (ok && FindNextFileW(find, &item));
    FindClose(find);
    return ok;
}

std::string narrow(const std::wstring& w) { return utf8(fs::path(w.rfind(L"\\\\?\\", 0) == 0 ? w.substr(4) : w)); }

bool write_marker(const fs::path& folder, const AndroidToolsPackage& package) {
    std::ofstream out(folder / kAndroidToolsMarker, std::ios::trunc);
    out << kAndroidToolsMarkerText << ": " << package.name << "\n"
        << "EchoConstruct put this folder here and removes it only while this file is in it.\n";
    return static_cast<bool>(out);
}

bool make_folders(const fs::path& base, const fs::path& relative) {
    fs::path at = base;
    for (const fs::path& part : relative) {
        at /= part;
        if (!CreateDirectoryW(long_path(at).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    return true;
}

std::atomic<bool> g_offer_requested{false};
std::atomic<bool> g_removal_requested{false};

}  // namespace

Status download_android_tools(const AndroidToolsPackage& package, const fs::path& to, InstallProgress& progress) {
    return download_with_wininet(package.url, to, progress,
                                 {std::string(package.name), "Google's server", package.download_bytes,
                                  "the server sent more than the archive's known size, so it was stopped.", true});
}

bool android_tools_pinned(const AndroidToolsPackage& package) {
    const auto hex_digits = [](std::string_view s, std::size_t count) {
        return s.size() == count && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
    };
    const bool checksum = package.sha256.empty() ? hex_digits(package.sha1, 40) : hex_digits(package.sha256, 64);
    return checksum && package.download_bytes > 0 && package.unpacked_bytes > 0 && package.url.starts_with("https://");
}

std::string megabytes(unsigned long long bytes) {
    char text[32];
    if (bytes >= 1'000'000'000ull) {
        std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(bytes) / 1e9);
    } else {
        std::snprintf(text, sizeof text, "%llu MB", (bytes + 500'000ull) / 1'000'000ull);
    }
    return text;
}

std::string android_tools_offer(const AndroidToolsPackage& package) {
    if (android_tools_pinned(package)) {
        return "Custom scripts on Quest need the Android build tools (" + megabytes(package.download_bytes) +
               " to download). Get them now in Settings > Game, Script tools, or choose the folder of an "
               "Android NDK you already have there.";
    }
    return "Custom scripts on Quest need the Android build tools. This version of EchoConstruct cannot download them "
           "for you yet: get the Android NDK from " + std::string(package.licence_url) +
           ", unpack it, and choose its folder in Settings > Game, Script tools.";
}

std::string_view ndk_source_name(NdkSource source) {
    switch (source) {
    case NdkSource::EditorOwned: return "EchoConstruct's own copy";
    case NdkSource::Chosen: return "the folder you chose";
    case NdkSource::Computer: break;
    }
    return "found on this computer";
}

AndroidToolsState android_tools_state(const AndroidToolsPackage& package) {
    const fs::path    home = android_tools_home();
    AndroidToolsState state;
    if (const std::vector<fs::path> owned = editor_owned_ndks(home); !owned.empty()) state.editor_copy = owned.front();
    state.chosen_folder = chosen_ndk_folder(home);
    const Result<NdkToolset> ndk = find_ndk_toolset();
    if (!ndk.has_value()) {
        state.headline = android_tools_offer(package);
        return state;
    }
    state.found = true;
    state.folder = ndk.value().root;
    state.version = ndk.value().version;
    state.source = ndk_source(state.folder, home);
    const std::string where = state.source == NdkSource::Computer && !ndk.value().found_by.empty()
                                  ? "found with " + ndk.value().found_by
                                  : std::string(ndk_source_name(state.source));
    state.headline = "Ready: Android NDK " + state.version + " (" + where + ") at " + utf8(state.folder) + ".";
    return state;
}

namespace {
struct KeptToolsState {
    std::mutex                            mutex;
    std::optional<AndroidToolsState>      kept;
    std::chrono::steady_clock::time_point searched_at{};
    bool                                  forgotten{};
    bool                                  closed{};
    std::future<AndroidToolsState>        search;
};

KeptToolsState& kept_tools_state() {
    static KeptToolsState kept;
    return kept;
}
}  // namespace

std::optional<AndroidToolsState> latest_android_tools_state() {
    KeptToolsState& k = kept_tools_state();
    const std::lock_guard lock(k.mutex);
    if (k.search.valid() && k.search.wait_for(std::chrono::seconds(0)) == std::future_status::ready) k.kept = k.search.get();
    const auto now = std::chrono::steady_clock::now();
    if (!k.closed && !k.search.valid() && (!k.kept || k.forgotten || now - k.searched_at >= std::chrono::seconds(30))) {
        k.forgotten = false;
        k.searched_at = now;
        k.search = std::async(std::launch::async, [] { return android_tools_state(); });
    }
    return k.kept;
}

void forget_android_tools_state() {
    KeptToolsState& k = kept_tools_state();
    const std::lock_guard lock(k.mutex);
    k.forgotten = true;
}

void stop_android_tools_search() {
    KeptToolsState& k = kept_tools_state();
    const std::lock_guard lock(k.mutex);
    k.closed = true;
    if (k.search.valid()) k.search.wait();
}

void request_android_tools_offer() { g_offer_requested = true; }
bool take_android_tools_offer() { return g_offer_requested.exchange(false); }
void request_android_tools_removal() { g_removal_requested = true; }
bool take_android_tools_removal() { return g_removal_requested.exchange(false); }

namespace {
Result<std::string> digest_of_file(const fs::path& file, const wchar_t* kind, const std::atomic<bool>* cancel) {
    const auto failed = [&](std::string why) {
        Result<std::string> out;
        out.add(block("SCR.TOOLCHAIN.ANDROID_CHECKSUM", "Could not check " + utf8(file) + ": " + std::move(why)));
        return out;
    };
    std::ifstream in(file, std::ios::binary);
    if (!in) return failed("it could not be opened.");
    BCRYPT_ALG_HANDLE  algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool               ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, kind, nullptr, 0)) &&
                            BCRYPT_SUCCESS(BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0));
    std::vector<char> buffer(1 << 20);
    bool              stopped = false;
    while (ok && in) {
        if (cancel && *cancel) {
            stopped = true;
            break;
        }
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) ok = BCRYPT_SUCCESS(BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(got), 0));
    }
    DWORD length = 0, written = 0;
    ok = ok && BCRYPT_SUCCESS(BCryptGetProperty(hash, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&length), sizeof length, &written, 0));
    std::vector<unsigned char> digest(length);
    ok = ok && !stopped && in.eof() && BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), length, 0));
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    if (stopped) return failed("it was cancelled.");
    if (!ok) return failed("Windows could not compute its checksum.");
    std::string text;
    for (const unsigned char byte : digest) {
        char pair[3];
        std::snprintf(pair, sizeof pair, "%02x", byte);
        text += pair;
    }
    return text;
}
}  // namespace

Result<std::string> sha256_of_file(const fs::path& file, const std::atomic<bool>* cancel) { return digest_of_file(file, BCRYPT_SHA256_ALGORITHM, cancel); }

Result<ArchiveChecksum> archive_checksum(const AndroidToolsPackage& package, const fs::path& zip, const std::atomic<bool>* cancel) {
    const bool          sha1 = package.sha256.empty();
    Result<std::string> found = digest_of_file(zip, sha1 ? BCRYPT_SHA1_ALGORITHM : BCRYPT_SHA256_ALGORITHM, cancel);
    if (!found.has_value()) return std::vector<Diagnostic>(found.diagnostics().begin(), found.diagnostics().end());
    return ArchiveChecksum{sha1 ? "SHA-1" : "SHA-256", std::move(found.value()), std::string(sha1 ? package.sha1 : package.sha256)};
}

Result<fs::path> archive_entry_path(std::string_view name, std::string_view top_folder) {
    const auto refuse = [&](const char* why) {
        Result<fs::path> out;
        out.add(block("SCR.TOOLCHAIN.ANDROID_ARCHIVE",
                      "The downloaded archive was NOT unpacked: its entry \"" + std::string(name) + "\" " + why +
                          ". Nothing was installed."));
        return out;
    };
    if (name.empty()) return refuse("has no name");
    for (const char c : name) {
        if (c == '\\' || c == ':' || static_cast<unsigned char>(c) < 0x20) return refuse("names a place outside the install folder");
    }
    if (name.front() == '/') return refuse("names a place outside the install folder");
    const bool climbs_allowed = android_mutant(L"ndk-zip-slip");
    fs::path   relative;
    bool       first = true;
    for (std::size_t at = 0; at < name.size();) {
        const std::size_t slash = std::min(name.find('/', at), name.size());
        const std::string_view part = name.substr(at, slash - at);
        at = slash + 1;
        if (part.empty()) {
            if (slash != name.size()) return refuse("has an empty folder name");
            break;
        }
        // Windows drops trailing dots and spaces, so ".. " would open "..".
        if (!climbs_allowed && (part == "." || part == ".." || part.back() == '.' || part.back() == ' ')) {
            return refuse("names a place outside the install folder");
        }
        if (first) {
            if (part != top_folder) return refuse("is not inside the archive's expected top folder");
            first = false;
            continue;
        }
        relative /= fs::path(std::u8string(part.begin(), part.end()));
    }
    return relative;
}

Status remove_android_tools(const fs::path& home, const fs::path& folder) {
    const auto refuse = [&](const std::string& why) {
        return refusal("SCR.TOOLCHAIN.ANDROID_REMOVE", utf8(folder) + " was not removed: " + why + " Nothing was deleted.");
    };
    if (home.empty() || !home.is_absolute() || folder.empty()) return refuse("it is not one of EchoConstruct's own folders.");
    const fs::path target = folder.lexically_normal();
    if (!target.has_filename() || folded(target.parent_path()) != folded(home) || folded(target) == folded(home)) {
        return refuse("it is not directly inside " + utf8(home) + ", the only place EchoConstruct removes tools from.");
    }
    const std::wstring root = long_path(target);
    const DWORD        attributes = GetFileAttributesW(root.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return refuse("there is no such folder.");
    if (!(attributes & FILE_ATTRIBUTE_DIRECTORY) || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return refuse("it is a link or a file, not a folder EchoConstruct made.");
    }
    if (!android_tools_marked(target) && !android_mutant(L"ndk-remove-unmarked")) {
        return refuse("it does not hold EchoConstruct's marker file (" + std::string(kAndroidToolsMarker) +
                      "), so EchoConstruct did not put it there.");
    }
    TreeFault fault;
    if (!walk_tree(root, false, {}, fault)) {
        return refuse(fault.link ? "it holds a link to somewhere else (" + narrow(fault.path) +
                                       "), and EchoConstruct does not delete through links."
                                 : narrow(fault.path) + " could not be read.");
    }
    // The marker goes last, so a removal that stops half way can be finished by clicking Remove again.
    const std::wstring marker = root + L'\\' + widen(kAndroidToolsMarker);
    if (!walk_tree(root, true, marker, fault)) {
        return refusal("SCR.TOOLCHAIN.ANDROID_REMOVE",
                       utf8(folder) + " was only partly removed: " + narrow(fault.path) +
                           (fault.link ? " is a link, which EchoConstruct does not delete through."
                                       : " could not be deleted (a program may be using it). Close it and click Remove again."));
    }
    DeleteFileW(marker.c_str());
    if (!RemoveDirectoryW(root.c_str())) {
        return refusal("SCR.TOOLCHAIN.ANDROID_REMOVE", "The tools were deleted, but the empty folder " + utf8(folder) +
                                                           " could not be (a window may have it open).");
    }
    return {};
}

AndroidToolsOutcome install_android_tools(const AndroidToolsPackage& package, const fs::path& home, InstallProgress& progress,
                                          const AndroidToolsSeams& seams) {
    const auto set_phase = [&](InstallPhase p) { progress.phase = static_cast<int>(p); };
    const auto download = seams.download ? seams.download : download_android_tools;
    AndroidToolsOutcome out;
    const auto          finish = [&](Status status) {
        out.status = std::move(status);
        set_phase(InstallPhase::Finished);
        return out;
    };

    set_phase(InstallPhase::Detecting);
    if (!android_tools_pinned(package)) {
        return finish(refusal("SCR.TOOLCHAIN.ANDROID_NOT_PINNED",
                              "This version of EchoConstruct does not know the size and checksum of " + std::string(package.name) +
                                  " yet, so it will not download it." + kByHand));
    }
    if (home.empty() || !home.is_absolute() || !seams.open_archive) {
        return finish(refusal("SCR.TOOLCHAIN.ANDROID_INSTALL",
                              "Windows did not name this account's local app data folder, so there is nowhere to put the tools." + kByHand));
    }
    const fs::path final_folder = home / package.folder;
    const fs::path work = home / ("installing-" + std::string(package.folder));
    const fs::path unpacked = work / "tools";
    const fs::path zip = work / "download.zip";
    out.folder = final_folder;

    std::error_code ec;
    if (fs::exists(final_folder, ec)) {
        if (android_tools_marked(final_folder) && find_ndk_toolset(final_folder).has_value()) return finish({});
        return finish(refusal("SCR.TOOLCHAIN.ANDROID_INSTALL",
                              utf8(final_folder) + " is in the way and is not a finished copy of the tools. EchoConstruct replaces "
                                                   "nothing: remove it with the Remove button, or by hand, then try again."));
    }
    fs::create_directories(home, ec);
    if (fs::exists(work, ec)) {
        // What an install that was killed left behind; ours only if it carries the marker.
        if (Status stale = remove_android_tools(home, work); !stale.ok()) return finish(std::move(stale));
    }
    if (!CreateDirectoryW(work.c_str(), nullptr) || !write_marker(work, package)) {
        const Status failed = refusal("SCR.TOOLCHAIN.ANDROID_INSTALL", "Could not create " + utf8(work) + "." + kByHand);
        remove_android_tools(home, work);
        return finish(failed);
    }

    const auto cancelled = [&] {
        return refusal("SCR.TOOLCHAIN.ANDROID_CANCELLED", "The download was cancelled. Nothing was installed and nothing is left behind.");
    };
    const auto run = [&]() -> Status {
        const unsigned long long needed = package.download_bytes + package.unpacked_bytes;
        const unsigned long long free_bytes = seams.free_bytes ? seams.free_bytes(home) : fs::space(home, ec).available;
        if (free_bytes < needed) {
            return refusal("SCR.TOOLCHAIN.ANDROID_DISK",
                           "The Android build tools need " + megabytes(needed) + " of free space on the drive of " + utf8(home) +
                               " while they install, and it has " + megabytes(free_bytes) + ". Free some space and try again." + kByHand);
        }

        set_phase(InstallPhase::Downloading);
        progress.download_size = package.download_bytes;
        if (Status got = download(package, zip, progress); !got.ok()) return progress.cancel ? cancelled() : got;
        if (progress.cancel) return cancelled();

        set_phase(InstallPhase::Verifying);
        // Held with writes denied until the unpack is done, so what was checked is what is unpacked.
        struct Pinned {
            HANDLE h;
            ~Pinned() {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            }
        } pinned{CreateFileW(zip.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        const std::string not_unpacked = "The download was NOT unpacked: ";
        LARGE_INTEGER     size{};
        if (pinned.h == INVALID_HANDLE_VALUE || !GetFileSizeEx(pinned.h, &size)) {
            return refusal("SCR.TOOLCHAIN.ANDROID_CHECKSUM", not_unpacked + "it could not be opened to check it. Nothing was installed." + kByHand);
        }
        if (static_cast<unsigned long long>(size.QuadPart) != package.download_bytes) {
            return refusal("SCR.TOOLCHAIN.ANDROID_CHECKSUM",
                           not_unpacked + "it is " + std::to_string(size.QuadPart) + " bytes and " + std::string(package.name) + " is " +
                               std::to_string(package.download_bytes) + ", so it is incomplete or not the right file. Nothing was installed. Try again." + kByHand);
        }
        const Result<ArchiveChecksum> digest = archive_checksum(package, zip, &progress.cancel);
        if (progress.cancel) return cancelled();
        if (!digest.has_value()) return Status(std::vector<Diagnostic>(digest.diagnostics().begin(), digest.diagnostics().end()));
        if (!digest.value().matches() && !android_mutant(L"ndk-checksum-skipped")) {
            return refusal("SCR.TOOLCHAIN.ANDROID_CHECKSUM",
                           not_unpacked + "its " + std::string(digest.value().kind) + " checksum is " + digest.value().found + ", and " +
                               std::string(package.name) + " has " + digest.value().expected + ", so it is not the file Google published. Nothing was installed." + kByHand);
        }

        set_phase(InstallPhase::Installing);
        Result<std::unique_ptr<Archive>> archive = seams.open_archive(zip);
        if (!archive.has_value()) return Status(std::vector<Diagnostic>(archive.diagnostics().begin(), archive.diagnostics().end()));
        const std::vector<ArchiveEntry>& entries = archive.value()->entries();
        std::vector<fs::path>            places;
        places.reserve(entries.size());
        // Every name is checked before the first file is written.
        for (const ArchiveEntry& entry : entries) {
            Result<fs::path> place = archive_entry_path(entry.name, package.top_folder);
            if (!place.has_value()) return Status(std::vector<Diagnostic>(place.diagnostics().begin(), place.diagnostics().end()));
            places.push_back(std::move(place.value()));
        }
        if (!CreateDirectoryW(unpacked.c_str(), nullptr)) {
            return refusal("SCR.TOOLCHAIN.ANDROID_INSTALL", "Could not create " + utf8(unpacked) + "." + kByHand);
        }
        progress.steps = static_cast<int>(entries.size());
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (progress.cancel) return cancelled();
            progress.step = static_cast<int>(i + 1);
            const fs::path& place = places[i];
            if (!make_folders(unpacked, entries[i].folder ? place : place.parent_path())) {
                return refusal("SCR.TOOLCHAIN.ANDROID_INSTALL", "Could not create a folder for " + utf8(unpacked / place) +
                                                                    " (is the drive full?). Nothing was installed." + kByHand);
            }
            if (entries[i].folder || place.empty()) continue;
            if (Status wrote = archive.value()->extract(i, fs::path(long_path(unpacked / place))); !wrote.ok()) return wrote;
        }
        archive.value().reset();

        set_phase(InstallPhase::Checking);
        if (!find_ndk_toolset(unpacked).has_value()) {
            return refusal("SCR.TOOLCHAIN.ANDROID_INSTALL",
                           "The archive unpacked, but it holds no compiler for Windows, so it was removed again. Nothing was installed." + kByHand);
        }
        if (!write_marker(unpacked, package) || !MoveFileExW(unpacked.c_str(), final_folder.c_str(), 0)) {
            return refusal("SCR.TOOLCHAIN.ANDROID_INSTALL",
                           "The tools unpacked, but could not be moved to " + utf8(final_folder) + " (Windows error " +
                               std::to_string(GetLastError()) + "). Nothing was installed." + kByHand);
        }
        return {};
    };

    Status status = run();
    if (status.ok() || !android_mutant(L"ndk-cancel-leaves-temp")) {
        const Status cleared = remove_android_tools(home, work);
        if (!status.ok()) {
            for (const Diagnostic& d : cleared.diagnostics()) status.add(d);
        }
    }
    return finish(std::move(status));
}

}  // namespace echo::script
