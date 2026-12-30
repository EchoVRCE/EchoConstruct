#include <ui/object_glow.hpp>

#include <ui/controller.hpp>
#include <ui/session.hpp>

#include <echo/codecs/emitters.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <unordered_map>

namespace echo::ui {

namespace {

std::vector<std::string> tab_fields(const std::string& line) {
    std::vector<std::string> out;
    std::size_t from = 0;
    while (true) {
        const std::size_t tab = line.find('\t', from);
        out.push_back(line.substr(from, tab == std::string::npos ? std::string::npos : tab - from));
        if (tab == std::string::npos) return out;
        from = tab + 1;
    }
}

// Each data row of `tsv` (no comments, no blank lines, '\r' dropped); false when the file can't be read.
bool tsv_rows(const std::filesystem::path& tsv, std::vector<std::vector<std::string>>& rows) {
    std::ifstream in(tsv);
    if (!in) return false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line.front() == '#') continue;
        rows.push_back(tab_fields(line));
    }
    return true;
}

template <class T>
T value_or_logged(Result<T> loaded) {
    if (loaded.has_value()) return std::move(loaded.value());
    for (const Diagnostic& d : loaded.diagnostics()) std::fprintf(stderr, "%s: %s\n", d.code.c_str(), d.message.c_str());
    return T{};
}

constexpr std::array<std::pair<std::string_view, ModelPath>, 4> kPathWords{{
    {"none", ModelPath::None}, {"model", ModelPath::Model}, {"instance_model", ModelPath::InstanceModel}, {"twin", ModelPath::Twin}}};

}  // namespace

const codecs::EmissiveRule& emissive_rule() {
    static const codecs::EmissiveRule rule = [] {
        Result<codecs::EmissiveRule> loaded = codecs::load_emissive_rule(executable_dir() / "data" / "materials" / "emissive_params.tsv");
        if (loaded.has_value()) return std::move(loaded.value());
        for (const Diagnostic& d : loaded.diagnostics()) std::fprintf(stderr, "%s: %s\n", d.code.c_str(), d.message.c_str());
        return codecs::EmissiveRule{};
    }();
    return rule;
}

std::string_view model_path_word(ModelPath path) noexcept {
    for (const auto& [word, p] : kPathWords)
        if (p == path) return word;
    return "none";
}

Result<GlowPathRule> load_glow_paths(const std::filesystem::path& tsv) {
    const std::string file = echo::generic_path_utf8(tsv);
    const auto refused = [&](std::string message) {
        return Result<GlowPathRule>(std::vector<Diagnostic>{{Severity::Blocking, "SCR.GLOW_PATHS", std::move(message), file, {}}});
    };
    std::vector<std::vector<std::string>> rows;
    if (!tsv_rows(tsv, rows)) return refused("The glow path table " + file + " can't be read.");
    GlowPathRule rule;
    std::vector<std::string> named;
    for (const std::vector<std::string>& row : rows) {
        if (row.size() < 2 || row[0].empty() || row[1].empty()) return refused("The row '" + row[0] + "' in " + file + " needs a component type and a path.");
        const auto word = std::ranges::find(kPathWords, std::string_view(row[1]), &std::pair<std::string_view, ModelPath>::first);
        if (word == kPathWords.end()) return refused("The path '" + row[1] + "' for " + row[0] + " in " + file + " is not none, model, instance_model or twin.");
        if (std::ranges::find(named, row[0]) != named.end()) return refused(file + " names the component type " + row[0] + " twice.");
        const u64 system = static_cast<u64>(codecs::system_of_type(row[0]));
        if (system == 0) return refused(file + " names " + row[0] + ", which is not a component type the editor knows.");
        named.push_back(row[0]);
        rule.types.emplace_back(system, word->second);
    }
    if (rule.types.empty()) return refused(file + " names no component type.");
    return rule;
}

// data/scripts ships as script/scripts beside the editor (CMakeLists copy_directory).
const GlowPathRule& glow_paths() {
    static const GlowPathRule rule = value_or_logged(load_glow_paths(executable_dir() / "script" / "scripts" / "glow_paths.tsv"));
    return rule;
}

