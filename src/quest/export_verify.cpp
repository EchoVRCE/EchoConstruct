#include <echo/quest/export_verify.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <miniz.h>
#include <zstd.h>

#include <echo/codecs/component_space_keys.hpp>
#include <echo/codecs/material_resource.hpp>
#include <echo/codecs/mesh_resource.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/meshlist_resource.hpp>
#include <echo/codecs/scene_resource.hpp>
#include <echo/codecs/skeleton_resource.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/codecs/ui_canvas.hpp>
#include <echo/distribution/engine_mount.hpp>
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/foundation/work_counters.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/combat_names.hpp>
#include <echo/quest/export_context.hpp>
#include <echo/quest/material_quest.hpp>
#include <echo/quest/merge_report.hpp>
#include <echo/quest/platform_corpus.hpp>
#include <echo/quest/quest_content_pack.hpp>
#include <echo/quest/quest_map_writer.hpp>
#include <echo/quest/quest_shader_cache.hpp>
#include <echo/quest/quest_shaderset.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/rules.hpp>
#include <echo/quest/steps_smalldiff.hpp>
#include <echo/quest/texture_quest_format.hpp>
#include <echo/quest/steps_script.hpp>
#include <echo/scripting/build.hpp>
#include <echo/scripting/quest_script.hpp>
#include <echo/scripting/script_rekey.hpp>

namespace echo::quest {

namespace fs = std::filesystem;
using platform::Platform;

namespace {

constexpr std::string_view kCensus = "QUEST.VERIFY.CENSUS: ";
constexpr std::string_view kLedgerCode = "QUEST.VERIFY.LEDGER";
constexpr std::string_view kLedgerHeader = "type\tname\tfamily\toutcome\trule\tcause\toutputs";
constexpr std::array<std::string_view, 7> kOutcomeNames = {"Same", "Native", "Converted", "Dropped", "Override", "Reference", "Produced"};
constexpr std::array<std::string_view, 6> kProducedCauses = {"F15", "AS_DYNAMIC", "SCRIPT", "STANDIN", "MERGE", "COPY"};

std::string hex16(u64 v) {
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
    return buf;
}

bool parse_hex16(std::string_view s, u64& out) {
    if (s.size() != 16) return false;
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return std::from_chars(s.data(), s.data() + 16, out, 16).ec == std::errc{};
}

std::string_view outcome_name(LedgerOutcome o) { return kOutcomeNames[static_cast<std::size_t>(o)]; }

// Type names for defect lines, from the swap table; the hash alone when the type is not in it.
std::string type_text(u64 type, Platform p) {
    static const auto names = [] {
        std::unordered_map<u64, std::string_view> win10, android;
        for (std::span<const platform::TypeSwap> table : {platform::type_swaps(), platform::sidecar_swaps()}) {
            for (const platform::TypeSwap& s : table) {
                win10.emplace(s.win10, s.name);
                android.emplace(s.android, s.name);
            }
        }
        return std::pair{std::move(win10), std::move(android)};
    }();
    const auto& table = p == Platform::Win10 ? names.first : names.second;
    const auto  it = table.find(type);
    return it == table.end() ? hex16(type) : std::string(it->second);
}

std::string pc_key(const AssetKey& k) { return type_text(k.first, Platform::Win10) + "/" + hex16(k.second); }
std::string quest_key(const AssetKey& k) { return type_text(k.first, Platform::Android) + "/" + hex16(k.second) + " (Quest)"; }

// The emitter's own twin, so a row it carries under a derived type is checked under that type, not called twinless.
std::optional<AssetKey> android_of(const AssetKey& win10) {
    const std::optional<u64> type =
        perf::mutant("census-twin-tables-only") ? emit::android_type(win10.first) : emit::quest_type(win10.first);
    if (!type) return std::nullopt;
    return AssetKey{*type, win10.second};
}

// The same, under the name the package gives a level's own rows.
std::optional<AssetKey> twin_of(const AssetKey& win10, std::span<const std::pair<u64, u64>> level_names) {
    std::optional<AssetKey> twin = android_of(win10);
    if (const auto level = std::ranges::find(level_names, win10.second, &std::pair<u64, u64>::first); twin && level != level_names.end()) twin->second = level->second;
    return twin;
}

u8 step_bit(Step s) { return static_cast<u8>(1u << static_cast<unsigned>(s)); }

bool rule_chars_ok(std::string_view rule) {
    return std::ranges::all_of(rule, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'; });
}

auto ledger_order(const LedgerRow& r) { return std::tie(r.type, r.name, r.outcome, r.rule, r.cause, r.outputs); }

Diagnostic ledger_refusal(std::size_t line, std::string message) {
    return Diagnostic{Severity::Blocking, std::string(kLedgerCode), "line " + std::to_string(line) + ": " + std::move(message), "quest_ledger.tsv", std::nullopt};
}

std::vector<std::string_view> split(std::string_view s, char sep) {
    std::vector<std::string_view> out;
    std::size_t start = 0;
    for (;;) {
        const std::size_t at = s.find(sep, start);
        out.push_back(s.substr(start, at == std::string_view::npos ? std::string_view::npos : at - start));
        if (at == std::string_view::npos) return out;
        start = at + 1;
    }
}

template <class R>
std::string codes_of(const R& r) {
    std::string out;
    for (const Diagnostic& d : r.diagnostics()) out += (out.empty() ? "" : "; ") + d.code + " " + d.message;
    return out;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

fs::path normal_form(const fs::path& p) {
    std::error_code ec;
    fs::path out = fs::weakly_canonical(fs::absolute(p, ec), ec);
    if (ec) out = fs::absolute(p, ec).lexically_normal();
    return out;
}

bool same_component(const fs::path& a, const fs::path& b) {
#ifdef _WIN32
    return lower(path_utf8(a)) == lower(path_utf8(b));
#else
    return a == b;
#endif
}

std::optional<fs::path> android_dir(const fs::path& path) {
    std::error_code ec;
    for (const fs::path& candidate : {path, path / "android", path / "rad15" / "android", path / "data" / "rad15" / "android"}) {
        if (fs::is_directory(candidate / "manifests", ec)) return candidate;
    }
    return std::nullopt;
}

Result<std::vector<u8>> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return Result<std::vector<u8>>(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.VERIFY.READ", "the file cannot be opened", path_utf8(path), std::nullopt}});
    return std::vector<u8>(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

Result<dist::Manifest> decode_manifest_file(std::span<const u8> file, const std::string& subject) {
    Result<ManifestFile> unwrapped = unwrap_manifest_file(file);
    if (!unwrapped.has_value()) {
        return Result<dist::Manifest>(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.VERIFY.MANIFEST", "not a manifest file: " + codes_of(unwrapped), subject, std::nullopt}});
    }
    Result<dist::ManifestPayload> payload = dist::read_manifest_payload(unwrapped.value().payload, Platform::Android);
    if (!payload.has_value()) {
        return Result<dist::Manifest>(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.VERIFY.MANIFEST", "not an Android Boot manifest: " + codes_of(payload), subject, std::nullopt}});
    }
    return std::move(payload.value().manifest);
}

fs::path part_path(const fs::path& android, u64 manifest, u32 part) { return android / "packages" / (hex16(manifest) + "_" + std::to_string(part)); }

bool same_row(const dist::ResourceIndexEntry& a, const dist::ResourceIndexEntry& b) {
    return a.type_hash == b.type_hash && a.resource_hash == b.resource_hash && a.frame_index == b.frame_index && a.offset == b.offset && a.size == b.size &&
           a.package_index == b.package_index;
}

bool same_frame(const dist::FrameEntry& a, const dist::FrameEntry& b) {
    return a.package_path_index == b.package_path_index && a.cumulative_offset == b.cumulative_offset && a.compressed_size == b.compressed_size &&
           a.decompressed_size == b.decompressed_size;
}

}  // namespace

std::vector<std::string> census_export(const CensusInput& in) {
    std::vector<std::string> defects;
    const auto defect = [&](std::string line) { defects.push_back(std::string(kCensus) + std::move(line)); };

    std::vector<AssetKey> inputs;
    inputs.reserve(in.pc_index.size() + in.carry.items.size());
    for (const IndexEntry& e : in.pc_index) inputs.emplace_back(static_cast<u64>(e.type), static_cast<u64>(e.name));
    for (const CarryItem& item : in.carry.items) inputs.push_back(item.key);
    std::ranges::sort(inputs);
    inputs.erase(std::unique(inputs.begin(), inputs.end()), inputs.end());

    std::vector<AssetKey> written(in.quest_index.begin(), in.quest_index.end());
    std::ranges::sort(written);
    for (auto it = std::adjacent_find(written.begin(), written.end()); it != written.end(); it = std::adjacent_find(it + 1, written.end())) {
        defect(quest_key(*it) + " is written twice");
    }
    written.erase(std::unique(written.begin(), written.end()), written.end());
    const auto is_written = [&](const AssetKey& k) { return std::ranges::binary_search(written, k); };

    std::unordered_map<AssetKey, const LedgerRow*, AssetKeyHash> ledger;
    ledger.reserve(in.ledger.size());
    std::vector<const LedgerRow*> ledger_sorted;
    ledger_sorted.reserve(in.ledger.size());
    for (const LedgerRow& row : in.ledger) {
        if (!ledger.emplace(AssetKey{row.type, row.name}, &row).second) defect(pc_key({row.type, row.name}) + " has more than one ledger row");
        ledger_sorted.push_back(&row);
    }
    std::ranges::sort(ledger_sorted, {}, [](const LedgerRow* r) { return AssetKey{r->type, r->name}; });

    std::unordered_map<AssetKey, u8, AssetKeyHash> entry_steps;
    for (const ConversionEntry& e : in.report.entries()) {
        if (e.type == 0 && e.name == 0) {
            defect("report entry " + std::to_string(e.id) + " (" + e.rule + ") is keyed 0/0; a level-wide entry must carry the level row " + pc_key(in.level_row));
        }
        entry_steps[{e.type, e.name}] |= step_bit(e.step);
    }
    const auto has_entry = [&](const AssetKey& k, Step s) {
        const auto it = entry_steps.find(k);
        return it != entry_steps.end() && (it->second & step_bit(s)) != 0;
    };

    std::unordered_set<AssetKey, AssetKeyHash> explained;
    explained.reserve(written.size());
    const auto check_outputs = [&](const LedgerRow& row, bool must_be_written) {
        for (const AssetKey& out : row.outputs) {
            if (is_written(out)) explained.insert(out);
            else if (must_be_written) defect(pc_key({row.type, row.name}) + " is " + std::string(outcome_name(row.outcome)) + " as " + quest_key(out) + ", which the pack does not write");
            else if (!in.presence(out.first, out.second)) {
                defect(pc_key({row.type, row.name}) + " is " + std::string(outcome_name(row.outcome)) + " to " + quest_key(out) + ", which neither the pack nor the Quest stock holds");
            }
        }
    };

    for (const AssetKey& key : inputs) {
        const auto found = ledger.find(key);
        const std::optional<AssetKey> twin = twin_of(key, in.level_names);
        if (found == ledger.end()) {
            // The map's own scripts are left out before the conversion starts, so only the report names them.
            if (has_entry(key, Step::Dropped) && !(twin && is_written(*twin))) continue;
            defect(pc_key(key) + " has no outcome: no ledger row names it" +
                   (twin && is_written(*twin) ? ", although the pack writes it" : " and the pack does not write it, so it was dropped silently"));
            continue;
        }
        const LedgerRow& row = *found->second;
        switch (row.outcome) {
        case LedgerOutcome::Same:
        case LedgerOutcome::Native:
            if (!twin) defect(pc_key(key) + " is " + std::string(outcome_name(row.outcome)) + ", but its type has no Quest twin");
            else if (!is_written(*twin)) defect(pc_key(key) + " is " + std::string(outcome_name(row.outcome)) + ", but the pack does not write " + quest_key(*twin));
            else explained.insert(*twin);
            check_outputs(row, false);
            break;
        case LedgerOutcome::Converted:
            if (row.rule.empty()) defect(pc_key(key) + " is Converted with no rule");
            if (row.outputs.empty()) defect(pc_key(key) + " is Converted but names no output");
            check_outputs(row, false);
            break;
        case LedgerOutcome::Reference:
            if (!twin || !in.presence(twin->first, twin->second)) defect(pc_key(key) + " is Reference, but the Quest stock does not hold it");
            check_outputs(row, false);
            break;
        case LedgerOutcome::Dropped:
            if (!has_entry(key, Step::Dropped)) defect(pc_key(key) + " is Dropped without a report entry naming it");
            // A stand-in keeps the dropped row's name, so the pack writes the Quest default's rows under it.
            if (row.cause == "STANDIN") {
                if (row.outputs.empty()) defect(pc_key(key) + " is Dropped for a stand-in but names no output");
                check_outputs(row, true);
            } else if (!row.outputs.empty()) {
                defect(pc_key(key) + " is Dropped but names outputs");
            }
            break;
        case LedgerOutcome::Override:
            if (!has_entry(key, Step::Override)) defect(pc_key(key) + " is Override without a report entry naming it");
            check_outputs(row, false);
            break;
        case LedgerOutcome::Produced:
            defect(pc_key(key) + " is an input row marked Produced; Produced is only for rows no input explains");
            break;
        }
    }

    for (const LedgerRow* row : ledger_sorted) {
        const AssetKey key{row->type, row->name};
        if (std::ranges::binary_search(inputs, key)) continue;
        // A game script rebuilt for Quest only: the export produced its library, and its stub came along.
        const auto library = row->type == script::kScriptResourceType ? ledger.find({script::kStreamingScriptType, row->name}) : ledger.end();
        if (row->outcome == LedgerOutcome::Same && library != ledger.end() && library->second->outcome == LedgerOutcome::Produced) {
            check_outputs(*row, true);
            continue;
        }
        if (row->outcome != LedgerOutcome::Produced) {
            defect("the ledger row " + pc_key(key) + " (" + std::string(outcome_name(row->outcome)) + ") names a key that is neither a PC row nor a carry item");
            continue;
        }
        if (std::ranges::find(kProducedCauses, row->cause) == kProducedCauses.end()) defect(pc_key(key) + " is Produced with an unknown cause \"" + row->cause + "\"");
        if (row->outputs.empty()) defect(pc_key(key) + " is Produced but names no output");
        check_outputs(*row, true);
    }

    for (const AssetKey& out : written) {
        if (!explained.contains(out)) defect("the pack writes " + quest_key(out) + ", which no input and no Produced row explains");
    }
    return defects;
}

std::string ledger_tsv(std::span<const LedgerRow> rows) {
    std::vector<const LedgerRow*> sorted;
    sorted.reserve(rows.size());
    for (const LedgerRow& r : rows) sorted.push_back(&r);
    std::ranges::sort(sorted, [](const LedgerRow* a, const LedgerRow* b) { return ledger_order(*a) < ledger_order(*b); });

    std::string out(kLedgerHeader);
    out += '\n';
    for (const LedgerRow* r : sorted) {
        std::vector<AssetKey> keys = r->outputs;
        std::ranges::sort(keys);
        out += hex16(r->type) + '\t' + hex16(r->name) + '\t' + std::string(family_name(r->family)) + '\t' + std::string(outcome_name(r->outcome)) + '\t' +
               r->rule + '\t' + r->cause + '\t';
        for (std::size_t i = 0; i < keys.size(); ++i) out += (i ? "," : "") + hex16(keys[i].first) + "/" + hex16(keys[i].second);
        out += '\n';
    }
    return out;
}

Result<std::vector<LedgerRow>> parse_ledger_tsv(std::string_view text) {
    using Out = Result<std::vector<LedgerRow>>;
    if (text.empty() || text.back() != '\n') return Out(std::vector<Diagnostic>{ledger_refusal(0, "the file does not end with a newline")});
    text.remove_suffix(1);
    const std::vector<std::string_view> lines = split(text, '\n');
    if (lines.front() != kLedgerHeader) return Out(std::vector<Diagnostic>{ledger_refusal(1, "the header is not \"" + std::string(kLedgerHeader) + "\"")});

    std::vector<LedgerRow> rows;
    rows.reserve(lines.size() - 1);
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const std::size_t line = i + 1;
        const std::vector<std::string_view> f = split(lines[i], '\t');
        if (f.size() != 7) return Out(std::vector<Diagnostic>{ledger_refusal(line, "expected 7 tab-separated fields, found " + std::to_string(f.size()))});
        LedgerRow row;
        if (!parse_hex16(f[0], row.type) || !parse_hex16(f[1], row.name)) return Out(std::vector<Diagnostic>{ledger_refusal(line, "type and name must be 16 lowercase hex digits")});
        const std::optional<Family> family = family_from_name(f[2]);
        if (!family) return Out(std::vector<Diagnostic>{ledger_refusal(line, "unknown family \"" + std::string(f[2]) + "\"")});
        row.family = *family;
        const auto outcome = std::ranges::find(kOutcomeNames, f[3]);
        if (outcome == kOutcomeNames.end()) return Out(std::vector<Diagnostic>{ledger_refusal(line, "unknown outcome \"" + std::string(f[3]) + "\"")});
        row.outcome = static_cast<LedgerOutcome>(outcome - kOutcomeNames.begin());
        if (!rule_chars_ok(f[4])) return Out(std::vector<Diagnostic>{ledger_refusal(line, "the rule holds a character a rule code cannot")});
        row.rule = std::string(f[4]);
        if (!f[5].empty() && std::ranges::find(kProducedCauses, f[5]) == kProducedCauses.end()) {
            return Out(std::vector<Diagnostic>{ledger_refusal(line, "unknown cause \"" + std::string(f[5]) + "\"")});
        }
        row.cause = std::string(f[5]);
        if (!f[6].empty()) {
            for (std::string_view pair : split(f[6], ',')) {
                AssetKey key;
                if (pair.size() != 33 || pair[16] != '/' || !parse_hex16(pair.substr(0, 16), key.first) || !parse_hex16(pair.substr(17), key.second)) {
                    return Out(std::vector<Diagnostic>{ledger_refusal(line, "an output is not <type>/<name> in hex")});
                }
                if (!row.outputs.empty() && !(row.outputs.back() < key)) return Out(std::vector<Diagnostic>{ledger_refusal(line, "outputs are not sorted and unique")});
                row.outputs.push_back(key);
            }
        }
        if (!rows.empty() && ledger_order(row) < ledger_order(rows.back())) return Out(std::vector<Diagnostic>{ledger_refusal(line, "rows are not in ledger order")});
        rows.push_back(std::move(row));
    }
    return rows;
}

bool inside_any_root(const fs::path& path, std::span<const fs::path> roots) {
    const auto components = [](const fs::path& p) {
        std::vector<fs::path> out;
        for (const fs::path& c : normal_form(p)) {
            if (!c.empty()) out.push_back(c);   // a trailing separator yields an empty component
        }
        return out;
    };
    const std::vector<fs::path> target = components(path);
    for (const fs::path& root : roots) {
        if (root.empty()) continue;
        const std::vector<fs::path> base = components(root);
        if (base.size() <= target.size() && std::equal(base.begin(), base.end(), target.begin(), same_component)) return true;
    }
    return false;
}

Status write_guarded(const fs::path& path, std::string_view text, std::span<const fs::path> protected_roots) {
    if (inside_any_root(path, protected_roots)) {
        return Status({Diagnostic{Severity::Blocking, std::string(kInsideQuestData), "refused: this file would be written inside the Quest data or the game install",
                                  path_utf8(path), std::nullopt}});
    }
    fs::path temp = path;
    temp += ".partial";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!out) return Status({Diagnostic{Severity::Blocking, "QUEST.VERIFY.WRITE", "the file could not be written", path_utf8(temp), std::nullopt}});
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(temp, ec);
        return Status({Diagnostic{Severity::Blocking, "QUEST.VERIFY.WRITE", "the file could not be renamed into place", path_utf8(path), std::nullopt}});
    }
    return {};
}

Status remove_scratch_dir(const fs::path& dir) {
    std::error_code ec;
    if (!fs::exists(dir / kScratchMarker, ec)) {
        return Status({Diagnostic{Severity::Blocking, "QUEST.VERIFY.SCRATCH_UNMARKED", "refused: the folder has no scratch marker, so it is not a test's to delete",
                                  path_utf8(dir), std::nullopt}});
    }
    for (const fs::directory_entry& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) fs::permissions(entry.path(), fs::perms::owner_write, fs::perm_options::add, ec);
    }
    fs::remove_all(dir, ec);
    if (ec) return Status({Diagnostic{Severity::Blocking, "QUEST.VERIFY.SCRATCH_REMOVE", ec.message(), path_utf8(dir), std::nullopt}});
    return {};
}

Result<fs::path> make_scratch_dir(const fs::path& dir) {
    using Out = Result<fs::path>;
    std::error_code ec;
    if (fs::exists(dir, ec)) {
        Status removed = remove_scratch_dir(dir);
        if (!removed.ok()) return Out(std::vector<Diagnostic>(removed.diagnostics().begin(), removed.diagnostics().end()));
    }
    fs::create_directories(dir, ec);
    std::ofstream marker(dir / kScratchMarker, std::ios::binary | std::ios::trunc);
    if (ec || !marker) return Out(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.VERIFY.SCRATCH", "the scratch folder could not be made", path_utf8(dir), std::nullopt}});
    return dir;
}

std::vector<std::string> scan_for_link_calls(std::span<const fs::path> roots) {
    constexpr std::array<std::string_view, 5> kLinkCalls = {"create_hard_link", "create_symlink", "create_directory_symlink", "CreateHardLink", "CreateSymbolicLink"};
    const auto identifier = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    std::vector<std::string> hits;
    for (const fs::path& root : roots) {
        std::error_code ec;
        for (const fs::directory_entry& entry : fs::recursive_directory_iterator(root, ec)) {
            const std::string ext = lower(path_utf8(entry.path().extension()));
            if (!entry.is_regular_file(ec) || (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".inc" && ext != ".py")) continue;
            std::ifstream in(entry.path(), std::ios::binary);
            std::string   text;
            std::size_t   line_no = 0;
            while (std::getline(in, text)) {
                ++line_no;
                for (std::string_view call : kLinkCalls) {
                    for (std::size_t at = text.find(call); at != std::string::npos; at = text.find(call, at + 1)) {
                        if (at > 0 && identifier(text[at - 1])) continue;
                        std::size_t next = at + call.size();
                        if (next < text.size() && (text[next] == 'W' || text[next] == 'A')) ++next;
                        while (next < text.size() && text[next] == ' ') ++next;
                        if (next < text.size() && text[next] == '(') hits.push_back(path_utf8(entry.path()) + ":" + std::to_string(line_no) + ": " + std::string(call));
                    }
                }
            }
        }
        if (ec) hits.push_back(path_utf8(root) + ": the folder could not be scanned (" + ec.message() + ")");
    }
    return hits;
}

Result<PackManifests> read_pack_manifests(const fs::path& quest_data, const fs::path& pack_dir) {
    using Out = Result<PackManifests>;
    const auto refuse = [](std::string message, const fs::path& subject) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, "QUEST.VERIFY.PACK", std::move(message), path_utf8(subject), std::nullopt}});
    };
    PackManifests out;
    const std::optional<fs::path> pack = android_dir(pack_dir);
    if (!pack) return refuse("the pack holds no data\\rad15\\android\\manifests folder", pack_dir);
    const std::optional<fs::path> stock = android_dir(quest_data);
    if (!stock) return refuse("the Quest data is not a folder holding rad15\\android\\manifests (unpack an OBB first)", quest_data);
    out.pack_android = *pack;
    out.stock_android = *stock;

