// The Quest map file (follow-up F2): the PC map writer over the Quest stock and the Android package layout.
#include <echo/quest/quest_map_writer.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/codecs/json_resource.hpp>
#include <echo/codecs/visibility_resource.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/roster.hpp>
#include <echo/quest/row_source.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t kFrameTarget = 524288;        // the stock packer's frame size; also the Boot block size
constexpr u64         kPartLimit = 0x7FFF0000ull;   // each part < 2 GiB, as stock's largest
// The resource row's alignment word for the decompressed frame (engine_mount.cpp); the 1-part stock manifests use 16.
constexpr u32 kRowAlignment = 16;
constexpr u32 kManifestHeaderAlign = 24;            // the "ZSTD" file header's word, as write_engine_mount writes it

Diagnostic blocking(std::string code, std::string message, std::string subject = {}) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt};
}

Status refuse(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector{blocking(std::move(code), std::move(message), std::move(subject))});
}

std::string hex16(u64 v) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

void put_u32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_u64(std::vector<u8>& out, u64 v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

// The part sizes build_android_package reaches, from the row sizes alone (its frames are raw): the same frame and
// part breaks.
std::vector<u64> planned_part_sizes(std::span<const dist::ShippedRow> rows) {
    std::vector<u64> parts(1, 0);
    std::size_t      frame = 0;
    bool             frame_open = false;
    const auto       flush = [&] {
        if (!frame_open) return;
        const u64 encoded = dist::zstd_raw_frame_size(frame);
        if (parts.back() != 0 && parts.back() + encoded > kPartLimit) parts.push_back(0);
        parts.back() += encoded;
        frame = 0;
        frame_open = false;
    };
    for (const dist::ShippedRow& r : rows) {
        if (frame != 0 && frame + r.bytes.size() > kFrameTarget) flush();
        frame += r.bytes.size();
        frame_open = true;
    }
    flush();
    return parts;
}

// The ADDS package for Android: a fresh Boot-layout manifest holding only the map's rows (the layout both Quest
// manifests and the headset pack use), and its parts, straight into zip members. Nothing is staged on disk.
Result<dist::BuiltPackage> build_android_package(std::span<const dist::ShippedRow> rows, u64 package_hash, const fs::path&,
                                                 std::vector<dist::Member>& overlay, const std::function<std::string(u64)>& name_of) {
    dist::ManifestPayload payload;
    payload.variant = dist::ManifestVariant::Boot;
    dist::Manifest& manifest = payload.manifest;
    manifest.block_size = static_cast<u32>(kFrameTarget);

    for (const dist::ShippedRow& r : rows) {
        if (r.bytes.size() + 64 > kPartLimit) {
            return std::vector{blocking("QUEST.MAP.TOO_LARGE", "One Quest row is larger than a package part (2 GiB). Set a Quest texture cap.",
                                        perf::mutant("quest-map-too-large-hex") ? hex16(r.type) + "." + hex16(r.name)
                                                                                : quest_row_name(r.type, r.name, name_of))};
        }
    }
    // A part is close to a gigabyte for an arena: each is allocated once, at the size the frames below give it.
    const std::vector<u64>       part_sizes = planned_part_sizes(rows);
    std::vector<std::vector<u8>> parts;
    const auto                   open_part = [&] {
        const std::size_t index = parts.size();
        parts.emplace_back().reserve(index < part_sizes.size() ? part_sizes[index] : 0);
    };
    open_part();
    std::vector<u8>          frame;
    std::vector<std::size_t> in_frame;
    const auto flush = [&] {
        if (in_frame.empty()) return;
        const std::vector<u8> encoded = dist::zstd_raw_frame(frame);
        if (!parts.back().empty() && parts.back().size() + encoded.size() > kPartLimit) open_part();
        for (const std::size_t k : in_frame) manifest.resources[k].frame_index = static_cast<u32>(manifest.frames.size());
        manifest.frames.push_back({static_cast<u32>(parts.size() - 1), static_cast<u32>(parts.back().size()),
                                   static_cast<u32>(encoded.size()), static_cast<u32>(frame.size())});
        parts.back().insert(parts.back().end(), encoded.begin(), encoded.end());
        frame.clear();
        in_frame.clear();
    };

    dist::BuiltPackage built{package_hash, 0, {}};
    for (const dist::ShippedRow& r : rows) {
        // A row bigger than the target gets a frame to itself: a row cannot straddle two frames.
        if (!frame.empty() && frame.size() + r.bytes.size() > kFrameTarget) flush();
        manifest.resources.push_back({r.type, r.name, 0, static_cast<u32>(frame.size()), static_cast<u32>(r.bytes.size()), kRowAlignment});
        in_frame.push_back(manifest.resources.size() - 1);
        frame.insert(frame.end(), r.bytes.begin(), r.bytes.end());
        built.rows.push_back({r.type, r.name, r.bytes.size(), dist::digest_hex(dist::Digest::Sha256, r.bytes)});
    }
    flush();
    // The part end markers and the terminator stock manifests carry after the data frames.
    for (std::size_t p = 0; p < parts.size(); ++p) manifest.frames.push_back({static_cast<u32>(p), static_cast<u32>(parts[p].size()), 0, 0});
    manifest.frames.push_back({0, 0, 0, 0});
    manifest.package_count = static_cast<u32>(parts.size());

    const std::vector<u8> manifest_payload = dist::write_manifest_payload(payload);
    const std::vector<u8> zframe = dist::zstd_raw_frame(manifest_payload);
    std::vector<u8>       manifest_file{'Z', 'S', 'T', 'D'};
    put_u32(manifest_file, kManifestHeaderAlign);
    put_u64(manifest_file, manifest_payload.size());
    put_u64(manifest_file, zframe.size());
    manifest_file.insert(manifest_file.end(), zframe.begin(), zframe.end());

    const std::string name = hex16(package_hash);
    const std::string prefix(kfclvl::kOverlayAndroidDir);
    overlay.push_back({prefix + "manifests/" + name, std::move(manifest_file)});
    for (std::size_t p = 0; p < parts.size(); ++p) overlay.push_back({prefix + "packages/" + name + "_" + std::to_string(p), std::move(parts[p])});
    built.parts = static_cast<u32>(parts.size());
    std::sort(built.rows.begin(), built.rows.end(), [](const dist::PackageRow& a, const dist::PackageRow& b) {
        return a.type_hash != b.type_hash ? a.type_hash < b.type_hash : a.resource_hash < b.resource_hash;
    });
    return built;
}

std::string engine_limits_text(const kfclvl::EngineLimits& limits) {
    return "(thread scratch " + std::to_string(limits.thread_scratch_mb) + " MB, physics zone stack " +
           std::to_string(limits.physics_zone_stack_mb) + " MB, " + std::to_string(limits.stack_max_allocs) + " stack allocations)";
}

// The writer's container refusals, named for the Quest file; any other code passes as it is.
Status quest_codes(Status wrote) {
    Status out;
    for (Diagnostic d : wrote.diagnostics()) {
        if (d.code == "KFCLVL.TOO_LARGE") d.code = "QUEST.MAP.TOO_LARGE";
        else if (d.code == "KFCLVL.ZIP" || d.code == "KFCLVL.WRITE" || d.code == "KFCLVL.RENAME") d.code = "QUEST.MAP.WRITE";
        out.add(std::move(d));
    }
    return out;
}

}  // namespace

