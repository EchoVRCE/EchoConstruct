// The Quest .nevrmap (CDN_DESIGN 10.4 E4, 5.4 Quest): each Android row routed by its ledger row, then the E1 writer.
#include <echo/quest/quest_nevrmap_writer.hpp>

#include <algorithm>
#include <cstdio>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/codecs/texture_author.hpp>
#include <echo/quest/closure.hpp>
#include <echo/quest/texture_quest_encode.hpp>

#include "emit_detail.hpp"
#include "steps_common.hpp"

namespace echo::quest {
namespace {

using nevrmap::hash_digits;
using nevrmap::NevrmapFinding;
using nevrmap::StockMark;

std::string key_text(u64 type, u64 name) { return hash_digits(type) + "." + hash_digits(name); }

std::optional<nevrmap::Sha256> sha256_of(std::span<const u8> bytes) {
    const std::string hex = dist::digest_hex(dist::Digest::Sha256, bytes);
    nevrmap::Sha256   out{};
    if (hex.size() != out.size() * 2) return std::nullopt;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        out[i] = static_cast<u8>(nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]));
    }
    return out;
}

const dist::StockScript* listed_script(std::span<const dist::StockScript> scripts, u64 hash) {
    const auto at = std::lower_bound(scripts.begin(), scripts.end(), hash, [](const dist::StockScript& s, u64 h) { return s.hash < h; });
    return at != scripts.end() && at->hash == hash ? &*at : nullptr;
}

// The stock the E1 writer sees for a Quest package: the Quest install, except that a shipped byte is checked against
// the PC lists too (CDN_DESIGN 10.4: "against the Quest and PC lists").
class QuestPublishStock final : public nevrmap::StockFacts {
public:
    explicit QuestPublishStock(const QuestNevrmapSources& src)
        : quest_(src.quest_stock), pc_(src.pc_stock), scripts_(src.quest_scripts), quest_parent_(src.quest_parent) {
        script_hashes_.reserve(scripts_.size());
        for (const dist::StockScript& s : scripts_) script_hashes_.push_back(s.hash);
    }
    bool         contains(u64 type, u64 name) const override { return quest_.contains(type, name); }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override { return quest_.same_bytes(type, name, bytes); }
    bool         contains_bytes_sha256(const nevrmap::Sha256& sha) const override {
        return quest_.contains_bytes_sha256(sha) || pc_.contains_bytes_sha256(sha);
    }
    // The Quest list when the caller has one: an Android extract's index lists no scripts of its own.
    std::span<const u64> stock_scripts() const override { return scripts_.empty() ? quest_.stock_scripts() : std::span<const u64>(script_hashes_); }
    std::optional<nevrmap::Sha256> stock_script_sha256(u64 asset) const override {
        if (scripts_.empty()) return quest_.stock_script_sha256(asset);
        const dist::StockScript* listed = listed_script(scripts_, asset);
        return listed != nullptr ? std::optional(listed->file_sha256) : std::nullopt;
    }
    Result<std::vector<u8>> stock_script_bytes(u64 asset) const override { return quest_.stock_script_bytes(asset); }
    std::optional<u64>             stock_parent(u64 level) const override { return quest_parent_ ? quest_parent_(level) : quest_.stock_parent(level); }
    Result<std::vector<u8>>        stock_bytes(u64 type, u64 name) const override { return quest_.stock_bytes(type, name); }
    std::optional<u64>             find_stock_block(std::span<const u8> bytes) const override {
        if (const std::optional<u64> quest = quest_.find_stock_block(bytes)) return quest;
        return pc_.find_stock_block(bytes);
    }

private:
    const nevrmap::StockFacts&         quest_;
    const nevrmap::StockFacts&         pc_;
    std::span<const dist::StockScript> scripts_;
    std::function<std::optional<u64>(u64)> quest_parent_;
    std::vector<u64>                   script_hashes_;
};

