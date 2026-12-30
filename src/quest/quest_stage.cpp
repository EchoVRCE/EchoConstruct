#include <echo/quest/quest_stage.hpp>

#include <echo/foundation/hex_key.hpp>
#include <echo/quest/texture_quest_import.hpp>

#include <process.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <echo/codecs/material_convert.hpp>
#include <echo/codecs/material_conform.hpp>
#include <echo/codecs/material_convert_rows.hpp>
#include <echo/codecs/material_family.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/model_conform.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/texture_streaming.hpp>
#include <echo/codecs/vertex_colour_use.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/app_data.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/worker_pool.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/rules_import.hpp>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;

std::atomic<bool> g_keep_quest_row{false};
std::atomic<bool> g_no_material_conform{false};
std::atomic<bool> g_conform_all{false};
std::atomic<bool> g_no_movable_family{false};
std::atomic<bool> g_skip_quest_row_check{false};

const codecs::MaterialFamily* family_of(u64 shaderset, u32 element) {
    const codecs::MaterialFamily* family = codecs::material_family(shaderset, element);
    if (g_no_movable_family && std::ranges::any_of(codecs::movable_material_families(), [&](const codecs::MaterialFamily& f) { return &f == family; }))
        return nullptr;
    return family;
}

template <class T>
Result<T> blocking(std::string code, std::string what, std::string subject) {
    return Result<T>(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(what), std::move(subject), {}}});
}

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }
u64 win10_type(std::string_view name) { return hash_of(std::string(name) + "Win10"); }
u64 win10_gpu_type(std::string_view name) { return hash_of(std::string(name) + "Win10gpu"); }

std::string hex16(u64 v) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::optional<std::vector<u8>> read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// The PC extract's load lists by archive name.
std::unordered_map<u64, fs::path> archive_files(const fs::path& pc_corpus) {
    std::unordered_map<u64, fs::path> archives;
    std::error_code ec;
    for (const fs::directory_entry& entry : fs::directory_iterator(pc_corpus / "carchiveresourceWin10", ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string stem = path_utf8(entry.path().stem());
        u64 hash = 0;
        const bool hex = stem.starts_with("0x") && std::from_chars(stem.data() + 2, stem.data() + stem.size(), hash, 16).ptr == stem.data() + stem.size();
        archives.emplace(hex ? hash : hash_of(stem), entry.path());
    }
    return archives;
}

// Every key the PC game levels' load lists name, following the lists they list, as the PC custom-map
// import's not-own test does (stock_level.cpp listed_by_game_levels). Sorted.
std::vector<Win10Key> game_shipped(const fs::path& pc_corpus, std::span<const u64> game_levels) {
    const u64 list_type = win10_type("carchiveresource");
    const std::unordered_map<u64, fs::path> archives = archive_files(pc_corpus);
    std::vector<Win10Key>   listed;
    std::unordered_set<u64> visited;
    std::vector<u64>        pending(game_levels.begin(), game_levels.end());
    while (!pending.empty()) {
        const u64 name = pending.back();
        pending.pop_back();
        if (!visited.insert(name).second) continue;
        const auto archive = archives.find(name);
        if (archive == archives.end()) continue;
        const std::optional<std::vector<u8>> bytes = read_file(archive->second);
        const auto entries = bytes ? dist::load_list_entries(*bytes) : std::nullopt;
        if (!entries) continue;
        for (const auto& [type, entry] : *entries) {
            listed.push_back(Win10Key{type, entry});
            if (type == list_type) pending.push_back(entry);
        }
    }
    std::sort(listed.begin(), listed.end());
    listed.erase(std::unique(listed.begin(), listed.end()), listed.end());
    return listed;
}

struct Disposition {
    StageAction action;
    ConvertKind kind;
    std::string_view rule;
};

// §6: the action for a file the PC game does not ship and no other import owns, by its Win10 type.
Disposition by_type(u64 type, Family family) {
    static const std::unordered_map<u64, Disposition> special = {
        {win10_type("cgtextureresource"), {StageAction::Convert, ConvertKind::Texture, "QI.TEX.TO_PC"}},
        {win10_gpu_type("cgtextureresource"), {StageAction::Convert, ConvertKind::None, "QI.SAME.SIDECAR"}},
        {win10_type("RawTexturePackfile"), {StageAction::Convert, ConvertKind::TexturePack, "QI.TEX.TO_PC"}},
        {win10_type("CGMaterialResource"), {StageAction::Convert, ConvertKind::Material, "QI.MAT.RELAYOUT"}},
        {win10_type("CPhysicsResource"), {StageAction::Convert, ConvertKind::Physics, "QI.SAME.INVERSE_RULE"}},
        {win10_type("CGLightMapResource"), {StageAction::Convert, ConvertKind::LightmapCpu, "QI.SAME.INVERSE_RULE"}},
        {win10_gpu_type("CGLightMapResource"), {StageAction::Convert, ConvertKind::None, "QI.SAME.SIDECAR"}},
        {win10_type("CGReflectionProbeResource"), {StageAction::Convert, ConvertKind::ProbeCpu, "QI.SAME.INVERSE_RULE"}},
        {win10_gpu_type("CGReflectionProbeResource"), {StageAction::Convert, ConvertKind::None, "QI.SAME.SIDECAR"}},
        // Regenerated by the streaming-list level pass for the PC models (QI0c).
        {win10_type("CGTextureStreamingResource"), {StageAction::Convert, ConvertKind::None, "QI.TEX.STREAMING"}},
        {win10_type("CTextureOverrideCR"), {StageAction::Retype, ConvertKind::None, "QI.SAME.UNVERIFIED"}},
        {win10_type("CUICanvasResource"), {StageAction::Convert, ConvertKind::Canvas, "QI.SAME.INVERSE_RULE"}},
        {win10_type("canimsetresource"), {StageAction::Convert, ConvertKind::Animset, "QI.SAME.UNVERIFIED"}},
        {win10_type("CWWiseSoundBankResource"), {StageAction::ForeignCarry, ConvertKind::None, "QI.BANK.FOREIGN"}},
        {win10_type("StreamingScript"), {StageAction::ForeignCarry, ConvertKind::None, "QI.SCR.FOREIGN"}},
        // A Quest-only shaderset is never staged: its materials take the retarget pass (§6.2).
        {win10_type("CGShaderSetResource"), {StageAction::Drop, ConvertKind::None, "QI.MAT.SHADERSET_QUEST"}},
        {win10_gpu_type("CGShaderSetResource"), {StageAction::Drop, ConvertKind::None, "QI.MAT.SHADERSET_QUEST"}},
    };
    if (const auto it = special.find(type); it != special.end()) return it->second;
    switch (family) {
        case Family::F2:
        case Family::F3:
        case Family::F5s:
        case Family::F10:
        case Family::F14: return {StageAction::Retype, ConvertKind::None, "QI.SAME.UNVERIFIED"};
        default: return {StageAction::Retype, ConvertKind::None, ""};
    }
}

// A CPU row's sidecar (its gpu stream) by the CPU row's Win10 type: the family table's row of the same name.
const std::unordered_map<u64, u64>& sidecar_types() {
    static const std::unordered_map<u64, u64> map = [] {
        std::unordered_map<std::string_view, u64> sidecar_by_name;
        for (const FamilyType& t : quest_family_types())
            if (t.sidecar) sidecar_by_name.emplace(t.name, t.win10);
        std::unordered_map<u64, u64> out;
        for (const FamilyType& t : quest_family_types()) {
            if (t.sidecar) continue;
            if (const auto it = sidecar_by_name.find(t.name); it != sidecar_by_name.end()) out.emplace(t.win10, it->second);
        }
        return out;
    }();
    return map;
}

// Keys the Quest level loads through its dependency archives that the PC archives of the same names do not load,
// reached by name from `roots`. Another PC level may ship one, but this level's PC list must still name it, or the PC
// export of the level finds no stock list for it (CB.LOADLIST.NO_DONOR, qopen_defer D3). Sorted.
std::vector<AndroidKey> dependency_only_keys(const QuestSource& quest, std::span<const u8> list_bytes, std::span<const AndroidKey> roots,
                                             const fs::path& pc_corpus) {
    const std::optional<ArchiveList>  list = decode_archive_list(list_bytes);
    const std::optional<AndroidKey>   archive = to_android(Win10Key{win10_type("carchiveresource"), 0});
    if (!list || !archive) return {};
    const std::vector<Win10Key> pc_loaded = game_shipped(pc_corpus, list->dependencies);
    std::unordered_map<u64, std::vector<AndroidKey>> by_name;
    std::unordered_set<u64> seen_archives;
    std::vector<u64>        pending = list->dependencies;
    while (!pending.empty()) {
        const u64 name = pending.back();
        pending.pop_back();
        if (!seen_archives.insert(name).second) continue;
        const Result<std::vector<u8>> bytes = quest.read(AndroidKey{archive->type, name});
        const std::optional<ArchiveList> dependency = bytes.ok() ? decode_archive_list(bytes.value()) : std::nullopt;
        if (!dependency) continue;
        pending.insert(pending.end(), dependency->dependencies.begin(), dependency->dependencies.end());
        for (const auto& [type, entry_name] : dependency->entries) {
            const AndroidKey key{type, entry_name};
            const std::optional<Win10Key> pc = to_win10(key);
            if (!pc || std::binary_search(pc_loaded.begin(), pc_loaded.end(), *pc) || !quest.has(key)) continue;
            by_name[entry_name].push_back(key);
        }
    }
    if (by_name.empty()) return {};
    std::unordered_set<u64> names_nothing{win10_type("cgtextureresource")};   // pixel and vertex data
    for (const auto& [cpu, gpu] : sidecar_types()) names_nothing.insert(gpu);
    std::set<AndroidKey>    reached;
    std::vector<AndroidKey> frontier(roots.begin(), roots.end());
    while (!frontier.empty()) {
        const AndroidKey key = frontier.back();
        frontier.pop_back();
        const std::optional<Win10Key> pc = to_win10(key);
        if (!pc || names_nothing.contains(pc->type)) continue;
        const Result<std::vector<u8>> bytes = quest.read(key);
        if (!bytes.ok()) continue;
        const std::vector<u8>& b = bytes.value();
        // Names sit at any offset in the resource formats, so every offset is read.
        for (std::size_t at = 0; at + sizeof(u64) <= b.size(); ++at) {
            u64 value;
            std::memcpy(&value, b.data() + at, sizeof value);
            const auto it = by_name.find(value);
            if (it == by_name.end()) continue;
            for (const AndroidKey& k : it->second)
                if (reached.insert(k).second) frontier.push_back(k);
        }
    }
    return {reached.begin(), reached.end()};
}

}  // namespace

Result<StagePlan> plan_quest_level(const QuestSource& quest, const dist::StockIndex&, std::span<const u64> pc_game_levels,
                                   const fs::path& pc_corpus, const QuestLevelEntry& level) {
    if (!level.unavailable_reason.empty())
        return blocking<StagePlan>("QI.PLAN.NOT_OPENABLE", "this Quest level cannot be opened: " + level.unavailable_reason, level.quest_name);
    const std::optional<AndroidKey> list_key = to_android(Win10Key{win10_type("carchiveresource"), level.hash});
    const Result<std::vector<u8>> list_bytes = list_key ? quest.read(*list_key) : Result<std::vector<u8>>(std::vector<Diagnostic>{});
    const auto entries = list_key && list_bytes.ok() ? dist::load_list_entries(list_bytes.value()) : std::nullopt;
    if (!entries) return blocking<StagePlan>("QI.PLAN.LOAD_LIST", "the Quest level's load list is missing or does not decode", level.quest_name);

    // Seeds (§4.2 step 3): the load list and itself, every level-keyed row, and the level's map settings and
    // arena rules. Rows another import owns are the level's own data whatever their name.
    const auto derived = [](const Result<keys::LevelDerivedKey>& k) { return k.ok() ? static_cast<u64>(k.value().hash) : u64{0}; };
    const u64 settings = derived(keys::map_settings(level.quest_name));
    const u64 arena = derived(keys::arena_rules(level.quest_name));
    const auto level_owned_name = [&](u64 name) { return name == level.hash || (settings != 0 && name == settings) || (arena != 0 && name == arena); };
    const std::vector<Win10Key> shipped = game_shipped(pc_corpus, pc_game_levels);
    if (shipped.empty())
        return blocking<StagePlan>("QI.PLAN.NO_PC_LEVELS", "no PC game level's load list could be read, so nothing can use its PC original",
                                   path_utf8(pc_corpus));
    std::vector<AndroidKey> seeds{*list_key};
    for (const auto& [type, name] : *entries) seeds.push_back(AndroidKey{type, name});
    for (const AndroidKey& key : quest.keys()) {
        if (level_owned_name(key.name)) seeds.push_back(key);
    }
    std::vector<AndroidKey> dependency_loads = dependency_only_keys(quest, list_bytes.value(), seeds, pc_corpus);
    seeds.insert(seeds.end(), dependency_loads.begin(), dependency_loads.end());
    // A sidecar is never a load-list entry; the engine loads it with its CPU row, so it is planned with that row. A
    // row the PC game ships keeps the PC sidecar, which load lists never name either.
    for (std::size_t i = 0, cpu_rows = seeds.size(); i < cpu_rows; ++i) {
        const std::optional<Win10Key> pc = to_win10(seeds[i]);
        if (!pc || std::binary_search(shipped.begin(), shipped.end(), *pc)) continue;
        const auto sidecar = sidecar_types().find(pc->type);
        if (sidecar == sidecar_types().end()) continue;
        const std::optional<AndroidKey> quest_sidecar = to_android(Win10Key{sidecar->second, pc->name});
        if (quest_sidecar && quest.has(*quest_sidecar)) seeds.push_back(*quest_sidecar);
    }
    std::sort(seeds.begin(), seeds.end());
    seeds.erase(std::unique(seeds.begin(), seeds.end()), seeds.end());
    const u64 script_type = win10_type("CScriptResource");

    StagePlan plan{.quest_level = level.quest_name, .level_name = level.quest_name, .pc_parent = level.pc_parent, .mode_family = level.mode_family,
                   .level_hash = level.hash};
    plan.dependency_loads = std::move(dependency_loads);
    plan.items.reserve(seeds.size());
    for (const AndroidKey& key : seeds) {
        StageItem item{.quest = key};
        const std::optional<Win10Key> pc = to_win10(key);
        if (!pc) {
            item.pc = Win10Key{0, key.name};
            item.family = Family::F15;
            item.action = StageAction::Drop;
            item.rule = "QI.TYPE.PC_ABSENT";
            item.reason = "Quest type " + hex16(key.type) + " has no PC type";
            plan.items.push_back(std::move(item));
            continue;
        }
        item.pc = *pc;
        const std::optional<Family> family = quest_family_of(pc->type);
        item.family = family.value_or(Family::F15);
        if (std::binary_search(shipped.begin(), shipped.end(), *pc)) {
            item.action = StageAction::PcShips;
        } else if (level_owned_name(pc->name) || pc->type == script_type) {
            // Kept in the project, but its bytes still take the converter or pass of its type.
            item.action = StageAction::LevelData;
            if (family) {
                const Disposition d = by_type(pc->type, *family);
                if (d.action == StageAction::Convert || d.action == StageAction::Retype) {
                    item.kind = d.kind;
                    item.rule = d.rule;
                }
            }
        } else if (!family) {
            item.action = StageAction::Retype;
            item.rule = "QI.TYPE.NO_FAMILY";
            item.reason = "type " + hex16(pc->type) + " has no family row";
        } else {
            const Disposition d = by_type(pc->type, *family);
            item.action = d.action;
            item.kind = d.kind;
            item.rule = d.rule;
        }
        if (item.kind == ConvertKind::Animset)
            item.reason = "kept in its Quest bytes; no animset reader proves the layout, and 25 of the 40 stock twins are byte-identical";
        plan.items.push_back(std::move(item));
    }
    return Result<StagePlan>(std::move(plan));
}