QuestMapStock::QuestMapStock(const QuestExportContext& ctx, std::function<std::string(u64)> name_of) : ctx_(ctx), name_of_(std::move(name_of)) {
    if (!ctx.roster) return;
    const auto hash_of = [](std::string_view name) { return name.empty() ? u64{0} : static_cast<u64>(rad_hash(name)); };
    for (const LevelTwin& twin : ctx.roster->twins()) {
        parent_of_[hash_of(twin.quest_level)] = hash_of(twin.quest_parent);
        pc_twin_.emplace(twin.quest_level, twin.pc_level);
    }
    // A parent Quest ships that is not itself twinned (a global level): its parent is its PC namesake's roster parent.
    // When Quest ships that parent under the PC name, the PC hash is the Quest hash; the real roster is integration-only.
    for (const LevelTwin& twin : ctx.roster->twins()) {
        if (twin.quest_parent.empty() || parent_of_.contains(hash_of(twin.quest_parent))) continue;
        std::string pc_name = twin.quest_parent;
        if (pc_name.ends_with(kQuestLevelSuffix)) pc_name.resize(pc_name.size() - kQuestLevelSuffix.size());
        const std::optional<u64> pc_parent = ctx.pc_stock ? ctx.pc_stock->stock_parent(hash_of(pc_name)) : std::nullopt;
        std::optional<u64> quest_parent = pc_parent;
        for (const auto& [quest_name, pc] : pc_twin_) {
            if (pc_parent && *pc_parent != 0 && hash_of(pc) == *pc_parent) quest_parent = hash_of(quest_name);
        }
        parent_of_[hash_of(twin.quest_parent)] = quest_parent.value_or(0);
        pc_twin_.emplace(twin.quest_parent, pc_name);
    }
}