enum class Route : u8 { Ship, Recipe, Standin, Reference, Drop, Refuse, Unexplained, ScriptOverride, ScriptCopy };

struct Decision {
    Route                    route{};
    const LedgerRow*         source{};
    const StockMark*         derived{};   // the PC mark of a Duplicate asset row
    std::optional<StockMark> recipe;      // the same mark re-pointed at the Quest stock source
};

struct Routed {
    dist::MapFile               map;
    std::vector<StockMark>      marks;
    std::vector<u64>            standins;
    std::vector<NevrmapFinding> findings;
};

u64 texture_gpu_android() {
    static const u64 type = emit::android_type(detail::family_type_hash("cgtextureresource", true)).value_or(0);
    return type;
}

// A Duplicate asset row is a recipe when its Quest output is a small edit of the Quest game's own copy of the mark's
// asset (the same rule and cap the E1 writer applies), and is stood in otherwise. It never ships as the map's own row.
Decision route_derived_row(const dist::MapResource& r, const StockMark& mark, const QuestNevrmapSources& src,
                           const nevrmap::StockBlockFinder& finder, std::size_t& insert_used) {
    Decision d{Route::Standin, nullptr, &mark, std::nullopt};
    if (r.bytes.size() < nevrmap::kStockBytesMinSize) {
        d.route = Route::Ship;   // 5.4's floor: equal bytes this small are no evidence of stock
        return d;
    }
    if (!src.quest_stock.contains(r.type_hash, mark.name)) return d;
    const Result<std::vector<u8>> stock = src.quest_stock.stock_bytes(r.type_hash, mark.name);
    if (!stock.has_value()) return d;
    const std::optional<nevrmap::Sha256> sha = sha256_of(stock.value());
    if (!sha) return d;
    // E1's rule, its re-authoring measure included (OI-3, CODE_AUDIT_EC1 M1); a derived row it would ship as authored
    // (over the caps, re-authored) is still stood in here, which OI-3 also allows.
    const nevrmap::ShipDecision decision = nevrmap::classify_shipped(r.bytes, std::span<const u8>(stock.value()), finder, insert_used);
    if (decision.route != nevrmap::ShipRoute::Recipe) return d;
    d.route = Route::Recipe;
    d.recipe = StockMark{r.type_hash, mark.name, *sha, r.type_hash, r.resource_hash};
    return d;
}