namespace {

constexpr std::string_view kDoneFile = "stage.done";
constexpr std::string_view kStageFormat = "quest stage 13";   // bump when a converter or pass changes its output
constexpr std::size_t      kParentOffset = 0x10;              // CGameLevelResource: the gamespace the level nests in

Diagnostic stop_diag(std::string code, std::string what, std::string subject) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(what), std::move(subject), {}};
}
Status stop(std::string code, std::string what, std::string subject) {
    return Status(std::vector<Diagnostic>{stop_diag(std::move(code), std::move(what), std::move(subject))});
}
std::string first_code(std::span<const Diagnostic> diags) { return diags.empty() ? std::string("no diagnostic") : diags.front().code; }

std::string_view kind_name(ConvertKind kind) {
    switch (kind) {
        case ConvertKind::None: return "none";
        case ConvertKind::Texture: return "texture";
        case ConvertKind::TexturePack: return "texture pack";
        case ConvertKind::Material: return "material";
        case ConvertKind::Physics: return "physics";
        case ConvertKind::LightmapCpu: return "lightmap";
        case ConvertKind::ProbeCpu: return "reflection probe";
        case ConvertKind::Canvas: return "UI canvas";
        case ConvertKind::Bank: return "sound bank";
        case ConvertKind::Animset: return "animset";
        case ConvertKind::kCount: break;
    }
    return "unknown";
}

const StageItem* find_item(const StagePlan& plan, AndroidKey key) {
    const auto it = std::lower_bound(plan.items.begin(), plan.items.end(), key, [](const StageItem& item, AndroidKey k) { return item.quest < k; });
    return it != plan.items.end() && it->quest == key ? &*it : nullptr;
}

bool copied_or_converted(const StageItem& item) {
    if (item.action == StageAction::PcShips || item.action == StageAction::Drop) return false;
    // A sidecar is written with its CPU row; a model streaming list is regenerated by its pass.
    return !(item.action == StageAction::Convert && item.kind == ConvertKind::None);
}

template <class T>
void put(std::vector<u8>& out, T v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}

// The PC extract folder for a type: its public Win10 name when the generated table holds one, else its hash.
std::string type_folder(u64 type) {
    static const std::unordered_map<u64, std::string> names = [] {
        std::unordered_map<u64, std::string> map;
        for (const FamilyType& t : quest_family_types()) {
            std::string name = std::string(t.name) + (t.sidecar ? "Win10gpu" : "Win10");
            if (hash_of(name) == t.win10) map.emplace(t.win10, std::move(name));
        }
        return map;
    }();
    const auto it = names.find(type);
    return it != names.end() ? it->second : hex16(type);
}

std::optional<u64> parse_hex(std::string_view s) {
    if (s.starts_with("0x")) s.remove_prefix(2);
    u64 v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (ec != std::errc{} || end != s.data() + s.size() || s.empty()) return std::nullopt;
    return v;
}

std::optional<std::array<u8, 32>> sha256_of(std::span<const u8> bytes) {
    const std::string hex = dist::digest_hex(dist::Digest::Sha256, bytes);
    if (hex.size() != 64) return std::nullopt;
    std::array<u8, 32> out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        const std::optional<u64> byte = parse_hex(std::string_view(hex).substr(i * 2, 2));
        if (!byte) return std::nullopt;
        out[i] = static_cast<u8>(*byte);
    }
    return out;
}

std::string sha_hex(const std::array<u8, 32>& sha) {
    std::string out;
    for (u8 b : sha) {
        char buf[3];
        std::snprintf(buf, sizeof buf, "%02x", b);
        out += buf;
    }
    return out;
}

u64 manifest_set_hash(const QuestSource& quest) {
    std::string text;
    for (const std::string& m : quest.info().manifests) text += m + '\n';
    return hash_of(text + std::to_string(quest.info().rows));
}

// The plan and every rule and converter slot that shaped it: a stage folder is reused only for the same inputs.
u64 stage_version(const StagePlan& plan, const ReverseRegistry& registry) {
    std::string text(kStageFormat);
    if (stage_mutant_keep_quest_row()) text += " keep-quest-row";
    if (stage_mutant_skip_quest_row_check()) text += " skip-quest-row-check";
    if (stage_mutant_no_model_convert()) text += " no-model-convert";
    if (stage_mutant_dynamic_as_static()) text += " dynamic-as-static";
    if (stage_mutant_no_load_guard()) text += " no-load-guard";
    if (stage_mutant_no_material_conform()) text += " no-material-conform";
    if (stage_mutant_conform_all()) text += " conform-all";
    if (stage_mutant_no_movable_family()) text += " no-movable-family";
    text += '\n';
    for (const RuleCode& r : quest_import_rule_codes()) {
        text += r.code;
        text += '\t';
        text += r.report_template;
        text += '\n';
    }
    for (const ReverseConverter& c : registry.converters) text += c ? '1' : '0';
    for (const auto& pass : registry.passes) {
        text += '\n';
        text += pass->name();
    }
    text += '\n' + plan.level_name + '\n' + plan.pc_parent + '\n';
    text.reserve(text.size() + plan.items.size() * 36);
    for (const StageItem& item : plan.items) {
        char row[48];
        std::snprintf(row, sizeof row, "%016llX%016llX%u%u\n", static_cast<unsigned long long>(item.quest.type),
                      static_cast<unsigned long long>(item.quest.name), unsigned(item.action), unsigned(item.kind));
        text += row;
    }
    return hash_of(text);
}

bool write_bytes(const fs::path& path, std::span<const u8> bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return !out.fail();
}
bool write_text(const fs::path& path, std::string_view text) {
    return write_bytes(path, std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()));
}

std::string escape_field(std::string_view s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '\t') out += "\\t";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}
std::string unescape_field(std::string_view s) {
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 == s.size()) {
            out += s[i];
            continue;
        }
        const char c = s[++i];
        out += c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c;
    }
    return out;
}
std::vector<std::string_view> split_tabs(std::string_view line) {
    std::vector<std::string_view> fields;
    for (std::size_t at = 0;;) {
        const std::size_t tab = line.find('\t', at);
        fields.push_back(line.substr(at, tab == std::string_view::npos ? tab : tab - at));
        if (tab == std::string_view::npos) return fields;
        at = tab + 1;
    }
}
std::vector<std::string_view> split_lines(std::string_view text) {
    std::vector<std::string_view> lines;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t nl = text.find('\n', at);
        lines.push_back(text.substr(at, nl == std::string_view::npos ? nl : nl - at));
        if (nl == std::string_view::npos) break;
        at = nl + 1;
    }
    return lines;
}

}  // namespace

// The converters' and passes' own entries; the plan's are rebuilt from the plan on every call.
std::string stage_report_rows(std::span<const ConversionEntry> entries) {
    std::string out;
    for (const ConversionEntry& e : entries) {
        out += std::to_string(unsigned(e.step)) + '\t' + (e.unverified ? "1" : "0") + '\t' + std::to_string(unsigned(e.severity)) + '\t' +
               hex16(e.type) + '\t' + hex16(e.name);
        for (const std::string* s : {&e.rule, &e.family, &e.subject, &e.original, &e.replacement, &e.reason, &e.go_to}) out += '\t' + escape_field(*s);
        out += '\t' + std::to_string(e.subject_id) + '\t' + std::to_string(unsigned(e.subject_kind)) + '\n';
    }
    return out;
}
std::optional<std::vector<ConversionEntry>> parse_stage_report_rows(std::string_view text) {
    std::vector<ConversionEntry> entries;
    for (std::string_view line : split_lines(text)) {
        const std::vector<std::string_view> f = split_tabs(line);
        if (f.size() != 14) return std::nullopt;
        const std::optional<u64> type = parse_hex(f[3]), name = parse_hex(f[4]);
        u64 subject_id = 0;
        const auto [id_end, id_ec] = std::from_chars(f[12].data(), f[12].data() + f[12].size(), subject_id);
        unsigned subject_kind = 0;
        const auto [kind_end, kind_ec] = std::from_chars(f[13].data(), f[13].data() + f[13].size(), subject_kind);
        if (!type || !name || id_ec != std::errc{} || id_end != f[12].data() + f[12].size() || f[0].size() != 1 || f[2].size() != 1 || kind_ec != std::errc{} ||
            kind_end != f[13].data() + f[13].size() || subject_kind > unsigned(foundation::IdKind::Rule))
            return std::nullopt;
        ConversionEntry e;
        e.step = Step(f[0][0] - '0');
        e.unverified = f[1] == "1";
        e.severity = Severity(f[2][0] - '0');
        e.type = *type;
        e.name = *name;
        std::string* fields[] = {&e.rule, &e.family, &e.subject, &e.original, &e.replacement, &e.reason, &e.go_to};
        for (std::size_t i = 0; i < std::size(fields); ++i) *fields[i] = unescape_field(f[5 + i]);
        e.subject_id = subject_id;
        e.subject_kind = foundation::IdKind(subject_kind);
        entries.push_back(std::move(e));
    }
    return entries;
}