bool QuestMapStock::contains(u64 type, u64 name) const noexcept { return ctx_.quest_stock && ctx_.quest_stock->contains(type, name); }

Result<bool> QuestMapStock::same_bytes(u64 type, u64 name, std::span<const u8> bytes) const {
    auto known = stock_sha_.find({type, name});
    if (known == stock_sha_.end()) {
        if (!ctx_.quest) {
            const std::string row = perf::mutant("quest-map-unloaded-hex") ? hex16(type) + "." + hex16(name) : quest_row_name(type, name, name_of_);
            return std::vector{blocking("QUEST.MAP.WRITE", "The Quest game data's rows are not loaded, so " + row + " cannot be compared with stock.", row)};
        }
        Result<std::vector<u8>> stock = ctx_.quest->read(type, name);
        if (!stock.has_value()) return std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end());
        known = stock_sha_.emplace(std::pair{type, name}, dist::digest_hex(dist::Digest::Sha256, stock.value())).first;
    }
    return known->second == dist::digest_hex(dist::Digest::Sha256, bytes);
}

bool QuestMapStock::session_held(u64, u64) const noexcept { return false; }

std::optional<dist::StockLevelInfo> QuestMapStock::level(std::string_view name) const {
    const auto twin = pc_twin_.find(name);
    if (twin == pc_twin_.end()) return std::nullopt;
    const u64 hash = static_cast<u64>(rad_hash(name));
    dist::StockLevelInfo info{std::string(name), hash, levels::StockRole::Play, levels::Scope::Play, parent_of_.at(hash)};
    if (ctx_.pc_stock) {
        if (const std::optional<dist::StockLevelInfo> pc = ctx_.pc_stock->level(twin->second)) {
            info.role = pc->role;
            info.scope = pc->scope;
        }
    }
    return info;
}

std::optional<u64> QuestMapStock::stock_parent(u64 level_hash) const noexcept {
    const auto at = parent_of_.find(level_hash);
    return at == parent_of_.end() ? std::nullopt : std::optional(at->second);
}

std::optional<std::string> QuestMapStock::quest_level_name(std::string_view pc_name, QuestApk apk) const {
    std::string loaded = quest_load_name(pc_name, apk);
    if (pc_twin_.contains(loaded)) return loaded;
    return std::nullopt;
}

namespace {
// How many leading '_'-separated parts two level names share: mpl_lobby_b_combat and mpl_lobby_b_arena share 3.
std::size_t shared_name_parts(std::string_view a, std::string_view b) {
    std::size_t parts = 0;
    for (std::size_t i = 0;; ++i) {
        const bool a_end = i == a.size() || a[i] == '_';
        const bool b_end = i == b.size() || b[i] == '_';
        if (a_end != b_end) return parts;
        if (a_end) {
            ++parts;
            if (i == a.size() || i == b.size()) return parts;
        } else if (a[i] != b[i]) {
            return parts;
        }
    }
}

std::size_t name_parts(std::string_view name) { return static_cast<std::size_t>(std::ranges::count(name, '_')) + 1; }

constexpr std::size_t kFamilyParts = 2;   // mpl_lobby_*: a shared map prefix alone (mpl_) is not a family
}  // namespace

std::optional<QuestMapStock::Counterpart> QuestMapStock::quest_counterpart(std::string_view pc_name, QuestApk apk) const {
    std::optional<Counterpart> best;
    std::tuple<std::size_t, bool, std::size_t> best_rank{};   // shared parts, a base of pc_name, fewer parts
    for (const auto& [quest, pc] : pc_twin_) {
        if (pc == pc_name || quest != quest_load_name(pc, apk)) continue;
        const std::size_t shared = shared_name_parts(pc_name, pc);
        if (shared < kFamilyParts) continue;
        const std::size_t parts = name_parts(pc);
        const std::tuple  rank{shared, parts == shared, std::numeric_limits<std::size_t>::max() - parts};
        if (!best || rank > best_rank) {   // pc_twin_ is ordered, so a tie keeps the first name
            best = Counterpart{quest, pc};
            best_rank = rank;
        }
    }
    return best;
}

std::string quest_load_name(std::string_view requested, QuestApk apk) {
    if (apk == QuestApk::CombatOrQ15t && requested == kfclvl::kParentLevelName) return std::string(requested);
    return std::string(requested) + std::string(kQuestLevelSuffix);
}

u64 quest_load_hash(u64 requested_hash, QuestApk apk) noexcept {
    if (apk == QuestApk::CombatOrQ15t && requested_hash == kfclvl::kParentLevelHash) return requested_hash;
    return rad_hash_seeded(requested_hash, kQuestLevelSuffix);
}

