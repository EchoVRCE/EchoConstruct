#include <ui/share_info.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <vector>

#include <echo/quest/headset_link.hpp>
#include <echo/scripting/toolchain_install.hpp>

namespace echo::ui {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kQuestEnding = "_lowspec";

std::string json_text(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        if (c == '"' || c == '\\') out += '\\';
        out += static_cast<unsigned char>(c) < 0x20 ? ' ' : c;
    }
    return out + "\"";
}

}  // namespace

bool is_social_lobby(std::string_view level) {
    if (level.ends_with(kQuestEnding)) level.remove_suffix(kQuestEnding.size());
    constexpr std::array<std::string_view, 3> kLobbies{"mpl_lobby_b2", "mpl_lobby_b_arena", "mpl_lobby_b_combat"};
    return std::ranges::find(kLobbies, level) != kLobbies.end();
}

ExportShareInfo export_share_info(const std::filesystem::path& exported_file) {
    ExportShareInfo info;
    info.location = path_utf8(exported_file);
    info.needs = "Everybody in the match needs EVR-Runtime, and " + path_utf8(exported_file.filename()) + " in the folder " + kPlayerMapsFolder
                 + " of their Echo VR. Keep the file name: a renamed map isn't loaded.";
    return info;
}

Result<std::string> map_list_line(const std::filesystem::path& file, std::string_view title, std::string_view author) {
    std::error_code           ec;
    const Result<std::string> sum = script::sha256_of_file(file);
    if (!sum.has_value() || fs::file_size(file, ec) == 0 || ec)
        return std::vector{Diagnostic{Severity::Blocking, "SHARE.LINE.NO_FILE", "The exported file could not be read. Export the map again.", path_utf8(file), {}}};
    std::string notes(title.empty() ? std::string_view("A map") : title);
    if (!author.empty()) notes += " by " + std::string(author);
    const bool quest = file.extension() == L".zip";
    return json_text((quest ? "quest/dev/" : "pc/dev/") + path_utf8(file.filename())) + ": {\"sha256\": \"" + sum.value() + "\", \"notes\": " + json_text(notes) + "}";
}

void write_for_everyone(const fs::path& file, std::string_view title, std::string_view author, std::string_view level) {
    const fs::path            to = file.parent_path() / kForEveryoneFile;
    std::error_code           ec;
    const Result<std::string> line = map_list_line(file, title, author);
    if (is_social_lobby(level) || !line.has_value()) {
        fs::remove(to, ec);   // an earlier export's
        return;
    }
    const std::string name = path_utf8(file.filename());
    std::ofstream     out(to, std::ios::binary | std::ios::trunc);
    out << "GET THIS MAP INTO EVERYONE'S GAME\n\n"
           "The official CDN gives maps to all players. Only its maintainers, the EVR-Runtime team, put maps there, and only\n"
           "with their explicit permission. They can say no. To play your map with friends you don't need the CDN.\n"
           "EchoConstruct sent nothing to anyone. Ask the team, and send them three things:\n\n"
           "1. The file " + name + ".\n"
           "2. The file for game servers of the same export: it ends in .server.json and lies in the PC export's folder.\n"
           "3. This line for their list (cdn-manifest):\n\n" +
           line.value() + "\n\n" +
           (level.ends_with(kQuestEnding) ? "On every headset it would take the place of the game's level " + std::string(level.substr(0, level.size() - kQuestEnding.size())) + ".\n" : "") +
           "The line fits this one file only. After another export, send the new files with the new line.\n"
           "The team's page: " + std::string(quest::kRuntimePage) + "\n";
}

std::filesystem::path user_guide_path(const std::filesystem::path& app_dir) {
    return app_dir / "docs" / "USER_GUIDE.md";
}

}  // namespace echo::ui