namespace {

struct StageFiles {
    std::vector<NativeOriginal>  originals;
    std::vector<ConversionEntry> entries;
};

Status write_stage(const fs::path& dir, const StagedSet& set, const std::vector<ConversionEntry>& entries) {
    std::error_code ec;
    fs::path    folder;
    u64         folder_type = 0;
    std::size_t written = 0;
    for (const auto& [key, file] : set.files) {
        if (folder.empty() || key.type != folder_type) {
            folder_type = key.type;
            folder = dir / type_folder(key.type);
            fs::create_directories(folder, ec);
        }
        const fs::path path = folder / (hex16(key.name) + ".bin");
        if (!write_bytes(path, file.bytes)) return stop("QUEST.STAGE.WRITE", "a staged file could not be written", path_utf8(path));
        ++written;
    }
    std::vector<u64> pending;
    for (const auto& [key, file] : set.files)
        if (file.provisional && key.type == kPcTextureType) pending.push_back(key.name);
    if (!pending.empty() && !write_pending_stage_textures(dir, pending))
        return stop("QUEST.STAGE.WRITE", "the stage's pending texture list could not be written", path_utf8(dir));
    std::string index;
    fs::create_directories(dir / "native", ec);
    for (std::size_t i = 0; i < set.originals.size(); ++i) {
        const NativeOriginal& o = set.originals[i];
        if (!write_bytes(dir / "native" / (std::to_string(i) + ".bin"), o.quest_bytes))
            return stop("QUEST.STAGE.WRITE", "a native original could not be written", path_utf8(dir / "native"));
        index += hex16(o.pc.type) + '\t' + hex16(o.pc.name) + '\t' + hex16(o.quest.type) + '\t' + hex16(o.quest.name) + '\t' +
                 sha_hex(o.canonical_sha256) + '\n';
    }
    if (!write_text(dir / "native.tsv", index) || !write_text(dir / "report.tsv", stage_report_rows(entries)) ||
        !write_text(dir / kDoneFile, std::to_string(written) + " files\n"))
        return stop("QUEST.STAGE.WRITE", "the stage index could not be written", path_utf8(dir));
    return {};
}

Result<StageFiles> read_stage(const fs::path& dir) {
    const auto text_of = [](const fs::path& p) -> std::optional<std::string> {
        const std::optional<std::vector<u8>> bytes = read_file(p);
        return bytes ? std::optional<std::string>(std::string(bytes->begin(), bytes->end())) : std::nullopt;
    };
    const std::optional<std::string> index = text_of(dir / "native.tsv"), report = text_of(dir / "report.tsv");
    std::optional<std::vector<ConversionEntry>> entries = report ? parse_stage_report_rows(*report) : std::nullopt;
    if (!index || !entries) return blocking<StageFiles>("QUEST.STAGE.DAMAGED", "the stage folder's index does not read", path_utf8(dir));
    StageFiles out{.entries = std::move(*entries)};
    for (std::string_view line : split_lines(*index)) {
        const std::vector<std::string_view> f = split_tabs(line);
        const auto pc_type = f.size() == 5 ? parse_hex(f[0]) : std::nullopt, pc_name = f.size() == 5 ? parse_hex(f[1]) : std::nullopt;
        const auto q_type = f.size() == 5 ? parse_hex(f[2]) : std::nullopt, q_name = f.size() == 5 ? parse_hex(f[3]) : std::nullopt;
        std::optional<std::vector<u8>> bytes = read_file(dir / "native" / (std::to_string(out.originals.size()) + ".bin"));
        if (!pc_type || !pc_name || !q_type || !q_name || f[4].size() != 64 || !bytes)
            return blocking<StageFiles>("QUEST.STAGE.DAMAGED", "the stage folder's native originals do not read", path_utf8(dir));
        NativeOriginal o{.pc = Win10Key{*pc_type, *pc_name}, .quest = AndroidKey{*q_type, *q_name}, .quest_bytes = std::move(*bytes)};
        for (std::size_t i = 0; i < 32; ++i) {
            const std::optional<u64> byte = parse_hex(f[4].substr(i * 2, 2));
            if (!byte) return blocking<StageFiles>("QUEST.STAGE.DAMAGED", "a native original's sha does not read", path_utf8(dir));
            o.canonical_sha256[i] = static_cast<u8>(*byte);
        }
        out.originals.push_back(std::move(o));
    }
    return out;
}

// Removes a temp folder on every early return; released once the folder is renamed into place.
struct TempFolder {
    fs::path path;
    ~TempFolder() {
        std::error_code ec;
        if (!path.empty()) fs::remove_all(path, ec);
    }
};

// The plan's own report rows: every Converted and Dropped item, and every unverified carry.
Status add_plan_entries(const StagePlan& plan, ConversionReport& report) {
    for (const StageItem& item : plan.items) {
        if (item.rule.empty()) continue;
        const RuleCode* rule = find_import_rule_code(item.rule);
        if (!rule) return stop("QI.STAGE.REPORT", "rule " + item.rule + " is not a reverse rule", hex16(item.pc.name));
        if (rule->step == Step::Same && rule->severity != Severity::Warning) continue;
        ConversionEntry e;
        e.step = rule->step;
        e.unverified = rule->step == Step::Same;
        e.rule = item.rule;
        e.family = std::string(family_name(item.family));
        e.subject = hex16(item.pc.name);
        e.type = item.pc.type;
        e.name = item.pc.name;
        e.reason = item.reason;
        e.severity = rule->severity;
        if (Status added = report.add(std::move(e)); !added.ok()) return added;
    }
    return {};
}

Status add_entries(std::span<const ConversionEntry> entries, ConversionReport& report) {
    for (const ConversionEntry& e : entries)
        if (Status added = report.add(e); !added.ok()) return added;
    return {};
}

// Win10 load-list stamps by type, from the PC twin's and parent's lists first, then every other PC list in hash
// order, until each wanted type is found.
std::unordered_map<u64, ArchiveStamp> pc_stamps(const fs::path& pc_corpus, const StagePlan& plan, const std::unordered_set<u64>& wanted) {
    std::unordered_map<u64, ArchiveStamp> found;
    const std::unordered_map<u64, fs::path> archives = archive_files(pc_corpus);
    std::string twin = plan.level_name;
    if (twin.ends_with("_lowspec")) twin.resize(twin.size() - std::string_view("_lowspec").size());
    std::vector<u64> order;
    for (const std::string& first : {twin, plan.pc_parent})
        if (!first.empty()) order.push_back(hash_of(first));
    std::vector<u64> rest;
    for (const auto& [name, path] : archives) rest.push_back(name);
    std::sort(rest.begin(), rest.end());
    order.insert(order.end(), rest.begin(), rest.end());
    for (u64 name : order) {
        if (found.size() == wanted.size()) break;
        const auto file = archives.find(name);
        if (file == archives.end()) continue;
        const std::optional<std::vector<u8>> bytes = read_file(file->second);
        const std::optional<ArchiveList> list = bytes ? decode_archive_list(*bytes) : std::nullopt;
        if (!list) continue;
        for (const ArchiveStamp& s : list->stamps)
            if (wanted.contains(s.type)) found.try_emplace(s.type, s);
    }
    return found;
}

// After the last entry of its type, else before the first entry of a signed-greater type (the engine groups
// entries by signed type).
void add_entry(std::vector<std::pair<u64, u64>>& entries, std::pair<u64, u64> entry) {
    const auto signed_less = [](u64 a, u64 b) { return static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b); };
    const auto last = std::find_if(entries.rbegin(), entries.rend(), [&](const auto& x) { return x.first == entry.first; });
    const auto at = last != entries.rend() ? last.base()
                                           : std::find_if(entries.begin(), entries.end(), [&](const auto& x) { return signed_less(entry.first, x.first); });
    entries.insert(at, entry);
}

class StreamingListPass final : public LevelPass {
public:
    std::string_view name() const noexcept override { return "streaming lists"; }
    Status run(const StagePlan& plan, StagedSet& set, const ReverseContext& ctx, ConversionReport&) const override {
        const u64 streaming = win10_type("CGTextureStreamingResource");
        for (const StageItem& item : plan.items) {
            if (item.action != StageAction::Convert || item.kind != ConvertKind::None || item.pc.type != streaming || !ctx.quest.has(item.quest))
                continue;
            const Result<std::vector<u8>> bytes = ctx.quest.read(item.quest);
            if (!bytes.ok()) return Status(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
            Result<std::vector<u8>> authored = codecs::author_model_texture_streaming(bytes.value());
            if (!authored.ok())
                return stop("QI.DECODE", "a Quest model's texture streaming list does not decode as a model list (" + first_code(authored.diagnostics()) + ")",
                            hex16(item.quest.name));
            set.files[item.pc] = StagedFile{item.pc, std::move(authored.value()), false};
        }
        return {};
    }
};

// Re-authors the level's list in Win10 terms: Win10 types, dropped rows removed, rows only the PC form has
// (a converter's split output) added, and each type's stamp taken from a PC list.
class LoadListPass final : public LevelPass {
public:
    std::string_view name() const noexcept override { return "load list"; }
    Status run(const StagePlan& plan, StagedSet& set, const ReverseContext& ctx, ConversionReport&) const override {
        const Win10Key list_key{win10_type("carchiveresource"), plan.level_hash};
        const auto staged = set.files.find(list_key);
        if (staged == set.files.end()) return stop("QI.STAGE.LOAD_LIST", "the level's load list was not staged", plan.quest_level);
        std::optional<ArchiveList> list = decode_archive_list(staged->second.bytes);
        if (!list) return stop("QI.DECODE", "the Quest load list does not decode", plan.quest_level);

        std::vector<std::pair<u64, u64>> entries;
        entries.reserve(list->entries.size());
        for (const auto& [type, name] : list->entries) {
            const AndroidKey       quest{type, name};
            const StageItem*       item = find_item(plan, quest);
            const std::optional<Win10Key> pc = to_win10(quest);
            if (!pc || (item && item->action == StageAction::Drop)) continue;
            entries.emplace_back(pc->type, pc->name);
        }
        std::vector<std::pair<u64, u64>> listed = entries;
        std::sort(listed.begin(), listed.end());
        std::set<u64>           dependency_types;   // ordered: the stamps must come out the same every run
        for (const auto& [key, file] : set.files) {
            if (key == list_key || std::binary_search(listed.begin(), listed.end(), std::pair{key.type, key.name})) continue;
            const std::optional<AndroidKey> quest = to_android(key);
            // The Quest form loads a planned file some other way, and so does PC, unless only a Quest dependency archive loads it.
            if (quest && find_item(plan, *quest)) {
                if (!std::binary_search(plan.dependency_loads.begin(), plan.dependency_loads.end(), *quest)) continue;
                dependency_types.insert(key.type);
            }
            add_entry(entries, {key.type, key.name});
        }
        // A dependency load the PC game ships elsewhere is not staged, so the files above never name it.
        for (const AndroidKey& quest : plan.dependency_loads) {
            const StageItem* item = find_item(plan, quest);
            if (!item || item->action != StageAction::PcShips) continue;
            const std::pair<u64, u64> entry{item->pc.type, item->pc.name};
            if (std::binary_search(listed.begin(), listed.end(), entry) || std::ranges::find(entries, entry) != entries.end()) continue;
            dependency_types.insert(entry.first);
            add_entry(entries, entry);
        }
        for (const Win10Key& key : set.loads) {
            const std::pair<u64, u64> entry{key.type, key.name};
            if (!std::binary_search(listed.begin(), listed.end(), entry) && std::ranges::find(entries, entry) == entries.end()) add_entry(entries, entry);
        }
        list->entries = std::move(entries);

        std::vector<ArchiveStamp> stamps;
        std::unordered_set<u64>   wanted;
        for (const ArchiveStamp& s : list->stamps) {
            const std::optional<Win10Key> pc = to_win10(AndroidKey{s.type, 0});
            if (!pc) continue;
            stamps.push_back(ArchiveStamp{pc->type, s.stamp, s.flag});
            wanted.insert(pc->type);
        }
        for (const Win10Key& key : set.loads)
            if (wanted.insert(key.type).second) stamps.push_back(ArchiveStamp{key.type, 0, 0});
        for (const u64 type : dependency_types)
            if (wanted.insert(type).second) stamps.push_back(ArchiveStamp{type, 0, 0});
        const std::unordered_map<u64, ArchiveStamp> pc = pc_stamps(ctx.pc_corpus, plan, wanted);
        for (ArchiveStamp& s : stamps)
            if (const auto it = pc.find(s.type); it != pc.end()) s = it->second;
        list->stamps = std::move(stamps);
        staged->second.bytes = encode_archive_list(*list);
        return {};
    }
};

class LevelInfoPass final : public LevelPass {
public:
    std::string_view name() const noexcept override { return "level info"; }
    Status run(const StagePlan& plan, StagedSet& set, const ReverseContext&, ConversionReport&) const override {
        const Win10Key key{win10_type("cgamelevelresource"), plan.level_hash};
        const std::optional<AndroidKey> quest = to_android(key);
        const StageItem* item = quest ? find_item(plan, *quest) : nullptr;
        if (item && item->action == StageAction::PcShips) return {};   // PC loads its own original, which names its PC parent
        const auto staged = set.files.find(key);
        if (staged == set.files.end()) return stop("QI.STAGE.LEVEL_INFO", "the level's level resource was not staged", plan.quest_level);
        std::vector<u8>& bytes = staged->second.bytes;
        if (bytes.size() < kParentOffset + sizeof(u64)) return stop("QI.DECODE", "the Quest level resource is too short for its parent", plan.quest_level);
        if (plan.pc_parent.empty()) return {};
        const u64 parent = hash_of(plan.pc_parent);
        std::memcpy(bytes.data() + kParentOffset, &parent, sizeof parent);
        return {};
    }
};

std::string row_text(u64 shaderset, u64 value) { return hex16(shaderset) + "/" + std::to_string(static_cast<u32>(value & 0xFFFFFFFFu)); }

// A model header's SGMeshShaderSet rows as CGInstancedModel::Load reads them: row +0 the shaderset, +16 the element,
// +20 its index into the material names. Found by the table walk alone, so a header model_load_facts refuses still
// has its rows, their materials and its lightmap.
struct ModelShadersetRow {
    u64                shaderset{};
    u32                element{};
    std::optional<u64> material;   // nullopt when the row's index is past the material names
};
struct ModelShadersetRows {
    std::size_t                    payload_offset{}, stride{};
    std::vector<ModelShadersetRow> rows;
    bool                           lit{};
    std::string                    refusal;   // why model_load_facts refuses the header; "" when it loads
};
constexpr std::size_t kModelLightmapOffset = 864;
constexpr std::size_t kModelRowElement = 16, kModelRowMaterial = 20;

std::optional<ModelShadersetRows> model_shaderset_rows(std::span<const u8> header) {
    const Result<std::vector<codecs::MeshTablePlacement>> tables = codecs::mesh_table_placements(header);
    if (!tables.ok()) return std::nullopt;
    const codecs::MeshTablePlacement* rows = nullptr;
    const codecs::MeshTablePlacement* names = nullptr;
    for (const codecs::MeshTablePlacement& t : tables.value()) {
        if (t.name == "meshshadersets") rows = &t;
        if (t.name == "materialnames") names = &t;
    }
    if (rows == nullptr || rows->stride < kModelRowMaterial + sizeof(u32)) return std::nullopt;
    const auto rd = [&](std::size_t at, auto value) {
        std::memcpy(&value, header.data() + at, sizeof value);
        return value;
    };
    ModelShadersetRows out;
    out.payload_offset = rows->payload_offset;
    out.stride = rows->stride;
    out.lit = rd(kModelLightmapOffset, u64{}) != codecs::kModelNoLightMap;
    for (std::size_t i = 0; i < rows->count; ++i) {
        const std::size_t at = rows->payload_offset + i * rows->stride;
        ModelShadersetRow& row = out.rows.emplace_back();
        row.shaderset = rd(at, u64{});
        row.element = rd(at + kModelRowElement, u32{});
        const u32 material = rd(at + kModelRowMaterial, u32{});
        if (names != nullptr && material < names->count) row.material = rd(names->payload_offset + std::size_t{material} * names->stride, u64{});
    }
    if (const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header); !facts.ok()) out.refusal = first_code(facts.diagnostics());
    return out;
}

}  // namespace