bool is_quest_load_name(std::string_view level) noexcept {
    return level.ends_with(kQuestLevelSuffix) || level == kfclvl::kParentLevelName;
}

std::string quest_map_file_name(std::string_view quest_level) { return std::string(quest_level) + std::string(kfclvl::kQuestMapSuffix); }

namespace {
constexpr u64 kLevelAndroid = 0x275ADC4C85E7BA74ULL;      // CGameLevelResourceAndroid
constexpr u64 kSpaceAndroid = 0x6D2EC8E751E8B976ULL;      // CComponentSpaceResourceAndroid
constexpr u64 kArchiveAndroid = 0x004C5273BE3EAB58ULL;    // carchiveresourceAndroid
constexpr u64 kOccluderAndroid = 0xDCC79AAFF1D60454ULL;   // COccluderMeshCRAndroid
constexpr u64 kLevelInfoAndroid = 0x30F7FDE530F8CEA0ULL;  // CGameLevelInfoResourceAndroid
constexpr u64 kNamesLoadedLevels[] = {
    0xBA31062F2CDBDD6AULL,   // CLODRegionCRAndroid
    0x8697CB9FAC0AB0AEULL,   // StreamingScriptAndroid
    0x848CAC07097AD9E6ULL,   // CRxMaterialFXResourceAndroid
};
constexpr LevelSelfWordType kSelfWordTypes[] = {
    {kLevelAndroid, 0xE8E38D7781A338A6ULL},
    {kSpaceAndroid, 0x6901365C8BB8BF50ULL},
    {kArchiveAndroid, 0x2A41CF1C1D9E5D32ULL},
    {kOccluderAndroid, 0x85D28CE20F6A83F8ULL},
};
constexpr std::size_t kLevelSelfAt = 0x68;
constexpr std::size_t kSpaceCountAt = 0x38;     // the identity word, then the table descriptor's count
constexpr std::size_t kSpaceEntriesAt = 0x40;   // 16-byte (system, level) entries

u64 word_at(std::span<const u8> bytes, std::size_t at) {
    u64 value = 0;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}
}  // namespace

std::span<const LevelSelfWordType> level_self_word_types() noexcept { return kSelfWordTypes; }

std::optional<std::vector<std::size_t>> level_self_word_offsets(u64 android_type, std::span<const u8> bytes, u64 level_hash) {
    std::vector<std::size_t> at;
    if (android_type == kLevelAndroid) {
        if (bytes.size() < kLevelSelfAt + 8) return std::nullopt;
        at.push_back(kLevelSelfAt);
    } else if (android_type == kSpaceAndroid) {
        if (bytes.size() < kSpaceEntriesAt) return std::nullopt;
        const u64 count = word_at(bytes, kSpaceCountAt);
        if (count > (bytes.size() - kSpaceEntriesAt) / 16) return std::nullopt;
        at.push_back(0);
        for (u64 i = 0; i < count; ++i) at.push_back(kSpaceEntriesAt + 16 * i + 8);
    } else if (android_type == kArchiveAndroid) {
        // u32 dependency count, the u64 dependencies, u32 entry count, then 16-byte (type, name) entries.
        const std::optional<ArchiveList> list = decode_archive_list(bytes);
        if (!list) return std::nullopt;
        const std::size_t first = 8 + 8 * list->dependencies.size();
        for (std::size_t i = 0; i < list->entries.size(); ++i) {
            const std::size_t name_at = first + 16 * i + 8;
            if (name_at + 8 > bytes.size() || word_at(bytes, name_at) != list->entries[i].second) return std::nullopt;
            if (list->entries[i].second == level_hash) at.push_back(name_at);
        }
    } else if (android_type == kOccluderAndroid) {
        const Result<codecs::OccluderMeshTable> table = codecs::decode_occluder_mesh_cr(bytes);
        if (!table.has_value()) return std::nullopt;
        for (std::size_t i = 0; i < table.value().rows.size(); ++i) {
            if (table.value().rows[i].mesh_resource != level_hash) continue;
            at.push_back(codecs::kOccluderHeaderBytes + sizeof(codecs::OccluderMeshRow) * i + codecs::kOccluderResourceField);
        }
    }
    return at;
}

std::optional<std::vector<u8>> rename_level_row(u64 android_type, std::span<const u8> bytes, u64 from, u64 to) {
    const std::optional<std::vector<std::size_t>> words = level_self_word_offsets(android_type, bytes, from);
    if (!words) return std::nullopt;
    std::vector<u8> renamed(bytes.begin(), bytes.end());
    for (std::size_t at : *words) std::memcpy(renamed.data() + at, &to, sizeof to);
    return renamed;
}