Routed route_rows(const QuestNevrmapRows& rows, const QuestNevrmapSources& src, const nevrmap::StockFacts& publish) {
    Routed out;
    out.map = rows.map;
    out.map.resources.clear();
    const auto add = [&](Severity severity, std::string_view code, std::string message, u64 type, u64 name) {
        out.findings.push_back({{severity, std::string(code), std::move(message), key_text(type, name), std::nullopt}, {}, type, name});
    };
    if (!perf::mutant("quest-nevrmap-drops-level-notes")) {
        for (const ConversionEntry& note : rows.level_notes)
            out.findings.push_back({{note.severity, note.rule, render_entry(note), note.subject, std::nullopt}, {}, note.type, note.name});
    }

    std::unordered_map<AssetKey, const LedgerRow*, AssetKeyHash> source_of;
    for (const std::span<const LedgerRow> ledger : rows.ledgers) {
        for (const LedgerRow& row : ledger) {
            if (row.outcome == LedgerOutcome::Dropped) continue;
            const auto index = [&](AssetKey key) {
                if (key.second == rows.pc_level) key.second = rows.quest_level;
                source_of.emplace(key, &row);
            };
            if (!row.outputs.empty()) {
                for (const AssetKey& output : row.outputs) index(output);
            } else if (const std::optional<u64> android = emit::android_type(row.type)) {
                index({*android, row.name});
            }
        }
    }

    const nevrmap::StockBlockFinder finder = [&](std::span<const u8> bytes) { return publish.find_stock_block(bytes); };
    const bool trusts_derived = perf::mutant("quest-nevrmap-trusts-derived");
    const bool ships_pc_stock = perf::mutant("quest-nevrmap-ships-pc-stock");
    const bool ships_referenced = perf::mutant("quest-nevrmap-ships-referenced");
    const bool ships_stock_script = perf::mutant("quest-nevrmap-ships-stock-script");
    const u64  script_type = quest_stock_script_type();
    std::vector<nevrmap::Sha256> stock_script_shas;
    stock_script_shas.reserve(src.quest_scripts.size());
    for (const dist::StockScript& s : src.quest_scripts) stock_script_shas.push_back(s.file_sha256);
    std::sort(stock_script_shas.begin(), stock_script_shas.end());
    std::vector<Decision>                decisions(rows.map.resources.size());
    std::unordered_set<const LedgerRow*> stood_in;   // a stand-in replaces the whole asset: its texture and GPU file together
    std::size_t                          insert_used = 0;
    for (std::size_t i = 0; i < decisions.size(); ++i) {
        const dist::MapResource& r = rows.map.resources[i];
        Decision&                d = decisions[i];
        if (r.type_hash == script_type && !src.quest_scripts.empty()) {
            if (const std::optional<nevrmap::Sha256> sha = sha256_of(r.bytes)) {
                if (const dist::StockScript* stock = listed_script(src.quest_scripts, r.resource_hash)) {
                    d.route = *sha != stock->file_sha256 ? Route::ScriptOverride : ships_stock_script ? Route::Ship : Route::Reference;
                    continue;
                }
                if (r.bytes.size() >= nevrmap::kStockBytesMinSize && std::binary_search(stock_script_shas.begin(), stock_script_shas.end(), *sha)) {
                    d.route = Route::ScriptCopy;
                    continue;
                }
            }
        }
        const auto               found = source_of.find({r.type_hash, r.resource_hash});
        if (found == source_of.end()) {
            d.route = Route::Unexplained;
            continue;
        }
        const LedgerRow& source = *found->second;
        const auto       mark = std::find_if(src.derived_marks.begin(), src.derived_marks.end(),
                                             [&](const StockMark& m) { return m.row_type == source.type && m.row_name == source.name; });
        if (mark != src.derived_marks.end() && !trusts_derived) {
            d = route_derived_row(r, *mark, src, finder, insert_used);
        } else if (source.cause == "STANDIN") {
            d.route = Route::Standin;
        } else if (src.pc_stock.contains(source.type, source.name)) {
            if (src.quest_stock.contains(r.type_hash, r.resource_hash)) {
                d.route = ships_referenced ? Route::Ship : Route::Reference;
            } else if (ships_pc_stock) {
                d.route = Route::Ship;
            } else {
                d.route = src.optional_row && src.optional_row(source) ? Route::Drop : Route::Refuse;
            }
        } else {
            d.route = Route::Ship;
        }
        d.source = &source;
        if (d.route == Route::Standin) stood_in.insert(&source);
    }

    const Result<QuestTextureFiles>& standin = quest_standin_texture();
    for (std::size_t i = 0; i < decisions.size(); ++i) {
        const dist::MapResource& r = rows.map.resources[i];
        Decision&                d = decisions[i];
        const std::string        subject = key_text(r.type_hash, r.resource_hash);
        if (d.source != nullptr && stood_in.contains(d.source)) d.route = Route::Standin;
        switch (d.route) {
            case Route::Ship: out.map.resources.push_back(r); break;
            case Route::Recipe:
                out.map.resources.push_back(r);
                out.marks.push_back(*d.recipe);
                break;
            case Route::Reference:
                add(Severity::Info, kFindingQuestReferenced,
                    "The Quest package leaves out " + subject + ": it is a game file the Quest game ships under the same key, so the headset uses its own copy.",
                    r.type_hash, r.resource_hash);
                break;
            case Route::Drop:
                add(Severity::Warning, kFindingQuestStockDropped,
                    "The Quest package leaves out " + subject + ", the Quest form of the PC game's file " + key_text(d.source->type, d.source->name) +
                        ": game files are never uploaded and the Quest game has no such file. The map loads without it on Quest.",
                    r.type_hash, r.resource_hash);
                break;
            case Route::Refuse:
                add(Severity::Blocking, kFindingQuestStockDerived,
                    "The Quest package would carry " + subject + ", a conversion of the PC game's file " + key_text(d.source->type, d.source->name) +
                        ", and game files are never uploaded. The Quest game has no such file. Use an asset of your own, or one the Quest game ships.",
                    r.type_hash, r.resource_hash);
                break;
            case Route::ScriptOverride:
                add(Severity::Blocking, nevrmap::kFindingScriptOverride,
                    "The Quest package would replace the Quest game's own script " + subject + ". A CDN map may only add scripts.", r.type_hash,
                    r.resource_hash);
                break;
            case Route::ScriptCopy:
                add(Severity::Blocking, nevrmap::kFindingStockBytes,
                    "The Quest package would carry " + subject + ", a copy of one of the Quest game's own scripts under a new name. Game files are never uploaded.",
                    r.type_hash, r.resource_hash);
                break;
            case Route::Unexplained:
                add(Severity::Blocking, kFindingQuestLedger,
                    "The Quest export wrote " + subject + " without a ledger row, so where its bytes came from is unknown and it cannot be published. "
                        "This is an editor defect; please report it.",
                    r.type_hash, r.resource_hash);
                break;
            case Route::Standin: {
                const bool texture = r.type_hash == kfclvl::kTypeTextureAndroid;
                const bool gpu = r.type_hash == texture_gpu_android() && texture_gpu_android() != 0;
                const bool streamed = r.type_hash == kfclvl::kTypeRawTexturePackfileAndroid || r.type_hash == kfclvl::kTypeRawTexturePackfileCacheAndroid;
                if (streamed) break;   // the stand-in is fully resident: the original's streamed levels are not needed
                if ((texture || gpu) && !standin.has_value()) {
                    for (const Diagnostic& diag : standin.diagnostics()) out.findings.push_back({diag, {}, r.type_hash, r.resource_hash});
                    break;
                }
                if (!texture && !gpu) {
                    add(Severity::Blocking, kFindingQuestStockDerived,
                        "The Quest package cannot carry " + subject +
                            (d.derived ? ", a Duplicate asset copy of the game's file " + key_text(d.derived->type, d.derived->name) +
                                             ": your edits do not fit the Quest game's copy of it"
                                       : ": the Quest export could not convert it") +
                            ", and there is no stand-in for this kind of asset. Game files are never uploaded. Make the asset from your own files instead.",
                        r.type_hash, r.resource_hash);
                    break;
                }
                out.map.resources.push_back({r.type_hash, r.resource_hash, texture ? std::span<const u8>(standin.value().resource)
                                                                                   : std::span<const u8>(standin.value().gpu)});
                if (!texture) break;
                out.standins.push_back(r.resource_hash);
                add(Severity::Warning, kFindingQuestStandin,
                    "On Quest, " + subject + " is a plain magenta stand-in made from no game files" +
                        (d.derived ? ": it is a Duplicate asset copy of the game's file " + key_text(d.derived->type, d.derived->name) +
                                         ", and your edits do not fit the Quest game's copy of it"
                                   : ": the Quest export could not convert it") +
                        ". Game files are never uploaded.",
                    r.type_hash, r.resource_hash);
                break;
            }
        }
    }
    std::sort(out.standins.begin(), out.standins.end());
    out.standins.erase(std::unique(out.standins.begin(), out.standins.end()), out.standins.end());
    return out;
}

