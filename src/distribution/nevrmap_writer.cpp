#include <echo/distribution/nevrmap_writer.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ostream>
#include <streambuf>
#include <system_error>
#include <unordered_map>

#include <echo/distribution/nevrres_writer.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/data_overlay.hpp>
#include <echo/foundation/keys.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>

#include <miniz.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace echo::nevrmap {
namespace {

namespace fs = std::filesystem;
using detail::WriterMutant;

std::vector<Diagnostic> copied(std::span<const Diagnostic> d) { return {d.begin(), d.end()}; }

std::string hash_json(u64 v) { return "\"" + hash_hex(v) + "\""; }

std::string key_subject(u64 type, u64 name) { return hash_digits(type) + "." + hash_digits(name); }

std::optional<Sha256> sha256_of(std::span<const u8> bytes) {
    Sha256 out{};
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return std::nullopt;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool               ok = BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0;
    // BCryptHashData takes a ULONG length: feed large members in 1 GiB slices.
    for (std::size_t at = 0; ok && at < bytes.size();) {
        const std::size_t n = std::min<std::size_t>(bytes.size() - at, std::size_t{1} << 30);
        ok = BCryptHashData(hash, const_cast<PUCHAR>(bytes.data() + at), static_cast<ULONG>(n), 0) == 0;
        at += n;
    }
    ok = ok && BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0) == 0;
    if (hash != nullptr) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return std::nullopt;
    return out;
}

std::string sha_hex(const Sha256& sha) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string text(64, '0');
    for (std::size_t i = 0; i < sha.size(); ++i) {
        text[2 * i] = kDigits[sha[i] >> 4];
        text[2 * i + 1] = kDigits[sha[i] & 15];
    }
    return text;
}

std::string json_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (u < 0x20) {
            char escaped[8];
            std::snprintf(escaped, sizeof escaped, "\\u%04x", u);
            out += escaped;
        } else {
            out += c;
        }
    }
    return out + "\"";
}

struct PlatformRules {
    std::string_view name;
    std::string_view level_suffix;
    std::string_view script_prefix, script_extension;
    std::string_view script_magic;
};

constexpr std::array<PlatformRules, 2> kPlatforms{{
    {kPlatformPc, "", "", kPcScriptExtension, "MZ"},
    {kPlatformQuest, kQuestLevelSuffix, kQuestScriptPrefix, kQuestScriptExtension, "\x7F" "ELF"},
}};

const PlatformRules* rules_of(std::string_view platform) {
    for (const PlatformRules& p : kPlatforms) {
        if (p.name == platform) return &p;
    }
    return nullptr;
}

// v1 aliases one JsonConfig key, the arena rules the editor edits, to the map's own <id>_arena_rules.
struct AliasRule {
    std::string_view key_name, alias_suffix;
};
constexpr std::array<AliasRule, 1> kAliasAllowlist{{{"mp_arena_rules", "_arena_rules"}}};

struct ScriptMember {
    u64                 asset{};
    std::span<const u8> dll;
};

struct Rekeyed {
    u64                    asset{}, stock_source{};
    Sha256                 stock_sha256{};
    std::vector<FieldEdit> edits;
    Sha256                 result_sha256{};
    std::size_t            result_size{};
};

struct Derived {
    u64         type{}, name{}, stock_type{}, stock_name{};
    Sha256      stock_sha256{}, result_sha256{};
    std::size_t stock_size{}, result_size{};
    Recipe      recipe;
};

struct ConfigAlias {
    u64              key{}, alias{};
    std::string_view key_name;
    std::string      alias_name;
};

struct Plan {
    const PlatformRules*        platform{};
    std::string                 level_name;
    std::vector<SetRecord>      records;
    std::vector<ScriptMember>   scripts;
    std::vector<Rekeyed>        rekeyed;
    std::vector<ConfigAlias>    aliases;
    std::vector<NevrmapFinding> findings;

    std::span<const StockMark> marks;
    std::vector<Derived>       derived;
    std::vector<u8>            recipe_member;        // every diff recipe's inserts, in derived[] order
    std::size_t                recipe_insert_used{};   // against kRecipeMapInsertMax

    void note(std::string_view code, std::string message, std::string subject, u64 type, u64 name) {
        findings.push_back({{Severity::Info, std::string(code), std::move(message), std::move(subject), {}}, {}, type, name});
    }
    void refuse(std::string_view code, std::string message, std::string subject = {}, u64 type = 0, u64 name = 0,
                std::string_view fix = {}) {
        findings.push_back({{Severity::Blocking, std::string(code), std::move(message), std::move(subject), {}}, fix, type, name});
    }
};

bool is_dotted_version(std::string_view v) {
    std::size_t digits = 0;
    for (const char c : v) {
        if (c >= '0' && c <= '9') {
            if (++digits > 9) return false;
        } else if (c == '.' && digits > 0) {
            digits = 0;
        } else {
            return false;
        }
    }
    return digits > 0;
}

// map_scoped(id, "rekeyed/<hex>") and "kit/<hex>" of every stock script: the names script_rekey ships a re-keyed
// copy under, so such an asset is recognised by its name alone.
std::unordered_map<u64, u64> rekey_sources(std::string_view id, const StockFacts& stock) {
    std::unordered_map<u64, u64> sources;
    for (const u64 asset : stock.stock_scripts()) {
        for (const std::string_view scope : {"rekeyed/", "kit/"}) {
            Result<keys::MapScopedKey> key = keys::map_scoped(id, std::string(scope) + hash_digits(asset));
            if (key.has_value()) sources.emplace(static_cast<u64>(key.value().hash), asset);
        }
    }
    return sources;
}