bool holds_word(std::span<const u8> bytes, u64 word) {
    std::array<u8, 8> pattern{};
    std::memcpy(pattern.data(), &word, sizeof word);
    return std::search(bytes.begin(), bytes.end(), std::boyer_moore_horspool_searcher(pattern.begin(), pattern.end())) != bytes.end();
}

bool may_name_pc_level(u64 android_type, u64 row_name, u64 pc_level) noexcept {
    if (std::ranges::find(kNamesLoadedLevels, android_type) != std::end(kNamesLoadedLevels)) return true;
    const bool names_parent = android_type == kLevelAndroid || android_type == kLevelInfoAndroid;
    return names_parent && row_name != pc_level && row_name != quest_load_hash(pc_level, QuestApk::Standard);
}

std::vector<LevelRename> level_renames(std::optional<LevelRename> main, std::span<const QuestEmitOutput> levels,
                                       std::span<const std::string> level_names, QuestApk apk) {
    std::vector<LevelRename> renames;
    if (main && main->pc != main->quest) renames.push_back(std::move(*main));
    for (std::size_t i = 0; i < std::min(levels.size(), level_names.size()); ++i) {
        const u64 pc = static_cast<u64>(rad_hash(level_names[i]));
        if (find_rename(renames, pc)) continue;
        // A main level that replaces a Quest level is listed by that level's name, which none of its rows carry.
        const bool own_name = std::ranges::any_of(levels[i].package.index(), [&](const IndexEntry& e) {
            return static_cast<u64>(e.type) == kLevelAndroid && static_cast<u64>(e.name) == pc;
        });
        if (!own_name) continue;
        const u64 quest = quest_load_hash(pc, apk);
        if (quest != pc) renames.push_back({level_names[i], quest_load_name(level_names[i], apk), pc, quest});
    }
    return renames;
}

const LevelRename* find_rename(std::span<const LevelRename> renames, u64 pc_level) noexcept {
    const auto at = std::ranges::find(renames, pc_level, &LevelRename::pc);
    return at == renames.end() ? nullptr : &*at;
}

std::vector<LedgerRow> map_ledger(std::span<const QuestEmitOutput> levels, std::span<const std::string> level_names,
                                  const std::string& map_name, QuestApk apk) {
    const u64  pc = static_cast<u64>(rad_hash(map_name));
    const auto renames = level_renames(LevelRename{map_name, quest_load_name(map_name, apk), pc, quest_load_hash(pc, apk)}, levels, level_names, apk);
    // Which level's word counts when several hold the key.
    const auto rank = [](const LedgerRow& r) {
        switch (r.outcome) {
            case LedgerOutcome::Dropped: return r.outputs.empty() ? 0 : 2;   // with a stand-in it is written
            case LedgerOutcome::Reference: return 1;
            case LedgerOutcome::Same: return 2;
            default: return 3;
        }
    };
    std::map<AssetKey, LedgerRow> rows;
    for (const QuestEmitOutput& level : levels) {
        for (LedgerRow row : level.ledger) {
            for (AssetKey& out : row.outputs)
                if (const LevelRename* own = find_rename(renames, out.second)) out.second = own->quest;
            const auto [at, fresh] = rows.try_emplace(AssetKey{row.type, row.name}, row);
            if (fresh) continue;
            LedgerRow& kept = at->second;
            if (rank(kept) >= 2 && rank(row) >= 2) row.outputs.insert(row.outputs.end(), kept.outputs.begin(), kept.outputs.end());
            if (rank(row) > rank(kept)) kept = std::move(row);
            else if (rank(row) >= 2) kept.outputs = std::move(row.outputs);
        }
    }
    std::vector<LedgerRow> out;
    out.reserve(rows.size());
    for (auto& [key, row] : rows) {
        std::ranges::sort(row.outputs);
        row.outputs.erase(std::unique(row.outputs.begin(), row.outputs.end()), row.outputs.end());
        out.push_back(std::move(row));
    }
    return out;
}

dist::MapPlatformOps android_map_platform(std::function<std::string(u64)> name_of) {
    return {kfclvl::MapPlatform::Android,
            kfclvl::kOverlayAndroidDir,
            kfclvl::kTypeRawTexturePackfileAndroid,
            kfclvl::kTypeRawTexturePackfileCacheAndroid,
            kfclvl::kTypeTextureAndroid,
            [name_of = std::move(name_of)](std::span<const dist::ShippedRow> rows, u64 package_hash, const fs::path& stage,
                                           std::vector<dist::Member>& overlay) {
                return build_android_package(rows, package_hash, stage, overlay, name_of);
            }};
}