std::optional<std::vector<u64>> shaderset_site_keys(ShadersetSiteKind kind, std::span<const u8> bytes) {
    std::vector<u64> keys;
    switch (kind) {
    case ShadersetSiteKind::RunRows: {
        const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(bytes);
        if (!table.ok()) return std::nullopt;
        for (const codecs::KeyValue64& row : table.value().shadersets) keys.push_back(row.key);
        return keys;
    }
    case ShadersetSiteKind::ModelRows: {
        const std::optional<ModelShadersetRows> rows = model_shaderset_rows(bytes);
        if (!rows) return std::nullopt;
        for (const ModelShadersetRow& row : rows->rows) keys.push_back(row.shaderset);
        return keys;
    }
    case ShadersetSiteKind::SceneRows: {
        const Result<codecs::SceneResource> scene = codecs::decode_scene_resource(bytes);
        if (!scene.ok()) return std::nullopt;
        for (const codecs::SceneRecord<24>& record : scene.value().table_2888) {
            u64 key;
            std::memcpy(&key, record.data(), sizeof key);
            keys.push_back(key);
        }
        return keys;
    }
    }
    return std::nullopt;
}

std::vector<ShadersetRowLeft> shaderset_rows_left(const StagedSet& set, const std::unordered_set<u64>& shadersets) {
    std::vector<ShadersetRowLeft> left;
    if (shadersets.empty()) return left;
    std::array<bool, 256> low_byte{};
    for (const u64 key : shadersets) low_byte[key & 0xFFu] = true;
    for (const auto& [key, file] : set.files) {
        const auto site = std::ranges::find_if(kShadersetSites, [&](const ShadersetSite& s) { return key.type == win10_type(s.type); });
        if (site == std::end(kShadersetSites)) continue;
        if (const std::optional<std::vector<u64>> keys = shaderset_site_keys(site->kind, file.bytes)) {
            for (std::size_t r = 0; r < keys->size(); ++r)
                if (shadersets.contains((*keys)[r])) {
                    left.push_back({site->type, key.name, "row " + std::to_string(r), (*keys)[r]});
                    break;
                }
            continue;
        }
        const std::vector<u8>& bytes = file.bytes;
        for (std::size_t at = 0; at + sizeof(u64) <= bytes.size(); ++at) {
            if (!low_byte[bytes[at]]) continue;
            u64 value;
            std::memcpy(&value, bytes.data() + at, sizeof value);
            if (!shadersets.contains(value)) continue;
            left.push_back({site->type, key.name, "+" + std::to_string(at), value});
            break;
        }
    }
    return left;
}

namespace {

// QI2b: a PC row qualifies for a material when its stock materials share the material's pass and blend class, it
// reads baked lighting exactly when the drawing model is lit, and it takes the material's constants and texture inputs
// as a stock material's (material_constants_refusal). The vertex gate is per row: the row's vertex shader may read only
// what every draw on the row provides. The row the most stock materials draw wins; when the model's other rows read
// GI, the pick reads it with the same multiplier, as the bake requires.
// The PC game cannot load a Quest-only shaderset, so a site no row qualifies for takes a fallback, reported
// QI.MAT.FALLBACK: a row of its class that refuses its constants or textures, then a row of any class. Both keep the
// lighting and vertex gates. D3D11 reads an out-of-range constant or an unbound texture as 0, so a fallback draws wrong
// but loads; a vertex element the draw lacks fails its input layout, so that gate is never relaxed. A site still naming
// a Quest-only shaderset after the pass stops the stage (QI.MAT.QUEST_ROW_LEFT).
// A Quest-only shaderset is named at three draw sites, all taking that pick: a static-instance run row (a static model
// draws by the level's row), a model header's own SGMeshShaderSet row (a dynamic model draws by it; a static model's
// follows its run row), and a model scene's +2888 instance row (its mesh list's draws index it at +44 and +48..+60).
class ShadersetRetargetPass final : public LevelPass {
public:
    ShadersetRetargetPass(std::span<const codecs::MaterialFamily> rows, ShadersetSites sites) : rows_(rows), sites_(sites) {
        for (const codecs::MaterialFamily& f : rows_) any_class_[codecs::row_gi_slices(f.shaderset, f.element) != 0].push_back(&f);
        for (auto& lit_rows : any_class_) std::ranges::stable_sort(lit_rows, most_drawn);
    }
    std::string_view name() const noexcept override { return "shaderset retarget"; }

    Status run(const StagePlan& plan, StagedSet& set, const ReverseContext& ctx, ConversionReport& report) const override {
        const u64 shaderset_type = win10_type("CGShaderSetResource");
        std::unordered_set<u64> quest_only;
        for (const StageItem& item : plan.items)
            if (item.pc.type == shaderset_type && item.action == StageAction::Drop && item.rule == "QI.MAT.SHADERSET_QUEST") quest_only.insert(item.pc.name);
        const auto read = [&](std::string_view type, u64 name) -> std::optional<std::vector<u8>> {
            if (const auto staged = set.files.find(Win10Key{win10_type(type), name}); staged != set.files.end()) return staged->second.bytes;
            return read_file(ctx.pc_corpus / (std::string(type) + "Win10") / (hex16(name) + ".bin"));
        };
        const auto read_gpu = [&](std::string_view type, u64 name) -> std::optional<std::vector<u8>> {
            if (const auto staged = set.files.find(Win10Key{win10_gpu_type(type), name}); staged != set.files.end()) return staged->second.bytes;
            return read_file(ctx.pc_corpus / hex16(win10_gpu_type(type)) / (hex16(name) + ".bin"));
        };
        Status failed;
        const auto add = [&](std::string rule, u64 type, u64 name, std::string subject, std::string original, std::string replacement,
                             std::string reason) {
            const RuleCode* code = find_import_rule_code(rule);
            ConversionEntry e;
            e.step = code->step;
            e.severity = code->severity;
            e.rule = std::move(rule);
            e.family = std::string(family_name(Family::F6));
            e.subject = std::move(subject);
            e.type = type;
            e.name = name;
            e.original = std::move(original);
            e.replacement = std::move(replacement);
            e.reason = std::move(reason);
            if (Status s = report.add(std::move(e)); !s.ok() && failed.ok()) failed = std::move(s);
        };
        const auto miss = [&](u64 type, u64 name, const std::string& subject, u64 quest_set, u32 element, std::string reason) {
            add("QI.MAT.NO_PC_ROW", type, name, subject, "the Quest-only shaderset " + row_text(quest_set, element), "", std::move(reason));
        };
        // `unknown` says why the row's material or draws are not known ("" when both are); a pick made without them is a fallback.
        const auto choose = [&](u64 type, u64 name, const std::string& subject, u64 quest_set, u32 element, std::optional<u64> material, bool lit, u8 gi,
                                const DrawInputs& draws, std::string_view unknown) -> std::optional<Pick> {
            std::string            why;
            std::optional<Ranking> ranked;
            if (material) {
                if (const std::optional<std::vector<u8>> bytes = read("CGMaterialResource", *material)) ranked = ranking(*material, *bytes, lit);
                else why = "its material is neither staged nor in the PC game";
            }
            std::optional<Pick> pick;
            if (unknown.empty() || !stage_mutant_keep_quest_row()) pick = pick_row(ranked ? &*ranked : nullptr, lit, gi, draws, ctx.pc_corpus, why);
            if (pick) {
                if (!unknown.empty()) pick->fallback = joined(std::string(unknown), pick->fallback);
                return pick;
            }
            why = joined(std::string(unknown), why);
            miss(type, name, subject, quest_set, element, material ? "material " + hex16(*material) + ": " + why : why);
            return std::nullopt;
        };
        const u64 material_type = win10_type("CGMaterialResource");
        std::set<std::tuple<u64, u64, u32, u64, u32, bool>> announced;   // (reported name, Quest row, PC row, fallback)
        // Reported against the material when the row names one, else against its site.
        const auto adopt = [&](u64 type, u64 name, const std::string& subject, std::optional<u64> material, u64 quest_set, u32 element, const Pick& pick) {
            set.loads.insert(Win10Key{shaderset_type, pick.row.shaderset});   // PC shadersets have no gpu stream file
            const u64 reported = material.value_or(name);
            if (!announced.emplace(reported, quest_set, element, pick.row.shaderset, pick.row.element, !pick.fallback.empty()).second) return;
            add(pick.fallback.empty() ? "QI.MAT.PC_ROW" : "QI.MAT.FALLBACK", material ? material_type : type, reported,
                material ? "material " + hex16(*material) : subject, row_text(quest_set, element), row_text(pick.row.shaderset, pick.row.element), pick.fallback);
        };

        std::map<std::pair<u64, std::size_t>, PcRow> header_follows;   // (static model, row) -> the PC row its run row took
        std::set<std::pair<u64, std::size_t>>        run_reported;
        for (const ShadersetSite& site : kShadersetSites) {
            if (quest_only.empty() || !sites_.on(site.kind)) continue;
            Status s;
            switch (site.kind) {
            case ShadersetSiteKind::RunRows:
                s = retarget_run_rows(set, quest_only, ctx.pc_corpus, read, miss, choose, adopt, header_follows, run_reported);
                break;
            case ShadersetSiteKind::ModelRows: retarget_model_rows(set, quest_only, choose, adopt, header_follows, run_reported); break;
            case ShadersetSiteKind::SceneRows: s = retarget_scene_rows(set, quest_only, read, read_gpu, miss, choose, adopt); break;
            }
            if (!s.ok()) return s;
            if (!failed.ok()) return failed;
        }
        if (Status s = conform_materials(set, ctx, report); !s.ok()) return s;
        if (stage_mutant_skip_quest_row_check()) return {};
        for (const ShadersetRowLeft& l : shaderset_rows_left(set, quest_only))
            add("QI.MAT.QUEST_ROW_LEFT", win10_type(l.type), l.name, std::string(l.type) + " " + hex16(l.name), hex16(l.shaderset), l.where, "");
        return failed;
    }

private:
    using DrawInputs = std::vector<std::span<const codecs::MeshVertexElement>>;   // each draw's vertex elements

    // C3 material phase. Every staged material a static-instance run row or a dynamic header row draws must carry
    // what its PC row's stock materials carry (the export's check_materials). Per material, the families its pairs
    // name, most pairs first: a family the material already passes keeps it as it is; else the first family keeps the
    // key with the conformed bytes; every other family gets a conformed copy under a derived key. Models then name the
    // key their rows' family took. One pass over a sorted set; the postcondition reports each pair still refused.
    struct MaterialPair {
        u64 model{};
        u32 row{};
        u64 material{};
        u64 shaderset{};
        u32 element{};
        bool dynamic{};   // a dynamic header row: the export does not check it
    };
    using FamilyKey = std::pair<u64, u32>;

    static std::vector<MaterialPair> staged_material_pairs(const StagedSet& set) {
        const u64 material_type = win10_type("CGMaterialResource");
        const u64 model_type = win10_type("CGInstancedModelResource");
        const u64 table_type = win10_type("CGStaticInstanceResource");
        std::vector<std::span<const u8>> tables;
        for (auto it = set.files.lower_bound(Win10Key{table_type, 0}); it != set.files.end() && it->first.type == table_type; ++it) tables.push_back(it->second.bytes);
        // Staged headers only, as the export looks them up: a PC model names PC materials, which the stage never stages.
        const std::vector<codecs::DrawnMaterialRow> drawn = codecs::drawn_material_rows(tables, [&](u64 model) -> std::optional<std::span<const u8>> {
            const auto it = set.files.find(Win10Key{model_type, model});
            if (it == set.files.end()) return std::nullopt;
            return std::span<const u8>(it->second.bytes);
        });
        std::vector<MaterialPair> pairs;
        const auto staged = [&](u64 material) { return set.files.contains(Win10Key{material_type, material}); };
        for (const codecs::DrawnMaterialRow& d : drawn)
            if (staged(d.material)) pairs.push_back({d.model, d.row, d.material, d.shaderset, d.element});
        // A dynamic model draws by its own header rows (a CInstanceModelCR row places it, not a run row).
        for (auto it = set.files.lower_bound(Win10Key{model_type, 0}); it != set.files.end() && it->first.type == model_type; ++it) {
            const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(it->second.bytes);
            if (!facts.ok() || !facts.value().dynamic_instanced) continue;
            const codecs::ModelLoadFacts& f = facts.value();
            for (std::size_t r = 0; r < f.shaderset_rows.size() && r < f.shaderset_materials.size(); ++r)
                if (f.shaderset_materials[r] < f.materials.size() && staged(f.materials[f.shaderset_materials[r]]))
                    pairs.push_back({it->first.name, u32(r), f.materials[f.shaderset_materials[r]], f.shaderset_rows[r].first, f.shaderset_rows[r].second, true});
        }
        return pairs;
    }

    static std::string conform_reason(const codecs::ConformLoss& l) {
        char bits[11];
        std::snprintf(bits, sizeof bits, "0x%X", l.row_free_bits);
        std::string why = "kept " + std::to_string(l.carried) + " constants (" + std::to_string(l.refused_unknown) + " not on the row, " +
                          std::to_string(l.refused_size) + " of another size, " + std::to_string(l.refused_toggle) + " switches, " +
                          std::to_string(l.refused_range) + " out of range); flag word " + (l.flags_from_row ? "from the row" : "unchanged") +
                          ", own bits " + bits + " kept";
        if (!l.moved_inputs.empty()) why += "; " + std::to_string(l.moved_inputs.size()) + " textures moved by role";
        if (l.stand_in_inputs > 0) why += "; " + std::to_string(l.stand_in_inputs) + " row inputs take the row's stand-in textures";
        return why;
    }

