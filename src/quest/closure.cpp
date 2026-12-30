#include <echo/foundation/primitives.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/row_source.hpp>
#include "row_source_extract.hpp"
#include <echo/foundation/work_counters.hpp>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_set>

namespace echo::quest {
namespace fs = std::filesystem;
namespace {

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

u64 win10_hash(std::string_view type_name) { return hash_of(std::string(type_name) + "Win10"); }

const u64 kModel = win10_hash("CGInstancedModelResource");
const u64 kMeshList = win10_hash("CGMeshListResource");
const u64 kMaterial = win10_hash("CGMaterialResource");
const u64 kTexture = win10_hash("cgtextureresource");
const u64 kShaderset = win10_hash("CGShaderSetResource");
const u64 kWalked[] = {kModel, kMeshList, kMaterial, kTexture, kShaderset};

bool is_shader(u64 type) {
    static const std::unordered_set<u64> shaders = {
        kShaderset, hash_of("CGShaderSetResourceWin10gpu"), win10_hash("CGStandaloneShaderResource"),
        hash_of("CGStandaloneShaderResourceWin10gpu")};
    return shaders.contains(type);
}
bool is_sound_bank(u64 type) {
    static const u64 bank = win10_hash("CWWiseSoundBankResource");
    return type == bank;
}

std::vector<Diagnostic> blocking(std::string code, std::string message, std::string subject) {
    return {Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}};
}

std::string hex16(u64 v) {
    char buf[20];
    std::snprintf(buf, sizeof buf, "%016llX", static_cast<unsigned long long>(v));
    return buf;
}

u64 hash_of_stem(std::string_view stem) {
    if (stem.starts_with("0x") || stem.starts_with("0X")) {
        u64                    value = 0;
        const std::string_view digits = stem.substr(2);
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, 16);
        if (ec == std::errc{} && end == digits.data() + digits.size()) return value;
    }
    return hash_of(stem);
}