const dist::MapPlatformOps& android_map_platform() {
    static const dist::MapPlatformOps ops = android_map_platform(nullptr);
    return ops;
}

std::string quest_row_name(u64 android_type, u64 name, const std::function<std::string(u64)>& name_of) {
    u64 win10 = android_type;
    for (const auto swaps : {&platform::type_swaps, &platform::sidecar_swaps}) {
        for (const platform::TypeSwap& s : swaps())
            if (s.android == android_type) win10 = s.win10;
    }
    std::string type = "row";
    for (const FamilyType& t : quest_family_types())
        if (t.win10 == win10) type = std::string(t.name) + (t.sidecar ? " (GPU)" : "");
    const std::string shown = name_of ? name_of(name) : std::string();
    return shown.empty() ? "an unnamed " + type : type + " '" + shown + "'";
}

Status gather_quest_map(const QuestMapRequest& r, const QuestMapStock& stock, dist::MapFile& map, std::deque<std::vector<u8>>& renamed_rows,
                        std::vector<ConversionEntry>* notes) {
    if (r.levels.empty()) return refuse("QUEST.MAP.WRITE", "The Quest map file has no level to write.");
    map = r.map;
    map.scripts.clear();
    map.resources.clear();
    const u64 pc_level_hash = static_cast<u64>(rad_hash(r.map.name));
    if (!perf::mutant("quest-map-pc-level-name")) map.name = quest_load_name(r.map.name, r.apk);
    if (!kfclvl::is_valid_map_name(map.name)) {
        return refuse("QUEST.MAP.NAME",
                      "The headset loads this map as " + map.name + ", which is longer than " + std::to_string(kfclvl::kMaxMapNameLength) +
                          " characters. Shorten the map name to " + std::to_string(kfclvl::kMaxMapNameLength - kQuestLevelSuffix.size()) +
                          " characters or fewer.",
                      map.name);
    }
    const u64 quest_level_hash = static_cast<u64>(rad_hash(map.name));
    // A family level the headset asks for by its PC name loads as <name>_lowspec, so each copy is renamed as the main level is.
    const std::vector<LevelRename> renames =
        level_renames(LevelRename{r.map.name, map.name, pc_level_hash, quest_level_hash}, r.levels, r.level_names, r.apk);
    const std::function<std::string(u64)> names = [&](u64 hash) {
        if (hash == quest_level_hash) return map.name;
        for (const LevelRename& level : renames) {
            if (hash == level.pc) return level.pc_name;
            if (hash == level.quest) return level.quest_name;
        }
        return r.name_of ? r.name_of(hash) : std::string();
    };
    const auto level_text = [&](std::size_t level) {
        return level < r.level_names.size() && !r.level_names[level].empty() ? r.level_names[level] : std::to_string(level + 1);
    };
    const auto note = [&](std::string rule, Step step, std::string original, std::string replacement, std::string reason) {
        if (!notes) return;
        ConversionEntry e;
        e.step = step;
        e.rule = std::move(rule);
        e.family = "F15";
        e.subject = r.map.name;
        e.type = static_cast<u64>(rad_hash("CGameLevelResourceWin10"));
        e.name = pc_level_hash;
        e.original = std::move(original);
        e.replacement = std::move(replacement);
        e.reason = std::move(reason);
        e.severity = Severity::Warning;
        notes->push_back(std::move(e));
    };
    const bool stop_without_twin = perf::mutant("quest-map-no-parent-stop");
    if (!map.parent.empty()) {
        std::optional<std::string> parent = stock.quest_level_name(map.parent, r.apk);
        if (!parent && !stop_without_twin) {
            std::optional<QuestMapStock::Counterpart> stand_in = stock.quest_counterpart(map.parent, r.apk);
            if (!stand_in && map.parent != kfclvl::kParentLevelName) {
                if (std::optional<std::string> global = stock.quest_level_name(kfclvl::kParentLevelName, r.apk))
                    stand_in = QuestMapStock::Counterpart{*global, std::string(kfclvl::kParentLevelName)};
            }
            if (stand_in) {
                note("QS.F15.LEVEL_COUNTERPART", Step::Converted, map.parent, stand_in->pc_level, "parent level");
                parent = stand_in->quest_level;
            }
        }
        if (!parent) {
            return refuse("QUEST.MAP.NO_PARENT",
                          "The map loads under " + map.parent + " on PC, and the Quest game data has no " + quest_load_name(map.parent, r.apk) +
                              ", the level the headset loads for it, nor the global level. The Quest game data is incomplete; reinstall it.",
                          map.parent);
        }
        map.parent = *parent;
    }
    if (!map.clone_source.empty()) {
        std::optional<std::string> source = stock.quest_level_name(map.clone_source, r.apk);
        if (!source && stop_without_twin) {
            return refuse("QUEST.MAP.NO_PARENT", "The map was cloned from " + map.clone_source + ", which the Quest game data does not ship.",
                          map.clone_source);
        }
        if (!source) {
            if (const std::optional<QuestMapStock::Counterpart> stand_in = stock.quest_counterpart(map.clone_source, r.apk)) {
                note("QS.F15.LEVEL_COUNTERPART", Step::Converted, map.clone_source, stand_in->pc_level, "level it was cloned from");
                source = stand_in->quest_level;
            } else {
                note("QS.F15.CLONE_SOURCE_PC_ONLY", Step::Dropped, map.clone_source, {},
                     "Quest ships no level of its family; the Quest map inherits nothing from a stock level");
            }
        }
        map.clone_source = source.value_or(std::string());
    }

    // Every level's rows once, in packing order; a key two levels carry must carry the same bytes.
    std::unordered_map<AssetKey, std::pair<std::span<const u8>, std::size_t>, AssetKeyHash> written;   // bytes, first level
    for (std::size_t level = 0; level < r.levels.size(); ++level) {
        const std::span<const u8> bytes = r.levels[level].package.bytes();
        std::size_t               at = 0;
        for (const IndexEntry& e : r.levels[level].package.index()) {
            if (at + e.bytes > bytes.size()) return refuse("QUEST.MAP.WRITE", "A Quest level's package index runs past its bytes.");
            const LevelRename*  own = find_rename(renames, static_cast<u64>(e.name));
            const AssetKey      key{static_cast<u64>(e.type), own ? own->quest : static_cast<u64>(e.name)};
            std::span<const u8> row = bytes.subspan(at, e.bytes);
            at += e.bytes;
            if (own && !perf::mutant("quest-map-skips-self-words")) {
                std::optional<std::vector<u8>> renamed = rename_level_row(key.first, row, own->pc, own->quest);
                if (!renamed) {
                    const std::string named = quest_row_name(key.first, own->pc, names);
                    return refuse("QUEST.MAP.WRITE",
                                  "The level row " + named +
                                      " does not decode, so the level name inside it cannot be changed for Quest. This is an editor defect; please report it.",
                                  named);
                }
                row = renamed_rows.emplace_back(std::move(*renamed));
            }
            const auto [it, fresh] = written.emplace(key, std::pair{row, level});
            if (fresh) {
                map.resources.push_back({key.first, key.second, row});
            } else if (!std::ranges::equal(it->second.first, row)) {
                if (perf::mutant("quest-map-conflict-hex")) {
                    return refuse("QUEST.MAP.KEY_CONFLICT",
                                  "Two levels of the family write different bytes under " + hex16(key.first) + "." + hex16(key.second) +
                                      ". This is an editor defect; please report it.",
                                  hex16(key.first) + "." + hex16(key.second));
                }
                const std::string named = quest_row_name(key.first, key.second, names);
                return refuse("QUEST.MAP.KEY_CONFLICT",
                              "The family's levels " + level_text(it->second.second) + " and " + level_text(level) +
                                  " write different bytes for " + named + ". This is an editor defect; please report it.",
                              named);
            }
        }
    }

    for (const dist::MapResource& row : map.resources) {
        for (const LevelRename& level : renames) {
            if (may_name_pc_level(row.type_hash, row.resource_hash, level.pc) || !holds_word(row.bytes, level.pc)) continue;
            const std::string named = quest_row_name(row.type_hash, row.resource_hash, names);
            return refuse("QUEST.MAP.PC_LEVEL_HASH",
                          "The " + named + " still names the PC level " + level.pc_name + ", but the headset loads " + level.quest_name +
                              ". This is an editor defect; please report it.",
                          named);
        }
    }
    return Status{};
}

