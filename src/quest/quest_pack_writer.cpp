// The headset pack (QUEST_EXPORT_DESIGN §5.5): the stock Quest manifest with our rows appended or repointed, our
// package parts beside stock's, and a library for each script the Quest game lacks.
#include <echo/quest/quest_pack_writer.hpp>
#include <echo/quest/quest_pack_mutant.hpp>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>

namespace echo::quest {
namespace {

namespace fs = std::filesystem;
using foundation::HexKey;

std::atomic<QuestPackMutant> g_mutant{QuestPackMutant::None};

constexpr std::size_t kFrameTarget = 524288;          // the stock packer's frame size; a bigger row gets its own frame
constexpr u64         kPartLimit = 0x7FFF0000ull;     // each part < 2 GiB, as stock's largest (2,147,000,082 B)
constexpr std::size_t kMaxAddedParts = 7;             // 14 GiB: past the 4 GB a zip may hold

Status refuse(std::string code, std::string message, std::string subject = {}) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt}});
}

// A row's name for a person: its resource, then its file type.
std::string row_called(const AssetKey& k) {
    return foundation::id_name(k.second, foundation::IdKind::Asset) + " (" + foundation::id_name(k.first, foundation::IdKind::Object) + ")";
}

Status refuse(std::string code, std::string message, u64 manifest_id) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message),
                                                     foundation::id_name(manifest_id, foundation::IdKind::Asset), std::nullopt,
                                                     manifest_id, foundation::IdKind::Asset}});
}

Status refuse(std::string code, std::string message, const AssetKey& row) {
    return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), row_called(row),
                                                     std::nullopt, row.second, foundation::IdKind::Asset}});
}

std::string stock_manifest_text(const QuestPackRequest& r) {
    return r.stock_manifest_name.empty() ? std::string("the Quest game data's manifest") : r.stock_manifest_name;
}