    std::error_code ec;
    std::vector<u64> named;
    for (const fs::directory_entry& entry : fs::directory_iterator(*pack / "manifests", ec)) {
        u64 hash = 0;
        if (entry.is_regular_file(ec) && parse_hex16(lower(path_utf8(entry.path().filename())), hash)) named.push_back(hash);
    }
    if (named.size() != 1) return refuse("the pack must hold exactly one manifest; it holds " + std::to_string(named.size()), *pack / "manifests");
    out.replaced = named.front();

    Result<std::vector<u8>> pack_file = read_file(*pack / "manifests" / hex16(out.replaced));
    if (!pack_file.has_value()) return Out(std::vector<Diagnostic>(pack_file.diagnostics().begin(), pack_file.diagnostics().end()));
    out.pack_file = std::move(pack_file.value());
    Result<dist::Manifest> pack_manifest = decode_manifest_file(out.pack_file, "pack manifest " + hex16(out.replaced));
    if (!pack_manifest.has_value()) return Out(std::vector<Diagnostic>(pack_manifest.diagnostics().begin(), pack_manifest.diagnostics().end()));
    out.pack = std::move(pack_manifest.value());

    Result<std::vector<u8>> stock_file = read_file(*stock / "manifests" / hex16(out.replaced));
    if (!stock_file.has_value()) return refuse("the Quest data holds no manifest " + hex16(out.replaced) + "; the pack was made from other Quest data", quest_data);
    Result<dist::Manifest> stock_manifest = decode_manifest_file(stock_file.value(), "stock manifest " + hex16(out.replaced));
    if (!stock_manifest.has_value()) return Out(std::vector<Diagnostic>(stock_manifest.diagnostics().begin(), stock_manifest.diagnostics().end()));
    out.stock = std::move(stock_manifest.value());
    return out;
}