bool is_manifest_folder(std::string_view name) {
    return name.size() == 16 && std::all_of(name.begin(), name.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

std::optional<u64> target_type(u64 win10_type) {
    if (auto t = platform::retype(win10_type, platform::Platform::Android)) return t;
    return platform::retype_sidecar(win10_type, platform::Platform::Android);
}

std::string type_label(u64 win10_type) {
    for (const auto* swaps : {&platform::type_swaps, &platform::sidecar_swaps}) {
        for (const platform::TypeSwap& s : (*swaps)()) {
            if (s.win10 == win10_type) return std::string(s.name);
        }
    }
    return hex16(win10_type);
}

// The code a PC-only asset of `family` takes; empty when the family has no candidate, which the caller turns
// into the NO_RULE hard stop.
std::string_view carry_rule(Family family, const AssetKey& key, bool material_retargets, const CarryRules& rules) {
    switch (family) {
        case Family::F1: return "QS.F1.RETYPE";
        case Family::F2: return "QS.F2.ENGINE_CARRY";
        case Family::F3: return "QS.F3.COMBAT_CARRY";
        case Family::F4: return "QS.F4.SCRIPT_MODULE";
        case Family::F5: return "QS.F5.RETYPE";
        case Family::F5s: return "QS.STATIC.AS_DYNAMIC";   // until triage T-1 proves the static-instance layout
        case Family::F6:
            if (is_shader(key.first)) return rules.retarget_shaders ? "QS.MAT.PC_SHADER" : "";
            return material_retargets ? "QS.MAT.NEAREST" : "QS.F6.MATERIAL";
        case Family::F7: return "QS.F7.ASTC";
        case Family::F8: return "QS.F8.LIGHTING";
        case Family::F9: return "QS.F9.KEPT";
        case Family::F10: return "QS.F10.RETYPE";
        case Family::F11: return "QS.F11.PHYSICS";
        case Family::F12: return "QS.F12.CANVAS";
        case Family::F13:
            if (!is_sound_bank(key.first)) return "QS.F13.STOCK_SWAP";
            if (std::ranges::find(rules.project_banks, key.second) != rules.project_banks.end() && !perf::mutant("project-bank-silent"))
                return "QS.AUDIO.PROJECT_SOUND";
            if (rules.nearest_bank && rules.nearest_bank(key)) return "QS.AUDIO.NEAREST_BANK";
            return "QS.AUDIO.SILENT";
        case Family::F14: return "QS.ANIM.CARRY_PC";   // a PC-only animset or skeleton has no twin to swap
        case Family::F15: return "QS.F15.REBUILT";
        case Family::F16: return "";
    }
    return "";
}

CarryOutcome outcome_of(Step step) {
    switch (step) {
        case Step::Same: return CarryOutcome::Same;
        case Step::Converted: return CarryOutcome::Converted;
        case Step::Dropped: return CarryOutcome::Dropped;
        case Step::Override: break;
    }
    return CarryOutcome::Converted;
}

}  // namespace

Result<std::unique_ptr<AssetGraph>> AssetGraph::load(const fs::path& extract_root, platform::Platform platform) {
    using Out = std::unique_ptr<AssetGraph>;
    std::error_code ec;
    if (!fs::is_directory(extract_root, ec)) {
        return Result<Out>(blocking("QUEST.CORPUS.MISSING", "the stock extract folder does not exist", echo::path_utf8(extract_root)));
    }
    std::vector<fs::path> manifests;
    for (const fs::directory_entry& d : fs::directory_iterator(extract_root, ec)) {
        if (d.is_directory(ec) && is_manifest_folder(echo::path_utf8(d.path().filename()))) manifests.push_back(d.path());
    }
    if (manifests.empty()) manifests.push_back(extract_root);
    detail::sort_manifests_main_first(manifests);

    std::unordered_map<u64, u64> win10_of_folder;
    for (u64 type : kWalked) {
        const std::optional<u64> folder = platform == platform::Platform::Win10 ? std::optional<u64>(type) : target_type(type);
        if (folder) win10_of_folder.emplace(*folder, type);
    }

    auto graph = std::unique_ptr<AssetGraph>(new AssetGraph());
    for (const fs::path& manifest : manifests) {
        for (const fs::directory_entry& d : fs::directory_iterator(manifest, ec)) {
            const auto type = win10_of_folder.find(hash_of_stem(echo::path_utf8(d.path().filename())));
            if (type == win10_of_folder.end() || !d.is_directory(ec)) continue;
            for (const fs::directory_entry& f : fs::directory_iterator(d.path(), ec)) {
                const u64 name = hash_of_stem(echo::path_utf8(f.path().stem()));
                if (graph->files_.try_emplace({type->second, name}, f.path()).second) graph->types_of_name_[name].push_back(type->second);
            }
        }
    }
    if (graph->files_.empty()) {
        return Result<Out>(blocking("QUEST.CORPUS.MISSING", "the stock extract holds no model, material, texture or shaderset files",
                                   echo::path_utf8(extract_root)));
    }
    return Result<Out>(std::move(graph));
}

Result<std::unique_ptr<AssetGraph>> AssetGraph::load(std::shared_ptr<const RowSource> rows) {
    using Out = std::unique_ptr<AssetGraph>;
    if (!rows) return Result<Out>(blocking("QUEST.CORPUS.MISSING", "no stock rows to walk", ""));
    const platform::Platform platform = rows->platform();
    auto graph = std::unique_ptr<AssetGraph>(new AssetGraph());
    for (u64 type : kWalked) {
        const std::optional<u64> source_type = platform == platform::Platform::Win10 ? std::optional<u64>(type) : target_type(type);
        if (!source_type) continue;
        graph->row_type_.emplace(type, *source_type);
        for (u64 name : rows->names_of(*source_type)) {
            if (graph->files_.try_emplace({type, name}).second) graph->types_of_name_[name].push_back(type);
        }
    }
    if (graph->files_.empty()) {
        return Result<Out>(blocking("QUEST.CORPUS.MISSING", "the stock rows hold no model, material, texture or shaderset", ""));
    }
    graph->rows_ = std::move(rows);
    return Result<Out>(std::move(graph));
}

std::optional<std::vector<u8>> AssetGraph::read(const AssetKey& key) const {
    const auto file = files_.find(key);
    if (file == files_.end()) return std::nullopt;
    if (rows_) {
        Result<std::vector<u8>> bytes = rows_->read(row_type_.at(key.first), key.second);
        if (!bytes.ok()) return std::nullopt;
        return std::move(bytes.value());
    }
    std::ifstream in(file->second, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::optional<std::vector<u8>> AssetGraph::read_sidecar(const AssetKey& key, u64 sidecar_type) const {
    const auto file = files_.find(key);
    if (file == files_.end()) return std::nullopt;
    if (rows_) {
        Result<std::vector<u8>> bytes = rows_->read(sidecar_type, key.second);
        if (!bytes.ok()) return std::nullopt;
        return std::move(bytes.value());
    }
    // An extract keeps a sidecar in its own "0x<type>" folder beside the main file's type folder.
    char folder[24];
    std::snprintf(folder, sizeof folder, "0x%016llX", static_cast<unsigned long long>(sidecar_type));
    std::ifstream in(file->second.parent_path().parent_path() / folder / file->second.filename(), std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

bool AssetGraph::walks(u64 win10_type) noexcept { return std::find(std::begin(kWalked), std::end(kWalked), win10_type) != std::end(kWalked); }

bool AssetGraph::contains(const AssetKey& key) const noexcept { return files_.contains(key); }

const fs::path* AssetGraph::path(const AssetKey& key) const noexcept {
    const auto it = files_.find(key);
    return it == files_.end() || rows_ ? nullptr : &it->second;
}

std::vector<u64> AssetGraph::names_of(u64 win10_type) const {
    std::vector<u64> out;
    for (const auto& [key, path] : files_) {
        if (key.first == win10_type) out.push_back(key.second);
    }
    std::sort(out.begin(), out.end());
    return out;
}

const std::vector<AssetKey>& AssetGraph::references(const AssetKey& key) const {
    {
        std::lock_guard lock(memo_mutex_);
        if (const auto it = memo_.find(key); it != memo_.end()) return it->second;
    }
    std::vector<AssetKey> refs;
    // A texture file is pixels: scanning it would only find chance matches.
    if (const std::optional<std::vector<u8>> file = key.first != kTexture ? read(key) : std::nullopt) {
        const std::vector<u8>& bytes = *file;
        std::unordered_set<u64> seen;
        for (std::size_t i = 0; i + 8 <= bytes.size(); ++i) {
            u64 v;
            std::memcpy(&v, bytes.data() + i, 8);
            if (v == 0 || v == ~0ull) continue;
            const auto types = types_of_name_.find(v);
            if (types == types_of_name_.end() || !seen.insert(v).second) continue;
            for (u64 type : types->second) {
                if (AssetKey{type, v} != key) refs.emplace_back(type, v);
            }
        }
        std::sort(refs.begin(), refs.end());
    }
    std::lock_guard lock(memo_mutex_);
    return memo_.try_emplace(key, std::move(refs)).first->second;
}

std::vector<AssetKey> AssetGraph::closure(const AssetKey& root, const CarryRules& rules) const {
    std::unordered_set<AssetKey, AssetKeyHash> reached{root};
    std::vector<AssetKey>                      frontier{root};
    while (!frontier.empty()) {
        const AssetKey key = frontier.back();
        frontier.pop_back();
        const bool holds_materials = key.first == kModel || key.first == kMeshList;
        for (const AssetKey& ref : references(key)) {
            if (!rules.material_refs && holds_materials && ref.first == kMaterial) continue;
            if (reached.insert(ref).second) frontier.push_back(ref);
        }
    }
    std::vector<AssetKey> out(reached.begin(), reached.end());
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<AssetKey> needed_assets(std::span<const AssetKey> exported, std::span<const ParentArchive> chain) {
    std::vector<AssetKey> out(exported.begin(), exported.end());
    for (const ParentArchive& parent : chain) {
        if (!parent.on_quest) out.insert(out.end(), parent.entries.begin(), parent.entries.end());
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool is_project_content(Family family, u64 win10_type) noexcept {
    switch (family) {
        case Family::F5:
        case Family::F7: return true;
        case Family::F6: return !is_shader(win10_type);
        default: return false;
    }
}

std::string_view carry_outcome_name(CarryOutcome o) noexcept {
    switch (o) {
        case CarryOutcome::Reference: return "reference";
        case CarryOutcome::Same: return "same";
        case CarryOutcome::Converted: return "converted";
        case CarryOutcome::Dropped: return "dropped";
    }
    return "?";
}

const CarryItem* CarryPlan::find(const AssetKey& key) const noexcept {
    const auto it = std::lower_bound(items.begin(), items.end(), key, [](const CarryItem& item, const AssetKey& k) { return item.key < k; });
    return it != items.end() && it->key == key ? &*it : nullptr;
}

Result<CarryPlan> plan_carry(const AssetGraph& pc, const QuestPresence& on_quest, std::span<const AssetKey> needed,
                             const CarryRules& rules) {
    std::unordered_map<AssetKey, bool, AssetKeyHash> present;   // memo: each key is looked up once
    const auto quest_has = [&](const AssetKey& key) {
        const auto [it, inserted] = present.try_emplace(key, false);
        if (inserted) {
            const std::optional<u64> android = target_type(key.first);
            it->second = android && on_quest(*android, key.second);
        }
        return it->second;
    };

    std::unordered_set<AssetKey, AssetKeyHash> keys(needed.begin(), needed.end());
    std::unordered_set<AssetKey, AssetKeyHash> retargeted_materials;
    for (const AssetKey& root : needed) {
        if (!AssetGraph::walks(root.first) || quest_has(root)) continue;
        const std::vector<AssetKey> reach = pc.closure(root, rules);
        // Q6 lays a material out against the shader it is drawn with; with that shader absent on Quest, the
        // material retargets to the nearest Quest row instead.
        const bool shader_absent = std::any_of(reach.begin(), reach.end(), [&](const AssetKey& k) { return k.first == kShaderset && !quest_has(k); });
        for (const AssetKey& k : reach) {
            keys.insert(k);
            if (shader_absent && k.first == kMaterial) retargeted_materials.insert(k);
        }
    }

    CarryPlan plan;
    plan.items.reserve(keys.size());
    for (const AssetKey& key : keys) {
        const std::optional<Family> family = quest_family_of(key.first);
        if (!family) {
            return Result<CarryPlan>(blocking("QUEST.EMIT.NO_RULE", "type " + type_label(key.first) + " has no Quest family", hex16(key.second)));
        }
        if (quest_has(key)) {
            plan.items.push_back({key, *family, CarryOutcome::Reference, {}});
            continue;
        }
        const std::string_view rule = carry_rule(*family, key, retargeted_materials.contains(key), rules);
        const RuleCode*        code = rule.empty() ? nullptr : find_rule_code(rule);
        if (code == nullptr || !family_has_code(*family, rule)) {
            return Result<CarryPlan>(blocking("QUEST.EMIT.NO_RULE",
                                             "no " + std::string(family_name(*family)) + " rule carries the PC-only " + type_label(key.first),
                                             hex16(key.second)));
        }
        plan.items.push_back({key, *family, outcome_of(code->step), code->code});
    }
    std::sort(plan.items.begin(), plan.items.end(), [](const CarryItem& a, const CarryItem& b) { return a.key < b.key; });
    for (const CarryItem& item : plan.items) ++plan.counts[static_cast<std::size_t>(item.outcome)];
    return Result<CarryPlan>(std::move(plan));
}

Status report_carry(const CarryPlan& plan, ConversionReport& report) {
    Status out;
    for (const CarryItem& item : plan.items) {
        if (item.outcome == CarryOutcome::Reference) continue;
        if (item.rule == "QS.F4.SCRIPT_MODULE") continue;   // the script step says what became of it
        const RuleCode*   code = find_rule_code(item.rule);
        const std::string label = type_label(item.key.first);
        ConversionEntry   entry;
        entry.step = code->step;
        entry.unverified = code->step == Step::Same;
        entry.rule = std::string(item.rule);
        entry.family = std::string(family_name(item.family));
        entry.subject = label + " " + hex16(item.key.second);
        entry.type = item.key.first;
        entry.name = item.key.second;
        entry.original = entry.subject;
        entry.severity = code->severity;
        switch (item.outcome) {
            case CarryOutcome::Same:
                entry.replacement = entry.subject;
                entry.reason = "PC-only stock asset carried; no Quest twin to compare";
                break;
            case CarryOutcome::Converted:
                entry.replacement = item.family == Family::F6 ? "the nearest Quest material row" : "the Quest form of " + label;
                entry.reason = item.family == Family::F6 ? "its shader is not on Quest" : "no Quest twin";
                break;
            case CarryOutcome::Dropped:
                entry.reason = item.family == Family::F13  ? "no Quest bank holds its events"
                               : item.family == Family::F6 ? "its materials draw with Quest shaders"
                                                           : "no Quest equivalent";
                break;
            case CarryOutcome::Reference: break;
        }
        for (const Diagnostic& d : report.add(std::move(entry)).diagnostics()) out.add(d);
    }
    return out;
}

}  // namespace echo::quest