void plan_identity(const dist::MapFile& map, const StockFacts& stock, std::string_view platform, Plan& plan) {
    plan.platform = rules_of(platform);
    if (plan.platform == nullptr) {
        plan.refuse(kFindingPlatform,
                    "A .nevrmap is built for one platform, windows-x86_64 or android-arm64; '" + std::string(platform) + "' is neither.");
    }
    if (!is_valid_map_id(map.name)) {
        plan.refuse(kFindingId,
                    "An online map id is lower-case letters, digits and '_', starts with a letter and is at most 55 characters (Quest adds "
                    "_lowspec to it). Rename the map.",
                    map.name);
        return;
    }
    plan.level_name = level_name_for(map.name, platform);
    for (const std::string_view level : {std::string_view(map.name), std::string_view(plan.level_name)}) {
        if (!level.empty() && stock.stock_parent(static_cast<u64>(rad_hash(level)))) {
            plan.refuse(kFindingReplacesStock,
                        "The map is named after the game's own level " + std::string(level) +
                            ". An online map only adds a level; export it under a new name.",
                        map.name);
            break;
        }
    }
    if (!is_dotted_version(map.version)) {
        plan.refuse(kFindingVersion, "An online map's version is dotted numbers, such as 1 or 1.2.0; '" + map.version + "' is not.", map.name);
    }
    if (map.parent.empty() || !stock.stock_parent(static_cast<u64>(rad_hash(map.parent)))) {
        plan.refuse(kFindingParent, "A map must load under a level the game ships; '" + map.parent + "' is not one.", map.name);
    }
    if (!map.submode.empty()) {
        plan.refuse(kFindingSubmode,
                    "The " + map.submode +
                        " sub-mode works by changing the game's own data, which online maps may not do yet. Clear the map's sub-mode to "
                        "publish it, or share it as a .kfclvl.",
                    map.name);
    }
    if (map.engine_limits.any()) {
        plan.refuse(kFindingEngineLimits,
                    "The map raises engine limits, which changes the game's own data; online maps may not do that yet. Reset the engine "
                    "limits to publish it, or share it as a .kfclvl.",
                    map.name);
    }
    if (!map.clone_source.empty()) {
        plan.refuse(kFindingClone,
                    "The map was cloned from " + map.clone_source +
                        " and inherits its content at load time, which online maps cannot do yet. Share it as a .kfclvl for now.",
                    map.clone_source);
    }
}

void plan_aliases(const dist::MapFile& map, Plan& plan) {
    if (map.config_redirects.size() > kMaxConfigAliases) {
        plan.refuse(kFindingConfigKey, "A map redirects at most " + std::to_string(kMaxConfigAliases) + " JsonConfig keys.", map.name);
    }
    for (const kfclvl::format2::ConfigRedirect& r : map.config_redirects) {
        const auto rule = std::find_if(kAliasAllowlist.begin(), kAliasAllowlist.end(),
                                       [&](const AliasRule& a) { return static_cast<u64>(rad_hash(a.key_name)) == r.key; });
        if (rule == kAliasAllowlist.end()) {
            plan.refuse(kFindingConfigKey,
                        "The map redirects the game setting 0x" + hash_digits(r.key) + ", and online maps may redirect only mp_arena_rules.",
                        hash_digits(r.key));
            continue;
        }
        std::string alias_name = map.name + std::string(rule->alias_suffix);
        if (static_cast<u64>(rad_hash(alias_name)) != r.alias) {
            plan.refuse(kFindingConfigAlias, std::string(rule->key_name) + " must be redirected to the map's own " + alias_name + ".",
                        hash_digits(r.key) + "->" + hash_digits(r.alias));
            continue;
        }
        plan.aliases.push_back({r.key, r.alias, rule->key_name, std::move(alias_name)});
    }
    std::sort(plan.aliases.begin(), plan.aliases.end(), [](const ConfigAlias& a, const ConfigAlias& b) { return a.key < b.key; });
}

StockBlockFinder block_finder(const StockFacts& stock) {
    return [&stock](std::span<const u8> bytes) { return stock.find_stock_block(bytes); };
}