std::vector<AssetKey> written_quest_index(const PackManifests& m) {
    std::unordered_map<AssetKey, const dist::ResourceIndexEntry*, AssetKeyHash> stock;
    stock.reserve(m.stock.resources.size());
    for (const dist::ResourceIndexEntry& r : m.stock.resources) stock.emplace(AssetKey{r.type_hash, r.resource_hash}, &r);
    std::vector<AssetKey> out;
    for (const dist::ResourceIndexEntry& r : m.pack.resources) {
        const auto it = stock.find({r.type_hash, r.resource_hash});
        if (it == stock.end() || !same_row(*it->second, r)) out.emplace_back(r.type_hash, r.resource_hash);
    }
    std::ranges::sort(out);
    return out;
}

std::vector<std::string> verify_container(const PackManifests& m, std::span<const AssetKey> repointed) {
    std::vector<std::string> defects;
    const auto defect = [&](std::string line) { defects.push_back("QUEST.VERIFY.CONTAINER: " + std::move(line)); };
    const dist::Manifest& stock = m.stock;
    const dist::Manifest& pack = m.pack;
    const u32 stock_parts = stock.package_count;
    const std::size_t stock_frames = stock.frames.size();

    if (pack.block_size != stock.block_size) defect("the block size is " + std::to_string(pack.block_size) + ", the stock manifest's is " + std::to_string(stock.block_size));
    if (pack.package_count < stock_parts) defect("the manifest lists " + std::to_string(pack.package_count) + " parts, fewer than the stock " + std::to_string(stock_parts));
    else if (pack.package_count - stock_parts > kMaxAddedParts) defect("the pack adds " + std::to_string(pack.package_count - stock_parts) + " parts; at most 7 fit");

    if (pack.frames.size() < stock_frames) defect("the manifest lists fewer frames than the stock manifest");
    for (std::size_t i = 0; i < std::min(stock_frames, pack.frames.size()); ++i) {
        if (!same_frame(stock.frames[i], pack.frames[i])) defect("stock frame " + std::to_string(i) + " changed");
    }

    std::error_code ec;
    const u32 checked_parts = std::min<u32>(pack.package_count, stock_parts + kMaxAddedParts);
    std::vector<u64> part_sizes(checked_parts, 0);
    for (u32 part = stock_parts; part < checked_parts; ++part) {
        const fs::path file = part_path(m.pack_android, m.replaced, part);
        part_sizes[part] = fs::file_size(file, ec);
        if (ec) {
            defect("part " + std::to_string(part) + " is missing (" + path_utf8(file.filename()) + ")");
            part_sizes[part] = 0;
            continue;
        }
        if (part_sizes[part] >= (2ull << 30)) defect("part " + std::to_string(part) + " is 2 GiB or larger");
    }
    for (u32 part = 0; part < stock_parts; ++part) {
        if (fs::exists(part_path(m.pack_android, m.replaced, part), ec)) defect("the pack ships stock part " + std::to_string(part) + "; stock parts stay on the headset");
    }
    for (std::size_t i = stock_frames; i < pack.frames.size(); ++i) {
        const dist::FrameEntry& f = pack.frames[i];
        if (f.package_path_index < stock_parts || f.package_path_index >= checked_parts) {
            defect("frame " + std::to_string(i) + " names part " + std::to_string(f.package_path_index) + ", not one of the pack's parts");
        } else if (u64{f.cumulative_offset} + f.compressed_size > part_sizes[f.package_path_index]) {
            defect("frame " + std::to_string(i) + " runs past the end of part " + std::to_string(f.package_path_index));
        }
    }

    // EVR-Runtime takes the manifest only when every part's frames stand together, in order, each closed by one record with the part's size.
    u32 open_part = 0;
    for (std::size_t i = 0; i < pack.frames.size(); ++i) {
        const dist::FrameEntry& f = pack.frames[i];
        if (f.package_path_index != open_part) {
            defect("frame " + std::to_string(i) + " belongs to part " + std::to_string(f.package_path_index) + ", but part " + std::to_string(open_part) + " is not closed yet");
            break;
        }
        if (f.decompressed_size != 0) continue;
        if (open_part >= stock_parts && open_part < checked_parts && f.cumulative_offset != part_sizes[open_part])
            defect("the record that closes part " + std::to_string(open_part) + " has another size than the part");
        ++open_part;
    }
    if (open_part != pack.package_count) defect("the manifest closes " + std::to_string(open_part) + " of its " + std::to_string(pack.package_count) + " parts");

    std::unordered_map<AssetKey, const dist::ResourceIndexEntry*, AssetKeyHash> ours;
    ours.reserve(pack.resources.size());
    for (const dist::ResourceIndexEntry& r : pack.resources) {
        if (!ours.emplace(AssetKey{r.type_hash, r.resource_hash}, &r).second) defect(quest_key({r.type_hash, r.resource_hash}) + " is listed twice");
        if (r.frame_index >= pack.frames.size() || u64{r.offset} + r.size > pack.frames[r.frame_index].decompressed_size) {
            defect(quest_key({r.type_hash, r.resource_hash}) + " points outside its frame");
        }
    }
    const std::unordered_set<AssetKey, AssetKeyHash> may_repoint(repointed.begin(), repointed.end());
    std::unordered_set<AssetKey, AssetKeyHash> in_stock;
    in_stock.reserve(stock.resources.size());
    for (const dist::ResourceIndexEntry& s : stock.resources) {
        const AssetKey key{s.type_hash, s.resource_hash};
        in_stock.insert(key);
        const auto it = ours.find(key);
        if (it == ours.end()) defect("stock entry " + quest_key(key) + " is missing from the pack's manifest");
        else if (!same_row(s, *it->second)) {
            if (!may_repoint.contains(key)) defect("stock entry " + quest_key(key) + " changed, and the export did not list it as repointed");
            else if (it->second->frame_index < stock_frames) defect("repointed stock entry " + quest_key(key) + " points into a stock frame, not the pack's");
        }
    }
    for (const dist::ResourceIndexEntry& r : pack.resources) {
        const AssetKey key{r.type_hash, r.resource_hash};
        if (!in_stock.contains(key) && r.frame_index < stock_frames) defect(quest_key(key) + " is new but points into a stock frame");
    }
    return defects;
}

std::vector<std::string> verify_reopen(const fs::path& quest_data, const fs::path& pack_dir, const PackManifests& m) {
    std::vector<std::string> defects;
    Result<QuestSource> source = open_overlay_source(quest_data, m.pack_file, pack_dir);
    if (!source.has_value()) return {"QUEST.VERIFY.REOPEN: the overlay source does not open: " + codes_of(source)};
    for (const dist::ResourceIndexEntry& r : m.pack.resources) {
        if (r.frame_index < m.stock.frames.size()) continue;
        Result<std::vector<u8>> bytes = source.value().read(AndroidKey{r.type_hash, r.resource_hash});
        if (!bytes.has_value()) defects.push_back("QUEST.VERIFY.REOPEN: " + quest_key({r.type_hash, r.resource_hash}) + " does not read: " + codes_of(bytes));
        else if (bytes.value().size() != r.size) defects.push_back("QUEST.VERIFY.REOPEN: " + quest_key({r.type_hash, r.resource_hash}) + " reads " + std::to_string(bytes.value().size()) + " bytes, not " + std::to_string(r.size));
    }
    return defects;
}

std::vector<std::string> verify_report(const ConversionReport& report) {
    std::vector<std::string> defects;
    for (std::string& line : check_rules_table(quest_rules_table(), quest_rule_codes())) defects.push_back("QUEST.VERIFY.REPORT: " + std::move(line));
    for (const ConversionEntry& e : report.entries()) {
        const std::string text = render_entry(e);
        if (text.empty() || text.find('{') != std::string::npos) defects.push_back("QUEST.VERIFY.REPORT: entry " + std::to_string(e.id) + " (" + e.rule + ") renders as \"" + text + "\"");
    }
    return defects;
}

namespace {

// Where two byte strings first differ; nullopt when they are equal.
std::optional<std::size_t> first_difference(std::span<const u8> a, std::span<const u8> b) {
    const auto [ia, ib] = std::ranges::mismatch(a, b);
    if (ia == a.end() && ib == b.end()) return std::nullopt;
    return static_cast<std::size_t>(ia - a.begin());
}

std::string difference_text(std::span<const u8> ours, std::span<const u8> pc, std::size_t at) {
    return "at byte " + std::to_string(at) + " (" + std::to_string(ours.size()) + " bytes, the PC row " + std::to_string(pc.size()) + ")";
}

const std::unordered_map<u64, std::string_view>& android_cpu_type_names() {
    static const auto names = [] {
        std::unordered_map<u64, std::string_view> out;
        for (const platform::TypeSwap& s : platform::type_swaps()) out.emplace(s.android, s.name);
        return out;
    }();
    return names;
}

u64 android_type_named(std::string_view name, bool sidecar = false) {
    for (const platform::TypeSwap& s : sidecar ? platform::sidecar_swaps() : platform::type_swaps()) {
        if (s.name == name) return s.android;
    }
    return 0;
}

u64 particle_effect_android_type() { return android_type_named("CParticleEffectCR"); }

// Texels and shader code hold no names. The game reads a material's pictures only by the inputs its shader names, never the
// material's own list, and stock Quest materials name 196 absent ones; verify_load checks those that are read.
std::unordered_set<u64> types_not_scanned() {
    std::unordered_set<u64> out{android_type_named("CGMaterialResource")};
    for (const platform::TypeSwap& s : platform::sidecar_swaps()) out.insert(s.android);
    return out;
}

// The record stride of a component table (u64 record bytes at +8, u64 count at +40, records from +56); 0 when the
// bytes are not one.
constexpr std::size_t kTableHeader = 56;
std::size_t table_stride(std::span<const u8> bytes) {
    if (bytes.size() < kTableHeader) return 0;
    u64 record_bytes = 0, count = 0;
    std::memcpy(&record_bytes, bytes.data() + 8, 8);
    std::memcpy(&count, bytes.data() + 40, 8);
    if (count == 0 || record_bytes % count != 0 || record_bytes > bytes.size() - kTableHeader) return 0;
    return static_cast<std::size_t>(record_bytes / count);
}

}  // namespace