    Status conform_materials(StagedSet& set, const ReverseContext& ctx, ConversionReport& report) const {
        const u64 material_type = win10_type("CGMaterialResource");
        Status failed;
        const auto add = [&](std::string rule, Family family, u64 type, u64 name, std::string subject, std::string original, std::string replacement,
                             std::string reason) {
            const RuleCode* code = find_import_rule_code(rule);
            ConversionEntry e;
            e.step = code->step;
            e.severity = code->severity;
            e.rule = std::move(rule);
            e.family = std::string(family_name(family));
            e.subject = std::move(subject);
            e.type = type;
            e.name = name;
            e.original = std::move(original);
            e.replacement = std::move(replacement);
            e.reason = std::move(reason);
            if (Status s = report.add(std::move(e)); !s.ok() && failed.ok()) failed = std::move(s);
        };
        const auto material_subject = [](u64 m) { return "material " + hex16(m); };
        const auto decode = [](std::span<const u8> bytes, codecs::MaterialReader& reader, std::string& error) {
            return reader.decode(std::vector<u8>(bytes.begin(), bytes.end()), error);
        };

        std::vector<MaterialPair> pairs = staged_material_pairs(set);
        std::map<u64, std::map<FamilyKey, u64>> key_of;   // material -> family -> the key its rows on that family name
        std::map<u64, FamilyKey>                keeper;   // material -> the family its own key's bytes are for
        if (!stage_mutant_no_material_conform()) {
            std::map<u64, std::map<FamilyKey, std::size_t>> counts;
            for (const MaterialPair& p : pairs) ++counts[p.material][{p.shaderset, p.element}];
            std::map<u64, codecs::MaterialResource> originals;
            // Builds M's bytes for family f: under M's own key when no family holds it yet, else as a copy (a variant).
            const auto conform_onto = [&](u64 material, FamilyKey f) -> std::optional<u64> {
                const codecs::MaterialFamily* family = family_of(f.first, f.second);
                if (!family) return std::nullopt;
                const codecs::MaterialResource& own = originals.at(material);
                Result<codecs::MaterialConform> conformed = codecs::conform_material_to_family(own, *family);
                if (!conformed.ok()) return std::nullopt;   // the postcondition reports it
                std::vector<u8> bytes = codecs::encode_material_resource(conformed.value().resource);
                const codecs::ConformLoss& loss = conformed.value().loss;
                u64 key = material;
                if (keeper.contains(material)) {
                    const std::string base = "questx-d3b/" + hex16(material) + "/" + hex16(f.first) + "/" + std::to_string(f.second);
                    key = hash_of(base);
                    for (u32 salt = 1; set.files.contains(Win10Key{material_type, key}) || fs::exists(ctx.pc_corpus / "CGMaterialResourceWin10" / (hex16(key) + ".bin"));
                         ++salt)
                        key = hash_of(base + "/" + std::to_string(salt));
                    set.files[Win10Key{material_type, key}] = StagedFile{Win10Key{material_type, key}, std::move(bytes), false};
                    add("QI.MAT.VARIANT", Family::F6, material_type, material, material_subject(material), hex16(key), row_text(f.first, f.second), conform_reason(loss));
                } else {
                    set.files.at(Win10Key{material_type, material}).bytes = std::move(bytes);
                    keeper.emplace(material, f);
                    add("QI.MAT.CONFORM", Family::F6, material_type, material, material_subject(material), "", row_text(f.first, f.second), conform_reason(loss));
                }
                key_of[material][f] = key;
                if (!loss.lost_inputs.empty()) {
                    std::string lost;
                    for (const u64 input : loss.lost_inputs) {
                        const u64* texture = own.find_texture(input);
                        lost += (lost.empty() ? "" : ", ") + hex16(input) + " (texture " + (texture ? hex16(*texture) : std::string("none")) + ")";
                    }
                    add("QI.MAT.TEXTURE_LOST", Family::F6, material_type, key, material_subject(key), std::to_string(loss.lost_inputs.size()), row_text(f.first, f.second),
                        "lost " + lost);
                }
                return key;
            };
            for (const auto& [material, by_family] : counts) {
                std::vector<std::pair<FamilyKey, std::size_t>> families(by_family.begin(), by_family.end());
                std::ranges::stable_sort(families, [](const auto& a, const auto& b) { return a.second > b.second; });   // ties stay (shaderset, element)
                codecs::MaterialReader reader;
                std::string            error;
                if (!decode(set.files.at(Win10Key{material_type, material}).bytes, reader, error)) continue;   // the postcondition reports it
                const codecs::MaterialResource& own = originals.emplace(material, reader.resource()).first->second;
                for (const auto& [f, count] : families) {
                    const codecs::MaterialFamily* family = family_of(f.first, f.second);
                    if (family && !stage_mutant_conform_all() && !codecs::material_constants_refusal(own, *family)) {
                        key_of[material][f] = material;
                        keeper.try_emplace(material, f);
                    }
                }
                for (const auto& [f, count] : families)
                    if (!key_of[material].contains(f)) (void)conform_onto(material, f);
            }
            if (Status s = repoint_models(set, pairs, key_of, add); !s.ok()) return s;
            if (Status s = retarget_scene_materials(set, keeper, key_of, conform_onto, add); !s.ok()) return s;
        }
        if (!failed.ok()) return failed;

        // Postcondition, over the final set: each pair the export checks passes.
        std::set<std::tuple<u64, u64, u32>> left;
        for (const MaterialPair& p : staged_material_pairs(set)) {
            if (left.contains({p.material, p.shaderset, p.element})) continue;
            const codecs::MaterialFamily* family = family_of(p.shaderset, p.element);
            codecs::MaterialReader        reader;
            std::string                   why;
            if (!family && p.dynamic) why = "the movable row has no stock material family in the editor's catalog, so the material is left as converted";
            else if (!family) why = "no stock material is drawn with that row";
            else if (!decode(set.files.at(Win10Key{material_type, p.material}).bytes, reader, why)) why = "it does not read back (" + why + ")";
            else if (const std::optional<codecs::MaterialRefusal> r = codecs::material_constants_refusal(reader.resource(), *family)) why = r->code + ": " + r->message;
            else continue;
            left.emplace(p.material, p.shaderset, p.element);
            add("QI.MAT.CONFORM_LEFT", Family::F6, material_type, p.material, material_subject(p.material), "", row_text(p.shaderset, p.element),
                "model " + hex16(p.model) + " row " + std::to_string(p.row) + ": " + why);
        }
        return failed;
    }

    // Each model's header material k names the key its rows' family took. One key for every row using k: entry k is
    // renamed in place. Rows using k that took different keys: the model is re-authored with a slot per row (T2); a
    // header that loads is never turned into boxes (Rev 3a), so a refused T2 leaves the rows to the postcondition.
    template <class Add>
    Status repoint_models(StagedSet& set, const std::vector<MaterialPair>& pairs, const std::map<u64, std::map<FamilyKey, u64>>& key_of, const Add& add) const {
        const u64 model_type = win10_type("CGInstancedModelResource");
        const u64 model_gpu_type = win10_gpu_type("CGInstancedModelResource");
        constexpr std::size_t kMaterialNamesSlot = 10;   // mesh_encoder.cpp kSlotMaterialNames
        std::map<u64, std::map<u32, u64>> row_key;      // model -> header row -> key (first family met wins)
        for (const MaterialPair& p : pairs) {
            const auto m = key_of.find(p.material);
            if (m == key_of.end()) continue;
            const auto k = m->second.find({p.shaderset, p.element});
            if (k != m->second.end()) row_key[p.model].try_emplace(p.row, k->second);
        }
        for (const auto& [model, rows] : row_key) {
            StagedFile&                          header = set.files.at(Win10Key{model_type, model});
            const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header.bytes);
            if (!facts.ok()) continue;
            const codecs::ModelLoadFacts& f = facts.value();
            std::map<u32, std::set<u64>> keys_of_slot;
            for (const auto& [row, key] : rows)
                if (row < f.shaderset_materials.size()) keys_of_slot[f.shaderset_materials[row]].insert(key);
            const bool split = std::ranges::any_of(keys_of_slot, [](const auto& s) { return s.second.size() > 1; });
            if (!split) {
                const Result<std::vector<codecs::MeshTablePlacement>> tables = codecs::mesh_table_placements(header.bytes);
                if (!tables.ok() || tables.value().size() <= kMaterialNamesSlot) continue;
                const codecs::MeshTablePlacement& names = tables.value()[kMaterialNamesSlot];
                for (const auto& [slot, keys] : keys_of_slot) {
                    const std::size_t at = names.payload_offset + std::size_t(slot) * names.stride;
                    if (slot >= names.count || names.stride < sizeof(u64) || at + sizeof(u64) > header.bytes.size()) continue;
                    const u64 key = *keys.begin();
                    std::memcpy(header.bytes.data() + at, &key, sizeof key);
                }
                continue;
            }
            const auto gpu = set.files.find(Win10Key{model_gpu_type, model});
            if (gpu == set.files.end() || f.dynamic_instanced) continue;   // the postcondition reports the rows
            codecs::ModelConformInput in;
            in.header = header.bytes;
            in.gpu = gpu->second.bytes;
            bool known = true;   // a row with no material of its own cannot be given a slot
            for (std::size_t r = 0; r < f.shaderset_materials.size(); ++r) {
                const auto taken = rows.find(u32(r));
                if (taken != rows.end()) in.row_materials.push_back(taken->second);
                else if (f.shaderset_materials[r] < f.materials.size()) in.row_materials.push_back(f.materials[f.shaderset_materials[r]]);
                else known = false;
            }
            if (!known) continue;
            Result<codecs::ModelConversion> converted = codecs::convert_model(in);
            if (!converted.ok() || converted.value().tier != codecs::ModelTier::Reauthor) continue;
            const Result<codecs::ModelLoadFacts> after = codecs::model_load_facts(converted.value().files.header);
            if (!after.ok() || after.value().shadersets != f.shadersets) continue;
            std::string lost = converted.value().lost.empty() ? std::string("nothing dropped") : converted.value().lost;
            header.bytes = std::move(converted.value().files.header);
            gpu->second.bytes = std::move(converted.value().files.gpu);
            add("QI.MODEL.REAUTHOR", Family::F5, model_type, model, "model " + hex16(model), "", "",
                "one material slot per shaderset row, as its rows' PC rows take different copies of a material; " + lost);
        }
        return {};
    }

    // Step 5 (F6): a scene +2888 record draws its material on the row it names, which the export never checks. M3
    // found +20 indexing the scene's +2832 symbols and selecting the +8 material on every PC record (2612/2612), so a
    // record whose row is not the one the material's key is for names that row's copy in both fields. A record that
    // cannot (no copy for its row, or +20 not selecting +8) stays and is reported QI.MAT.SCENE_ROW.
    template <class ConformOnto, class Add>
    Status retarget_scene_materials(StagedSet& set, const std::map<u64, FamilyKey>& keeper, std::map<u64, std::map<FamilyKey, u64>>& key_of,
                                    const ConformOnto& conform_onto, const Add& add) const {
        const u64 material_type = win10_type("CGMaterialResource");
        const u64 scene_type = win10_type("CGSceneResource");
        std::vector<u64> scenes;
        for (auto it = set.files.lower_bound(Win10Key{scene_type, 0}); it != set.files.end() && it->first.type == scene_type; ++it) scenes.push_back(it->first.name);
        std::set<std::tuple<u64, u64, u32>> reported;
        for (const u64 name : scenes) {
            Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(set.files.at(Win10Key{scene_type, name}).bytes);
            if (!decoded.ok()) continue;
            codecs::SceneResource& scene = decoded.value();
            bool changed = false;
            for (codecs::SceneRecord<24>& record : scene.table_2888) {
                u64 shaderset, material;
                u32 element, index;
                std::memcpy(&shaderset, record.data(), sizeof shaderset);
                std::memcpy(&material, record.data() + 8, sizeof material);
                std::memcpy(&element, record.data() + 16, sizeof element);
                std::memcpy(&index, record.data() + 20, sizeof index);
                const FamilyKey f{shaderset, element};
                const auto kept = keeper.find(material);
                if (kept == keeper.end() || kept->second == f) continue;
                const auto known = key_of[material].find(f);
                const std::optional<u64> key = known != key_of[material].end() ? std::optional(known->second) : conform_onto(material, f);
                if (!key || index >= scene.symbols_2832.size() || scene.symbols_2832[index] != material) {
                    if (reported.emplace(material, shaderset, element).second)
                        add("QI.MAT.SCENE_ROW", Family::F6, material_type, material, "material " + hex16(material), row_text(kept->second.first, kept->second.second),
                            row_text(shaderset, element), "");
                    continue;
                }
                if (*key == material) continue;
                const auto entry = std::ranges::find(scene.symbols_2832, *key);
                const u32  at = u32(entry - scene.symbols_2832.begin());
                if (entry == scene.symbols_2832.end()) scene.symbols_2832.push_back(*key);
                std::memcpy(record.data() + 8, &*key, sizeof(u64));
                std::memcpy(record.data() + 20, &at, sizeof at);
                changed = true;
            }
            if (!changed) continue;
            Result<std::vector<u8>> encoded = codecs::encode_scene_resource(scene);
            if (!encoded.ok()) return stop("QI.DECODE", "a scene with retargeted materials does not encode (" + first_code(encoded.diagnostics()) + ")", hex16(name));
            set.files.at(Win10Key{scene_type, name}).bytes = std::move(encoded.value());
        }
        return {};
    }
    struct PcRow {
        u64 shaderset{};
        u32 element{};
    };
    struct Pick {
        PcRow       row;
        std::string fallback;   // why the row is a fallback (QI.MAT.FALLBACK); "" for a qualifying row (QI.MAT.PC_ROW)
    };
    struct Ranking {
        std::vector<const codecs::MaterialFamily*> rows;       // qualifying PC rows, best first
        std::vector<const codecs::MaterialFamily*> fallback;   // of its class and lighting but refusing its constants or textures, best first
        std::string                                 why;        // when none qualifies
    };
    struct RankingSlot {
        std::vector<u8> bytes;
        Ranking         ranking;
    };
    enum class VertexFit { Fits, Unreadable, LacksInput };