Status drop_unshipped_redirects(const dist::MapFile& pc, dist::MapFile& quest, ConversionReport& report) {
    const u64 json_type = static_cast<u64>(rad_hash(codecs::kJsonResourceType));
    std::vector<kfclvl::format2::ConfigRedirect> kept;
    bool added = false;
    for (const kfclvl::format2::ConfigRedirect& redirect : quest.config_redirects) {
        const bool shipped = std::ranges::any_of(quest.resources, [&](const dist::MapResource& row) { return row.resource_hash == redirect.alias; });
        if (shipped || perf::mutant("quest-map-keeps-unshipped-redirect")) {
            kept.push_back(redirect);
            continue;
        }
        const auto pc_row = std::ranges::find_if(pc.resources, [&](const dist::MapResource& row) { return row.resource_hash == redirect.alias; });
        std::string file_name;
        if (pc_row != pc.resources.end() && pc_row->type_hash == json_type) {
            if (Result<codecs::JsonResource> json = codecs::decode_json_resource(pc_row->bytes); json.has_value()) {
                file_name = path_utf8(path_from_utf8(json.value().source_path).stem());
            }
        }
        const auto conversion_entry = std::ranges::find_if(report.entries(), [&](const ConversionEntry& e) {
            return e.name == redirect.alias && e.step == Step::Dropped;
        });
        if (file_name.empty() && conversion_entry != report.entries().end()) file_name = conversion_entry->subject;
        if (file_name.empty()) file_name = "the map's own rules file";

        ConversionEntry entry;
        entry.step = Step::Dropped;
        entry.rule = "QS.F15.RULES_PC_ONLY";
        entry.family = "F15";
        entry.subject = pc.name;
        entry.type = pc_row != pc.resources.end() ? pc_row->type_hash : json_type;
        entry.name = redirect.alias;
        entry.original = file_name;
        entry.reason = conversion_entry != report.entries().end() ? "the conversion left it out: " + conversion_entry->reason
                                                                  : "the Quest conversion did not write this rules row";
        entry.severity = Severity::Warning;
        if (Status s = report.add(std::move(entry)); !s.ok()) return s;
        added = true;
    }
    quest.config_redirects = std::move(kept);
    if (added) report.assign_ids();
    return Status{};
}