ReimportResult verify_reimport(const ReimportInput& in) {
    ReimportResult out;
    const auto defect = [&](std::string line) { out.defects.push_back("QUEST.VERIFY.REIMPORT: " + std::move(line)); };
    std::map<AssetKey, std::string> changed;   // the rows the report calls changed for Quest -> their content before the conversion
    std::vector<u64>                hidden;
    if (in.report != nullptr)
        for (const ConversionEntry& e : in.report->entries()) {
            if (e.rule == kQuestCopyRule) changed[{e.type, e.name}] = e.replacement;
            if (e.rule == "QS.OVERRIDE.HIDE") hidden.push_back(e.name);
        }
    std::vector<AssetKey> written(in.written.begin(), in.written.end());
    std::ranges::sort(written);

    for (const LedgerRow& row : in.ledger) {
        if (row.outcome != LedgerOutcome::Same && row.outcome != LedgerOutcome::Converted) continue;
        if (row.rule.starts_with("QS.MERGE.")) continue;   // joining objects has no inverse
        const AssetKey key{row.type, row.name};
        const bool     on_purpose = row.rule == kQuestCopyRule;
        const auto     told = changed.extract(key);
        if (on_purpose && told.empty()) {
            defect(pc_key(key) + " was changed for Quest, but the report doesn't name it");
            continue;
        }
        if (!on_purpose && !told.empty()) defect(pc_key(key) + " is changed for Quest in the report, but not in the ledger");
        const std::optional<AssetKey> twin = twin_of(key, in.level_names);
        std::vector<AssetKey> targets = row.outputs;
        if (row.outcome == LedgerOutcome::Same && twin) targets.push_back(*twin);
        std::ranges::sort(targets);
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());

        for (const AssetKey& target : targets) {
            const auto skip = [&](std::string_view why) {
                out.unchecked.push_back(pc_key(key) + " as " + quest_key(target) + ": " + (on_purpose ? "changed for Quest on purpose; " : "") + std::string(why));
            };
            if (!std::ranges::binary_search(written, target)) {
                if (row.outcome == LedgerOutcome::Converted) skip("the Quest stock holds it (a stand-in), so the pack has nothing of its own to re-import");
                continue;   // a Same row the pack does not write is V6's defect
            }
            if (target != twin) {
                skip("written under another key, so its inverse belongs to the row that holds it");
                continue;
            }
            std::optional<std::vector<u8>> quest = in.ours(target.first, target.second);
            // A level's own rows hold its name, which the package changed with the rows' own.
            if (quest && target.second != row.name) quest = rename_level_row(target.first, *quest, target.second, row.name);
            if (!quest) {
                skip("it does not read back from the pack (V2 reports why)");
                continue;
            }
            const std::optional<std::vector<u8>> pc = in.pc(row.type, row.name);
            if (!pc) {
                skip("the PC row does not read here");
                continue;
            }
            const std::optional<SmallDiffKind> kind = small_diff_kind(row.type);
            if (on_purpose) {
                for (std::size_t at = 0; at + 8 <= quest->size(); at += 4) {
                    u64 value = 0;
                    std::memcpy(&value, quest->data() + at, 8);
                    if (std::ranges::find(hidden, value) == hidden.end()) continue;
                    defect(quest_key(target) + " +" + std::to_string(at) + " still holds " + hex16(value) + ", which the report calls hidden on Quest");
                    break;
                }
                if (row.outcome == LedgerOutcome::Converted) {
                    SmallDiffResult back = kind ? pc_small_diff(*kind, *quest) : SmallDiffResult{};
                    if (!kind || back.kept) {
                        skip("no way back from its Quest form");
                        continue;
                    }
                    quest = std::move(back.bytes);
                }
                ++out.checked;
                if (!first_difference(*quest, *pc)) defect(pc_key(key) + " is changed for Quest in the report, but " + quest_key(target) + " is the PC row");
                else if (const std::string found = content_mark(*quest); found != told.mapped())
                    defect(quest_key(target) + " goes back to " + found + "; the report says " + told.mapped());
            } else if (row.outcome == LedgerOutcome::Same) {
                ++out.checked;
                if (const std::optional<std::size_t> at = first_difference(*quest, *pc)) {
                    defect(pc_key(key) + " is Same, but the pack's " + quest_key(target) + " differs from the PC row " + difference_text(*quest, *pc, *at));
                }
            } else if (kind) {
                ++out.checked;
                const SmallDiffResult back = pc_small_diff(*kind, *quest);
                const std::optional<std::size_t> at = back.kept ? std::nullopt : first_difference(back.bytes, *pc);
                // What Quest leaves out (a light map's occlusion pages) can't come back; then converting the PC row must give ours.
                if (at && first_difference(quest_small_diff(*kind, *pc).bytes, *quest)) defect(pc_key(key) + " is Converted, but the import's inverse of " + quest_key(target) + " differs from the PC row " + difference_text(back.bytes, *pc, *at));
            } else if (row.family == Family::F6) {
                if (in.layouts == nullptr) {
                    skip("F6 needs the Quest material layouts");
                    continue;
                }
                ++out.checked;
                Result<QuestMaterial> back = inverse_material(*quest, *in.layouts);
                if (!back.has_value()) defect(pc_key(key) + " is Converted, but " + quest_key(target) + " does not go back through inverse_material: " + codes_of(back));
            } else {
                skip("V3 holds no inverse for " + std::string(family_name(row.family)));
            }
        }
    }
    for (const auto& [key, mark] : changed) defect(pc_key(key) + " is changed for Quest in the report, but the ledger holds no such row");
    return out;
}

namespace {

// V4's scan of one row: each distinct 64-bit value that names a PC row the headset lacks. RAD's own Quest particle
// rows leave the effect-name column (+32 in a record) dangling, so that column is skipped.
void report_dangling(const AssetKey& key, std::span<const u8> data, bool particle, const std::unordered_set<u64>& pc,
                     const std::unordered_set<u64>& headset, std::string_view ours, std::vector<std::string>& defects) {
    const std::size_t stride = particle ? table_stride(data) : 0;
    std::vector<u64>  named;
    for (std::size_t at = 0; at + 8 <= data.size(); at += 4) {
        u64 value = 0;
        std::memcpy(&value, data.data() + at, 8);
        if (!pc.contains(value) || headset.contains(value)) continue;
        if (stride != 0 && at >= kTableHeader && (at - kTableHeader) % stride == 32) continue;
        if (std::ranges::find(named, value) != named.end()) continue;
        named.push_back(value);
        defects.push_back("QUEST.VERIFY.DANGLING: " + quest_key(key) + " +" + std::to_string(at) + " names " + hex16(value) + ", a PC row that neither " +
                          std::string(ours) + " nor the Quest stock holds");
    }
}

// Whether the Quest game's own rows of a type name PC rows it lacks too. Then such a name in ours says nothing: the game
// does not load the rows it names. `written` are the package's rows.
class StockDangles {
public:
    StockDangles(const QuestSource& source, const std::unordered_set<u64>& pc, const std::unordered_set<u64>& headset, const std::unordered_set<AssetKey, AssetKeyHash>& written)
        : source_(source), pc_(pc), headset_(headset), written_(written) {}
    bool of(u64 type) {
        const auto [at, fresh] = types_.try_emplace(type, false);
        if (!fresh) return at->second;
        std::vector<std::string> found;
        for (const AndroidKey& k : source_.keys()) {
            if (k.type != type || written_.contains({k.type, k.name})) continue;
            if (Result<std::vector<u8>> bytes = source_.read(k); bytes.has_value()) report_dangling({k.type, k.name}, bytes.value(), false, pc_, headset_, "", found);
            if (!found.empty()) break;
        }
        return at->second = !found.empty();
    }

private:
    const QuestSource&                                source_;
    const std::unordered_set<u64>&                    pc_;
    const std::unordered_set<u64>&                    headset_;
    const std::unordered_set<AssetKey, AssetKeyHash>& written_;
    std::unordered_map<u64, bool>                     types_;
};

}  // namespace

std::vector<std::string> verify_references(const fs::path& quest_data, const fs::path& pack_dir, const PackManifests& m, std::span<const u64> pc_names,
                                           std::span<const u64> combat_names) {
    Result<QuestSource> source = open_overlay_source(quest_data, m.pack_file, pack_dir);
    if (!source.has_value()) return {"QUEST.VERIFY.DANGLING: the overlay source does not open: " + codes_of(source)};
    std::unordered_set<u64> pc(pc_names.begin(), pc_names.end());
    pc.erase(0);
    std::unordered_set<u64> headset(combat_names.begin(), combat_names.end());
    headset.reserve(headset.size() + source.value().keys().size());
    for (const AndroidKey& k : source.value().keys()) headset.insert(k.name);

    const u64 particle_type = particle_effect_android_type();
    const std::unordered_set<u64> not_scanned = types_not_scanned();
    std::unordered_set<AssetKey, AssetKeyHash> own;
    for (const dist::ResourceIndexEntry& r : m.pack.resources)
        if (r.frame_index >= m.stock.frames.size()) own.insert({r.type_hash, r.resource_hash});
    StockDangles             stock_dangles(source.value(), pc, headset, own);
    std::vector<std::string> defects;
    for (const dist::ResourceIndexEntry& r : m.pack.resources) {
        if (r.frame_index < m.stock.frames.size() || not_scanned.contains(r.type_hash)) continue;
        Result<std::vector<u8>> bytes = source.value().read(AndroidKey{r.type_hash, r.resource_hash});
        if (!bytes.has_value()) continue;   // V2 reports it
        std::vector<std::string> found;
        report_dangling({r.type_hash, r.resource_hash}, bytes.value(), r.type_hash == particle_type, pc, headset, "the pack", found);
        if (!found.empty() && !stock_dangles.of(r.type_hash)) defects.insert(defects.end(), found.begin(), found.end());
    }
    return defects;
}

std::vector<std::string> verify_determinism(const fs::path& pack_a, const fs::path& pack_b) {
    const Result<std::vector<u8>> a = read_file(pack_a), b = read_file(pack_b);
    if (!a.has_value() || !b.has_value()) return {"QUEST.VERIFY.DETERMINISM: a pack does not read: " + codes_of(a.has_value() ? b : a)};
    const std::optional<std::size_t> at = first_difference(a.value(), b.value());
    if (!at) return {};
    return {"QUEST.VERIFY.DETERMINISM: the two exports differ at byte " + std::to_string(*at) + " (" + std::to_string(a.value().size()) + " and " +
            std::to_string(b.value().size()) + " bytes)"};
}

std::vector<std::string> verify_libraries(const ContentPack& pack, const fs::path& folder, std::span<const AssetKey> written, const RowReader& read,
                                          const QuestPresence& in_stock) {
    std::vector<std::string> defects;
    const auto defect = [&](u64 script, std::string_view what) { defects.push_back("QUEST.VERIFY.SCRIPT: the script " + hex16(script) + " " + std::string(what)); };
    const u64          type = platform::retype(script::kStreamingScriptType, Platform::Android).value_or(0);
    std::set<u64>      ours;
    for (const AssetKey& key : written) {
        if (key.first != type || in_stock(key.first, key.second)) continue;
        ours.insert(key.second);
        const std::string member = library_member(key.second);
        if (const std::string program = program_member(key.second); pack.files.contains(program)) {
            const Result<std::vector<u8>> bytes = read_file(folder / program);
            if (!bytes.has_value()) defect(key.second, "has a program that can't be read");
            else if (const std::string why = quest_program_refusal(bytes.value()); !why.empty()) defect(key.second, "would not run: " + why);
            continue;
        }
        if (!pack.files.contains(member)) {
            defect(key.second, "has no library in the pack");
            continue;
        }
        const std::optional<std::vector<u8>> row = read(key.first, key.second);
        const Result<std::vector<u8>>        library = read_file(folder / member);
        const Result<script::QuestScriptResource> resource = script::unwrap_quest_script(row ? std::span<const u8>(*row) : std::span<const u8>(), member);
        if (!resource.has_value() || !library.has_value() || resource.value().elf != library.value()) defect(key.second, "is not the library beside it");
        else if (const Status loads = script::elf_loads(library.value(), member); !loads.ok()) defect(key.second, "would not load: " + codes_of(loads));
    }
    for (const auto& file : pack.files) {
        const std::optional<u64> library = library_script(file.first), script = library ? library : program_script(file.first);
        if (script && !ours.contains(*script)) defect(*script, "is in the pack, but the map holds no such script of its own");
    }
    return defects;
}

Result<std::size_t> dump_pack_tables(const fs::path& quest_data, const fs::path& pack_dir, const PackManifests& m, const fs::path& out,
                                     std::span<const fs::path> protected_roots) {
    using Out = Result<std::size_t>;
    if (inside_any_root(out, protected_roots)) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, std::string(kInsideQuestData), "refused: the table dump would be written inside the Quest data", path_utf8(out), std::nullopt}});
    }
    Result<QuestSource> source = open_overlay_source(quest_data, m.pack_file, pack_dir);
    if (!source.has_value()) return Out(std::vector<Diagnostic>(source.diagnostics().begin(), source.diagnostics().end()));
    const auto& names = android_cpu_type_names();
    const fs::path bucket = out / "0000000000000000";
    std::size_t dumped = 0;
    for (const dist::ResourceIndexEntry& r : m.pack.resources) {
        if (r.frame_index < m.stock.frames.size()) continue;
        const auto name = names.find(r.type_hash);
        if (name == names.end()) continue;
        Result<std::vector<u8>> bytes = source.value().read(AndroidKey{r.type_hash, r.resource_hash});
        if (!bytes.has_value()) return Out(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        if (table_stride(bytes.value()) == 0) continue;
        const fs::path dir = bucket / (std::string(name->second) + "Android");
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
        Status wrote = write_guarded(dir / ("0x" + hex16(r.resource_hash) + ".bin"), text, protected_roots);
        if (!wrote.ok()) return Out(std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end()));
        ++dumped;
    }
    return dumped;
}

namespace {

Diagnostic map_refusal(std::string message, std::string subject) {
    return Diagnostic{Severity::Blocking, "QUEST.VERIFY.MAP", std::move(message), std::move(subject), std::nullopt};
}

// The 16-hex value after `marker` in `text`; nothing when it is absent or not 16 hex digits.
std::optional<u64> hex_after(std::string_view text, std::string_view marker) {
    const std::size_t at = text.find(marker);
    u64               value = 0;
    if (at == std::string_view::npos || !parse_hex16(text.substr(at + marker.size(), 16), value)) return std::nullopt;
    return value;
}

}  // namespace

