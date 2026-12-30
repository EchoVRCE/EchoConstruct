#include <echo/scripting/port_roles.hpp>

#include <echo/document-model/scene_lights.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace echo::script {
namespace {

struct PortRoleRow {
    std::string cls, port, role_word;
    std::optional<PortRole> role;
};

struct PortRoleTable {
    std::filesystem::path    path;
    bool                     opened{};
    std::vector<PortRoleRow> rows;
    std::map<std::pair<std::string, std::string>, PortRole, std::less<>> roles;
};

// Beside the exe (the deployed copy), else data/scripts up from the working directory, like target_sets.tsv.
std::optional<std::filesystem::path> find_port_roles_file() {
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) != 0) {
        const std::filesystem::path beside = std::filesystem::path(exe).parent_path() / "script" / "scripts" / "port_roles.tsv";
        if (std::filesystem::exists(beside)) return beside;
    }
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::current_path(ec);
    for (int up = 0; up < 8 && !dir.empty(); ++up, dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "data" / "scripts" / "port_roles.tsv")) return dir / "data" / "scripts" / "port_roles.tsv";
        if (dir == dir.parent_path()) break;
    }
    return std::nullopt;
}

std::optional<PortRole> role_of_word(std::string_view word) {
    if (word == "level_light") return PortRole::LevelLight;
    if (word == "this_level") return PortRole::ThisLevel;
    return std::nullopt;
}

PortRoleTable load_table() {
    PortRoleTable t;
    const auto path = find_port_roles_file();
    if (!path) return t;
    t.path = *path;
    std::ifstream in(*path);
    t.opened = static_cast<bool>(in);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        std::vector<std::string> cells;
        for (std::size_t at = 0;;) {
            const std::size_t tab = line.find('\t', at);
            cells.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
            if (tab == std::string::npos) break;
            at = tab + 1;
        }
        PortRoleRow row{cells.size() > 0 ? cells[0] : "", cells.size() > 1 ? cells[1] : "", cells.size() > 2 ? cells[2] : "", {}};
        row.role = cells.size() == 3 ? role_of_word(row.role_word) : std::nullopt;
        if (row.role) t.roles.emplace(std::pair{row.cls, row.port}, *row.role);
        t.rows.push_back(std::move(row));
    }
    return t;
}

const PortRoleTable& table() {
    static const PortRoleTable loaded = load_table();
    return loaded;
}

Diagnostic refusal(std::string message, std::string subject) {
    return {Severity::Blocking, "SCR.PORT_ROLES", std::move(message), std::move(subject), {}};
}

}  // namespace

std::optional<PortRole> port_role(std::string_view node_class, std::string_view port) {
    const auto& roles = table().roles;
    const auto it = roles.find(std::pair{std::string(node_class), std::string(port)});
    return it == roles.end() ? std::nullopt : std::optional{it->second};
}

std::vector<Diagnostic> check_port_roles(const NodeCatalog& c) {
    const PortRoleTable& t = table();
    if (!t.opened) return {refusal("data/scripts/port_roles.tsv was not found or could not be read, so no light port shows its light's name.", "port_roles.tsv")};
    std::vector<Diagnostic> out;
    for (const PortRoleRow& row : t.rows) {
        const std::string subject = "port_roles.tsv: " + row.cls + " " + row.port;
        const NodeTypeInfo* info = c.find(row.cls);
        if (!row.role) {
            out.push_back(refusal("The row '" + row.cls + " " + row.port + " " + row.role_word + "' needs three columns and a role of level_light or this_level.", subject));
        } else if (info == nullptr) {
            out.push_back(refusal("The node class '" + row.cls + "' is not in the catalogue.", subject));
        } else if (std::none_of(info->ports.begin(), info->ports.end(), [&](const CatalogPort& p) { return !p.output && p.name == row.port; })) {
            std::string inputs;
            for (const CatalogPort& p : info->ports) {
                if (!p.output) inputs += (inputs.empty() ? "" : ", ") + p.name;
            }
            out.push_back(refusal("'" + info->friendly + "' has no input port named '" + row.port + "'; its inputs: " + inputs + ".", subject));
        }
    }
    return out;
}

Literal light_literal(const model::Document& doc, const model::SceneLight& light) {
    Literal lit{PinType::Symbol, model::light_engine_id(light)};
    if (echo::perf::mutant("light_ref_by_index")) {
        for (std::size_t i = 0; i < doc.lights.size(); ++i) {
            if (&doc.lights[i] == &light) lit.bits = i;
        }
    }
    return lit;
}

Literal this_level_literal() { return {PinType::Symbol, kThisLevelBits}; }

const model::SceneLight* light_by_engine_id(const model::Document& doc, u64 engine_id) {
    for (const model::SceneLight& light : doc.lights) {
        if (model::light_engine_id(light) == engine_id) return &light;
    }
    return nullptr;
}

std::vector<const model::SceneLight*> lights_named(const model::Document& doc, std::string_view name) {
    std::vector<const model::SceneLight*> out;
    for (const model::SceneLight& light : doc.lights) {
        if (light.name == name) out.push_back(&light);
    }
    return out;
}

}  // namespace echo::script
