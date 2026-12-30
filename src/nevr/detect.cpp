#include "local_internal.hpp"

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>

#include <windows.h>

#include <algorithm>
#include <cwctype>

namespace echo::nevr {

namespace fs = std::filesystem;
using namespace detail;

fs::path default_nevr_root() {
    if (dist::test_copy()) return {};
    const DWORD chars = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (chars == 0) return {};
    std::wstring value(chars, L'\0');
    const DWORD got = GetEnvironmentVariableW(L"LOCALAPPDATA", value.data(), chars);
    if (got == 0 || got >= chars) return {};
    value.resize(got);
    return fs::path(value) / std::wstring(nevr_layout::kRootUnderLocalAppData);
}

fs::path game_bin_dir(const fs::path& game) {
    if (game.empty()) return {};
    if (const fs::path root = dist::game_root(game); !root.empty()) return dist::game_exe(root).parent_path();
    std::error_code ec;
    if (fs::is_regular_file(game / std::wstring(kGameExe), ec)) return game;
    return game / L"bin" / L"win10";
}

fs::path loader_root(const fs::path& nevr_root) {
    if (nevr_root.empty()) return {};
    return nevr_root / std::wstring(nevr_layout::kLoaderRootUnderNevrRoot);
}

namespace {

bool starts_with_ci(std::wstring_view text, std::wstring_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(text[i]) != std::towlower(prefix[i])) return false;
    }
    return true;
}

std::vector<fs::path> files_starting_with(const fs::path& dir, std::wstring_view prefix) {
    std::vector<fs::path> found;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec) && starts_with_ci(it->path().filename().native(), prefix)) found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    return found;
}

bool is_kfclvl(const fs::path& p) {
    std::wstring ext = p.extension().native();
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext == L".kfclvl" && !kfclvl::is_quest_map_file_name(p.filename().native());
}

std::string upstream_dbgcore_sha(const fs::path& bundled_plugin) {
    if (bundled_plugin.empty()) return {};
    const Result<std::string> text = read_text(bundled_plugin.parent_path() / L"UPSTREAM.txt");
    if (!text.has_value()) return {};
    constexpr std::string_view kKey = "dbgcore_sha256:";
    const std::size_t at = text.value().find(kKey);
    if (at == std::string::npos) return {};
    std::size_t begin = at + kKey.size();
    while (begin < text.value().size() && text.value()[begin] == ' ') ++begin;
    return text.value().substr(begin, 64);
}

HoldState read_hold(const fs::path& nevr_root) {
    HoldState hold;
    const Result<std::string> text = read_text(nevr_root / std::wstring(nevr_layout::kStateDir) / L"hold.txt");
    if (!text.has_value()) return hold;
    const std::map<std::string, std::string> values = parse_key_values(text.value());
    hold.active = true;
    if (auto it = values.find("held_api"); it != values.end()) hold.held_api = static_cast<unsigned>(std::strtoul(it->second.c_str(), nullptr, 10));
    if (auto it = values.find("held_version"); it != values.end()) hold.held_version = it->second;
    if (auto it = values.find("reason"); it != values.end()) hold.reason = it->second;
    return hold;
}

}  // namespace

NevrInstallState detect_nevr(const fs::path& bin_dir, const fs::path& nevr_root, const fs::path& bundled_plugin) {
    NevrInstallState state;
    if (!bin_dir.empty()) state.host = file_facts(bin_dir / std::wstring(kHostDll));
    state.runtime = file_facts(nevr_root / std::wstring(kRuntimeDll));

    if (const Result<std::string> record = read_text(nevr_root / L"installer" / L"nevr-install.txt"); record.has_value()) {
        state.record.present = true;
        state.record.values = parse_key_values(record.value());
        const auto value = [&](const char* key) {
            const auto it = state.record.values.find(key);
            return it == state.record.values.end() ? std::string() : it->second;
        };
        state.record.release = value("release");
        state.record.installed_sha256 = value("installed_sha256");
        state.record.backup = value("backup");
        state.record.legacy = value("legacy");
    }

    LegacyState& legacy = state.legacy;
    if (!bin_dir.empty()) {
        legacy.dbgcore = file_facts(bin_dir / L"dbgcore.dll");
        const std::string ours = upstream_dbgcore_sha(bundled_plugin);
        legacy.dbgcore_is_ours = legacy.dbgcore.present && !ours.empty() && legacy.dbgcore.sha256 == ours;
        legacy.old_plugin = file_facts(bin_dir / std::wstring(nevr_layout::kPluginsDir) / std::wstring(kPluginFile));
        legacy.bak_files = files_starting_with(bin_dir, L"dbgcore.dll.bak");
        for (fs::path& p : files_starting_with(bin_dir / std::wstring(nevr_layout::kPluginsDir), L"EchoMapLoader.dll.bak")) {
            legacy.bak_files.push_back(std::move(p));
        }
        std::error_code ec;
        for (fs::directory_iterator it(bin_dir / L"maps", ec), end; !ec && it != end; it.increment(ec)) {
            if (it->is_regular_file(ec) && is_kfclvl(it->path())) ++legacy.old_map_count;
        }
        const fs::path old_root = old_echomaps_root(nevr_root);
        legacy.old_root_present = !old_root.empty() && fs::is_directory(old_root, ec);
        legacy.bin_writable = with_defaults({}).dir_writable(bin_dir);
    }
    if (const fs::path content_root = content_echomaps_root(nevr_root); !content_root.empty()) {
        std::error_code ec;
        legacy.content_root_present = fs::is_directory(content_root, ec);
    }

    state.plugin = file_facts(nevr_root / std::wstring(nevr_layout::kPluginsDir) / std::wstring(kPluginFile));
    if (state.plugin.present && !bundled_plugin.empty()) {
        state.plugin_current = state.plugin.sha256 == sha256_or_empty(bundled_plugin);
    }

    if (const Result<std::string> yaml = read_text(nevr_root / L"config.yaml"); yaml.has_value()) {
        state.config = inspect_config(yaml.value());
    } else {
        state.config.plugin_block = ConfigBlockState::NoFile;
    }
    state.hold = read_hold(nevr_root);

    const bool nevr_host = state.host.present && state.host.product_name == kNevrProductName;
    state.status = !nevr_host ? NevrStatus::Absent : state.runtime.present ? NevrStatus::Installed : NevrStatus::Broken;
    return state;
}

}  // namespace echo::nevr