// A duplicate never ships while stock is in it (CDN_DESIGN 5.4, the ruling on capped duplicates): an edit within the
// recipe caps is a recipe, a heavier one ships as the map's own bytes once no stock block is left in it, else it is
// refused. True when the row goes on through the authored checks.
bool plan_derived(const dist::MapResource& r, const StockMark& mark, const StockFacts& stock, const std::string& subject, Plan& plan) {
    const std::string             source      = key_subject(mark.type, mark.name);
    const Result<std::vector<u8>> stock_bytes = stock.stock_bytes(mark.type, mark.name);
    const std::optional<Sha256>   stock_sha   = stock_bytes.has_value() ? sha256_of(stock_bytes.value()) : std::nullopt;
    if (!stock_sha || *stock_sha != mark.stock_sha256) {
        plan.refuse(kFindingDerivedStale,
                    "The file " + subject + " was duplicated from the game's file " + source +
                        ", which is missing or different in this game install. Duplicate the game's file again.",
                    subject, r.type_hash, r.resource_hash, kFixDuplicate);
        return false;
    }
    ShipDecision decision = classify_shipped(r.bytes, std::span<const u8>(stock_bytes.value()), block_finder(stock), plan.recipe_insert_used);
    const auto   refuse = [&](std::string_view code, std::string message) { plan.refuse(code, std::move(message), subject, r.type_hash, r.resource_hash); };
    switch (decision.route) {
        case ShipRoute::Recipe: {
            const std::optional<Sha256> result_sha = sha256_of(r.bytes);
            if (!result_sha) {
                refuse("NEVRMAP.DIGEST", "SHA-256 is unavailable from Windows CNG.");
                return false;
            }
            Recipe& recipe = *decision.recipe;
            plan.note(kFindingDerivedRoute,
                      "Duplicate " + subject + " ships as a recipe: " + std::to_string(recipe_insert_bytes(recipe)) + " bytes of your edits (" +
                          (recipe.kind == EditKind::Fields ? "fields" : "diff") + ") over the player's own copy of the game's file " + source + ".",
                      subject, r.type_hash, r.resource_hash);
            plan.derived.push_back({r.type_hash, r.resource_hash, mark.type, mark.name, *stock_sha, *result_sha, stock_bytes.value().size(),
                                    r.bytes.size(), std::move(recipe)});
            return false;
        }
        case ShipRoute::Authored:
            plan.note(kFindingDerivedRoute,
                      decision.over_cap ? "Duplicate " + subject + " ships as the map's own file: it changes too much of the game's file " + source +
                                              " for a recipe, and it is re-authored (no stock block, no run of " +
                                              std::to_string(kStructureRunBytes) + " bytes the game's file holds, and under 1% of its bytes unchanged in place)."
                                        : "Duplicate " + subject + " ships as the map's own file: it is under " +
                                              std::to_string(kStockBytesMinSize) + " bytes.",
                      subject, r.type_hash, r.resource_hash);
            return true;
        case ShipRoute::Refused: break;
    }
    const std::string found = decision.stock_block_of ? hash_digits(*decision.stock_block_of) : source;
    if (decision.code == kFindingRecipeCap && decision.keeps_structure) {
        refuse(kFindingRecipeCap, "The file " + subject + " rewrites too much of the game's file " + source +
                                      " to ship as a recipe, yet this asset still keeps the original's structure (over 1% of its bytes are "
                                      "unchanged in place, or it holds a run of " + std::to_string(kStructureRunBytes) +
                                      " bytes or more of the game's file), and game files are never uploaded. Edit less (it ships as a "
                                      "recipe) or replace it entirely.");
    } else if (decision.code == kFindingRecipeCap) {
        refuse(kFindingRecipeCap, "The file " + subject + " rewrites too much of the game's file " + source + " to ship as a recipe (at most " +
                                      std::to_string(recipe_insert_cap(r.bytes.size())) +
                                      " bytes of edits per file and 64 MiB per map), yet it still holds unchanged parts of the game's file " +
                                      found +
                                      ", and game files are never uploaded. Edit less, so it ships as a recipe, or replace every unchanged "
                                      "part, so it ships as the map's own file.");
    } else if (decision.code == kFindingStockBlocks) {
        refuse(kFindingStockBlocks, "The edits to " + subject + " carry a large part of the game's file " + found +
                                        ", and game files are never uploaded. Undo that part of the edit (for example a body taken from "
                                        "another game file) and publish again.");
    } else {
        refuse(decision.code, "The recipe built for " + subject + " did not rebuild it from the game's file " + source +
                                  ". This is an editor fault: report it with the project.");
    }
    return false;
}

std::optional<StockMark> implied_mark(const dist::MapResource& r, std::optional<u64> stock_block_of, const StockFacts& stock) {
    if (!stock_block_of || !stock.contains(r.type_hash, *stock_block_of)) return std::nullopt;
    const Result<std::vector<u8>> bytes = stock.stock_bytes(r.type_hash, *stock_block_of);
    const std::optional<Sha256>   sha   = bytes.has_value() ? sha256_of(bytes.value()) : std::nullopt;
    if (!sha) return std::nullopt;
    return StockMark{r.type_hash, *stock_block_of, *sha, r.type_hash, r.resource_hash};
}

// The thumbnail travels inside the shareable .nevrmap, so E1 checks it as E2 does (CODE_AUDIT_EC2 N7).
void plan_thumbnail(const dist::MapFile& map, const StockFacts& stock, Plan& plan) {
    const std::span<const u8> png = map.thumbnail_png;
    if (png.empty()) return;
    if (png.size() > kThumbnailMaxBytes || !is_png_container(png)) {
        plan.refuse(kFindingThumbnail, "The map's thumbnail is not a PNG of at most 4 MiB. Pick another picture.", map.name);
        return;
    }
    const std::optional<Sha256> sha = sha256_of(png);
    if (!sha) {
        plan.refuse("NEVRMAP.DIGEST", "SHA-256 is unavailable from Windows CNG.", map.name);
        return;
    }
    if (stock.contains_bytes_sha256(*sha) || stock.find_stock_block(png)) {
        plan.refuse(kFindingStockBytes,
                    "The map's thumbnail is, or holds part of, one of the game's own files, and game files are never uploaded. Pick "
                    "another picture.",
                    map.name);
    }
}

// The must-fail arm is a test-only perf mutant: WriterMutant's enum is not this file's to extend, and no environment
// variable may switch the check off in a shipped build.
bool is_sound_bank_type(u64 type) {
    return type == kTypeSoundBank || (type == kTypeSoundBankAndroid && !perf::mutant("android-skips-soundbank"));
}

// The bank a map made of its own imported sounds: "<map>_sounds", salted "#1".."#15" (SND design D11). The editor's
// ui::custom_bank_names_for states the same rule; distribution cannot depend on shell-ui.
// map.name is the CDN id on both platforms (the writer appends _lowspec to the Quest level itself), so one rule serves both
// bank types.
bool own_sound_bank(const dist::MapFile& map, u64 name) {
    const std::string stem = map.name + "_sounds";
    if (data_name_key(stem) == name) return true;
    for (int salt = 1; salt <= 15; ++salt) {
        if (data_name_key(stem + "#" + std::to_string(salt)) == name) return true;
    }
    return false;
}