const ProofRow* FlashProofTable::of(std::string_view path, std::string_view parameter) const {
    const ProofRow* any = nullptr;
    for (const ProofRow& row : rows) {
        if (row.path != path) continue;
        if (row.parameter == parameter) return &row;
        if (row.parameter == "*" && any == nullptr) any = &row;
    }
    return any;
}

Result<FlashProofTable> load_flash_proof(const std::filesystem::path& tsv) {
    const std::string file = echo::generic_path_utf8(tsv);
    const auto refused = [&](std::string message) {
        return Result<FlashProofTable>(std::vector<Diagnostic>{{Severity::Blocking, "MAT.FLASH_PROOF", std::move(message), file, {}}});
    };
    std::vector<std::vector<std::string>> rows;
    if (!tsv_rows(tsv, rows)) return refused("The flash proof table " + file + " can't be read.");
    constexpr std::array<std::pair<std::string_view, Proof>, 5> kVerdicts{
        {{"seen", Proof::Seen}, {"stock", Proof::Stock}, {"unverified", Proof::Unverified}, {"unreachable", Proof::Unreachable}, {"unsupported", Proof::Unsupported}}};
    FlashProofTable table;
    for (const std::vector<std::string>& row : rows) {
        if (row.size() < 5 || std::ranges::any_of(row.begin(), row.begin() + 5, &std::string::empty)) {
            return refused("The row '" + row[0] + "' in " + file + " needs a path, a parameter, a verdict, a section and its words.");
        }
        const bool known_path = row[0] == "light" || row[0] == "tint" || std::ranges::find(kPathWords, std::string_view(row[0]), &std::pair<std::string_view, ModelPath>::first) != kPathWords.end();
        if (!known_path) return refused("The path '" + row[0] + "' in " + file + " is not light, tint or a glow_paths.tsv path.");
        const auto verdict = std::ranges::find(kVerdicts, std::string_view(row[2]), &std::pair<std::string_view, Proof>::first);
        if (verdict == kVerdicts.end()) return refused("The verdict '" + row[2] + "' in " + file + " is not seen, stock, unverified, unreachable or unsupported.");
        if (table.of(row[0], row[1]) != nullptr && table.of(row[0], row[1])->parameter == row[1]) {
            return refused(file + " lists " + row[0] + " " + row[1] + " twice.");
        }
        table.rows.push_back({row[0], row[1], verdict->second, row[3], row[4]});
    }
    for (const std::string_view path : {"light", "model", "instance_model", "none"}) {
        const ProofRow* any = table.of(path, "*");
        if (any == nullptr || any->parameter != "*") return refused(file + " has no '" + std::string(path) + " *' row.");
    }
    return table;
}

const FlashProofTable& flash_proof() {
    static const FlashProofTable table = value_or_logged(load_flash_proof(executable_dir() / "data" / "materials" / "flash_proof.tsv"));
    return table;
}

bool is_emissive_tint(const codecs::ShaderParam& p) { return p.emissive && p.count >= 3; }

std::vector<ObjectMaterialParams> object_shader_params(const EditorController& c, ActorId actor) {
    std::vector<ObjectMaterialParams> out;
    const NameTable& names = c.session().names();
    for (const EditorController::PanelMaterial& m : c.panel_materials(std::span(&actor, 1))) {
        out.push_back({m.ref.stock, m.name,
                       codecs::named_shader_params(m.properties, emissive_rule(), [&](u64 hash) { return names.lookup(hash); })});
    }
    return out;
}

std::vector<GlowingObject> glowing_objects(const EditorController& c, std::span<const ActorId> candidates) {
    const EditorController::GlowIndex& index = c.glow_index();
    std::vector<GlowingObject> out;
    const auto add_once = [](std::vector<std::string>& names, const std::string& name) {
        if (std::ranges::find(names, name) == names.end()) names.push_back(name);
    };
    for (const ActorId actor : candidates) {
        const auto at = index.position.find(actor);
        if (at == index.position.end()) continue;
        GlowingObject glowing{actor, {}, false, index.path[at->second]};
        for (const u32 i : index.of_actor[at->second]) {
            const EditorController::GlowFacts& facts = *index.facts[i];
            glowing.lit = glowing.lit || facts.lit;
            glowing.first = glowing.first || facts.first;
            for (const EditorController::GlowTint& tint : facts.tints) add_once(glowing.tints, tint.name);
            for (const EditorController::GlowTint& tint : facts.flash) add_once(glowing.flash, tint.name);
        }
        if (!glowing.tints.empty() || !glowing.flash.empty()) out.push_back(std::move(glowing));
    }
    return out;
}