std::optional<std::vector<std::pair<AssetKey, u64>>> parse_overrides(std::string_view json) {
    constexpr std::string_view kKey = "\"overrides\": [";
    const std::size_t          start = json.find(kKey);
    if (start == std::string_view::npos) return std::nullopt;
    const std::size_t end = json.find(']', start);
    if (end == std::string_view::npos) return std::nullopt;
    std::vector<std::pair<AssetKey, u64>> out;
    for (std::size_t at = json.find('{', start); at < end; at = json.find('{', at + 1)) {
        const std::size_t close = json.find('}', at);
        if (close == std::string_view::npos || close > end) return std::nullopt;
        const std::string_view   entry = json.substr(at, close - at);
        const std::optional<u64> type = hex_after(entry, "\"type\": \""), name = hex_after(entry, "\"name\": \""),
                                 alias = hex_after(entry, "\"alias\": \"");
        if (!type || !name || !alias) return std::nullopt;
        out.push_back({{*type, *name}, *alias});
    }
    return out;
}

namespace {

// The ADDS rows in the order their frames come, so a one-frame cache decodes each frame once.
std::vector<const dist::ResourceIndexEntry*> rows_in_frame_order(const dist::Manifest& m) {
    std::vector<const dist::ResourceIndexEntry*> rows;
    rows.reserve(m.resources.size());
    for (const dist::ResourceIndexEntry& r : m.resources) rows.push_back(&r);
    std::ranges::sort(rows, [](const dist::ResourceIndexEntry* a, const dist::ResourceIndexEntry* b) {
        return std::tie(a->frame_index, a->offset) < std::tie(b->frame_index, b->offset);
    });
    return rows;
}

class MapFileSource final : public RowSource {
public:
    MapFileSource(std::shared_ptr<const QuestSource> stock, std::shared_ptr<const QuestMapContents> map)
        : stock_(std::move(stock)), map_(std::move(map)) {
        for (const dist::ResourceIndexEntry& r : map_->adds.resources) adds_.emplace(AssetKey{r.type_hash, r.resource_hash}, &r);
        for (const auto& [key, alias] : map_->overrides) alias_of_.emplace(key, alias);
    }
    Platform platform() const noexcept override { return Platform::Android; }
    bool has(u64 type, u64 name) const noexcept override {
        return adds_.contains({type, name}) || (stock_ && stock_->has(AndroidKey{type, name}));
    }
    Result<std::vector<u8>> read(u64 type, u64 name) const override {
        AssetKey key{type, name};
        const auto alias = alias_of_.find(key);
        if (alias != alias_of_.end()) key.second = alias->second;
        if (const auto row = adds_.find(key); row != adds_.end()) return read_row(*row->second);
        if (alias != alias_of_.end()) {
            return std::vector{map_refusal("the override's alias " + hex16(alias->second) + " is not a row of the map", quest_key({type, name}))};
        }
        if (!stock_) return std::vector{map_refusal("no stock and no map row", quest_key(key))};
        return stock_->read(AndroidKey{type, name});
    }
    std::vector<u64> names_of(u64 type) const override {
        std::vector<u64> out;
        if (stock_) {
            for (const AndroidKey& k : stock_->keys()) {
                if (k.type == type) out.push_back(k.name);
            }
        }
        for (const auto& entry : adds_) {
            if (entry.first.first == type) out.push_back(entry.first.second);
        }
        std::ranges::sort(out);
        out.erase(std::unique(out.begin(), out.end()), out.end());
        return out;
    }

private:
    Result<std::vector<u8>> read_row(const dist::ResourceIndexEntry& r) const {
        const std::string subject = quest_key({r.type_hash, r.resource_hash});
        if (r.frame_index != frame_index_) {
            frame_index_ = kNoFrame;
            const std::vector<dist::FrameEntry>& frames = map_->adds.frames;
            if (r.frame_index >= frames.size()) return std::vector{map_refusal("the row names frame " + std::to_string(r.frame_index) + ", past the manifest's frames", subject)};
            const dist::FrameEntry& f = frames[r.frame_index];
            if (f.package_path_index >= map_->parts.size() || u64{f.cumulative_offset} + f.compressed_size > map_->parts[f.package_path_index].size()) {
                return std::vector{map_refusal("frame " + std::to_string(r.frame_index) + " is not inside its part", subject)};
            }
            frame_.resize(f.decompressed_size);
            const std::size_t got = ZSTD_decompress(frame_.data(), frame_.size(), map_->parts[f.package_path_index].data() + f.cumulative_offset, f.compressed_size);
            if (ZSTD_isError(got) || got != frame_.size()) return std::vector{map_refusal("frame " + std::to_string(r.frame_index) + " does not decompress", subject)};
            frame_index_ = r.frame_index;
        }
        if (u64{r.offset} + r.size > frame_.size()) return std::vector{map_refusal("the row runs past its frame", subject)};
        return std::vector<u8>(frame_.begin() + r.offset, frame_.begin() + r.offset + r.size);
    }

    static constexpr u32 kNoFrame = 0xFFFFFFFFu;
    std::shared_ptr<const QuestSource>                                          stock_;
    std::shared_ptr<const QuestMapContents>                                     map_;
    std::unordered_map<AssetKey, const dist::ResourceIndexEntry*, AssetKeyHash> adds_;
    std::unordered_map<AssetKey, u64, AssetKeyHash>                             alias_of_;
    mutable u32                                                                 frame_index_ = kNoFrame;
    mutable std::vector<u8>                                                     frame_;
};

}  // namespace

Result<QuestMapContents> read_quest_map_file(const fs::path& file) {
    using Out = Result<QuestMapContents>;
    const std::string subject = path_utf8(file);
    Result<std::vector<u8>> bytes = read_file(file);
    if (!bytes.has_value()) return Out(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, bytes.value().data(), bytes.value().size(), 0)) return Out(std::vector{map_refusal("the file is not a zip", subject)});

    const std::string prefix(kfclvl::kOverlayAndroidDir);
    const std::string manifests = prefix + "manifests/", packages = prefix + "packages/";
    QuestMapContents  out;
    std::vector<std::string>               manifest_names;
    std::vector<u8>                        manifest_file;
    std::map<std::string, std::vector<u8>> stored_parts;
    bool                                   extracted = true;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&zip, i, &stat)) {
            extracted = false;
            break;
        }
        const std::string name = stat.m_filename;
        out.members.push_back(name);
        out.methods.push_back(stat.m_method);
        const bool is_manifest = name.starts_with(manifests), is_part = name.starts_with(packages);
        if (name != kfclvl::kManifestMember && !is_manifest && !is_part) continue;
        std::size_t size = 0;
        void*       data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        if (data == nullptr) {
            extracted = false;
            break;
        }
        std::vector<u8> member(static_cast<const u8*>(data), static_cast<const u8*>(data) + size);
        mz_free(data);
        if (is_manifest) {
            manifest_names.push_back(name.substr(manifests.size()));
            manifest_file = std::move(member);
        } else if (is_part) {
            stored_parts.emplace(name, std::move(member));
        } else {
            out.manifest_json.assign(member.begin(), member.end());
        }
    }
    mz_zip_reader_end(&zip);
    if (!extracted) return Out(std::vector{map_refusal("a member does not extract", subject)});
    if (out.manifest_json.empty()) return Out(std::vector{map_refusal("the file has no manifest.json", subject)});
    if (manifest_names.size() != 1 || !parse_hex16(manifest_names.front(), out.package)) {
        return Out(std::vector{map_refusal("the file must hold exactly one ADDS manifest under " + manifests + "; it holds " + std::to_string(manifest_names.size()), subject)});
    }
    Result<ManifestFile> unwrapped = unwrap_manifest_file(manifest_file);
    if (!unwrapped.has_value()) return Out(std::vector{map_refusal("the ADDS manifest is not a manifest file: " + codes_of(unwrapped), subject)});
    Result<dist::ManifestPayload> payload = dist::read_manifest_payload(unwrapped.value().payload, Platform::Android);
    if (!payload.has_value()) return Out(std::vector{map_refusal("the ADDS manifest does not decode as an Android manifest: " + codes_of(payload), subject)});
    out.variant = payload.value().variant;
    out.adds = std::move(payload.value().manifest);
    if (out.adds.package_count > out.members.size()) {
        return Out(std::vector{map_refusal("the ADDS manifest lists " + std::to_string(out.adds.package_count) + " parts, more than the file has members", subject)});
    }
    out.parts.resize(out.adds.package_count);
    for (u32 p = 0; p < out.adds.package_count; ++p) {
        if (auto part = stored_parts.find(packages + hex16(out.package) + "_" + std::to_string(p)); part != stored_parts.end()) out.parts[p] = std::move(part->second);
    }
    std::optional<std::vector<std::pair<AssetKey, u64>>> overrides = parse_overrides(out.manifest_json);
    if (!overrides) return Out(std::vector{map_refusal("manifest.json's \"overrides\" does not read", subject)});
    out.overrides = std::move(*overrides);
    return out;
}

std::unique_ptr<RowSource> map_file_source(std::shared_ptr<const QuestSource> stock, std::shared_ptr<const QuestMapContents> map) {
    return std::make_unique<MapFileSource>(std::move(stock), std::move(map));
}

Result<std::unique_ptr<RowSource>> open_map_file_source(const fs::path& stock_quest_data, const fs::path& quest_kfclvl) {
    using Out = Result<std::unique_ptr<RowSource>>;
    Result<QuestSource> stock = QuestSource::open(stock_quest_data);
    if (!stock.has_value()) return Out(std::vector<Diagnostic>(stock.diagnostics().begin(), stock.diagnostics().end()));
    Result<QuestMapContents> map = read_quest_map_file(quest_kfclvl);
    if (!map.has_value()) return Out(std::vector<Diagnostic>(map.diagnostics().begin(), map.diagnostics().end()));
    return Out(map_file_source(std::make_shared<const QuestSource>(std::move(stock.value())), std::make_shared<const QuestMapContents>(std::move(map.value()))));
}