void plan_resources(const dist::MapFile& map, const StockFacts& stock, Plan& plan) {
    std::vector<std::pair<u64, u64>> keys;
    keys.reserve(map.resources.size());
    for (const dist::MapResource& r : map.resources) keys.emplace_back(r.type_hash, r.resource_hash);
    std::sort(keys.begin(), keys.end());
    if (const auto dup = std::adjacent_find(keys.begin(), keys.end()); dup != keys.end()) {
        plan.refuse(kFindingDuplicateKey, "The same resource key appears twice in the map.", key_subject(dup->first, dup->second), dup->first,
                    dup->second);
        return;
    }
    const bool ships_stock = detail::writer_mutant() == WriterMutant::ShipsStock;
    // In key order, so the map's recipe budget is spent the same way whatever order the rows arrive in.
    std::vector<const dist::MapResource*> order;
    order.reserve(map.resources.size());
    for (const dist::MapResource& r : map.resources) order.push_back(&r);
    std::sort(order.begin(), order.end(), [](const dist::MapResource* a, const dist::MapResource* b) {
        return std::pair(a->type_hash, a->resource_hash) < std::pair(b->type_hash, b->resource_hash);
    });
    for (const dist::MapResource* row : order) {
        const dist::MapResource& r = *row;
        const std::string subject = key_subject(r.type_hash, r.resource_hash);
        const auto        mark    = std::find_if(plan.marks.begin(), plan.marks.end(), [&](const StockMark& m) {
            return m.row_type == r.type_hash && m.row_name == r.resource_hash;
        });
        const bool derived = mark != plan.marks.end();
        if (derived && !plan_derived(r, *mark, stock, subject, plan)) continue;
        if (stock.contains(r.type_hash, r.resource_hash)) {
            Result<bool> same = stock.same_bytes(r.type_hash, r.resource_hash, r.bytes);
            if (!same.has_value()) {
                for (const Diagnostic& d : same.diagnostics()) plan.findings.push_back({d, {}, r.type_hash, r.resource_hash});
                continue;
            }
            if (same.value()) continue;
            // The arena rules ship as the map's own <id>_arena_rules; the alias supersedes a stock-keyed copy.
            const bool superseded = std::any_of(plan.aliases.begin(), plan.aliases.end(), [&](const ConfigAlias& a) { return a.key == r.resource_hash; });
            if (superseded) continue;
            plan.refuse(kFindingStockKeyChanged,
                        "The map changes the game's own file " + subject +
                            ". An online map may only add files: use Duplicate asset to give the map its own copy, then publish.",
                        subject, r.type_hash, r.resource_hash, kFixDuplicate);
            continue;
        }
        if (is_sound_bank_type(r.type_hash) && !own_sound_bank(map, r.resource_hash)) {
            plan.refuse(kFindingSoundbank,
                        "The map adds a sound bank it did not make. online maps may add only the bank of their own imported sounds; remove it "
                        "to publish, or share the map as a .kfclvl.",
                        subject, r.type_hash, r.resource_hash);
            continue;
        }
        if (!ships_stock && r.bytes.size() >= kStockBytesMinSize) {
            // A duplicate was block-checked by plan_derived; a row of the map's own is checked here.
            const ShipDecision own = derived ? ShipDecision{} : classify_shipped(r.bytes, std::nullopt, block_finder(stock), plan.recipe_insert_used);
            if (own.route == ShipRoute::Refused) {
                // A copy that lost its derived_from mark (CODE_AUDIT_EC2 m2): a block of a stock file of its own type
                // makes it a duplicate of that file, so it ships as a recipe or is refused, never as the map's own.
                const std::optional<StockMark> implied = implied_mark(r, own.stock_block_of, stock);
                if (!implied) {
                    plan.refuse(kFindingStockBlocks,
                                "The file " + subject + " contains a large part of the game's own file " + hash_digits(own.stock_block_of.value_or(0)) +
                                    ", and game files are never uploaded. A Duplicate asset copy ships only from the project that made it.",
                                subject, r.type_hash, r.resource_hash);
                    continue;
                }
                plan.note(kFindingDerivedRoute,
                          "The file " + subject + " has no Duplicate mark yet holds part of the game's file " +
                              key_subject(implied->type, implied->name) + ", so it ships as a duplicate of that file.",
                          subject, r.type_hash, r.resource_hash);
                if (!plan_derived(r, *implied, stock, subject, plan)) continue;
            }
            const std::optional<Sha256> sha = sha256_of(r.bytes);
            if (!sha) {
                plan.refuse("NEVRMAP.DIGEST", "SHA-256 is unavailable from Windows CNG.", subject);
                return;
            }
            if (stock.contains_bytes_sha256(*sha)) {
                plan.refuse(kFindingStockBytes,
                            "The file " + subject +
                                " is a copy of one of the game's own files under a new name, and game files are never uploaded. Use the "
                                "game's file itself instead of a copy.",
                            subject, r.type_hash, r.resource_hash);
                continue;
            }
        }
        plan.records.push_back({r.type_hash, r.resource_hash, r.bytes, 16});
    }
    for (const ConfigAlias& a : plan.aliases) {
        const bool shipped = std::any_of(plan.records.begin(), plan.records.end(), [&](const SetRecord& rec) { return rec.name == a.alias; });
        if (!shipped) {
            plan.refuse(kFindingConfigAlias, "The map redirects " + std::string(a.key_name) + " to " + a.alias_name + ", which it does not carry.",
                        hash_digits(a.key) + "->" + hash_digits(a.alias));
        }
    }
}