bool any_blocking(std::span<const NevrmapFinding> findings) {
    return std::any_of(findings.begin(), findings.end(), [](const NevrmapFinding& f) { return f.diagnostic.severity == Severity::Blocking; });
}

}  // namespace

const Result<QuestTextureFiles>& quest_standin_texture() {
    static const Result<QuestTextureFiles> built = [] {
        constexpr u32 kSide = 4;
        constexpr u32 kBgra8 = 87;   // DXGI_FORMAT_B8G8R8A8_UNORM: authored by texture_author, stored raw on Quest
        model::TextureMip mip{kSide, kSide, {}};
        for (u32 i = 0; i < kSide * kSide; ++i) mip.blocks.insert(mip.blocks.end(), {0xFF, 0x00, 0xFF, 0xFF});
        model::TextureBody body;
        body.dxgi_format = kBgra8;
        body.streaming_disabled = true;
        body.mips.push_back(std::move(mip));
        const Result<codecs::TextureResource> pc = codecs::texture_resource_from_body(body);
        if (!pc.has_value() || pc.value().images.size() != 1) {
            return Result<QuestTextureFiles>(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.STANDIN.TEXTURE",
                                                                       "The Quest stand-in texture could not be built. This is an editor defect; please report it.",
                                                                       {}, std::nullopt}});
        }
        QuestTextureRules rules;
        rules.formats = {QuestFormatRule{kBgra8, kQuestRawRgba8, 1, 1, 4, "Quest stand-in"}};
        const Result<QuestTexture> quest = transform_texture(pc.value(), rules);
        if (!quest.has_value()) return Result<QuestTextureFiles>(std::vector<Diagnostic>(quest.diagnostics().begin(), quest.diagnostics().end()));
        const codecs::TextureImage&             image = pc.value().images.front();
        const std::span<const u8>               texels = std::span<const u8>(pc.value().payload).subspan(image.offset, image.bytes);
        const std::vector<std::span<const u8>> images{texels};
        return write_quest_texture(quest.value(), images);
    }();
    return built;
}