    static bool most_drawn(const codecs::MaterialFamily* a, const codecs::MaterialFamily* b) { return a->stock_materials > b->stock_materials; }
    static std::string joined(std::string a, const std::string& b) { return a.empty() ? b : b.empty() ? a : a + "; " + b; }

    // Per model shaderset row, the vertex elements of each draw on it.
    static std::vector<DrawInputs> model_draw_inputs(const codecs::MeshResource& res, std::size_t rows) {
        std::vector<DrawInputs> draws(rows);
        for (const codecs::MeshRow& m : res.meshes) {
            if (m.vertex_buffer >= res.vertex_buffers.size()) continue;
            for (u32 d = m.draw_first; d < m.draw_first + m.draw_count && d < res.draws.size(); ++d)
                if (res.draws[d].shaderset_index < rows) draws[res.draws[d].shaderset_index].push_back(res.vertex_buffers[m.vertex_buffer].elements);
        }
        return draws;
    }

    template <class Read, class Miss, class Choose, class Adopt>
    Status retarget_run_rows(StagedSet& set, const std::unordered_set<u64>& quest_only, const fs::path& corpus, const Read& read, const Miss& miss,
                             const Choose& choose, const Adopt& adopt, std::map<std::pair<u64, std::size_t>, PcRow>& header_follows,
                             std::set<std::pair<u64, std::size_t>>& run_reported) const {
        const u64 model_type = win10_type("CGInstancedModelResource");
        for (auto& [key, file] : set.files) {
            if (key.type != win10_type("CGStaticInstanceResource")) continue;
            Result<codecs::StaticInstanceResource> decoded = codecs::decode_static_instance_resource(file.bytes);
            if (!decoded.ok()) return stop("QI.DECODE", "a static-instance table does not decode", hex16(key.name));
            codecs::StaticInstanceResource& table = decoded.value();
            std::map<std::size_t, codecs::KeyValue64> moved;   // table row -> the PC row it takes
            for (const codecs::StaticInstanceAsset& asset : table.assets) {
                if (u64{asset.first_shaderset} + asset.shaderset_row_count > table.shadersets.size()) continue;
                const std::span<const codecs::KeyValue64> run(table.shadersets.data() + asset.first_shaderset, asset.shaderset_row_count);
                if (std::ranges::none_of(run, [&](const codecs::KeyValue64& r) { return quest_only.contains(r.key); })) continue;
                const std::string subject = "model " + hex16(asset.model);
                const auto element_of = [](const codecs::KeyValue64& r) { return static_cast<u32>(r.value & 0xFFFFFFFFu); };

                const std::optional<std::vector<u8>> header = read("CGInstancedModelResource", asset.model);
                const std::optional<ModelShadersetRows> model_rows = header ? model_shaderset_rows(*header) : std::nullopt;
                codecs::MeshResourceReader mesh;
                std::string error;
                const bool draws_known = model_rows && model_rows->refusal.empty() && mesh.decode_header(*header, error);
                const std::string_view unknown = !header ? "its model is neither staged nor in the PC game" : !draws_known ? "its model header does not decode" : "";
                const std::vector<DrawInputs> draws = draws_known ? model_draw_inputs(mesh.resource(), run.size()) : std::vector<DrawInputs>(run.size());
                u8 model_gi = 0;
                for (const codecs::KeyValue64& row : run)
                    if (!quest_only.contains(row.key) && (model_gi = codecs::row_gi_slices(row.key, element_of(row))) != 0) break;
                const bool lit = asset.lightmap_page != codecs::kNoLightmapPage;

                for (std::size_t i = 0; i < run.size(); ++i) {
                    const codecs::KeyValue64 row = run[i];
                    if (!quest_only.contains(row.key)) continue;
                    std::optional<u64> material;
                    std::string_view   row_unknown = unknown;
                    if (model_rows && i < model_rows->rows.size() && model_rows->rows[i].material)
                        material = model_rows->rows[i].material;
                    else if (row_unknown.empty())
                        row_unknown = "its model names no material for the row";
                    const std::optional<Pick> pick = choose(model_type, asset.model, subject, row.key, element_of(row), material, lit, model_gi, draws[i], row_unknown);
                    if (!pick) {
                        run_reported.emplace(asset.model, i);
                        continue;
                    }
                    const codecs::KeyValue64 pc_row{pick->row.shaderset, (row.value & ~u64{0xFFFFFFFFu}) | pick->row.element};
                    const std::size_t at = std::size_t{asset.first_shaderset} + i;
                    if (const auto [it, fresh] = moved.try_emplace(at, pc_row); !fresh && (it->second.key != pc_row.key || it->second.value != pc_row.value)) {
                        std::string why = "another model shares the run row and takes the PC row " + row_text(it->second.key, it->second.value);
                        if (stage_mutant_keep_quest_row()) {
                            miss(model_type, asset.model, subject, row.key, element_of(row), std::move(why));
                            run_reported.emplace(asset.model, i);
                            continue;
                        }
                        const PcRow taken{it->second.key, element_of(it->second)};
                        if (vertex_fit(taken.shaderset, taken.element, draws[i], corpus) != VertexFit::Fits)
                            why += ", whose vertex shader is unreadable or reads an element one of this model's draws lacks";
                        header_follows.try_emplace({asset.model, i}, taken);
                        adopt(model_type, asset.model, subject, std::nullopt, row.key, element_of(row), Pick{taken, std::move(why)});
                        continue;
                    }
                    header_follows.try_emplace({asset.model, i}, pick->row);
                    adopt(model_type, asset.model, subject, material, row.key, element_of(row), *pick);
                }
            }
            if (moved.empty()) continue;
            for (const auto& [at, pc_row] : moved) table.shadersets[at] = pc_row;
            Result<std::vector<u8>> encoded = codecs::encode_static_instance_resource(table);
            if (!encoded.ok()) return stop("QI.DECODE", "a retargeted static-instance table does not encode (" + first_code(encoded.diagnostics()) + ")", hex16(key.name));
            file.bytes = std::move(encoded.value());
        }
        return {};
    }

    // A header row is patched in place: +0 the shaderset, +16 the element. A static model's row follows its run row;
    // any other row takes its own pick from what the header says, a refused header's included (its draws are then
    // unknown, so the pick is a fallback). A header whose rows table is not found is left to QUEST_ROW_LEFT.
    template <class Choose, class Adopt>
    void retarget_model_rows(StagedSet& set, const std::unordered_set<u64>& quest_only, const Choose& choose, const Adopt& adopt,
                             const std::map<std::pair<u64, std::size_t>, PcRow>& header_follows,
                             const std::set<std::pair<u64, std::size_t>>& run_reported) const {
        const u64 model_type = win10_type("CGInstancedModelResource");
        for (auto& [key, file] : set.files) {
            if (key.type != model_type) continue;
            const std::optional<ModelShadersetRows> model = model_shaderset_rows(file.bytes);
            if (!model || std::ranges::none_of(model->rows, [&](const ModelShadersetRow& r) { return quest_only.contains(r.shaderset); })) continue;
            const std::string subject = "model " + hex16(key.name);
            codecs::MeshResourceReader mesh;
            std::string error;
            const bool draws_known = model->refusal.empty() && mesh.decode_header(file.bytes, error);
            const std::string unknown = !model->refusal.empty() ? "its model header does not decode (" + model->refusal + ")"
                                        : draws_known           ? std::string()
                                                                : "its model header does not decode";
            const std::size_t n = model->rows.size();
            const std::vector<DrawInputs> draws = draws_known ? model_draw_inputs(mesh.resource(), n) : std::vector<DrawInputs>(n);
            u8 gi = 0;
            for (const ModelShadersetRow& r : model->rows)
                if (!quest_only.contains(r.shaderset) && (gi = codecs::row_gi_slices(r.shaderset, r.element)) != 0) break;

            for (std::size_t i = 0; i < n; ++i) {
                const ModelShadersetRow& quest = model->rows[i];
                if (!quest_only.contains(quest.shaderset)) continue;
                PcRow pc;
                if (const auto follows = header_follows.find({key.name, i}); follows != header_follows.end()) {
                    pc = follows->second;
                } else if (run_reported.contains({key.name, i})) {
                    continue;
                } else {
                    const std::string_view row_unknown = !unknown.empty() ? std::string_view(unknown)
                                                         : !quest.material ? std::string_view("its model names no material for the row")
                                                                           : std::string_view();
                    const std::optional<Pick> pick =
                        choose(model_type, key.name, subject, quest.shaderset, quest.element, quest.material, model->lit, gi, draws[i], row_unknown);
                    if (!pick) continue;
                    adopt(model_type, key.name, subject, quest.material, quest.shaderset, quest.element, *pick);
                    pc = pick->row;
                }
                u8* row = file.bytes.data() + model->payload_offset + i * model->stride;
                std::memcpy(row, &pc.shaderset, sizeof pc.shaderset);
                std::memcpy(row + kModelRowElement, &pc.element, sizeof pc.element);
            }
        }
    }

    // The scene of a mesh list shares its name. Its +2888 row is {shaderset +0, material +8, element +16, material row +20}.
    template <class Read, class ReadGpu, class Miss, class Choose, class Adopt>
    Status retarget_scene_rows(StagedSet& set, const std::unordered_set<u64>& quest_only, const Read& read, const ReadGpu& read_gpu, const Miss& miss,
                               const Choose& choose, const Adopt& adopt) const {
        const u64 list_type = win10_type("CGMeshListResource");
        const auto field = [](const codecs::SceneRecord<24>& r, std::size_t at, auto value) {
            std::memcpy(&value, r.data() + at, sizeof value);
            return value;
        };
        for (auto& [key, file] : set.files) {
            if (key.type != win10_type("CGSceneResource")) continue;
            Result<codecs::SceneResource> decoded = codecs::decode_scene_resource(file.bytes);
            if (!decoded.ok()) continue;
            codecs::SceneResource& scene = decoded.value();
            const std::size_t n = scene.table_2888.size();
            std::vector<bool> quest(n);
            for (std::size_t r = 0; r < n; ++r) quest[r] = quest_only.contains(field(scene.table_2888[r], 0, u64{}));
            if (std::ranges::find(quest, true) == quest.end()) continue;
            const std::string subject = "mesh list " + hex16(key.name);
            if (const Result<std::vector<u8>> again = codecs::encode_scene_resource(scene); !again.ok() || again.value() != file.bytes) {
                for (std::size_t r = 0; r < n; ++r)
                    if (quest[r])
                        miss(list_type, key.name, subject, field(scene.table_2888[r], 0, u64{}), field(scene.table_2888[r], 16, u32{}),
                             "its scene does not re-encode byte for byte");
                continue;
            }
            const std::optional<std::vector<u8>> header = read("CGMeshListResource", key.name);
            const std::optional<std::vector<u8>> gpu = header ? read_gpu("CGMeshListResource", key.name) : std::nullopt;
            codecs::MeshListReader list;
            std::string error;
            std::string unknown;   // why the rows' draws are not known
            if (!header || !gpu) unknown = "its mesh list is neither staged nor in the PC game";
            else if (!list.decode(*header, *gpu, error)) unknown = "its mesh list does not decode (" + error + ")";
            std::vector<std::vector<codecs::MeshVertexElement>> elements;   // per vertex buffer; the draws below view them
            std::vector<DrawInputs> draws(n);
            std::vector<bool>       lit(n);
            std::vector<u8>         gi(n);
            if (unknown.empty()) {
                const codecs::MeshListResource& res = list.resource();
                elements.resize(res.vertex_buffers.size());   // the same eight bytes
                for (std::size_t b = 0; b < res.vertex_buffers.size(); ++b)
                    for (const codecs::MeshListVertexElement& e : res.vertex_buffers[b].elements)
                        elements[b].push_back({e.usage, e.offset, e.type, e.components, e.usage_index, e.bytes, e.stream, e.step});
                const auto each_row = [&](const codecs::MeshListRow& m, auto&& visit) {
                    for (u32 d = m.draw_first; d < m.draw_first + m.draw_count && d < res.draws.size(); ++d) {
                        if (res.draws[d].shaderset_index < n) visit(res.draws[d].shaderset_index);
                        for (const u32 extra : res.draws[d].shaderset_extra)
                            if (extra < n) visit(extra);
                    }
                };
                for (const codecs::MeshListRow& m : res.meshes) {
                    if (m.vertex_buffer >= elements.size()) continue;
                    u8 mesh_gi = 0;
                    each_row(m, [&](u32 r) {
                        if (!quest[r] && mesh_gi == 0) mesh_gi = codecs::row_gi_slices(field(scene.table_2888[r], 0, u64{}), field(scene.table_2888[r], 16, u32{}));
                    });
                    each_row(m, [&](u32 r) {
                        draws[r].push_back(elements[m.vertex_buffer]);
                        if (m.lightmap_page != 0xFFFFFFFFu) lit[r] = true;
                        if (gi[r] == 0) gi[r] = mesh_gi;
                    });
                }
            }
            bool changed = false;
            for (std::size_t r = 0; r < n; ++r) {
                if (!quest[r]) continue;
                codecs::SceneRecord<24>& record = scene.table_2888[r];
                const u64 quest_set = field(record, 0, u64{});
                const u32 element = field(record, 16, u32{});
                const u64 material = field(record, 8, u64{});
                const std::string_view row_unknown = !unknown.empty()   ? std::string_view(unknown)
                                                     : draws[r].empty() ? std::string_view("no draw of its mesh list uses the row")
                                                                        : std::string_view();
                const std::optional<Pick> pick = choose(list_type, key.name, subject, quest_set, element, material, lit[r], gi[r], draws[r], row_unknown);
                if (!pick) continue;
                adopt(list_type, key.name, subject, material, quest_set, element, *pick);
                std::memcpy(record.data(), &pick->row.shaderset, sizeof pick->row.shaderset);
                std::memcpy(record.data() + 16, &pick->row.element, sizeof pick->row.element);
                changed = true;
            }
            if (!changed) continue;
            Result<std::vector<u8>> encoded = codecs::encode_scene_resource(scene);
            if (!encoded.ok()) return stop("QI.DECODE", "a retargeted scene does not encode (" + first_code(encoded.diagnostics()) + ")", hex16(key.name));
            file.bytes = std::move(encoded.value());
        }
        return {};
    }