// A rekeyed stock script ships as a recipe over the player's own copy (CDN_DESIGN 5.4, E1 flag 1): the exact
// immediates script_rekey re-keyed and the result's sha256, so the client rebuilds the same bytes.
void plan_rekeyed(const dist::MapScript& s, u64 source, const Sha256& source_sha, const Sha256& result_sha, const StockFacts& stock, Plan& plan) {
    const std::string             subject = hash_digits(s.asset_hash), game_script = hash_digits(source);
    const Result<std::vector<u8>> stock_dll = stock.stock_script_bytes(source);
    if (!stock_dll.has_value() || sha256_of(stock_dll.value()) != source_sha) {
        plan.refuse(kFindingDerivedStale,
                    "Script " + subject + " re-keys the game's script " + game_script +
                        ", which is missing or different in this game install. Export the map again from this install.",
                    subject, 0, s.asset_hash);
        return;
    }
    std::vector<u64> targets{static_cast<u64>(rad_hash(plan.level_name))};
    for (const SetRecord& r : plan.records) targets.push_back(r.name);
    for (const Derived& d : plan.derived) targets.push_back(d.name);
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    Result<std::vector<FieldEdit>> edits = rekey_edits(stock_dll.value(), s.dll, targets, subject);
    if (!edits.has_value()) {
        for (const Diagnostic& d : edits.diagnostics()) plan.findings.push_back({d, {}, 0, s.asset_hash});
        return;
    }
    const std::size_t count = edits.value().size(), carried = count * 8;
    if (count > kRecipeOpsMax || carried > recipe_insert_cap(s.dll.size()) || carried > kRecipeMapInsertMax - plan.recipe_insert_used) {
        plan.refuse(kFindingRecipeCap,
                    "Script " + subject + " re-keys " + std::to_string(count) + " constants of the game's script " + game_script +
                        ", more than a recipe may carry.",
                    subject, 0, s.asset_hash);
        return;
    }
    plan.recipe_insert_used += carried;
    plan.note(kFindingDerivedRoute,
              "Script " + subject + " ships as a rekey recipe: " + std::to_string(count) + " re-keyed constants over the player's own copy of the game's script " +
                  game_script + ".",
              subject, 0, s.asset_hash);
    plan.rekeyed.push_back({s.asset_hash, source, source_sha, std::move(edits.value()), result_sha, s.dll.size()});
}

void plan_scripts(const dist::MapFile& map, const StockFacts& stock, Plan& plan) {
    std::vector<u64> assets;
    for (const dist::MapScript& s : map.scripts) assets.push_back(s.asset_hash);
    std::sort(assets.begin(), assets.end());
    if (const auto dup = std::adjacent_find(assets.begin(), assets.end()); dup != assets.end()) {
        plan.refuse(kFindingScript, "The same script asset appears twice in the map.", hash_digits(*dup));
        return;
    }
    const bool ships_stock = detail::writer_mutant() == WriterMutant::ShipsStock;
    std::unordered_map<u64, u64> sources;
    std::vector<Sha256>          stock_shas;
    bool                         stock_scripts_read = false;
    std::vector<const dist::MapScript*> order;
    order.reserve(map.scripts.size());
    for (const dist::MapScript& s : map.scripts) order.push_back(&s);
    std::sort(order.begin(), order.end(), [](const dist::MapScript* a, const dist::MapScript* b) { return a->asset_hash < b->asset_hash; });
    for (const dist::MapScript* script : order) {
        const dist::MapScript&      s = *script;
        const std::string           subject = hash_digits(s.asset_hash);
        const auto refuse_own = [&] {
            plan.refuse(kFindingScript, "Script " + subject + " is made or changed in the editor, and online maps can't hold scripts of their "
                                        "own yet. Use Export for PC (.kfclvl): it holds your scripts.", subject);
        };
        if (!s.program.empty()) {
            refuse_own();
            continue;
        }
        const std::optional<Sha256> sha = sha256_of(s.dll);
        if (!sha) {
            plan.refuse("NEVRMAP.DIGEST", "SHA-256 is unavailable from Windows CNG.", subject);
            return;
        }
        if (const std::optional<Sha256> stock_sha = stock.stock_script_sha256(s.asset_hash)) {
            if (*stock_sha == *sha && !ships_stock) continue;   // the player's own scripts\ file serves it
            if (*stock_sha != *sha) {
                plan.refuse(kFindingScriptOverride,
                            "The map replaces the game's own script " + subject + ". An online map may only add scripts.", subject);
                continue;
            }
        } else if (s.role == dist::RowRole::Override) {
            plan.refuse(kFindingScriptOverride, "The map marks script " + subject + " as replacing a game script the game does not have.", subject);
            continue;
        }
        if (!stock_scripts_read && !stock.stock_script_sha256(s.asset_hash)) {
            stock_scripts_read = true;
            if (is_valid_map_id(map.name)) sources = rekey_sources(map.name, stock);
            for (const u64 asset : stock.stock_scripts()) {
                if (std::optional<Sha256> h = stock.stock_script_sha256(asset)) stock_shas.push_back(*h);
            }
            std::sort(stock_shas.begin(), stock_shas.end());
        }
        if (const auto source = sources.find(s.asset_hash); source != sources.end()) {
            if (std::optional<Sha256> source_sha = stock.stock_script_sha256(source->second)) {
                plan_rekeyed(s, source->second, *source_sha, *sha, stock, plan);
                continue;
            }
        }
        if (!ships_stock && std::binary_search(stock_shas.begin(), stock_shas.end(), *sha)) {
            plan.refuse(kFindingStockBytes, "Script " + subject + " is a copy of one of the game's own scripts under a new name.", subject);
            continue;
        }
        // The Quest game runs no script programs yet, so its compiled scripts (.so) still go in.
        if (plan.platform == nullptr || plan.platform->script_magic.starts_with("MZ")) {
            refuse_own();
            continue;
        }
        if (s.dll.size() > kMaxScriptBytes) {
            plan.refuse(kFindingScript, "Script " + subject + " is over the 16 MiB an online map's script may be.", subject);
            continue;
        }
        if (plan.platform != nullptr) {
            const std::string_view magic = plan.platform->script_magic;
            if (s.dll.size() < magic.size() || std::memcmp(s.dll.data(), magic.data(), magic.size()) != 0) {
                plan.refuse(kFindingScript, "Script " + subject + " is not a " + std::string(plan.platform->name) + " script binary.", subject);
                continue;
            }
        }
        if (!ships_stock) {
            // A patched game script under a new hash matches no sha256; the block index still finds it.
            const ShipDecision own = classify_shipped(s.dll, std::nullopt, block_finder(stock), plan.recipe_insert_used);
            if (own.route == ShipRoute::Refused) {
                plan.refuse(kFindingStockBlocks,
                            "Script " + subject + " contains a large part of the game's own file " + hash_digits(own.stock_block_of.value_or(0)) +
                                ", and game files are never uploaded. An online map's script is built from its own source, not patched from "
                                "a game script.",
                            subject);
                continue;
            }
        }
        plan.scripts.push_back({s.asset_hash, s.dll});
    }
    std::sort(plan.scripts.begin(), plan.scripts.end(), [](const ScriptMember& a, const ScriptMember& b) { return a.asset < b.asset; });
    std::sort(plan.rekeyed.begin(), plan.rekeyed.end(), [](const Rekeyed& a, const Rekeyed& b) { return a.asset < b.asset; });
}