std::vector<AssetKey> written_map_index(const QuestMapContents& m) {
    std::unordered_map<AssetKey, u64, AssetKeyHash> stock_name_of;   // (type, alias) -> stock name
    for (const auto& [key, alias] : m.overrides) stock_name_of.emplace(AssetKey{key.first, alias}, key.second);
    std::vector<AssetKey> out;
    out.reserve(m.adds.resources.size());
    for (const dist::ResourceIndexEntry& r : m.adds.resources) {
        AssetKey key{r.type_hash, r.resource_hash};
        if (const auto stock = stock_name_of.find(key); stock != stock_name_of.end()) key.second = stock->second;
        out.push_back(key);
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// The first `marker` value in the writer's manifest; map and level names hold no escapes.
std::string_view manifest_string(std::string_view json, std::string_view marker) {
    const std::size_t at = json.find(marker);
    if (at == std::string_view::npos) return {};
    const std::string_view rest = json.substr(at + marker.size());
    return rest.substr(0, rest.find('"'));
}

std::vector<std::string> verify_map_file_list(const RowSource& source, const QuestMapContents& m) {
    std::vector<std::string> defects;
    const auto defect = [&](const AssetKey& key, std::string what) { defects.push_back("QUEST.VERIFY.FILES: " + quest_key(key) + " " + std::move(what)); };
    struct Listed {
        u64              size{};
        std::string_view sha256;
    };
    std::map<AssetKey, Listed> listed;
    const std::string_view     json = m.manifest_json;
    const std::size_t          start = json.find("\"rows\": [");
    const std::size_t          end = start == std::string_view::npos ? start : json.find(']', start);
    if (end == std::string_view::npos) return {"QUEST.VERIFY.FILES: manifest.json lists no files"};
    for (std::size_t at = json.find('{', start); at < end; at = json.find('{', at + 1)) {
        const std::string_view   entry = json.substr(at, json.find('}', at) - at);
        const std::optional<u64> type = hex_after(entry, "\"type\": \""), name = hex_after(entry, "\"name\": \"");
        if (!type || !name) return {"QUEST.VERIFY.FILES: manifest.json's file list does not read"};
        Listed row{0, manifest_string(entry, "\"sha256\": \"")};
        constexpr std::string_view kSize = "\"size\": ";
        if (const std::size_t size = entry.find(kSize); size != std::string_view::npos)
            std::from_chars(entry.data() + size + kSize.size(), entry.data() + entry.size(), row.size);
        listed.emplace(AssetKey{*type, *name}, row);
    }
    std::unordered_set<AssetKey, AssetKeyHash> held;
    for (const dist::ResourceIndexEntry* r : rows_in_frame_order(m.adds)) {
        const AssetKey key{r->type_hash, r->resource_hash};
        held.insert(key);
        const auto at = listed.find(key);
        if (at == listed.end()) {
            defect(key, "is in the file, but not in its list: a file too many");
            continue;
        }
        Result<std::vector<u8>> bytes = source.read(key.first, key.second);
        if (!bytes.has_value()) continue;   // V2 reports it
        if (bytes.value().size() != at->second.size) {
            defect(key, "has " + std::to_string(bytes.value().size()) + " bytes; the file's list says " + std::to_string(at->second.size));
            continue;
        }
        const std::span<const u8> all(bytes.value());
        std::string               sha;
        for (const u8 b : sha256_parts({&all, 1})) {
            char hex[3];
            std::snprintf(hex, sizeof hex, "%02x", b);
            sha += hex;
        }
        if (sha != at->second.sha256) defect(key, "has other content than the file's list says");
    }
    for (const auto& [key, row] : listed)
        if (!held.contains(key)) defect(key, "is missing: the file's list names it");
    return defects;
}

std::map<u64, u32> stock_type_versions(const QuestSource& stock) {
    const u64          archive = android_type_named("carchiveresource");
    std::map<u64, u32> out;
    for (const AndroidKey& k : stock.keys()) {
        if (k.type != archive) continue;
        Result<std::vector<u8>> bytes = stock.read(k);
        if (const std::optional<ArchiveList> list = bytes.has_value() ? decode_archive_list(bytes.value()) : std::nullopt)
            for (const ArchiveStamp& s : list->stamps) out.emplace(s.type, s.stamp);
    }
    return out;
}

namespace {

// What ends a level's load in the Quest game (addresses: libr15.so), read from the written files. Every line
// starts with the file to fix: a missing file's line names the missing file, then the one that needs it.
class LoadCheck {
public:
    explicit LoadCheck(const LoadInput& in) : in_(in) {}

    std::vector<std::string> run() {
        for (const AssetKey& key : in_.written) {
            const auto check = checks_.find(key.first);
            if (check == checks_.end()) continue;
            if (const std::optional<std::vector<u8>> bytes = in_.read(key.first, key.second)) (this->*check->second)(key, *bytes);
        }
        return std::move(defects_);
    }

private:
    using Bytes = std::vector<u8>;
    struct Model {
        std::vector<codecs::MeshDraw> draws;
        std::vector<u64>              materials;
        u32                           shader_rows{};   // its SGMeshShaderSet table's count
    };

    void defect(const AssetKey& key, std::string what) { defects_.push_back("QUEST.VERIFY.LOAD: " + quest_key(key) + " " + std::move(what)); }
    void missing(const AssetKey& file, const AssetKey& user) {
        if (!in_.has(file.first, file.second) && missing_.insert(file).second)
            defect(file, "is missing: neither the package nor the Quest game has it, and " + quest_key(user) + " needs it");
    }
    static u32 word(const Bytes& b, std::size_t at) {
        u32 v = 0;
        std::memcpy(&v, b.data() + at, sizeof v);
        return v;
    }
    static u64 long_word(const Bytes& b, std::size_t at) {
        u64 v = 0;
        std::memcpy(&v, b.data() + at, sizeof v);
        return v;
    }

    // CreateComponentSystems 0x1800f0c: a name without a load callback, or a system without its table, ends the load.
    void space(const AssetKey& key, const Bytes& b) {
        static const auto table_of = [] {
            std::unordered_map<u64, const codecs::ComponentSpaceKey*> out;
            for (const codecs::ComponentSpaceKey& k : codecs::component_space_keys()) out.emplace(k.key, &k);
            return out;
        }();
        constexpr std::size_t kCount = 0x38, kFirst = 0x40, kStride = 16;
        const u64 count = b.size() < kFirst ? 0 : long_word(b, kCount);
        if (b.size() < kFirst || count > (b.size() - kFirst) / kStride) return defect(key, "is cut off: its list of systems does not fit");
        for (u64 i = 0; i < count; ++i) {
            const u64  system = long_word(b, kFirst + kStride * i);
            const auto at = table_of.find(system);
            if (at == table_of.end()) {
                defect(key, "declares a system the game does not know (" + hex16(system) + ")");
                continue;
            }
            const std::optional<u64> table = emit::quest_type(static_cast<u64>(at->second->system));
            if (!table || !in_.has(*table, key.second)) defect(key, "declares the system " + std::string(at->second->cs_name) + ", but the level has no table of it");
        }
    }

    // CScriptResource::LoadPackage 0x28cf8d0 opens lib<name>.so from the app, never from a package. A map file has no
    // libraries beside it: there the script's own row must hold the one the headset pack is made from.
    void script(const AssetKey& key, const Bytes&) {
        if (in_.libraries.contains(key.second) || in_.in_stock(key.first, key.second)) return;
        const std::optional<Bytes>                own = in_.map_file ? in_.read(key.first, key.second) : std::nullopt;
        const Result<script::QuestScriptResource> module = script::unwrap_quest_script(own ? std::span<const u8>(*own) : std::span<const u8>(), "script");
        if (!module.has_value() || !script::elf_loads(module.value().elf, "script").ok()) defect(key, "is a script the Quest game has no library for, so the level would not load");
    }

    // 0x25439f0 and 0x1340960: every listed row and parent list loads, or the level does not. 0x1341fb8 compares the versions.
    void load_list(const AssetKey& key, const Bytes& b) {
        const std::optional<ArchiveList> list = decode_archive_list(b);
        if (!list) return defect(key, "is a load list that does not read");
        for (const u64 parent : list->dependencies) missing({key.first, parent}, key);
        for (const auto& [type, name] : list->entries) {
            if (type == script_ && !in_.in_stock(type, name) && !in_.has(type, name)) script({type, name}, b);
            else missing({type, name}, key);
        }
        for (const ArchiveStamp& s : list->stamps)
            if (const auto stock = in_.stock_versions.find(s.type); stock != in_.stock_versions.end() && stock->second != s.stamp)
                defect(key, "gives " + type_text(s.type, Platform::Android) + " version " + std::to_string(s.stamp) + "; the Quest game has " + std::to_string(stock->second));
    }

    // 0x18e75c4: the size the game works out from the picture's format has to be there.
    void texture(const AssetKey& key, const Bytes& b) {
        constexpr std::size_t kMipBytes = 128, kInGpu = 192, kLayers = 208, kFormat = 216, kArray = 224, kWidth = 232, kHeight = 236, kMips = 240, kPayload = 244;
        if (b.size() < kQuestTextureHeaderBytes) return defect(key, "is cut off: a picture has at least " + std::to_string(kQuestTextureHeaderBytes) + " bytes");
        const u64 payload = word(b, kPayload);
        u64       held = b.size() - kQuestTextureHeaderBytes;
        if (word(b, kInGpu) != 0) {
            const std::optional<Bytes> gpu = in_.read(texture_gpu_, key.second);
            if (!gpu) return defect({texture_gpu_, key.second}, "is missing: it holds the pixels of " + quest_key(key));
            held = gpu->size();
        }
        if (held != payload) return defect(key, "has " + std::to_string(held) + " bytes of pixels; its header says " + std::to_string(payload));
        const auto rules = quest_format_rules();
        if (const auto f = std::ranges::find(rules, word(b, kFormat), &QuestFormatRule::quest_format); f != rules.end()) {
            u64 bytes = 0;
            for (u32 mip = 0; mip < std::min(word(b, kMips), codecs::TextureResource::kMaxMips); ++mip) {
                const u64 w = std::max(1u, word(b, kWidth) >> mip), h = std::max(1u, word(b, kHeight) >> mip);
                bytes += (w + f->block_w - 1) / f->block_w * ((h + f->block_h - 1) / f->block_h) * f->bytes_per_block;
            }
            if (word(b, kArray) != 0) bytes *= word(b, kLayers);
            if (bytes > payload) return defect(key, "is " + std::to_string(word(b, kWidth)) + " x " + std::to_string(word(b, kHeight)) + " px, which takes " + std::to_string(bytes) + " bytes; it has " + std::to_string(payload));
        }
        for (std::size_t slot = 0; slot < codecs::TextureResource::kMaxMips; ++slot) {
            const u64 level = long_word(b, 8 * slot);
            if (level == ~0ull) continue;
            const AssetKey file{packfile_, level};
            missing(file, key);
            if (const std::optional<Bytes> pixels = in_.read(packfile_, level); pixels && pixels->size() != word(b, kMipBytes + 4 * slot))
                defect(file, "has " + std::to_string(pixels->size()) + " bytes; the picture " + quest_key(key) + " says " + std::to_string(word(b, kMipBytes + 4 * slot)));
        }
    }

    void model(const AssetKey& key, const Bytes& b) {
        const std::optional<Bytes> gpu = in_.read(model_gpu_, key.second);
        if (!gpu) return defect({model_gpu_, key.second}, "is missing: it holds the shape of " + quest_key(key));
        codecs::MeshResourceReader reader;
        std::string                error;
        if (!reader.decode(b, *gpu, error)) return defect(key, "is a model that does not read: " + error);
        for (const u64 material : reader.resource().material_names) missing({material_, material}, key);
        if (const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(b); facts.has_value())
            for (const auto& [shader, element] : facts.value().shaderset_rows) instancing(key, shader, element, true);
    }

    void mesh_list(const AssetKey& key, const Bytes& b) {
        codecs::MeshListReader reader;
        std::string            error;
        const std::optional<Bytes> gpu = in_.read(mesh_list_gpu_, key.second);
        if (!reader.decode(b, gpu.value_or(Bytes{}), error)) defect(key, "is a mesh list that does not read: " + error);
        else if (!reader.header_closed()) defect(key, "is a mesh list with bytes left over or cut off");
    }

    void material(const AssetKey& key, const Bytes& b) {
        codecs::MaterialReader reader;
        std::string            error;
        if (!reader.decode(b, error)) defect(key, "is a material that does not read: " + error);
        else if (!reader.closed()) defect(key, "is a material with bytes left over or cut off");
    }

    // InitializeMaterials 0x195321c: each property the skeleton drives is in the material of the draw it names.
    void skeleton(const AssetKey& key, const Bytes& b) {
        const Result<codecs::SkeletonResource> bones = codecs::SkeletonResource::decode(b);
        if (!bones.has_value()) return defect(key, "is a skeleton that does not read: " + codes_of(bones));
        const std::vector<codecs::SkeletonMaterialProperty> driven = bones.value().material_properties();
        const std::optional<Bytes> list = in_.read(mesh_list_, key.second), scene = in_.read(scene_, key.second);
        if (driven.empty() || !list || !scene) return;
        codecs::MeshListReader reader;
        std::string            error;
        const Result<codecs::SceneResource> look = codecs::decode_scene_resource(*scene);
        if (!reader.decode(*list, in_.read(mesh_list_gpu_, key.second).value_or(Bytes{}), error) || !look.has_value()) return;   // their own checks report it
        const codecs::MeshListResource& meshes = reader.resource();
        std::set<std::pair<u64, u64>>   told;
        for (const codecs::SkeletonMaterialProperty& p : driven) {
            if (p.mesh >= meshes.meshes.size() || p.draw >= meshes.meshes[p.mesh].draw_count) {
                defect(key, "drives a material of draw " + std::to_string(p.draw) + " of mesh " + std::to_string(p.mesh) + ", which its model does not have");
                continue;
            }
            const u64 at = u64{meshes.meshes[p.mesh].draw_first} + p.draw;
            if (at >= meshes.draws.size() || meshes.draws[at].material_index >= look.value().symbols_2832.size()) continue;
            const u64                  material = look.value().symbols_2832[meshes.draws[at].material_index];
            const std::optional<Bytes> file = in_.read(material_, material);
            codecs::MaterialReader     read;
            if (!file || !read.decode(*file, error)) continue;
            if (const codecs::MatPropHandle* own = read.resource().find_property(p.property); (own == nullptr || !own->valid()) && told.emplace(material, p.property).second)
                defect(key, "drives the property " + hex16(p.property) + ", which " + quest_key({material_, material}) + " lacks: the level would not load");
        }
    }

    void canvas(const AssetKey& key, const Bytes& b) {
        const Result<codecs::UiCanvas> screen = codecs::decode_ui_canvas(b);
        if (!screen.has_value()) defect(key, "is a screen that does not read: " + codes_of(screen));
        else if (screen.value().prims.empty() && screen.value().status == codecs::UiDecodeStatus::Honest) defect(key, "is an empty screen: nothing is on it");
    }

    const Model& model_of(u64 name) {
        const auto [at, fresh] = models_.try_emplace(name);
        if (!fresh) return at->second;
        codecs::MeshResourceReader reader;
        std::string                error;
        if (const std::optional<Bytes> b = in_.read(model_, name); b && reader.decode_header(*b, error))
            at->second = {reader.resource().draws, reader.resource().material_names, word(*b, kModelShaderRows)};
        return at->second;
    }

    using Inputs = std::vector<std::vector<ShaderInput>>;
    const std::optional<Inputs>& inputs_of(u64 shader) {
        const auto [at, fresh] = shaders_.try_emplace(shader);
        if (fresh)
            if (const std::optional<Bytes> b = in_.read(shader_, shader))
                if (Result<Inputs> inputs = decode_shaderset_inputs(*b); inputs.has_value()) at->second = std::move(inputs.value());
        return at->second;
    }

    // 0x18cb830: each input the shader names loads the material's picture of that name, or else the shader's own.
    void pictures(u64 material, const codecs::KeyValue64& drawn_with) {
        if (!drawn_.insert({material, drawn_with.key, drawn_with.value}).second) return;
        const std::optional<Inputs>& inputs = inputs_of(drawn_with.key);
        const std::optional<Bytes>   b = in_.read(material_, material);
        codecs::MaterialReader       reader;
        std::string                  error;
        if (!inputs || drawn_with.value >= inputs->size() || !b || !reader.decode(*b, error)) return;
        for (const ShaderInput& input : (*inputs)[drawn_with.value]) {
            if (input.engineresource != 0) continue;
            const u64* own = reader.resource().find_texture(input.inputname);
            const u64  picture = own != nullptr ? *own : input.textureassetid;
            if (picture != ~0ull && picture != 0) missing({texture_, picture}, {material_, material});
        }
    }

    // CollectInputs 0x183b314 reads each buffer the shader names, and only CGMeshInstanceRenderer::AddMesh 0x1865ec4 gives a
    // draw the instance buffers. Placed models go through it, a scene's own meshes don't.
    void instancing(const AssetKey& key, u64 shader, u64 element, bool placed) {
        const std::optional<Inputs>& inputs = inputs_of(shader);
        if (!inputs || element >= inputs->size() || reads_instance_buffers((*inputs)[element]) == placed) return;
        const std::string row = "element " + std::to_string(element) + " of " + quest_key({shader_, shader});
        defect(key, placed ? "draws a placed model with " + row + ", a shader for the scene's own meshes: it would show in the wrong place"
                           : "draws one of its own meshes with " + row + ", a shader for placed models: the game would crash");
    }

    void scene(const AssetKey& key, const Bytes& b) {
        const Result<codecs::SceneResource> level = codecs::decode_scene_resource(b);
        if (!level.has_value()) return defect(key, "is a scene that does not read: " + codes_of(level));
        for (const auto& row : level.value().table_2888) {
            const Bytes r(row.begin(), row.end());
            instancing(key, long_word(r, 0), word(r, 16), false);
        }
    }

    // 0x1856120: one (shader set, element) pair per draw of each placed model, or "Mismatched shader count" ends the load.
    void static_instances(const AssetKey& key, const Bytes& b) {
        const Result<codecs::StaticInstanceResource> placed = codecs::decode_static_instance_resource(b);
        if (!placed.has_value()) return defect(key, "is a placement list that does not read: " + codes_of(placed));
        const std::vector<codecs::KeyValue64>& rows = placed.value().shadersets;
        for (const codecs::StaticInstanceAsset& a : placed.value().assets) {
            missing({model_, a.model}, key);
            const Model& model = model_of(a.model);
            if (!in_.has(model_, a.model) || model.draws.empty()) continue;   // the model's own check reports it
            if (u64{a.first_shaderset} + a.shaderset_row_count > rows.size() || a.shaderset_row_count != model.shader_rows) {
                defect(key, "gives " + quest_key({model_, a.model}) + " " + std::to_string(a.shaderset_row_count) + " shaders; the model has " + std::to_string(model.shader_rows));
                continue;
            }
            for (u32 i = 0; i < a.shaderset_row_count; ++i) {
                const codecs::KeyValue64& row = rows[a.first_shaderset + i];
                missing({shader_, row.key}, key);
                instancing(key, row.key, row.value & 0xFFFFFFFFu, true);
            }
            for (const codecs::MeshDraw& d : model.draws) {
                if (d.material_index >= model.materials.size()) continue;
                for (const u32 at : {d.shaderset_index, d.shaderset_extra[0], d.shaderset_extra[1], d.shaderset_extra[2], d.shaderset_extra[3]})
                    if (at < a.shaderset_row_count) pictures(model.materials[d.material_index], rows[a.first_shaderset + at]);
            }
        }
    }

    static constexpr std::size_t kModelShaderRows = 632 + 48;   // the count in the meshshadersets descriptor
    const LoadInput& in_;
    const u64 texture_ = android_type_named("cgtextureresource"), texture_gpu_ = android_type_named("cgtextureresource", true),
              packfile_ = android_type_named("RawTexturePackfile"), model_ = android_type_named("CGInstancedModelResource"),
              model_gpu_ = android_type_named("CGInstancedModelResource", true), mesh_list_gpu_ = android_type_named("CGMeshListResource", true),
              material_ = android_type_named("CGMaterialResource"), shader_ = android_type_named("CGShaderSetResource"),
              script_ = android_type_named("StreamingScript"), mesh_list_ = android_type_named("CGMeshListResource"),
              scene_ = android_type_named("CGSceneResource");
    using Check = void (LoadCheck::*)(const AssetKey&, const Bytes&);
    const std::unordered_map<u64, Check> checks_ = {
        {android_type_named("CComponentSpaceResource"), &LoadCheck::space}, {script_, &LoadCheck::script},
        {android_type_named("carchiveresource"), &LoadCheck::load_list},    {texture_, &LoadCheck::texture},
        {model_, &LoadCheck::model},                                        {mesh_list_, &LoadCheck::mesh_list},
        {material_, &LoadCheck::material},                                  {android_type_named("CUICanvasResource"), &LoadCheck::canvas},
        {android_type_named("CGStaticInstanceResource"), &LoadCheck::static_instances},
        {scene_, &LoadCheck::scene},                                        {android_type_named("CSkeletonResource"), &LoadCheck::skeleton}};
    std::vector<std::string>                       defects_;
    std::unordered_set<AssetKey, AssetKeyHash>     missing_;
    std::unordered_map<u64, Model>                 models_;
    std::unordered_map<u64, std::optional<Inputs>> shaders_;
    std::set<std::tuple<u64, u64, u64>>            drawn_;
};

}  // namespace

std::vector<std::string> verify_load(const LoadInput& in) { return LoadCheck(in).run(); }

std::vector<std::string> verify_map_own_level(const RowSource& source, const QuestMapContents& m) {
    std::vector<std::string> defects;
    const std::string_view level = manifest_string(m.manifest_json, "\"name\": \"");
    if (!level.ends_with(kQuestLevelSuffix)) return defects;   // global_mp kept plain: it has no PC twin name
    const u64 own = static_cast<u64>(rad_hash(level));
    const u64 pc = static_cast<u64>(rad_hash(level.substr(0, level.size() - kQuestLevelSuffix.size())));
    for (const dist::ResourceIndexEntry& r : m.adds.resources) {
        const AssetKey          key{r.type_hash, r.resource_hash};
        Result<std::vector<u8>> bytes = source.read(key.first, key.second);
        if (!bytes.has_value()) continue;   // V2 reports it
        if (!may_name_pc_level(key.first, key.second, pc) && holds_word(bytes.value(), pc)) defects.push_back("QUEST.VERIFY.OWN_LEVEL: " + quest_key(key) + " holds the PC level hash " + hex16(pc));
        if (key.second != own) continue;
        const std::optional<std::vector<std::size_t>> words = level_self_word_offsets(key.first, bytes.value(), own);
        if (!words) {
            defects.push_back("QUEST.VERIFY.OWN_LEVEL: " + quest_key(key) + " does not decode as its type");
            continue;
        }
        for (std::size_t at : *words) {
            u64 word = 0;
            std::memcpy(&word, bytes.value().data() + at, sizeof word);
            if (word != own) defects.push_back("QUEST.VERIFY.OWN_LEVEL: " + quest_key(key) + " +" + std::to_string(at) + " is not the level hash");
        }
    }
    return defects;
}

std::vector<std::string> verify_map_container(const QuestMapContents& m) {
    std::vector<std::string> defects;
    const auto defect = [&](std::string line) { defects.push_back("QUEST.VERIFY.CONTAINER: " + std::move(line)); };

    if (m.members.empty() || m.members.front() != kfclvl::kManifestMember) defect("manifest.json is not the first member");
    std::vector<std::string_view> overlay;
    for (std::size_t i = 0; i < m.members.size(); ++i) {
        const std::string& name = m.members[i];
        if (m.methods[i] != 0 && m.methods[i] != 8) defect(name + " uses zip method " + std::to_string(m.methods[i]) + ", not STORE or DEFLATE");
        if (name.starts_with("overlay/")) {
            overlay.push_back(name);
            if (!name.starts_with(kfclvl::kOverlayAndroidDir)) defect(name + " is not under " + std::string(kfclvl::kOverlayAndroidDir));
        } else if (i > 0 && name != "thumbnail.png") {
            defect(name + " is not a map file member");
        }
    }
    if (!std::ranges::is_sorted(overlay)) defect("the overlay members are not sorted by name");
    if (std::ranges::adjacent_find(overlay) != overlay.end()) defect("an overlay member is written twice");

    const std::string_view json = m.manifest_json;
    if (json.find("\"format\": 2,") == std::string_view::npos) defect("manifest.json is not format 2");
    if (json.find("\"scripts\": []") == std::string_view::npos) defect("manifest.json lists scripts; a Quest map file carries none");
    if (json.find("\"engine_limits\"") != std::string_view::npos) defect("manifest.json carries the PC engine limits");
    constexpr std::string_view kPlatformTail = "\"platform\": \"android\"";
    const std::size_t          platform_at = json.rfind(kPlatformTail);
    // Only the hash of the map's server file may follow it: the export adds that key to the finished file.
    const auto ends_well = [](std::string_view rest) {
        const std::string server_file = ",\n  \"" + std::string(kfclvl::kServerFileKey) + "\": \"";
        if (rest.starts_with(server_file)) {
            rest.remove_prefix(server_file.size());
            const std::size_t digits = rest.find_first_not_of("0123456789abcdef");
            if (digits != 64 || rest[digits] != '"') return false;
            rest.remove_prefix(digits + 1);
        }
        return rest.find_first_not_of(" \t\r\n}") == std::string_view::npos;
    };
    if (kfclvl::manifest_platform(json) != "android" || platform_at == std::string_view::npos || !ends_well(json.substr(platform_at + kPlatformTail.size()))) {
        defect("\"platform\": \"android\" is not manifest.json's last key before the server file's hash");
    }
    // The Quest client appends _lowspec to every level it is asked for, so the map's level and parent carry it.
    const auto string_after = [&](std::string_view marker) { return manifest_string(json, marker); };
    const std::string_view level = string_after("\"name\": \""), parent = string_after("\"parent\": \"");
    if (!is_quest_load_name(level)) defect("the level is named '" + std::string(level) + "'; the headset loads only names ending in " + std::string(kQuestLevelSuffix));
    if (!parent.empty() && !is_quest_load_name(parent)) defect("the parent is '" + std::string(parent) + "'; the headset loads it as " + std::string(parent) + std::string(kQuestLevelSuffix));
    const u64 level_hash = static_cast<u64>(rad_hash(level));
    if (hex_after(json, "\"level_hash\": \"") != level_hash || m.package != level_hash) defect("the level hash or the ADDS package id is not rad_hash of the level name");

    const dist::Manifest& adds = m.adds;
    if (m.variant != dist::ManifestVariant::Boot) defect("the ADDS manifest is not a Boot manifest");
    for (u32 p = 0; p < m.parts.size(); ++p) {
        if (m.parts[p].empty()) defect("ADDS part " + std::to_string(p) + " is missing");
        else if (m.parts[p].size() >= (2ull << 30)) defect("ADDS part " + std::to_string(p) + " is 2 GiB or larger");
    }
    for (std::size_t i = 0; i < adds.frames.size(); ++i) {
        const dist::FrameEntry& f = adds.frames[i];
        if (f.compressed_size == 0) continue;   // part end markers and the terminator
        if (f.package_path_index >= m.parts.size() || u64{f.cumulative_offset} + f.compressed_size > m.parts[f.package_path_index].size()) {
            defect("frame " + std::to_string(i) + " is not inside part " + std::to_string(f.package_path_index));
        }
    }
    std::unordered_set<AssetKey, AssetKeyHash> rows;
    rows.reserve(adds.resources.size());
    for (const dist::ResourceIndexEntry& r : adds.resources) {
        const AssetKey key{r.type_hash, r.resource_hash};
        if (!rows.insert(key).second) defect(quest_key(key) + " is listed twice");
        if (platform::retype(key.first, platform::Platform::Android).value_or(key.first) != key.first ||
            platform::retype_sidecar(key.first, platform::Platform::Android).value_or(key.first) != key.first) {
            defect(quest_key(key) + " is a PC row: its type has an Android counterpart");
        }
        if (r.frame_index >= adds.frames.size() || u64{r.offset} + r.size > adds.frames[r.frame_index].decompressed_size) defect(quest_key(key) + " points outside its frame");
    }
    for (const auto& [key, alias] : m.overrides) {
        if (!rows.contains({key.first, alias})) defect("the override of " + quest_key(key) + " names alias " + hex16(alias) + ", which is not an ADDS row");
        if (rows.contains(key)) defect("the overridden stock key " + quest_key(key) + " is itself an ADDS row");
    }
    return defects;
}

std::vector<std::string> verify_map_reopen(const RowSource& source, const QuestMapContents& m) {
    std::vector<std::string> defects;
    const auto read_size = [&](const AssetKey& key, u32 listed) {
        Result<std::vector<u8>> bytes = source.read(key.first, key.second);
        if (!bytes.has_value()) defects.push_back("QUEST.VERIFY.REOPEN: " + quest_key(key) + " does not read: " + codes_of(bytes));
        else if (bytes.value().size() != listed) defects.push_back("QUEST.VERIFY.REOPEN: " + quest_key(key) + " reads " + std::to_string(bytes.value().size()) + " bytes, not " + std::to_string(listed));
    };
    for (const dist::ResourceIndexEntry* r : rows_in_frame_order(m.adds)) read_size({r->type_hash, r->resource_hash}, r->size);
    std::unordered_map<AssetKey, u32, AssetKeyHash> size_of;
    for (const dist::ResourceIndexEntry& r : m.adds.resources) size_of.emplace(AssetKey{r.type_hash, r.resource_hash}, r.size);
    for (const auto& [key, alias] : m.overrides) {
        if (const auto row = size_of.find({key.first, alias}); row != size_of.end()) read_size(key, row->second);
    }
    return defects;
}

std::vector<std::string> verify_map_references(const QuestSource& stock, const RowSource& source, const QuestMapContents& m, std::span<const u64> pc_names,
                                               std::span<const u64> combat_names) {
    std::unordered_set<u64> pc(pc_names.begin(), pc_names.end());
    pc.erase(0);
    std::unordered_set<u64> headset(combat_names.begin(), combat_names.end());
    headset.reserve(headset.size() + stock.keys().size() + m.adds.resources.size());
    for (const AndroidKey& k : stock.keys()) headset.insert(k.name);
    for (const dist::ResourceIndexEntry& r : m.adds.resources) headset.insert(r.resource_hash);

    const u64 particle_type = particle_effect_android_type();
    const std::unordered_set<u64> not_scanned = types_not_scanned();
    const std::unordered_set<AssetKey, AssetKeyHash> own;   // `stock` holds none of the map's rows
    StockDangles             stock_dangles(stock, pc, headset, own);
    std::vector<std::string> defects;
    for (const dist::ResourceIndexEntry* r : rows_in_frame_order(m.adds)) {
        if (not_scanned.contains(r->type_hash)) continue;
        Result<std::vector<u8>> bytes = source.read(r->type_hash, r->resource_hash);
        if (!bytes.has_value()) continue;   // V2 reports it
        std::vector<std::string> found;
        report_dangling({r->type_hash, r->resource_hash}, bytes.value(), r->type_hash == particle_type, pc, headset, "the map", found);
        if (!found.empty() && !stock_dangles.of(r->type_hash)) defects.insert(defects.end(), found.begin(), found.end());
    }
    return defects;
}

Result<std::size_t> dump_map_tables(const RowSource& source, const QuestMapContents& m, const fs::path& out, std::span<const fs::path> protected_roots) {
    using Out = Result<std::size_t>;
    if (inside_any_root(out, protected_roots)) {
        return Out(std::vector<Diagnostic>{{Severity::Blocking, std::string(kInsideQuestData), "refused: the table dump would be written inside the Quest data", path_utf8(out), std::nullopt}});
    }
    std::unordered_map<AssetKey, u64, AssetKeyHash> stock_name_of;
    for (const auto& [key, alias] : m.overrides) stock_name_of.emplace(AssetKey{key.first, alias}, key.second);
    const auto& names = android_cpu_type_names();
    const fs::path bucket = out / "0000000000000000";
    std::size_t dumped = 0;
    for (const dist::ResourceIndexEntry* r : rows_in_frame_order(m.adds)) {
        const auto type_name = names.find(r->type_hash);
        if (type_name == names.end()) continue;
        Result<std::vector<u8>> bytes = source.read(r->type_hash, r->resource_hash);
        if (!bytes.has_value()) return Out(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        if (table_stride(bytes.value()) == 0) continue;
        const auto stock = stock_name_of.find({r->type_hash, r->resource_hash});
        const u64  name = stock == stock_name_of.end() ? r->resource_hash : stock->second;
        const fs::path dir = bucket / (std::string(type_name->second) + "Android");
        std::error_code ec;
        fs::create_directories(dir, ec);
        const std::string_view text(reinterpret_cast<const char*>(bytes.value().data()), bytes.value().size());
        Status wrote = write_guarded(dir / ("0x" + hex16(name) + ".bin"), text, protected_roots);
        if (!wrote.ok()) return Out(std::vector<Diagnostic>(wrote.diagnostics().begin(), wrote.diagnostics().end()));
        ++dumped;
    }
    return dumped;
}

namespace {

// Our row -> the stock key it also stands for, as pack.json lists them. Only a stock entry that really leads to our row counts.
std::map<AssetKey, AssetKey> swapped_rows(const ContentPack& pack, const PackManifests& manifests) {
    std::map<AssetKey, AssetKey> out;
    const auto entry = [&](const AssetKey& key) {
        return std::ranges::find_if(manifests.pack.resources, [&](const dist::ResourceIndexEntry& r) { return AssetKey{r.type_hash, r.resource_hash} == key; });
    };
    for (const SwappedRow& swapped : pack.swapped) {
        const auto taken = entry(swapped.stock), row = entry(swapped.ours);
        if (taken == manifests.pack.resources.end() || row == manifests.pack.resources.end()) continue;
        if (std::tie(taken->frame_index, taken->offset, taken->size) == std::tie(row->frame_index, row->offset, row->size)) out.emplace(swapped.ours, swapped.stock);
    }
    return out;
}

std::string digest_text(std::span<const u8> digest) {
    std::string out;
    char        byte[3];
    for (const u8 b : digest) {
        std::snprintf(byte, sizeof byte, "%02x", b);
        out += byte;
    }
    return out;
}

// Whether the package and the combat pack it is checked with belong together.
std::vector<std::string> combat_defects(const ContentPack& pack, const CombatLayer* combat) {
    const std::optional<NeedsCombat>& needs = pack.needs_combat;
    if (combat == nullptr)
        return needs ? std::vector{"the package needs the combat pack, version " + needs->version + ", and none was given"} : std::vector<std::string>{};
    if (pack.replaces_level && combat_level(static_cast<u64>(rad_hash(*pack.replaces_level))) == nullptr)
        return {"the package takes the place of " + *pack.replaces_level + ", which players without Echo Combat load too, so it can't lean on the combat pack"};
    if (needs && needs->pack_json_sha256 != digest_text(combat->pack_json_sha))
        return {"the package was made for version " + needs->version + " of the combat pack, and this is version " + combat->version + "; export the map again"};
    return {};
}

}  // namespace

std::vector<u64> combat_pack_names(const QuestSource& with_pack, const CombatLayer& combat) {
    std::vector<u64> names = combat.scripts;
    names.reserve(names.size() + with_pack.keys().size());
    for (const AndroidKey& k : with_pack.keys()) names.push_back(k.name);
    return names;
}

PackCheck check_pack_file(const fs::path& zip, const fs::path& folder, const fs::path& quest_data, std::vector<LedgerRow>& ledger, const CombatLayer* combat) {
    const auto with_combat = [&](Result<QuestSource> source) {
        return combat != nullptr && source.has_value() ? lay_combat_over(std::move(source.value()), *combat) : std::move(source);
    };
    PackCheck  out;
    const auto found = [&](std::string check, std::vector<std::string> defects) { out.findings.push_back({std::move(check), std::move(defects)}); };
    Result<ContentPack> content = unpack_content_pack(zip, folder);
    if (!content.has_value()) return found("V1 pack file", {codes_of(content)}), std::move(out);
    out.content = std::move(content.value());
    if (std::vector<std::string> defects = combat_defects(out.content, combat); !defects.empty()) {
        found("combat pack", std::move(defects));
        if (combat != nullptr) return out;
    }
    Result<PackManifests> manifests = read_pack_manifests(quest_data, folder);
    if (!manifests.has_value()) return found("pack", {codes_of(manifests)}), std::move(out);
    out.manifests = std::move(manifests.value());

    std::unordered_set<AssetKey, AssetKeyHash> stock_keys;
    for (const dist::ResourceIndexEntry& r : out.manifests.stock.resources) stock_keys.insert({r.type_hash, r.resource_hash});
    out.written = written_quest_index(out.manifests);
    std::vector<AssetKey> repointed;
    // A pack that replaces a level writes its rows under that level's name; the ledger has the map's own.
    const std::optional<std::string>&  replaced = out.content.replaces_level;
    const std::map<AssetKey, AssetKey> swapped = swapped_rows(out.content, out.manifests);
    for (LedgerRow& row : ledger) {
        for (AssetKey& k : row.outputs)
            if (replaced && k.second != row.name && k.second == quest_load_hash(row.name, QuestApk::Standard)) k.second = static_cast<u64>(rad_hash(*replaced));
        for (std::size_t i = 0, own = row.outputs.size(); i < own; ++i)
            if (const auto at = swapped.find(row.outputs[i]); at != swapped.end()) row.outputs.push_back(at->second);
        for (const AssetKey& k : row.outputs)
            if (stock_keys.contains(k)) repointed.push_back(k);
    }
    found("V1 container", verify_container(out.manifests, repointed));
    found("V2 reopen", verify_reopen(quest_data, folder, out.manifests));

    Result<QuestSource> stock = with_combat(QuestSource::open(quest_data));
    if (!stock.has_value()) return found("pack", {"the Quest data does not open: " + codes_of(stock)}), std::move(out);
    out.stock = std::make_shared<const QuestSource>(std::move(stock.value()));
    Result<QuestSource> overlay = with_combat(open_overlay_source(quest_data, out.manifests.pack_file, folder));
    if (!overlay.has_value()) return found("pack", {"the overlay source does not open: " + codes_of(overlay)}), std::move(out);
    out.rows = quest_row_source(std::make_shared<const QuestSource>(std::move(overlay.value())));

    const QuestPresence in_stock = [&](u64 type, u64 name) { return out.stock->has(AndroidKey{type, name}); };
    const QuestPresence has = [&](u64 type, u64 name) { return out.rows->has(type, name); };
    const RowReader     ours = [&](u64 type, u64 name) -> std::optional<std::vector<u8>> {
        if (!out.rows->has(type, name)) return std::nullopt;
        Result<std::vector<u8>> bytes = out.rows->read(type, name);
        if (!bytes.has_value()) return std::nullopt;
        return std::move(bytes.value());
    };
    std::set<u64> libraries;
    for (const auto& [member, file] : out.content.files)
        if (const std::optional<u64> library = library_script(member), script = library ? library : program_script(member); script) libraries.insert(*script);
    found("V10 load", verify_load({out.written, ours, has, in_stock, stock_type_versions(*out.stock), std::move(libraries)}));
    found("V11 scripts", verify_libraries(out.content, folder, out.written, ours, in_stock));
    return out;
}

std::vector<std::string> verify_map_determinism(const fs::path& file_a, const fs::path& file_b) {
    Result<std::vector<u8>> first = read_file(file_a), second = read_file(file_b);
    if (!first.has_value() || !second.has_value()) return {"QUEST.VERIFY.DETERMINISM: a map file does not read: " + codes_of(first.has_value() ? second : first)};
    if (const std::optional<std::size_t> at = first_difference(first.value(), second.value())) {
        return {"QUEST.VERIFY.DETERMINISM: the two map files differ at byte " + std::to_string(*at) + " (" + std::to_string(first.value().size()) + " and " +
                std::to_string(second.value().size()) + " bytes)"};
    }
    return {};
}

}  // namespace echo::quest