    VertexFit vertex_fit(u64 shaderset, u32 element, const DrawInputs& draws, const fs::path& corpus) const {
        const std::optional<std::vector<codecs::VertexInputElement>> reads = vs_reads(shaderset, element, corpus);
        if (!reads) return VertexFit::Unreadable;
        const bool lacks =
            std::ranges::any_of(draws, [&](std::span<const codecs::MeshVertexElement> e) { return codecs::first_missing_input(*reads, e).has_value(); });
        return lacks ? VertexFit::LacksInput : VertexFit::Fits;
    }

    // The rungs, best first: a qualifying row of the material's class (`ranked`), a row of its class that refuses its
    // constants or textures, then the most-drawn row of any class. `why` holds, on entry, why `ranked` is null and, on a
    // miss, why no row fits.
    std::optional<Pick> pick_row(const Ranking* ranked, bool lit, u8 gi, const DrawInputs& draws, const fs::path& corpus, std::string& why) const {
        bool gi_differs = false, vs_lacks = false;
        const auto first_fit = [&](std::span<const codecs::MaterialFamily* const> rows) -> const codecs::MaterialFamily* {
            for (const codecs::MaterialFamily* f : rows) {
                if (gi != 0 && codecs::row_gi_slices(f->shaderset, f->element) != gi) {
                    gi_differs = true;
                    continue;
                }
                const VertexFit fit = vertex_fit(f->shaderset, f->element, draws, corpus);
                if (fit == VertexFit::Fits) return f;
                if (fit == VertexFit::LacksInput) vs_lacks = true;
            }
            return nullptr;
        };
        const auto gated = [&](const std::string& rows) {
            return vs_lacks     ? "every PC row " + rows + "reads a vertex element one of its draws lacks"
                   : gi_differs ? "no PC row " + rows + "reads baked lighting as its other rows do"
                                : "no PC row " + rows + "has a readable vertex shader";
        };
        const auto pick_of = [](const codecs::MaterialFamily* f, std::string fallback) { return Pick{{f->shaderset, f->element}, std::move(fallback)}; };
        if (ranked) {
            if (const codecs::MaterialFamily* f = first_fit(ranked->rows)) return pick_of(f, {});
            why = ranked->rows.empty() ? ranked->why : gated("of its class ");
            if (stage_mutant_keep_quest_row()) return std::nullopt;
            if (const codecs::MaterialFamily* f = first_fit(ranked->fallback))
                return pick_of(f, ranked->rows.empty() ? why : why + "; the fallback row refuses its constants or textures");
        } else if (stage_mutant_keep_quest_row()) {
            return std::nullopt;
        }
        const std::vector<const codecs::MaterialFamily*>& any = any_class_[lit ? 1 : 0];
        if (const codecs::MaterialFamily* f = first_fit(any)) return pick_of(f, joined(why, "the fallback is the most-drawn PC row of any class its lighting and draws allow"));
        why = joined(why, any.empty() ? (lit ? "no PC row reads baked lighting" : "every PC row reads baked lighting") : gated(""));
        return std::nullopt;
    }

    Ranking rank(const std::vector<u8>& bytes, bool lit) const {
        codecs::MaterialReader reader;
        std::string            error;
        if (!reader.decode(bytes, error)) return {{}, {}, "it does not decode as a PC material (" + error + ")"};
        const codecs::MaterialResource& m = reader.resource();
        const u16   cls = codecs::convert_class_bit(m.material_type, m.blend_mode);
        std::size_t of_class = 0, gi_match = 0;
        std::string refusal;
        Ranking     r;
        for (const codecs::MaterialFamily& f : rows_) {
            if ((codecs::row_convert_classes(f.shaderset, f.element) & cls) == 0) continue;
            ++of_class;
            if ((codecs::row_gi_slices(f.shaderset, f.element) != 0) != lit) continue;
            ++gi_match;
            if (const std::optional<codecs::MaterialRefusal> no = codecs::material_constants_refusal(m, f)) {
                if (refusal.empty()) refusal = no->message;
                r.fallback.push_back(&f);
                continue;
            }
            r.rows.push_back(&f);
        }
        std::ranges::stable_sort(r.rows, most_drawn);
        std::ranges::stable_sort(r.fallback, most_drawn);
        if (r.rows.empty())
            r.why = of_class == 0  ? "no PC row draws its pass and blend class"
                    : gi_match == 0 ? (lit ? "no PC row of its class reads baked lighting" : "every PC row of its class reads baked lighting, which the model has none of")
                                    : "every PC row of its class refuses its constants or textures (" + refusal + ")";
        return r;
    }

    // Keyed by name; the bytes are compared, so another source's material of the same name is ranked afresh.
    Ranking ranking(u64 material, const std::vector<u8>& bytes, bool lit) const {
        std::lock_guard lock(mutex_);
        RankingSlot& slot = rankings_[{material, lit}];
        if (slot.bytes != bytes || (slot.ranking.rows.empty() && slot.ranking.why.empty())) slot = RankingSlot{bytes, rank(bytes, lit)};
        return slot.ranking;
    }

    std::optional<std::vector<codecs::VertexInputElement>> vs_reads(u64 shaderset, u32 element, const fs::path& corpus) const {
        std::lock_guard lock(mutex_);
        if (corpus != vs_corpus_) {
            vs_.clear();
            vs_corpus_ = corpus;
        }
        const std::pair<u64, u32> key{shaderset, element};
        if (const auto it = vs_.find(key); it != vs_.end()) return it->second;
        std::optional<std::vector<codecs::VertexInputElement>> reads;
        if (const std::optional<std::vector<u8>> bytes = read_file(corpus / "CGShaderSetResourceWin10" / (hex16(shaderset) + ".bin")))
            if (Result<std::vector<codecs::VertexInputElement>> sig = codecs::vs_input_signature(*bytes, element); sig.ok()) reads = std::move(sig.value());
        return vs_.emplace(key, std::move(reads)).first->second;
    }

    std::span<const codecs::MaterialFamily>                                         rows_;
    std::array<std::vector<const codecs::MaterialFamily*>, 2>                       any_class_;   // [reads baked lighting], most drawn first
    mutable std::mutex                                                              mutex_;
    mutable std::map<std::pair<u64, bool>, RankingSlot>                             rankings_;
    mutable fs::path                                                                vs_corpus_;
    mutable std::map<std::pair<u64, u32>, std::optional<std::vector<codecs::VertexInputElement>>> vs_;
    ShadersetSites                                                                  sites_;
};

}  // namespace

std::unique_ptr<LevelPass> make_shaderset_retarget_pass(std::span<const codecs::MaterialFamily> pc_rows, ShadersetSites sites) {
    return std::make_unique<ShadersetRetargetPass>(pc_rows, sites);
}
std::unique_ptr<LevelPass> make_shaderset_retarget_pass() { return make_shaderset_retarget_pass(codecs::material_families()); }
std::unique_ptr<LevelPass> make_streaming_list_pass() { return std::make_unique<StreamingListPass>(); }
std::unique_ptr<LevelPass> make_load_list_pass() { return std::make_unique<LoadListPass>(); }
std::unique_ptr<LevelPass> make_level_info_pass() { return std::make_unique<LevelInfoPass>(); }

std::optional<ArchiveList> decode_archive_list(std::span<const u8> bytes) {
    std::size_t at = 0;
    const auto take = [&](void* out, std::size_t n) {
        if (bytes.size() - at < n) return false;
        std::memcpy(out, bytes.data() + at, n);
        at += n;
        return true;
    };
    ArchiveList list;
    u32         count = 0;
    if (!take(&count, 4) || u64{count} * 8 > bytes.size() - at) return std::nullopt;
    list.dependencies.resize(count);
    for (u64& d : list.dependencies) take(&d, 8);
    if (!take(&count, 4) || u64{count} * 16 > bytes.size() - at) return std::nullopt;
    list.entries.resize(count);
    for (auto& [type, name] : list.entries) {
        take(&type, 8);
        take(&name, 8);
    }
    if (!take(&count, 4) || u64{count} * 16 > bytes.size() - at) return std::nullopt;
    list.stamps.resize(count);
    for (ArchiveStamp& s : list.stamps) {
        take(&s.type, 8);
        take(&s.stamp, 4);
        take(&s.flag, 4);
    }
    if (!take(&list.trailer, 4) || at != bytes.size()) return std::nullopt;
    return list;
}

std::vector<u8> encode_archive_list(const ArchiveList& list) {
    std::vector<u8> out;
    out.reserve(4 + list.dependencies.size() * 8 + 4 + list.entries.size() * 16 + 4 + list.stamps.size() * 16 + 4);
    put(out, static_cast<u32>(list.dependencies.size()));
    for (u64 d : list.dependencies) put(out, d);
    put(out, static_cast<u32>(list.entries.size()));
    for (const auto& [type, name] : list.entries) {
        put(out, type);
        put(out, name);
    }
    put(out, static_cast<u32>(list.stamps.size()));
    for (const ArchiveStamp& s : list.stamps) {
        put(out, s.type);
        put(out, s.stamp);
        put(out, s.flag);
    }
    put(out, list.trailer);
    return out;
}

bool stage_path_contained(const fs::path& root, const fs::path& path) {
    std::error_code ec;
    const fs::path r = fs::weakly_canonical(root, ec);
    if (ec) return false;
    const fs::path p = fs::weakly_canonical(path, ec);
    if (ec) return false;
    auto [ri, pi] = std::mismatch(r.begin(), r.end(), p.begin(), p.end());
    if (ri != r.end()) return false;
    for (; pi != p.end(); ++pi)
        if (!pi->empty()) return true;
    return false;
}