// derived[] in key order, and the recipe member: each diff recipe's inserts appended in that order, its insert ops
// rebased onto the member. Each recipe's own bytes were block-checked; this catches a block split across two.
void finish_recipes(const StockFacts& stock, Plan& plan) {
    std::sort(plan.derived.begin(), plan.derived.end(),
              [](const Derived& a, const Derived& b) { return std::pair(a.type, a.name) < std::pair(b.type, b.name); });
    for (Derived& d : plan.derived) {
        if (d.recipe.kind != EditKind::Diff) continue;
        const std::size_t base = plan.recipe_member.size();
        for (DiffOp& op : d.recipe.diff) {
            if (op.insert) op.offset += base;
        }
        plan.recipe_member.insert(plan.recipe_member.end(), d.recipe.inserts.begin(), d.recipe.inserts.end());
        std::vector<u8>().swap(d.recipe.inserts);
    }
    if (plan.recipe_member.empty() || detail::writer_mutant() == WriterMutant::UncheckedPayload) return;
    if (const std::optional<u64> found = stock.find_stock_block(plan.recipe_member)) {
        plan.refuse(kFindingStockBlocks,
                    "The map's recipe edits together carry a large part of the game's file " + hash_digits(*found) +
                        ", and game files are never uploaded. Undo the edits that copy it.",
                    hash_digits(*found));
    }
}

Plan plan_package(const dist::MapFile& map, const StockFacts& stock, std::string_view platform, std::span<const StockMark> marks = {}) {
    Plan plan;
    plan_identity(map, stock, platform, plan);
    plan_aliases(map, plan);
    plan.marks = marks;
    plan_resources(map, stock, plan);
    plan_scripts(map, stock, plan);
    plan_thumbnail(map, stock, plan);
    finish_recipes(stock, plan);
    const bool refused = std::any_of(plan.findings.begin(), plan.findings.end(),
                                     [](const NevrmapFinding& f) { return f.diagnostic.severity == Severity::Blocking; });
    if (!refused && plan.records.empty()) {
        plan.refuse(dist::export_codes::kEmpty, "The map adds no resources of its own, so there is nothing to publish.", map.name);
    }
    return plan;
}

struct Member {
    std::string         path;
    std::span<const u8> bytes;
    bool                store{};   // already compressed: never worth a deflate pass
};

struct IndexBuffer : std::streambuf {
    std::vector<u8> bytes;
    int_type overflow(int_type c) override {
        if (!traits_type::eq_int_type(c, traits_type::eof())) bytes.push_back(static_cast<u8>(traits_type::to_char_type(c)));
        return traits_type::not_eof(c);
    }
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        const auto* first = reinterpret_cast<const u8*>(s);
        bytes.insert(bytes.end(), first, first + n);
        return n;
    }
};

// package.json: its bytes become the archive's first member and come out nowhere else.
class PackageIndex final : private IndexBuffer, public std::ostream {
public:
    PackageIndex() : std::ostream(static_cast<IndexBuffer*>(this)) {}
    std::size_t size() const noexcept { return bytes.size(); }
    Member member() const { return {std::string(kPackageMember), bytes, false}; }
};

struct IndexMember {
    std::string path;
    Role        role{};
    u64         hash{};
    u64         size{};
    Sha256      sha256{};
};

