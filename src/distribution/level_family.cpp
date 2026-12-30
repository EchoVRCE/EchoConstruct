#include <echo/distribution/level_family.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/primitives.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include <echo/distribution/level_roles.hpp>
#include <echo/distribution/stock_index.hpp>

namespace echo::dist {

namespace {

namespace fs = std::filesystem;

constexpr std::string_view kRolesFile = "level_session_roles.tsv";
constexpr std::string_view kStreamsFile = "level_script_streams.tsv";
constexpr std::array<std::string_view, 5> kStreamsColumns{"level_hash", "level", "sublevel_hash", "sublevel", "script_asset"};

struct Node {
    u64                parent{};
    std::optional<u64> host;
};

struct Families {
    std::mutex                    lock;
    bool                          loaded = false;
    std::vector<Diagnostic>       table_refusal;
    std::unordered_map<u64, Node> roster;
    std::unordered_map<u64, Node> project;
    std::unordered_map<u64, std::vector<u64>> script_streams;
};

Families& families() {
    static Families state;
    return state;
}

Diagnostic blocking(std::string_view code, std::string message, std::string subject) {
    return {Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}};
}

// A level named on any thread. A worker whose sources lack it leaves a hole that the boundary's fill_names names with
// the main thread's namer, so a worker never names a level itself (FWR-140).
foundation::NamedText& called(foundation::NamedText& text, u64 level) { return text.name(level, foundation::IdKind::Level); }

Diagnostic named_blocking(std::string_view code, foundation::NamedText message, std::string subject) {
    Diagnostic d = blocking(code, {}, std::move(subject));
    std::move(message).into(d.message, d.name_holes, Diagnostic::Message);
    return d;
}

Diagnostic level_blocking(std::string_view code, foundation::NamedText message, u64 level) {
    Diagnostic d = named_blocking(code, std::move(message), {});
    foundation::NamedText subject;
    called(subject, level);
    std::move(subject).into(d.subject, d.name_holes, Diagnostic::Subject);
    return d;
}

std::optional<u64> hex16(std::string_view text) {
    if (text.size() != 16) return std::nullopt;
    u64 value = 0;
    for (char c : text) {
        const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) return std::nullopt;
        value = value << 4 | static_cast<u64>(digit);
    }
    return value;
}

std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> cells;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        cells.push_back(line.substr(at, tab == std::string_view::npos ? std::string_view::npos : tab - at));
        if (tab == std::string_view::npos) return cells;
        at = tab + 1;
    }
}

Result<std::unordered_map<u64, Node>> read_table(const fs::path& file) {
    const auto refuse = [&](std::string message, std::string subject) {
        return std::vector{blocking(family_codes::kTable, echo::path_utf8(file.filename()) + ": " + std::move(message) + "; reinstall the editor.",
                                    std::move(subject))};
    };
    const std::string          table_prefix = echo::path_utf8(file.filename()) + ": ";
    constexpr std::string_view table_fix    = "; reinstall the editor.";
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return refuse("the level table is missing", echo::path_utf8(file));

    const std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    std::unordered_map<u64, Node>              table;
    std::vector<std::pair<u64, std::string>>   rows;   // file order, so the first bad row is the one named
    bool                                       header_seen = false;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t eol = std::min(text.find('\n', at), text.size());
        std::string_view  line = text.substr(at, eol - at);
        at = eol + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cells = split_tabs(line);
        if (!std::exchange(header_seen, true)) {
            if (!std::ranges::equal(cells, levels::kRolesColumns)) return refuse("the header is not the expected columns", std::string(line));
            continue;
        }
        const std::optional<u64> self = cells.size() == levels::kRolesColumns.size() ? hex16(cells[0]) : std::nullopt;
        const std::optional<u64> parent = self ? hex16(cells[3]) : std::nullopt;
        const std::optional<u64> host = self ? hex16(cells[5]) : std::nullopt;
        if (!self || !parent || !host || !hex16(cells[4]) || static_cast<u64>(rad_hash(cells[1])) != *self) {
            return refuse("the row for " + std::string(cells.size() > 1 ? cells[1] : line) + " is damaged", std::string(line));
        }
        if (!table.emplace(*self, Node{*parent, *host ? std::optional(*host) : std::nullopt}).second) {
            return refuse("the row for " + std::string(cells[1]) + " appears twice", std::string(cells[1]));
        }
        rows.emplace_back(*self, std::string(cells[1]));
    }
    if (!header_seen) return refuse("the level table is empty", echo::path_utf8(file));

    for (const auto& [self, name] : rows) {
        const Node& node = table.at(self);
        if (node.parent != 0 && !table.contains(node.parent)) {
            foundation::NamedText message;
            called(message << table_prefix << "the row for " << name << " names parent ", node.parent) << ", which is not a level of the table" << table_fix;
            return std::vector{named_blocking(family_codes::kTable, std::move(message), name)};
        }
        if (node.host && (*node.host == self || !table.contains(*node.host))) {
            foundation::NamedText message;
            called(message << table_prefix << "the row for " << name << " names host ", *node.host) << ", which is not another level of the table" << table_fix;
            return std::vector{named_blocking(family_codes::kTable, std::move(message), name)};
        }
    }
    for (const auto& [self, name] : rows) {
        u64 at = table.at(self).parent;
        for (std::size_t steps = 0; at != 0 && steps <= table.size(); ++steps) at = table.at(at).parent;
        if (at != 0) return refuse("the parents of " + name + " loop and never reach the root", name);
    }
    return table;
}