Status quest_nevrmap_rows(const QuestNevrmapRequest& r, QuestNevrmapRows& out, std::deque<std::vector<u8>>& renamed_rows) {
    if (r.context == nullptr) {
        return Status(std::vector{Diagnostic{Severity::Blocking, "QUEST.MAP.WRITE", "The Quest game data is not loaded, so the Quest package cannot be written.",
                                             r.map.name, std::nullopt}});
    }
    const QuestMapStock stock(*r.context);
    QuestMapRequest     request;
    request.map = r.map;
    request.levels = r.levels;
    request.context = r.context;
    request.apk = r.apk;
    out.level_notes.clear();
    if (Status gathered = gather_quest_map(request, stock, out.map, renamed_rows, &out.level_notes); !gathered.ok()) return gathered;
    out.pc_level = static_cast<u64>(rad_hash(r.map.name));
    out.quest_level = static_cast<u64>(rad_hash(out.map.name));
    out.map.name = r.map.name;   // the CDN id: the E1 writer names the level <id>_lowspec itself
    out.ledgers.clear();
    for (const QuestEmitOutput& level : r.levels) out.ledgers.emplace_back(level.ledger);
    return Status{};
}

// The Quest data's own type: StreamingScriptAndroid rows hold the modules (a 16-byte id, a u32 size, the ELF), while
// the CScriptResourceAndroid rows of the same names are 4-byte stubs (read from the stock Quest extract).
u64 quest_stock_script_type() { return static_cast<u64>(rad_hash("StreamingScriptAndroid")); }