Status write_quest_map(const QuestMapRequest& r, ConversionReport& report) {
    const fs::path folder = r.out_file.parent_path();
    if (r.out_file.empty() || dist::inside_game_folder(folder) || dist::inside_quest_data(folder, r.forbidden_roots)) {
        return refuse("QUEST.WRITE.INSIDE_QUEST_DATA",
                      "The Quest map file is never written inside the game install or the Quest game data. Choose another export folder.",
                      path_utf8(r.out_file));
    }
    if (dist::inside_quest_data(folder, r.pc_maps_roots)) {
        return refuse("QUEST.WRITE.INSIDE_PC_MAPS",
                      "Choose an export folder outside the PC maps folders; the Quest file goes in its quest subfolder.",
                      path_utf8(r.out_file));
    }
    if (r.context == nullptr || r.levels.empty()) return refuse("QUEST.MAP.WRITE", "The Quest map file has no level to write.");

    const QuestMapStock         stock(*r.context, r.name_of);
    dist::MapFile               map;
    std::deque<std::vector<u8>> renamed_rows;   // stable: spans into it live to the write
    std::vector<ConversionEntry> notes;
    if (Status gathered = gather_quest_map(r, stock, map, renamed_rows, &notes); !gathered.ok()) return gathered;
    for (ConversionEntry& e : notes)
        if (Status added = report.add(std::move(e)); !added.ok()) return added;
    if (perf::mutant("quest-map-keeps-pc-row")) {
        const auto pc_row = std::ranges::find_if(r.map.resources, [](const dist::MapResource& pc) {
            return !kfclvl::is_texture_packfile_type(pc.type_hash) && pc.type_hash != kfclvl::kTypeTexture &&
                   platform::retype(pc.type_hash, platform::Platform::Android).value_or(pc.type_hash) != pc.type_hash;
        });
        if (pc_row != r.map.resources.end()) map.resources.push_back(*pc_row);
    }
    if (Status redirects = drop_unshipped_redirects(r.map, map, report); !redirects.ok()) return redirects;

    std::error_code ec;
    fs::create_directories(folder, ec);
    Status wrote = quest_codes(dist::write_map_file(map, stock, android_map_platform(r.name_of), r.out_file));
    if (!wrote.ok() || !map.engine_limits.any()) return wrote;

    ConversionEntry omitted;
    omitted.step = Step::Dropped;
    omitted.rule = "QS.F15.ENGINE_LIMITS_OMITTED";
    omitted.family = "F15";
    omitted.subject = map.name;
    omitted.original = engine_limits_text(map.engine_limits);
    omitted.reason = "they size the PC engine; Quest's limits are unknown";
    omitted.severity = Severity::Info;
    if (Status added = report.add(std::move(omitted)); !added.ok()) return added;
    report.assign_ids();
    return wrote;
}

}  // namespace echo::quest
