#include <echo/distribution/identities.hpp>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>

#include <algorithm>
#include <unordered_set>

namespace echo::dist {
namespace {

constexpr std::string_view kHeader = "gametype\tfamily\tvariant\tlabel\trules_files\tsource";
constexpr std::size_t      kColumns = 6;

Result<std::vector<Identity>> refuse(std::string message) {
    return Result<std::vector<Identity>>(
        std::vector<Diagnostic>{{Severity::Blocking, "MODE.IDENTITIES", "identities.tsv: " + std::move(message), {}, {}}});
}

std::vector<std::string_view> split(std::string_view line, char separator) {
    std::vector<std::string_view> out;
    std::size_t                   start = 0;
    for (std::size_t at = line.find(separator); at != std::string_view::npos; at = line.find(separator, start)) {
        out.push_back(line.substr(start, at - start));
        start = at + 1;
    }
    out.push_back(line.substr(start));
    return out;
}

}  // namespace

Result<std::vector<Identity>> parse_identities(std::string_view tsv) {
    std::vector<Identity>           out;
    std::unordered_set<std::string> seen;
    bool                            header = false;
    std::size_t                     number = 0;
    for (std::string_view line : split(tsv, '\n')) {
        ++number;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::string where = "line " + std::to_string(number);
        if (!header) {
            if (line != kHeader) return refuse(where + " is not the header `" + std::string(kHeader) + "`");
            header = true;
            continue;
        }
        const std::vector<std::string_view> cells = split(line, '\t');
        if (cells.size() != kColumns) return refuse(where + " has " + std::to_string(cells.size()) + " columns, not 6");
        if (std::any_of(cells.begin(), cells.end(), [](std::string_view c) { return c.empty(); }))
            return refuse(where + " has an empty column (every row needs its source)");
        if (cells[1] != "arena" && cells[1] != "combat" && cells[1] != "social")
            return refuse(where + ": '" + std::string(cells[1]) + "' is not arena, combat or social");
        if (!kfclvl::is_valid_gametype(cells[0])) return refuse(where + ": '" + std::string(cells[0]) + "' is not a legal gametype");
        if (!seen.emplace(cells[0]).second) return refuse(where + " repeats '" + std::string(cells[0]) + "'");
        out.push_back({std::string(cells[0]), std::string(cells[1]), std::string(cells[2]), std::string(cells[3]), std::string(cells[4]),
                       std::string(cells[5])});
    }
    if (!header) return refuse("the header is missing");
    return Result<std::vector<Identity>>(std::move(out));
}

const Identity* find_identity(std::span<const Identity> table, std::string_view gametype) {
    const auto it = std::find_if(table.begin(), table.end(), [&](const Identity& i) { return i.gametype == gametype; });
    return it == table.end() ? nullptr : &*it;
}

GametypeClass classify_gametype(std::span<const Identity> table, std::string_view gametype) {
    if (!kfclvl::is_valid_gametype(gametype)) return GametypeClass::Invalid;
    return find_identity(table, gametype) != nullptr ? GametypeClass::Known : GametypeClass::Novel;
}

std::string effective_gametype(std::string_view family_gametype, std::string_view stored) {
    return std::string(stored.empty() ? family_gametype : stored);
}

std::string launch_command(std::string_view map, std::string_view gametype) {
    LaunchRequest request;
    request.level = std::string(map);
    request.gametype = std::string(gametype);
    const std::wstring args = launch_arguments(request);
    // Map names and gametypes are validated ASCII before they reach a launch.
    std::string out;
    out.reserve(args.size());
    for (wchar_t c : args) out += c < 0x80 ? static_cast<char>(c) : '?';
    return out;
}

}  // namespace echo::dist