void write_package_json(std::ostream& out, const dist::MapFile& map, const NevrmapOptions& options, const Plan& plan,
                        std::span<const IndexMember> members) {
    const auto list = [](const auto& items, const auto& one) {
        std::string out = "[";
        for (std::size_t i = 0; i < items.size(); ++i) out += (i ? "," : "") + one(items[i]);
        return out + "]";
    };
    std::string json = "{\"schema\":" + json_string(kPackageSchema) + ",\"schema_version\":" + std::to_string(kSchemaVersion) +
                       ",\"id\":" + json_string(map.name) + ",\"version\":" + json_string(map.version);
    if (detail::writer_mutant() != WriterMutant::NoPlatform) json += ",\"platform\":" + json_string(plan.platform->name);
    json += ",\"level\":" + hash_json(static_cast<u64>(rad_hash(plan.level_name))) + ",\"level_name\":" + json_string(plan.level_name) +
            ",\"parent\":" + hash_json(static_cast<u64>(rad_hash(map.parent))) + ",\"game_build\":" + json_string(options.game_build) +
            ",\"requires_stock_manifest_sha256\":" +
            list(options.requires_stock_manifest_sha256, [](const Sha256& s) { return "\"" + sha_hex(s) + "\""; }) +
            ",\"stock_data_version\":\"";
    out << json;
    if (options.stock_data_version) out << *foundation::HexKey::bytes(*options.stock_data_version);
    json = "\",\"source_sha256\":\"" + sha_hex(options.source_sha256) + "\"";
    json += ",\"members\":" + list(members, [](const IndexMember& m) {
        const std::string sha = "\"" + sha_hex(m.sha256) + "\"";
        const std::string size = std::to_string(m.size);
        std::string       out = "{\"path\":" + json_string(m.path) + ",\"role\":" + json_string(role_name(m.role));
        if (m.role == Role::Script) out += ",\"hash\":" + hash_json(m.hash);
        return out + ",\"size\":" + size + ",\"sha256\":" + sha + ",\"pieces\":[{\"sha256\":" + sha + ",\"size\":" + size + "}]}";
    });
    const auto field_ops = [&](std::span<const FieldEdit> edits) {
        return list(edits, [](const FieldEdit& e) {
            return "{\"at\":" + std::to_string(e.at) + ",\"width\":" + std::to_string(e.width) + ",\"to\":" + hash_json(e.to) + "}";
        });
    };
    json += ",\"rekeyed\":" + list(plan.rekeyed, [&](const Rekeyed& r) {
        return "{\"hash\":" + hash_json(r.asset) + ",\"stock_source\":" + hash_json(r.stock_source) + ",\"stock_sha256\":\"" + sha_hex(r.stock_sha256) +
               "\",\"edits\":" + field_ops(r.edits) + ",\"result_sha256\":\"" + sha_hex(r.result_sha256) + "\",\"result_size\":" + std::to_string(r.result_size) +
               "}";
    });
    json += ",\"derived\":" + list(plan.derived, [&](const Derived& d) {
        const std::string edits =
            d.recipe.kind == EditKind::Fields
                ? "{\"kind\":\"fields\",\"ops\":" + field_ops(d.recipe.fields) + "}"
                : "{\"kind\":\"diff\",\"ops\":" + list(d.recipe.diff, [](const DiffOp& op) {
                      return std::string(op.insert ? "{\"insert\":[" : "{\"copy\":[") + std::to_string(op.offset) + "," + std::to_string(op.size) + "]}";
                  }) + "}";
        return "{\"type\":" + hash_json(d.type) + ",\"name\":" + hash_json(d.name) + ",\"stock\":{\"type\":" + hash_json(d.stock_type) +
               ",\"name\":" + hash_json(d.stock_name) + ",\"sha256\":\"" + sha_hex(d.stock_sha256) + "\",\"size\":" + std::to_string(d.stock_size) +
               "},\"result\":{\"sha256\":\"" + sha_hex(d.result_sha256) + "\",\"size\":" + std::to_string(d.result_size) + "},\"edits\":" + edits + "}";
    });
    json += ",\"config_aliases\":" + list(plan.aliases, [](const ConfigAlias& a) {
        return "{\"key\":" + hash_json(a.key) + ",\"key_name\":" + json_string(a.key_name) + ",\"alias\":" + hash_json(a.alias) +
               ",\"alias_name\":" + json_string(a.alias_name) + "}";
    });
    if (!options.standins.empty()) json += ",\"standins\":" + list(options.standins, [](u64 s) { return hash_json(s); });
    out << json << '}';
}

Result<std::vector<u8>> zip_members(std::span<const Member> members) {
    u64 total = 0;
    for (const Member& m : members) total += m.bytes.size() + 128;
    if (total >= 0xF0000000ull) {
        return std::vector{Diagnostic{Severity::Blocking, "NEVRMAP.TOO_LARGE", "The package would exceed the 4 GiB zip limit.", {}, {}}};
    }
    const auto zip_refusal = [](std::string message, std::string subject = {}) {
        return std::vector{Diagnostic{Severity::Blocking, "NEVRMAP.ZIP", std::move(message), std::move(subject), {}}};
    };
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, static_cast<size_t>(total + 4096))) return zip_refusal("The zip writer could not start.");
    constexpr mz_uint kStoredFlags = static_cast<mz_uint>(MZ_NO_COMPRESSION) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    constexpr mz_uint kCompressedFlags = static_cast<mz_uint>(MZ_ZIP_FLAG_COMPRESSED_DATA) | static_cast<mz_uint>(MZ_ZIP_FLAG_ASCII_FILENAME);
    const mz_uint     deflate_flags = tdefl_create_comp_flags_from_zip_params(MZ_BEST_SPEED, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY);
    for (const Member& m : members) {
        std::size_t compressed_size = 0;
        void*       compressed = m.store || m.bytes.empty()
                                     ? nullptr
                                     : tdefl_compress_mem_to_heap(m.bytes.data(), m.bytes.size(), &compressed_size, static_cast<int>(deflate_flags));
        bool added = false;
        if (compressed != nullptr && compressed_size < m.bytes.size()) {
            const auto crc = static_cast<mz_uint32>(mz_crc32(MZ_CRC32_INIT, m.bytes.data(), m.bytes.size()));
            added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), compressed, compressed_size, nullptr, 0, kCompressedFlags, m.bytes.size(),
                                                crc, nullptr, nullptr, 0, nullptr, 0);
        } else {
            added = mz_zip_writer_add_mem_ex_v2(&zip, m.path.c_str(), m.bytes.data(), m.bytes.size(), nullptr, 0, kStoredFlags, 0, 0, nullptr,
                                                nullptr, 0, nullptr, 0);
        }
        mz_free(compressed);
        if (!added) {
            mz_zip_writer_end(&zip);
            return zip_refusal("The zip writer refused a member.", m.path);
        }
    }
    void*  archive = nullptr;
    size_t archive_size = 0;
    if (!mz_zip_writer_finalize_heap_archive(&zip, &archive, &archive_size)) {
        mz_zip_writer_end(&zip);
        return zip_refusal("The zip writer could not finish the archive.");
    }
    const auto*     first = static_cast<const u8*>(archive);
    std::vector<u8> out(first, first + archive_size);
    mz_zip_writer_end(&zip);
    return out;
}

}  // namespace