void put_u32(std::vector<u8>& out, u32 v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_u64(std::vector<u8>& out, u64 v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

struct OurRow {
    AssetKey            key;
    std::span<const u8> bytes;
    std::size_t         level{};   // the first level that wrote it, for KEY_CONFLICT
    u64                 emitted_name{};   // before the rename to the name the headset loads
};

std::vector<u8> replace_word(std::span<const u8> bytes, u64 from, u64 to) {
    std::vector<u8>   out(bytes.begin(), bytes.end());
    std::array<u8, 8> old{}, now{};
    std::memcpy(old.data(), &from, sizeof from);
    std::memcpy(now.data(), &to, sizeof to);
    for (auto at = out.begin(); (at = std::search(at, out.end(), old.begin(), old.end())) != out.end(); at += 8) std::ranges::copy(now, at);
    return out;
}

}  // namespace

void            set_quest_pack_mutant(QuestPackMutant m) noexcept { g_mutant = m; }
QuestPackMutant quest_pack_mutant() noexcept { return g_mutant; }

Status write_quest_pack(const QuestPackRequest& r) {
    if (r.replace_level && !r.acknowledged && quest_pack_mutant() != QuestPackMutant::ReplaceWithoutAck) {
        return refuse("QUEST.PACK.REPLACE_NEEDS_ACK",
                      "The Quest pack would replace " + *r.replace_level + " on the headset, and that was not confirmed. Export again and "
                      "choose Replace, or pick \"Load as its own level\".", *r.replace_level);
    }
    if (r.out_file.empty() || dist::inside_game_folder(r.out_file) || dist::inside_quest_data(r.out_file, r.forbidden_roots)) {
        return refuse("QUEST.WRITE.INSIDE_QUEST_DATA",
                      "The Quest pack is never written inside the game install or the Quest game data. Choose another export folder.",
                      path_utf8(r.out_file));
    }
    if (r.levels.empty()) return refuse("QUEST.PACK.WRITE", "The Quest pack has no level to write.");
    if (!r.left_out.empty()) {
        std::string which;
        for (const LevelLeftOut& level : r.left_out) which += (which.empty() ? "" : "; ") + level.name + " (" + level.why + ")";
        return refuse("QUEST.PACK.LEVELS_LEFT_OUT", "No headset pack was written, because the map leads to levels that could not be exported: " + which + ".",
                      r.left_out.front().name);
    }
    // The copies' compiled loader scripts ask for the map by its own name, which no patch of their bytes reliably changes.
    if (r.replace_level && r.levels.size() > 1) {
        return refuse("QUEST.PACK.REPLACE_FAMILY",
                      "This map ships as several levels, and those can only find it under its own name, so it cannot take the place of " +
                          *r.replace_level + ". Choose \"Its own level\" instead.", *r.replace_level);
    }
    if (r.stock_manifest_id == 0 && quest_pack_mutant() != QuestPackMutant::AcceptZeroId) {
        return refuse("QUEST.PACK.STOCK_MISMATCH", "The Quest pack does not know which stock manifest it extends. Choose the Quest data folder again.");
    }

    const Result<ManifestFile> stock_file = unwrap_manifest_file(r.stock_manifest);
    Result<dist::ManifestPayload> parsed = stock_file.has_value()
                                               ? dist::read_manifest_payload(stock_file.value().payload, platform::Platform::Android)
                                               : Result<dist::ManifestPayload>(std::vector<Diagnostic>(stock_file.diagnostics().begin(),
                                                                                                       stock_file.diagnostics().end()));
    if (!parsed.has_value()) {
        return refuse("QUEST.PACK.STOCK_MISMATCH",
                      "The Quest game data's manifest does not decode as an Android manifest ("
                          + (parsed.diagnostics().empty() ? std::string("no reason") : parsed.diagnostics().front().message)
                          + "). Choose the Quest data folder again.", stock_manifest_text(r));
    }
    dist::ManifestPayload payload = std::move(parsed.value());
    dist::Manifest&       manifest = payload.manifest;

    std::unordered_map<AssetKey, std::size_t, AssetKeyHash> stock_rows;
    stock_rows.reserve(manifest.resources.size());
    for (std::size_t i = 0; i < manifest.resources.size(); ++i)
        stock_rows.emplace(AssetKey{manifest.resources[i].type_hash, manifest.resources[i].resource_hash}, i);

    // Our rows across the family, in packing order; a key two levels carry is written once when the bytes agree.
    std::vector<OurRow> rows;
    std::unordered_map<AssetKey, std::size_t, AssetKeyHash> row_of;
    std::map<AssetKey, AssetKey> replaced;   // stock key -> our row
    // The map's level takes the name the headset loads: its own, or the replaced level's, whose tables its rows then stand in
    // for. Its family copies are always their own levels.
    std::optional<LevelRename> main_level;
    u64                        asked_for = 0;   // with replace_level: the name a level asks for to load the map
    if (!r.level_name.empty()) {
        const u64         pc = static_cast<u64>(rad_hash(r.level_name));
        const std::string name = r.replace_level.value_or(quest_load_name(r.level_name, QuestApk::Standard));
        main_level = LevelRename{r.level_name, name, pc, static_cast<u64>(rad_hash(name))};
        if (r.replace_level) {
            if (!name.ends_with(kQuestLevelSuffix))
                return refuse("QUEST.PACK.REPLACES_NOTHING", name + " is not a level a session loads, so a map cannot take its place. Choose another one.", name);
            asked_for = static_cast<u64>(rad_hash(std::string_view(name).substr(0, name.size() - kQuestLevelSuffix.size())));
        }
    }
    const u64 main_level_key = main_level ? main_level->quest : u64{0};
    const std::vector<LevelRename> renames = level_renames(std::move(main_level), r.levels, r.level_names, QuestApk::Standard);
    std::deque<std::vector<u8>> renamed_rows;   // stable: rows[].bytes point into it
    const std::function<std::string(u64)> names = [&](u64 hash) {
        for (const LevelRename& level : renames) {
            if (hash == level.pc) return level.pc_name;
            if (hash == level.quest) return level.quest_name;
        }
        return r.name_of ? r.name_of(hash) : std::string();
    };
    const auto row_text = [&](const AssetKey& k) { return quest_row_name(k.first, k.second, names); };
    const auto stock_text = [&](const AssetKey& k) { return row_text(k); };
    const auto level_text = [&](std::size_t level) {
        return level < r.level_names.size() && !r.level_names[level].empty() ? r.level_names[level] : std::to_string(level + 1);
    };
    for (std::size_t level = 0; level < r.levels.size(); ++level) {
        const QuestEmitOutput& out = r.levels[level];
        const std::span<const u8> bytes = out.package.bytes();
        std::size_t at = 0;
        for (const IndexEntry& e : out.package.index()) {
            if (at + e.bytes > bytes.size()) return refuse("QUEST.PACK.WRITE", "A Quest level's package index runs past its bytes.");
            const LevelRename* own = find_rename(renames, static_cast<u64>(e.name));
            const AssetKey key{static_cast<u64>(e.type), own ? own->quest : static_cast<u64>(e.name)};
            std::span<const u8> row = bytes.subspan(at, e.bytes);
            at += e.bytes;
            if (own) {
                std::optional<std::vector<u8>> renamed = rename_level_row(key.first, row, own->pc, own->quest);
                if (!renamed) return refuse("QUEST.PACK.WRITE", "The level row " + row_text(key) + " does not decode, so the level name inside it cannot be changed for Quest.", key);
                row = renamed_rows.emplace_back(std::move(*renamed));
            }
            // A row that asks for the map by its PC name must ask for the level it replaces.
            const u64 map_name = static_cast<u64>(rad_hash(r.level_name));
            if (asked_for != 0 && may_name_pc_level(key.first, static_cast<u64>(e.name), map_name) && holds_word(row, map_name))
                row = renamed_rows.emplace_back(replace_word(row, map_name, asked_for));
            const auto [it, fresh] = row_of.emplace(key, rows.size());
            if (fresh) {
                rows.push_back({key, row, level, static_cast<u64>(e.name)});
            } else if (!std::ranges::equal(rows[it->second].bytes, row)) {
                return refuse("QUEST.PACK.KEY_CONFLICT",
                              "The family's levels " + level_text(rows[it->second].level) + " and " + level_text(level)
                                  + " write different bytes for " + row_text(key) + ". This is an editor defect; please report it.",
                              key);
            }
        }
        for (const auto& [stock, emitted] : out.stock_replaced) {
            const LevelRename* own = find_rename(renames, emitted.second);
            const AssetKey     ours{emitted.first, own ? own->quest : emitted.second};
            const auto [it, fresh] = replaced.emplace(stock, ours);
            if (!fresh && it->second != ours) {
                return refuse("QUEST.PACK.KEY_CONFLICT", "Two levels of the family replace the stock " + row_text(stock) + " with different rows.",
                              stock);
            }
        }
    }
    for (const OurRow& row : rows) {
        for (const LevelRename& level : renames) {
            if (may_name_pc_level(row.key.first, row.emitted_name, level.pc) || !holds_word(row.bytes, level.pc)) continue;
            return refuse("QUEST.PACK.PC_LEVEL_HASH", "The " + row_text(row.key) + " still names the PC level " + level.pc_name +
                                                          ". This is an editor defect; please report it.", row.key);
        }
    }
    if (asked_for != 0 && std::ranges::none_of(replaced, [&](const auto& pair) { return pair.first.second == main_level_key; }))
        return refuse("QUEST.PACK.REPLACES_NOTHING", "This Quest game data has no level " + *r.replace_level + " to replace. Choose another one.", *r.replace_level);
    // A pack extends one manifest, but the headset loads every stock manifest: a key another one holds is taken too.
    const bool extended_only = quest_pack_mutant() == QuestPackMutant::ExtendedManifestOnly;
    const auto in_other_manifest = [&](const AssetKey& k) {
        return !extended_only && !stock_rows.contains(k) && r.stock_holds && r.stock_holds(k.first, k.second);
    };
    for (const auto& [stock, ours] : replaced) {
        if (in_other_manifest(stock)) {
            return refuse("QUEST.PACK.KEY_CONFLICT",
                          "The level replaces the stock " + row_text(stock) + ", which another Quest manifest holds; a pack can only "
                          "replace rows of the manifest it extends. This is an editor defect; please report it.", stock);
        }
        if (!stock_rows.contains(stock)) {
            return refuse("QUEST.PACK.STOCK_MISMATCH",
                          "The level replaces " + stock_text(stock) + " of the stock game, which this Quest game data does not have. "
                          "Export again against the headset's game data.", stock);
        }
        if (!row_of.contains(ours)) {
            return refuse("QUEST.PACK.WRITE", "A stock replacement names " + stock_text(ours) + ", which the level did not write.", ours);
        }
    }
    // A row under a stock key replaces it for every level on the headset, so it must be one the emitter reported.
    for (const OurRow& row : rows) {
        const auto rep = replaced.find(row.key);
        if (stock_rows.contains(row.key) && (rep == replaced.end() || rep->second != row.key)) {
            return refuse("QUEST.PACK.KEY_CONFLICT",
                          "One of the pack's rows, " + stock_text(row.key) + ", has the key of a stock Quest row but is not listed as a "
                          "stock replacement, so it would change the stock game without saying so. This is an editor defect; please "
                          "report it.", row.key);
        }
        if (in_other_manifest(row.key)) {
            return refuse("QUEST.PACK.KEY_CONFLICT",
                          "One of the pack's rows, " + stock_text(row.key) + ", has the key of a row in another stock Quest manifest, so "
                          "the headset would hold two rows under one key. This is an editor defect; please report it.", row.key);
        }
    }
    for (const QuestEmitOutput& out : r.levels) {
        for (const AssetKey& listed : out.quest_load_list) {
            // A level's own rows were renamed to the name the headset loads above, and so was the load list naming them.
            const LevelRename* renamed = perf::mutant("quest-pack-list-pc-name") ? nullptr : find_rename(renames, listed.second);
            const AssetKey k{listed.first, renamed ? renamed->quest : listed.second};
            if (!row_of.contains(k) && !stock_rows.contains(k) && !(r.stock_holds && r.stock_holds(k.first, k.second))) {
                return refuse("QUEST.PACK.STOCK_MISMATCH",
                              "The level loads " + stock_text(k) + ", which neither the pack nor this Quest game data holds. Export again "
                              "against the headset's game data.", k);
            }
        }
    }

    // The game opens a script as a library of its app, never from a package, so each of ours goes beside the package too.
    std::map<u64, std::vector<u8>>     libraries;
    std::map<u64, std::span<const u8>> programs;
    const u64 script_type = platform::retype(script::kStreamingScriptType, platform::Platform::Android).value_or(0);
    for (const OurRow& row : rows) {
        if (row.key.first != script_type) continue;
        if (stock_rows.contains(row.key) || in_other_manifest(row.key))
            return refuse("QUEST.PACK.KEY_CONFLICT", "The script " + row_text(row.key) + " has the name of one of the game's own scripts, and the headset would "
                          "run the game's. This is an editor defect; please report it.", row.key);
        if (const auto program = r.programs.find(row.emitted_name); program != r.programs.end()) {
            programs.emplace(row.key.second, program->second);
            continue;
        }
        Result<script::QuestScriptResource> resource = script::unwrap_quest_script(row.bytes, row_text(row.key));
        const bool   from_game = std::ranges::find(r.game_scripts, row.emitted_name) != r.game_scripts.end();
        const auto   check = from_game ? script::elf_loads : script::elf_validate;
        const Status loads = resource.has_value() ? check(resource.value().elf, row_text(row.key))
                                                  : Status(std::vector<Diagnostic>(resource.diagnostics().begin(), resource.diagnostics().end()));
        if (!loads.ok()) return loads;
        libraries.emplace(row.key.second, std::move(resource.value().elf));
    }

    const u32 stock_parts = manifest.package_count;
    const u32 alignment = manifest.resources.empty() ? 16 : manifest.resources.front().package_index;
    std::vector<std::vector<u8>> parts(1);
    std::vector<u8>              frame;
    std::vector<dist::ResourceIndexEntry> placed(rows.size());
    std::vector<std::size_t>     in_frame;
    Status                       overflow;
    // EVR-Runtime takes a manifest only when each part's frames are followed by one record holding the part's size.
    const auto end_part = [&] {
        manifest.frames.push_back({stock_parts + static_cast<u32>(parts.size() - 1), static_cast<u32>(parts.back().size()), 0, 0});
    };
    const auto flush = [&]() {
        if (frame.empty()) return;
        std::vector<u8> encoded = dist::zstd_raw_frame(frame);
        if (parts.back().size() + encoded.size() > kPartLimit && !parts.back().empty()) {
            end_part();
            parts.emplace_back();
        }
        if (encoded.size() > kPartLimit) {
            overflow = refuse("QUEST.PACK.TOO_MANY_PARTS", "One Quest row is larger than a package part (2 GiB). Set a Quest texture cap.");
        }
        for (const std::size_t k : in_frame) placed[k].frame_index = static_cast<u32>(manifest.frames.size());
        manifest.frames.push_back({stock_parts + static_cast<u32>(parts.size() - 1), static_cast<u32>(parts.back().size()),
                                   static_cast<u32>(encoded.size()), static_cast<u32>(frame.size())});
        parts.back().insert(parts.back().end(), encoded.begin(), encoded.end());
        frame.clear();
        in_frame.clear();
    };
    for (std::size_t k = 0; k < rows.size(); ++k) {
        if (!frame.empty() && frame.size() + rows[k].bytes.size() > kFrameTarget) flush();
        placed[k] = {rows[k].key.first, rows[k].key.second, 0, static_cast<u32>(frame.size()), static_cast<u32>(rows[k].bytes.size()), alignment};
        in_frame.push_back(k);
        frame.insert(frame.end(), rows[k].bytes.begin(), rows[k].bytes.end());
    }
    flush();
    if (!overflow.ok()) return overflow;
    if (parts.back().empty()) return refuse("QUEST.PACK.WRITE", "The Quest pack has no row to write.");
    end_part();
    if (parts.size() > kMaxAddedParts) {
        return refuse("QUEST.PACK.TOO_MANY_PARTS",
                      "The Quest pack needs " + std::to_string(parts.size()) + " package parts; a headset pack holds at most 7. Set a Quest "
                      "texture cap or remove content.");
    }

    for (const auto& [stock, ours] : replaced) {
        dist::ResourceIndexEntry& entry = manifest.resources[stock_rows.at(stock)];
        const dist::ResourceIndexEntry& from = placed[row_of.at(ours)];
        entry.frame_index = from.frame_index;
        entry.offset = from.offset;
        entry.size = from.size;
    }
    for (std::size_t k = 0; k < rows.size(); ++k)
        if (!stock_rows.contains(rows[k].key)) manifest.resources.push_back(placed[k]);

    manifest.package_count = stock_parts + static_cast<u32>(parts.size());

    const std::vector<u8> new_payload = dist::write_manifest_payload(payload);
    const std::vector<u8> zframe = dist::zstd_raw_frame(new_payload);
    std::vector<u8>       manifest_file{'Z', 'S', 'T', 'D'};
    put_u32(manifest_file, stock_file.value().header_align);
    put_u64(manifest_file, new_payload.size());
    put_u64(manifest_file, zframe.size());
    manifest_file.insert(manifest_file.end(), zframe.begin(), zframe.end());

    ContentPack pack;
    pack.id = r.pack_id;
    pack.version = r.version;
    pack.base_manifests.emplace(key_spelling(HexKey(r.stock_manifest_id)), dist::digest_hex(dist::Digest::Sha256, r.stock_manifest));
    pack.replaces_level = r.replace_level;
    for (const auto& [stock, ours] : replaced)
        if (stock != ours) pack.swapped.push_back({stock, ours});
    std::vector<ContentMember> members{{manifest_member(r.stock_manifest_id), manifest_file}};
    for (std::size_t p = 0; p < parts.size(); ++p) members.push_back({package_member(r.stock_manifest_id, stock_parts + static_cast<u32>(p)), parts[p]});
    for (const auto& [script, library] : libraries) members.push_back({library_member(script), library});
    for (const auto& [script, program] : programs) members.push_back({program_member(script), program});
    return write_content_pack(r.out_file, std::move(pack), members, r.check);
}

std::string quest_stock_replacement_message(std::optional<std::string_view> replaced_level, std::size_t stock_rows) {
    if (quest_pack_mutant() == QuestPackMutant::SilentStockSentence) return {};
    std::string out;
    if (replaced_level) out = "Replaces " + std::string(*replaced_level) + " on your headset.";
    if (!replaced_level && stock_rows > 0) {
        out = std::to_string(stock_rows) + (stock_rows == 1 ? " stock row changes" : " stock rows change") + " for every level.";
    }
    return out;
}

}  // namespace echo::quest