using Streams = std::unordered_map<u64, std::vector<u64>>;

Result<Streams> read_streams(const fs::path& file, const std::unordered_map<u64, Node>& roster) {
    Streams         streams;
    std::error_code ec;
    if (!fs::exists(file, ec)) return streams;
    const auto refuse = [&](std::string message, std::string subject) {
        return std::vector{blocking(family_codes::kTable, echo::path_utf8(file.filename()) + ": " + std::move(message) + "; reinstall the editor.",
                                    std::move(subject))};
    };
    const Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    if (!bytes.has_value()) return refuse("the table cannot be read", echo::path_utf8(file));
    const std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
    bool                   header_seen = false;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t eol = std::min(text.find('\n', at), text.size());
        std::string_view  line = text.substr(at, eol - at);
        at = eol + 1;
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::vector<std::string_view> cells = split_tabs(line);
        if (!std::exchange(header_seen, true)) {
            if (!std::ranges::equal(cells, kStreamsColumns)) return refuse("the header is not the expected columns", std::string(line));
            continue;
        }
        const std::optional<u64> level = cells.size() == kStreamsColumns.size() ? hex16(cells[0]) : std::nullopt;
        const std::optional<u64> sub = level ? hex16(cells[2]) : std::nullopt;
        if (!level || !sub || !hex16(cells[4]) || static_cast<u64>(rad_hash(cells[1])) != *level || static_cast<u64>(rad_hash(cells[3])) != *sub
            || !roster.contains(*level) || !roster.contains(*sub)) {
            return refuse("the row " + std::string(line) + " is damaged or names a level the roles table lacks", std::string(line));
        }
        streams[*level].push_back(*sub);
    }
    for (auto& [level, subs] : streams) {
        std::ranges::sort(subs);
        subs.erase(std::ranges::unique(subs).begin(), subs.end());
    }
    return streams;
}

void load_locked(Families& state, const fs::path& registry_dir) {
    state.loaded = true;
    Result<std::unordered_map<u64, Node>> table = read_table(registry_dir / kRolesFile);
    Result<Streams> streams = table.has_value() ? read_streams(registry_dir / kStreamsFile, table.value()) : Result<Streams>(Streams{});
    if (!streams.has_value()) table = Result<std::unordered_map<u64, Node>>(std::vector(streams.diagnostics().begin(), streams.diagnostics().end()));
    state.script_streams.clear();
    if (table.has_value()) {
        state.roster = std::move(table.value());
        state.script_streams = std::move(streams.value());
        state.table_refusal.clear();
    } else {
        state.roster.clear();
        state.table_refusal.assign(table.diagnostics().begin(), table.diagnostics().end());
    }
}