std::vector<FlashRow> flash_rows(const EditorController& c, std::span<const ActorId> objects) {
    const EditorController::GlowIndex& index = c.glow_index();
    const FlashProofTable& proof = flash_proof();
    std::vector<FlashRow> rows;
    for (const ActorId actor : objects) {
        const auto at = index.position.find(actor);
        if (at == index.position.end()) continue;
        const ModelPath path = index.path[at->second];
        if (path == ModelPath::None) continue;
        for (const u32 i : index.of_actor[at->second]) {
            for (const EditorController::GlowTint& tint : index.facts[i]->flash) {
                const ProofRow* row = proof.of(model_path_word(path), tint.name);
                rows.push_back({actor, index.material[i], tint.parameter, path, tint.value, row != nullptr ? row->verdict : Proof::Unverified});
            }
        }
    }
    return rows;
}

// Listed for honesty with no checkbox, lit or dark: static geometry, and paths no node can change in game yet.
static bool listed_only(Proof p) { return p == Proof::Unreachable || p == Proof::Unsupported; }

std::vector<FlashSection> flash_sections(std::span<const GlowingObject> objects, std::string_view dark_name) {
    const FlashProofTable& proof = flash_proof();
    const bool unverified_ticked = perf::mutant("unverified_ticked");
    std::unordered_map<const ProofRow*, std::size_t> section_of;
    std::vector<const ProofRow*> section_rows;
    std::vector<FlashSection> sections;
    FlashSection dark{std::string(dark_name), Proof::Unverified, true, false, true, {}};
    for (u32 k = 0; k < objects.size(); ++k) {
        const GlowingObject& g = objects[k];
        const std::string_view path = model_path_word(g.path);
        const ProofRow* row = nullptr;
        for (const std::string& parameter : g.flash) {
            const ProofRow* r = proof.of(path, parameter);
            if (r != nullptr && r->parameter != "*") { row = r; break; }
        }
        if (row == nullptr) row = proof.of(path, "*");
        if (row == nullptr) continue;
        // A flash_first colour blinks whatever the object glows now (the lasers are dark until a goal); unreachable
        // objects are listed as such, lit or not.
        if (!g.lit && !g.first && !listed_only(row->verdict)) {
            dark.objects.push_back(k);
            continue;
        }
        const auto [at, fresh] = section_of.try_emplace(row, sections.size());
        if (fresh) {
            const bool proven = row->verdict == Proof::Seen || row->verdict == Proof::Stock;
            sections.push_back({{}, row->verdict, !listed_only(row->verdict),
                                proven || (unverified_ticked && row->verdict == Proof::Unverified), false, {}});
            section_rows.push_back(row);
        }
        sections[at->second].objects.push_back(k);
    }
    for (std::size_t i = 0; i < sections.size(); ++i) {
        sections[i].title = section_rows[i]->section + ": " + std::to_string(sections[i].objects.size()) + " " + section_rows[i]->says;
    }
    const auto rank = [](const FlashSection& s) { return s.proof == Proof::Seen || s.proof == Proof::Stock ? 0 : s.proof == Proof::Unverified ? 1 : 2; };
    std::ranges::stable_sort(sections, {}, rank);
    if (!dark.objects.empty()) {
        dark.title += " (" + std::to_string(dark.objects.size()) + ")";
        sections.push_back(std::move(dark));
    }
    return sections;
}

std::string room_lights_line() {
    const ProofRow* row = flash_proof().of("light", "*");
    return row == nullptr ? std::string() : row->section + ": " + row->says;
}

}  // namespace echo::ui