std::string level_name_for(std::string_view id, std::string_view platform) {
    const PlatformRules* rules = rules_of(platform);
    if (rules == nullptr) return {};
    if (detail::writer_mutant() == WriterMutant::QuestNoSuffix) return std::string(id);
    return std::string(id) + std::string(rules->level_suffix);
}

std::vector<NevrmapFinding> nevrmap_findings(const dist::MapFile& map, const StockFacts& stock, std::string_view platform) {
    return plan_package(map, stock, platform).findings;
}

std::vector<NevrmapFinding> nevrmap_findings(const dist::MapFile& map, const StockFacts& stock, std::string_view platform,
                                             std::span<const StockMark> derived_marks) {
    return plan_package(map, stock, platform, derived_marks).findings;
}

Result<fs::path> write_nevrmap(const dist::MapFile& map, const StockFacts& stock, const NevrmapOptions& options, const fs::path& /*scratch_dir*/,
                               const fs::path& out_dir) {
    Plan plan = plan_package(map, stock, options.platform, options.derived_marks);
    if (options.source_sha256 == Sha256{}) {
        plan.refuse(kFindingSource, "The export did not say which map document it was built from (source_sha256).", map.name);
    }
    std::vector<Diagnostic> diagnostics;
    for (NevrmapFinding& f : plan.findings) diagnostics.push_back(std::move(f.diagnostic));
    if (!Status(diagnostics).ok()) return diagnostics;

    Result<std::vector<u8>> set = write_nevrres(plan.records);
    if (!set.has_value()) return copied(set.diagnostics());

    std::vector<Member>      members;
    std::vector<IndexMember> index;
    const auto               add = [&](std::string path, std::span<const u8> bytes, Role role, u64 hash, bool store) -> bool {
        const std::optional<Sha256> sha = sha256_of(bytes);
        if (!sha) return false;
        index.push_back({path, role, hash, bytes.size(), *sha});
        members.push_back({std::move(path), bytes, store});
        return true;
    };
    bool hashed = add(std::string(kSetDir) + std::string(plan.platform->name) + std::string(kSetExtension), set.value(), Role::Set, 0, true);
    for (const ScriptMember& s : plan.scripts) {
        hashed = hashed && add(std::string(kScriptsDir) + std::string(plan.platform->script_prefix) + hash_digits(s.asset) +
                                   std::string(plan.platform->script_extension),
                               s.dll, Role::Script, s.asset, false);
    }
    if (!plan.recipe_member.empty()) {
        hashed = hashed && add(std::string(kRecipeDir) + std::string(plan.platform->name) + std::string(kRecipeExtension), plan.recipe_member,
                               Role::Recipe, 0, false);
    }
    if (!hashed) return std::vector{Diagnostic{Severity::Blocking, "NEVRMAP.DIGEST", "SHA-256 is unavailable from Windows CNG.", {}, {}}};
    if (!map.thumbnail_png.empty()) members.push_back({std::string(kThumbnailMember), map.thumbnail_png, false});

    PackageIndex json;
    write_package_json(json, map, options, plan, index);
    if (json.size() > kMaxIndexBytes) {
        return std::vector{Diagnostic{Severity::Blocking, std::string(kFindingIndexSize),
                                      "The package index is over the 8 MiB nevr reads: the map's recipes list too many edits. Make fewer, larger "
                                      "edits, or make new assets instead of editing game ones.",
                                      map.name, {}}};
    }
    members.insert(members.begin(), json.member());
    Result<std::vector<u8>> file = zip_members(members);
    members.clear();
    std::vector<u8>().swap(set.value());
    if (!file.has_value()) return copied(file.diagnostics());

    std::error_code ec;
    fs::create_directories(out_dir, ec);
    const fs::path out_file = out_dir / path_from_utf8(nevrmap_file_name(map.name, plan.platform->name));
    fs::path       partial = out_file;
    partial += ".partial";
    // Written aside and renamed, so a failed export never leaves a half-written package where a good one was.
    if (Status wrote = fs_bytes::write_all_bytes(partial, file.value()); !wrote.ok()) return copied(wrote.diagnostics());
    fs::rename(partial, out_file, ec);
    if (ec) {
        fs::remove(partial, ec);
        return std::vector{Diagnostic{Severity::Blocking, "NEVRMAP.WRITE", "The package could not be moved into place.", path_utf8(out_file), {}}};
    }
    return out_file;
}

}  // namespace echo::nevrmap