Result<std::vector<dist::StockScript>> quest_stock_scripts(const PlatformCorpus& corpus) {
    const auto refuse = [](std::string message) {
        return std::vector{Diagnostic{Severity::Blocking, "QUEST.STOCK_SCRIPTS", std::move(message), {}, std::nullopt}};
    };
    const u64 script_type = quest_stock_script_type();
    if (corpus.platform != Platform::Android) return refuse("The Quest game's scripts are listed from Quest data, and this is another platform's.");
    std::vector<dist::StockScript> scripts;
    bool                           digest_failed = false;
    const auto is_script = [script_type](const dist::ResourceIndexEntry& row) {
        return row.type_hash == script_type && row.size >= nevrmap::kStockBytesMinSize;
    };
    const Status visited = corpus.for_each_row([&](const CorpusManifest&, const dist::ResourceIndexEntry& row, std::span<const u8> bytes) {
        const std::optional<nevrmap::Sha256> sha = sha256_of(bytes);
        if (!sha) {
            digest_failed = true;
            return;
        }
        scripts.push_back({row.resource_hash, *sha});
    }, is_script);
    if (!visited.ok()) return std::vector<Diagnostic>(visited.diagnostics().begin(), visited.diagnostics().end());
    if (digest_failed) return refuse("SHA-256 is unavailable from Windows CNG.");
    std::sort(scripts.begin(), scripts.end(), [](const dist::StockScript& a, const dist::StockScript& b) {
        return a.hash != b.hash ? a.hash < b.hash : a.file_sha256 < b.file_sha256;
    });
    scripts.erase(std::unique(scripts.begin(), scripts.end(), [](const dist::StockScript& a, const dist::StockScript& b) { return a.hash == b.hash; }),
                  scripts.end());
    // The stock Quest game has hundreds; none means these rows are not where the scripts are, and an empty list
    // would route every script by the ledger alone without a word.
    if (scripts.empty()) {
        return std::vector{Diagnostic{Severity::Blocking, std::string(kQuestStockScriptsEmpty),
                                      "The Quest data holds no StreamingScriptAndroid row of 64 bytes or more, so the Quest game's own scripts "
                                      "cannot be told apart from the map's. Choose the Quest data folder of an installed game.",
                                      {}, std::nullopt}};
    }
    return scripts;
}

std::vector<NevrmapFinding> quest_nevrmap_findings(const QuestNevrmapRows& rows, const QuestNevrmapSources& src) {
    const QuestPublishStock     publish(src);
    Routed                      routed = route_rows(rows, src, publish);
    std::vector<NevrmapFinding> writer = nevrmap::nevrmap_findings(routed.map, publish, nevrmap::kPlatformQuest, routed.marks);
    routed.findings.insert(routed.findings.end(), std::make_move_iterator(writer.begin()), std::make_move_iterator(writer.end()));
    return std::move(routed.findings);
}

Result<QuestNevrmapResult> write_quest_nevrmap(const QuestNevrmapRows& rows, const QuestNevrmapSources& src, nevrmap::NevrmapOptions options,
                                               const std::filesystem::path& scratch_dir, const std::filesystem::path& out_dir) {
    const QuestPublishStock publish(src);
    Routed                  routed = route_rows(rows, src, publish);
    if (any_blocking(routed.findings)) {
        std::vector<NevrmapFinding> writer = nevrmap::nevrmap_findings(routed.map, publish, nevrmap::kPlatformQuest, routed.marks);
        std::vector<Diagnostic>     diagnostics;
        for (const NevrmapFinding& f : routed.findings) diagnostics.push_back(f.diagnostic);
        for (const NevrmapFinding& f : writer) diagnostics.push_back(f.diagnostic);
        return diagnostics;
    }
    options.platform = nevrmap::kPlatformQuest;
    options.derived_marks = routed.marks;
    options.standins = routed.standins;
    Result<std::filesystem::path> file = nevrmap::write_nevrmap(routed.map, publish, options, scratch_dir, out_dir);
    if (!file.has_value()) return std::vector<Diagnostic>(file.diagnostics().begin(), file.diagnostics().end());
    return QuestNevrmapResult{std::move(file.value()), std::move(routed.findings), std::move(routed.standins)};
}

}  // namespace echo::quest