Result<LevelFamily> family_locked(Families& state, u64 level) {
    if (!state.loaded) load_locked(state, registry_dir());
    if (!state.table_refusal.empty()) return state.table_refusal;

    const auto find = [&](u64 hash) -> const Node* {
        if (const auto it = state.project.find(hash); it != state.project.end()) return &it->second;
        if (const auto it = state.roster.find(hash); it != state.roster.end()) return &it->second;
        return nullptr;
    };
    const auto broken = [&](foundation::NamedText& message) {
        message << "; set the level's parent level again.";
        return std::vector{level_blocking(family_codes::kBroken, std::move(message), level)};
    };
    foundation::NamedText message;

    const Node* node = find(level);
    if (node == nullptr) {
        called(message << "Level ", level) << " is neither a stock level nor a level of this project with a recorded parent; "
                                              "create it from a template or set its parent level.";
        return std::vector{level_blocking(family_codes::kUnknown, std::move(message), level)};
    }
    if (state.project.contains(level)) {
        if (node->parent == 0) {
            called(message << "Project level ", level) << " records no parent level";
            return broken(message);
        }
        if (node->host && (*node->host == level || find(*node->host) == nullptr)) {
            called(called(message << "Project level ", level) << " names host ", *node->host) << ", which is not another known level";
            return broken(message);
        }
    }

    LevelFamily family{level, {}, node->host, {}, {}};
    const std::size_t known = state.roster.size() + state.project.size();
    for (u64 at = node->parent; at != 0;) {
        const Node* up = find(at);
        if (up == nullptr) {
            called(called(message << "Level ", level) << " has parent ", at) << ", which is not a known level";
            return broken(message);
        }
        if (family.parent_chain.size() == known) {
            called(message << "The parents of level ", level) << " loop and never reach the root";
            return broken(message);
        }
        family.parent_chain.push_back(at);
        at = up->parent;
    }

    const auto visit = [&](u64 hash, const Node& other) {
        if (hash == level || !other.host) return;
        if (*other.host == level) family.children.push_back(hash);
        if (node->host && *other.host == *node->host) family.siblings.push_back(hash);
    };
    for (const auto& [hash, other] : state.project) visit(hash, other);
    for (const auto& [hash, other] : state.roster) {
        if (!state.project.contains(hash)) visit(hash, other);
    }
    std::ranges::sort(family.siblings);
    std::ranges::sort(family.children);
    return family;
}

}  // namespace

Status load_level_families(const fs::path& registry_dir) {
    Families&             state = families();
    const std::lock_guard hold(state.lock);
    load_locked(state, registry_dir);
    return Status(state.table_refusal);
}

void set_project_families(std::span<const ProjectLevelFamily> project_families) {
    Families&             state = families();
    const std::lock_guard hold(state.lock);
    state.project.clear();
    for (const ProjectLevelFamily& entry : project_families) state.project[entry.self] = Node{entry.parent, entry.host};
}

Result<LevelFamily> level_family(u64 level_hash) {
    Families&             state = families();
    const std::lock_guard hold(state.lock);
    return family_locked(state, level_hash);
}

std::optional<std::vector<u64>> stock_parent_chain(u64 level_hash) {
    Families&             state = families();
    const std::lock_guard hold(state.lock);
    if (!state.loaded) load_locked(state, registry_dir());
    auto node = state.roster.find(level_hash);
    if (node == state.roster.end()) return std::nullopt;
    std::vector<u64> chain;
    while (node->second.parent != 0 && chain.size() < state.roster.size()) {
        chain.push_back(node->second.parent);
        node = state.roster.find(node->second.parent);
        if (node == state.roster.end()) break;
    }
    return chain;
}

std::vector<u64> stock_script_streams(u64 level_hash) {
    Families&             state = families();
    const std::lock_guard hold(state.lock);
    if (!state.loaded) load_locked(state, registry_dir());
    const auto found = state.script_streams.find(level_hash);
    return found == state.script_streams.end() ? std::vector<u64>{} : found->second;
}

std::optional<u64> play_level_for(u64 level_hash) {
    const Result<LevelFamily> family = level_family(level_hash);
    if (!family.ok()) return std::nullopt;
    return family.value().host.value_or(level_hash);
}

bool loads_under_tutorial_global(u64 parent) {
    if (parent == kTutorialGlobal) return true;
    const Result<LevelFamily> family = level_family(parent);
    return family.ok() && std::ranges::find(family.value().parent_chain, kTutorialGlobal) != family.value().parent_chain.end();
}

}  // namespace echo::dist