Result<StagedLevel> stage_quest_level(const StagePlan& plan, const ReverseContext& ctx, const ReverseRegistry& registry, ConversionReport& report) {
    std::array<std::size_t, std::size_t(ConvertKind::kCount)> unbuilt{};
    std::size_t                                               absent = 0;
    for (const StageItem& item : plan.items) {
        if (!copied_or_converted(item)) continue;
        if (item.kind != ConvertKind::None && !registry.converters[std::size_t(item.kind)]) ++unbuilt[std::size_t(item.kind)];
        if (!ctx.quest.has(item.quest)) ++absent;
    }
    std::vector<Diagnostic> not_built;
    for (std::size_t k = 0; k < unbuilt.size(); ++k)
        if (unbuilt[k])
            not_built.push_back(stop_diag("QI.NOT_BUILT", std::to_string(unbuilt[k]) + " files need the " + std::string(kind_name(ConvertKind(k))) +
                                                              " converter, which is not built yet",
                                          plan.quest_level));
    if (!not_built.empty()) {
        for (const Diagnostic& d : not_built) report.hard_stop(d);
        return Result<StagedLevel>(std::move(not_built));
    }

    const fs::path cache = ctx.cache_dir.empty() ? app_data_root() / "cache" : ctx.cache_dir;
    const fs::path root = cache / "quest_stage" / hex16(manifest_set_hash(ctx.quest)) / hex16(plan.level_hash) / hex16(stage_version(plan, registry));
    if (!stage_path_contained(cache, root)) return blocking<StagedLevel>("QUEST.STAGE.PATH", "the stage folder resolves outside the app cache", path_utf8(root));

    const auto finish = [&](StageFiles files, bool reused) -> Result<StagedLevel> {
        if (Status s = add_plan_entries(plan, report); !s.ok()) return Result<StagedLevel>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        if (Status s = add_entries(files.entries, report); !s.ok()) return Result<StagedLevel>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        Result<StagedLevel> out(StagedLevel{root, std::move(files.originals), reused, pending_stage_textures(root).size()});
        if (absent)
            out.add(Diagnostic{Severity::Warning, "QI.REF.MISSING", std::to_string(absent) + " planned files are absent from the Quest source and are not staged",
                               plan.quest_level, {}});
        return out;
    };
    std::error_code ec;
    if (fs::is_regular_file(root / kDoneFile, ec)) {
        if (!ctx.defer_texture_encode && !pending_stage_textures(root).empty())
            if (Status s = finish_stage_textures(root, ctx.quest, ctx.cache_dir, ctx.progress); !s.ok())
                return Result<StagedLevel>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        Result<StageFiles> files = read_stage(root);
        if (!files.ok()) return Result<StagedLevel>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));
        return finish(std::move(files.value()), true);
    }
    if (fs::exists(root, ec)) fs::remove_all(root, ec);   // a folder without its done file was never renamed into place
    std::optional<QuestTextureCache> own_textures;
    ReverseContext                   job_ctx = ctx;
    if (!job_ctx.texture_cache) job_ctx.texture_cache = &own_textures.emplace(cache / "quest_textures");

    struct Job {
        const StageItem*        item;
        const ReverseConverter* convert;   // nullptr: copied under its PC key
    };
    struct Output {
        std::optional<Result<std::vector<StagedFile>>> files;
        std::vector<u8>                                quest_bytes;   // kept only when an output keeps its native original
        ConversionReport                               report;
    };
    std::vector<Job> jobs;
    for (const StageItem& item : plan.items) {
        if (!copied_or_converted(item) || !ctx.quest.has(item.quest)) continue;
        jobs.push_back(Job{&item, item.kind == ConvertKind::None ? nullptr : &registry.converters[std::size_t(item.kind)]});
    }
    std::vector<Output>      outputs(jobs.size());
    std::atomic<std::size_t> next{0};
    StageProgress* const     progress   = ctx.progress;
    const auto               is_texture = [](const Job& job) {
        return job.item->kind == ConvertKind::Texture || job.item->kind == ConvertKind::TexturePack;
    };
    if (progress) progress->textures_total = u32(std::ranges::count_if(jobs, is_texture));
    const auto cancelled = [&] { return progress && progress->cancel.load(std::memory_order_relaxed); };
    const auto work = [&] {
        for (std::size_t i; !cancelled() && (i = next.fetch_add(1)) < jobs.size();) {
            const Job& job = jobs[i];
            Output&    out = outputs[i];
            try {
                Result<std::vector<u8>> bytes = ctx.quest.read(job.item->quest);
                if (!bytes.ok()) {
                    out.files.emplace(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                } else if (!job.convert) {
                    out.files.emplace(std::vector<StagedFile>{StagedFile{job.item->pc, std::move(bytes.value()), false}});
                } else {
                    out.files.emplace((*job.convert)(*job.item, bytes.value(), job_ctx, out.report));
                    const bool keeps = out.files->has_value() &&
                                       std::ranges::any_of(out.files->value(), [](const StagedFile& f) { return f.keep_native_original; });
                    if (keeps) out.quest_bytes = std::move(bytes.value());
                }
            } catch (const std::exception& e) {
                out.files.emplace(std::vector<Diagnostic>{stop_diag("QI.CONVERT.FAILED", e.what(), hex16(job.item->quest.name))});
            }
            if (progress && is_texture(job)) progress->textures_done.fetch_add(1, std::memory_order_relaxed);
        }
    };
    run_on_workers(unsigned(jobs.size()), [&](unsigned, unsigned) { work(); });
    if (cancelled())
        return blocking<StagedLevel>(std::string(kStageCancelledCode), "the open was cancelled before its files were staged", plan.quest_level);

    StagedSet                        set;
    ConversionReport                 own;   // converter and pass entries, persisted with the stage
    std::vector<Diagnostic>          stops;
    std::set<Win10Key>               converted;
    std::vector<std::pair<Win10Key, std::size_t>> keep;   // staged key, job index
    for (std::size_t i = 0; i < jobs.size(); ++i) {
        Output& out = outputs[i];
        if (Status s = add_entries(out.report.entries(), own); !s.ok()) stops.insert(stops.end(), s.diagnostics().begin(), s.diagnostics().end());
        stops.insert(stops.end(), out.report.hard_stops().begin(), out.report.hard_stops().end());
        if (!out.files->ok()) {
            for (const Diagnostic& d : out.files->diagnostics())
                if (d.severity == Severity::Blocking) stops.push_back(d);
            continue;
        }
        const bool by_converter = jobs[i].convert != nullptr;
        for (StagedFile& f : out.files->value()) {
            const auto [it, inserted] = set.files.try_emplace(f.pc);
            if (!inserted) {
                // A converter's output (a CPU row's gpu stream) replaces a raw copy of the same key.
                if (!by_converter && converted.contains(f.pc)) continue;
                if (by_converter == converted.contains(f.pc) && it->second.bytes != f.bytes) {
                    stops.push_back(stop_diag("QI.STAGE.DUPLICATE", "two converters write different bytes for one PC file", hex16(f.pc.name)));
                    continue;
                }
            }
            if (by_converter) converted.insert(f.pc);
            if (f.keep_native_original) keep.emplace_back(f.pc, i);
            it->second = std::move(f);
        }
    }
    if (stops.empty()) {
        for (const auto& pass : registry.passes) {
            Status s = pass->run(plan, set, ctx, own);
            if (s.ok()) continue;
            for (const Diagnostic& d : s.diagnostics())
                if (d.severity == Severity::Blocking) stops.push_back(d);
            break;
        }
    }
    stops.insert(stops.end(), own.hard_stops().begin(), own.hard_stops().end());
    if (!stops.empty()) {
        for (const Diagnostic& d : stops) report.hard_stop(d);
        return Result<StagedLevel>(std::move(stops));
    }
    for (const auto& [key, job] : keep) {
        const std::optional<std::array<u8, 32>> sha = sha256_of(set.files.at(key).bytes);
        if (!sha) return blocking<StagedLevel>("QUEST.STAGE.WRITE", "a staged file's sha256 could not be computed", hex16(key.name));
        set.originals.push_back(NativeOriginal{key, *sha, jobs[job].item->quest, outputs[job].quest_bytes});
    }

    static std::atomic<u32> counter{0};
    fs::create_directories(root.parent_path(), ec);
    TempFolder temp{root.parent_path() / (path_utf8(root.filename()) + ".tmp" + std::to_string(::_getpid()) + "_" + std::to_string(counter++))};
    fs::remove_all(temp.path, ec);
    if (!fs::create_directory(temp.path, ec)) return blocking<StagedLevel>("QUEST.STAGE.WRITE", "the stage temp folder could not be made", path_utf8(temp.path));
    if (Status s = write_stage(temp.path, set, std::vector<ConversionEntry>(own.entries().begin(), own.entries().end())); !s.ok())
        return Result<StagedLevel>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    fs::rename(temp.path, root, ec);
    if (ec) {
        // A concurrent stage of the same inputs won the rename: reuse its folder.
        if (fs::is_regular_file(root / kDoneFile)) {
            Result<StageFiles> files = read_stage(root);
            if (!files.ok()) return Result<StagedLevel>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));
            return finish(std::move(files.value()), true);
        }
        return blocking<StagedLevel>("QUEST.STAGE.WRITE", "the stage folder could not be renamed into place (" + ec.message() + ")", path_utf8(root));
    }
    temp.path.clear();
    return finish(StageFiles{std::move(set.originals), std::vector<ConversionEntry>(own.entries().begin(), own.entries().end())}, false);
}

namespace {

std::mutex& stage_turn(const fs::path& root) {
    static std::mutex                                                   guard;
    static std::unordered_map<std::string, std::unique_ptr<std::mutex>> turns;
    std::error_code       ec;
    const fs::path        key = fs::weakly_canonical(root, ec);
    const std::lock_guard lock(guard);
    std::unique_ptr<std::mutex>& turn = turns[path_utf8(ec ? root : key)];
    if (!turn) turn = std::make_unique<std::mutex>();
    return *turn;
}

// A reader holding the target open makes the rename fail for a moment, so it retries for about a second.
bool replace_file(const fs::path& temp, const fs::path& target, std::span<const u8> bytes) {
    if (!write_bytes(temp, bytes)) return false;
    std::error_code ec;
    for (int attempt = 0; attempt < 50; ++attempt) {
        fs::rename(temp, target, ec);
        if (!ec) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    fs::remove(temp, ec);
    return false;
}

std::atomic<u32> g_finish_counter{0};

}  // namespace

Result<std::vector<NativeOriginal>> read_stage_natives(const fs::path& stage_root) {
    Result<StageFiles> files = read_stage(stage_root);
    if (!files.has_value()) return Result<std::vector<NativeOriginal>>(std::vector<Diagnostic>(files.diagnostics().begin(), files.diagnostics().end()));
    return Result<std::vector<NativeOriginal>>(std::move(files.value().originals));
}

std::vector<u64> pending_stage_textures(const fs::path& stage_root) {
    std::vector<u64>                     names;
    const std::optional<std::vector<u8>> bytes = read_file(stage_root / kPendingTexturesFile);
    if (!bytes) return names;
    const std::string text(bytes->begin(), bytes->end());
    for (std::string_view line : split_lines(text))
        if (const std::optional<u64> name = parse_hex(line)) names.push_back(*name);
    std::ranges::sort(names);
    return names;
}

bool write_pending_stage_textures(const fs::path& stage_root, std::span<const u64> names) {
    std::error_code ec;
    const fs::path  list = stage_root / kPendingTexturesFile;
    if (names.empty()) {
        fs::remove(list, ec);
        return !ec;
    }
    std::string text;
    for (const u64 name : names) text += hex16(name) + '\n';
    const fs::path temp = stage_root / (std::string(kPendingTexturesFile) + ".tmp" + std::to_string(::_getpid()));
    if (!write_text(temp, text)) return false;
    fs::rename(temp, list, ec);
    if (!ec) return true;
    std::error_code ignored;
    fs::remove(temp, ignored);
    return false;
}

Status finish_stage_textures(const fs::path& stage_root, const QuestSource& source, const fs::path& cache_dir, StageProgress* progress,
                             const StageTextureFinished& finished) {
    const std::lock_guard  turn(stage_turn(stage_root));
    const std::vector<u64> names = pending_stage_textures(stage_root);
    if (progress) {
        progress->textures_done  = 0;
        progress->textures_total = u32(names.size());
    }
    if (names.empty()) return {};
    QuestTextureCache textures(cache_dir.empty() ? fs::path{} : cache_dir / "quest_textures");
    std::error_code ec;
    // Beside the stage, not in it: a save mirrors the stage folder whole.
    TempFolder temp{stage_root.parent_path() / (path_utf8(stage_root.filename()) + ".finish" + std::to_string(::_getpid()) + "_" +
                                                std::to_string(g_finish_counter++))};
    fs::remove_all(temp.path, ec);
    if (!fs::create_directory(temp.path, ec)) return stop("QUEST.STAGE.WRITE", "the texture finish folder could not be made", path_utf8(temp.path));

    std::vector<Diagnostic>  refused(names.size());
    std::vector<u8>          placed(names.size(), 0);
    std::atomic<std::size_t> next{0};
    const auto cancelled = [&] { return progress && progress->cancel.load(std::memory_order_relaxed); };
    const auto work      = [&] {
        for (std::size_t i; !cancelled() && (i = next.fetch_add(1)) < names.size();) {
            const u64 name = names[i];
            try {
                const std::optional<AndroidKey> key   = to_android(Win10Key{kPcTextureType, name});
                Result<std::vector<u8>>         bytes = key ? source.read(*key)
                                                            : blocking<std::vector<u8>>("QUEST.TEXTURE.UNSUPPORTED", "the texture has no Quest key", hex16(name));
                Result<std::vector<StagedFile>> files =
                    bytes.ok() ? stage_texture_files(source, &textures, name, bytes.value(), false)
                               : Result<std::vector<StagedFile>>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
                if (!files.ok()) {
                    refused[i] = files.diagnostics().empty() ? stop_diag("QUEST.TEXTURE.UNSUPPORTED", "the texture did not convert", hex16(name))
                                                             : files.diagnostics().front();
                } else {
                    bool written = true;
                    for (const StagedFile& f : files.value())
                        written = written && replace_file(temp.path / (hex16(f.pc.type) + "_" + hex16(f.pc.name)),
                                                          stage_root / type_folder(f.pc.type) / (hex16(f.pc.name) + ".bin"), f.bytes);
                    if (written) {
                        placed[i] = 1;
                        if (finished) finished(name, files.value());
                    } else {
                        refused[i] = stop_diag("QUEST.STAGE.WRITE", "a finished texture could not replace its stand-in", hex16(name));
                    }
                }
            } catch (const std::exception& e) {
                refused[i] = stop_diag("QI.CONVERT.FAILED", e.what(), hex16(name));
            }
            if (progress) progress->textures_done.fetch_add(1, std::memory_order_relaxed);
        }
    };
    run_on_workers(unsigned(names.size()), [&](unsigned, unsigned) { work(); });

    std::vector<u64> left;
    Status           status;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (placed[i]) continue;
        left.push_back(names[i]);
        if (!refused[i].code.empty()) status.add(refused[i]);
    }
    if (!write_pending_stage_textures(stage_root, left))
        status.add(stop_diag("QUEST.STAGE.WRITE", "the stage's pending texture list could not be written", path_utf8(stage_root)));
    if (status.ok() && !left.empty())
        status.add(stop_diag(std::string(kStageCancelledCode), std::to_string(left.size()) + " textures are left uncompressed: the encode was cancelled",
                             path_utf8(stage_root)));
    return status;
}

StageTextureEncoder::StageTextureEncoder(fs::path stage_root, const QuestSource& source, fs::path cache_dir, StageTextureFinished finished)
    : root_(std::move(stage_root)) {
    std::promise<Status> promise;
    result_ = promise.get_future().share();
    thread_ = std::jthread([this, &source, cache_dir = std::move(cache_dir), finished = std::move(finished), promise = std::move(promise)]() mutable {
        Status status;
        try {
            status = finish_stage_textures(root_, source, cache_dir, &progress_, finished);
        } catch (const std::exception& e) {
            status.add(stop_diag("QI.CONVERT.FAILED", e.what(), path_utf8(root_)));
        }
        promise.set_value(std::move(status));
    });
}

StageTextureEncoder::~StageTextureEncoder() { cancel(); }

bool StageTextureEncoder::done() const { return result_.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }

Status StageTextureEncoder::wait() const { return result_.get(); }

void set_stage_mutant_keep_quest_row(bool on) noexcept { g_keep_quest_row = on; }
bool stage_mutant_keep_quest_row() noexcept { return g_keep_quest_row; }
void set_stage_mutant_no_material_conform(bool on) noexcept { g_no_material_conform = on; }
bool stage_mutant_no_material_conform() noexcept { return g_no_material_conform; }
void set_stage_mutant_conform_all(bool on) noexcept { g_conform_all = on; }
bool stage_mutant_conform_all() noexcept { return g_conform_all; }
void set_stage_mutant_no_movable_family(bool on) noexcept { g_no_movable_family = on; }
bool stage_mutant_no_movable_family() noexcept { return g_no_movable_family; }
void set_stage_mutant_skip_quest_row_check(bool on) noexcept { g_skip_quest_row_check = on; }
bool stage_mutant_skip_quest_row_check() noexcept { return g_skip_quest_row_check; }

}  // namespace echo::quest
