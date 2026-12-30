// lighting_ship_tooling_tests (LIGHTING-FIT-SHIP 4.7, P1): the key census, the manifest round trip, the attempt
// classifier, the temp-and-rename writer and both lookup tiers, the approvals and the miss table, on
// synthetic data. --gather-digest <corpus> checks the gather digests against a game corpus instead.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <type_traits>
#include <vector>

#include <echo/bakes/bake.hpp>
#include <echo/bakes/light_fit.hpp>
#include <echo/persistence/blob_ref.hpp>
#include <echo/persistence/project.hpp>
#include <ui/finding_text.hpp>
#include <ui/lighting_derivation.hpp>
#include <ui/lighting_refusal.hpp>
#include <ui/lighting_fit.hpp>
#include <ui/map_builder.hpp>
#include <ui/session.hpp>

#include "user_intent.hpp"

static_assert(!std::is_copy_constructible_v<echo::shell::UserIntent>);
static_assert(std::is_nothrow_move_constructible_v<echo::shell::UserIntent>);
static_assert(!std::is_default_constructible_v<echo::shell::UserIntent>);

namespace fs = std::filesystem;
using namespace echo;

namespace {

int g_failures = 0;
std::string g_mutant;

void check(bool ok, const std::string& what) {
    if (ok) return;
    ++g_failures;
    std::printf("FAIL %s\n", what.c_str());
}

std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_file(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary | std::ios::trunc) << text;
}

bakes::LightAssignment source_law() {
    const std::string table = read_file(fs::path(ECHO_SOURCE_DIR) / "data" / "bake_calibration.tsv");
    Result<bakes::LightAssignment> law = bakes::calibration_for("*", table);
    if (!law.ok() || law.value().source.rfind("*|", 0) != 0) {
        check(false, "lighting_ship: data/bake_calibration.tsv has a '*' row");
        return {};
    }
    return law.value();
}

template <class E>
E other_enum(E e) { return static_cast<E>(static_cast<u8>(e) == 0 ? 1 : 0); }

bool same(const bakes::LightRule& x, const bakes::LightRule& y) { return x.route == y.route && x.bounce_in_gi == y.bounce_in_gi; }

// Keeps the row's "sorted by key, unique" invariant.
template <class K, class V>
void put(std::vector<std::pair<K, V>>& rows, K key, V value) {
    const auto at = std::ranges::lower_bound(rows, key, {}, &std::pair<K, V>::first);
    if (at != rows.end() && at->first == key) at->second = value;
    else rows.insert(at, {key, value});
}

void key_census(const bakes::LightAssignment& base) {
    const std::string key = bakes::law_fit_key(base);
    check(key.size() == 64 && key.find_first_not_of("0123456789abcdef") == std::string::npos, "census: the key is 64 lowercase hex");
    using Mutation = std::pair<const char*, std::function<void(bakes::LightAssignment&)>>;
    const std::vector<Mutation> values = {
        {"directional", [](auto& a) { a.directional = same(a.directional, a.point) ? a.spot : a.point; }},
        {"secondary_directional", [](auto& a) { a.secondary_directional = same(a.secondary_directional, a.point) ? a.spot : a.point; }},
        {"spot", [](auto& a) { a.spot = same(a.spot, a.point) ? a.directional : a.point; }},
        {"point", [](auto& a) { a.point = same(a.point, a.spot) ? a.directional : a.spot; }},
        {"punocc_punctual", [](auto& a) { a.punocc_punctual = same(a.punocc_punctual, a.point) ? a.spot : a.point; }},
        {"overrides", [](auto& a) { put(a.overrides, u32{7}, same(a.point, bakes::kBakedLightRule) ? bakes::kNotBakedLightRule : bakes::kBakedLightRule); }},
        {"emissive", [](auto& a) { a.emissive = same(a.emissive, a.point) ? a.spot : a.point; }},
        {"emissive_scale", [](auto& a) { a.emissive_scale += 0.5f; }},
        {"bounces", [](auto& a) { a.bounces += 1; }},
        {"ambient", [](auto& a) { a.ambient = other_enum(a.ambient); }},
        {"ambient_radiance", [](auto& a) { a.ambient_radiance.g += 0.25f; }},
        {"sun_angular_radius_deg", [](auto& a) { a.sun_angular_radius_deg += 0.1f; }},
        {"dirocc_occluders", [](auto& a) { a.dirocc_occluders = other_enum(a.dirocc_occluders); }},
        {"punocc", [](auto& a) { a.punocc = other_enum(a.punocc); }},
        {"ground_ratio", [](auto& a) { a.ground_ratio.b += 0.5f; }},
        {"outside_sky_range", [](auto& a) { a.outside_sky_range += 3.f; }},
        {"sky_law", [](auto& a) { a.sky_law = other_enum(a.sky_law); }},
        {"emissive_scales", [](auto& a) { put(a.emissive_scales, u64{0x1234}, Rgb{2.f, 2.f, 2.f}); }},
        {"source kind derived", [](auto& a) { a.source = "derived|" + a.source; }},
        {"source kind template", [](auto& a) { a.source = "template|" + a.source; }},
    };
    for (const auto& [name, mutate] : values) {
        bakes::LightAssignment a = base;
        mutate(a);
        check(bakes::serialise(a) != bakes::serialise(base), std::string("census: the ") + name + " mutation changes the row");
        check(bakes::law_fit_key(a) != key, std::string("census: changing ") + name + " changes law_fit_key");
    }
    const std::vector<Mutation> provenance = {
        {"source", [](auto& a) { a.source = "*|0000000000000000000000000000000000000000000000000000000000000000"; }},
        {"status", [](auto& a) { a.status = other_enum(a.status); }},
        {"fit_error_ev", [](auto& a) { a.fit_error_ev = 0.75f; }},
    };
    for (const auto& [name, mutate] : provenance) {
        bakes::LightAssignment a = base;
        mutate(a);
        check(bakes::serialise(a) != bakes::serialise(base), std::string("census: the ") + name + " mutation changes the row");
        check(bakes::law_fit_key(a) == key, std::string("census: changing ") + name + " leaves law_fit_key");
    }
}

constexpr const char* kManifest =
    "# EchoConstruct shipped lighting fits. Written by tools/ship_lighting_fits.ps1; never edit by hand.\n"
    "#key_scheme\tlight-fit-law/1\n"
    "#law_key\t1111111111111111111111111111111111111111111111111111111111111111\n"
    "#law_row_sha256\t2222222222222222222222222222222222222222222222222222222222222222\n"
    "#fit_method\t7\n"
    "#baker\t22\n"
    "#fit_code\t3333333333333333333333333333333333333333333333333333333333333333\n"
    "#fit_code_proof\tbatch\n"
    "level\toutcome\tstock_lightmap_sha256\tfile\tseconds\tattempts\tcode\tstages\tgather_digest\tnote\n"
    "mpl_arena_a\tfitted\taaaa\taaaa-m7-1111.lighting\t312\t1\t-\tSampling,RowFit\tdddd\t-\n"
    "mpl_lobby_b\trefused\tbbbb\t-\t41\t2\tBAKE.LIGHTING.UNUSABLE_STOCK\t-\t-\tmpl_lobby_b: 97 % of the samples read black stock\n"
    "mpl_combat_dyson\tunsolved\tcccc\t-\t0\t3\tBATCH.TIMEOUT\t-\t-\tbatch failed: over 90 min\n"
    "mpl_tutorial\tno_stock_lightmap\t-\t-\t0\t0\t-\t-\t-\t-\n";

// A solved row names its data/solved_lighting file; a solved attempt makes the level solved, and the no-lightmap
// refusal reproduced makes it refused.
void solved_and_no_lightmap() {
    std::string text = kManifest;
    text += "mpl_lobby_c\tsolved\teeee\tmpl_lobby_c.tsv\t2\t1\t-\t-\t-\tcovered by data/solved_lighting/mpl_lobby_c.tsv\n";
    Result<ui::FitManifest> m = ui::parse_fit_manifest(text);
    check(m.ok() && m.value().row("mpl_lobby_c") && m.value().row("mpl_lobby_c")->outcome == "solved", "manifest: a solved row parses");
    if (m.ok()) check(ui::fit_manifest_text(m.value()) == text, "manifest: a solved row round-trips");
    std::string misnamed = kManifest;
    misnamed += "mpl_lobby_c\tsolved\teeee\tother.tsv\t2\t1\t-\t-\t-\t-\n";
    check(!ui::parse_fit_manifest(misnamed).ok(), "manifest: a solved row naming another file is refused");
    const ui::FitAttempt covered{"k", "s", 1, std::string(ui::kSolvedLightingCode), "ffff", 2, "covered"};
    check(ui::classify_fit_attempts({covered}, false) == ui::FitOutcome::Solved, "attempts: a solved attempt makes the level solved");
    const auto none = [](u32 n) { return ui::FitAttempt{"k", "s", n, std::string(ui::kNoStockLightmapCode), "no_stock_lightmap", 1, "none"}; };
    check(ui::is_deterministic_fit_refusal(ui::kNoStockLightmapCode), "codes: the no-lightmap refusal is deterministic");
    check(ui::classify_fit_attempts({none(1)}, false) == ui::FitOutcome::Pending, "attempts: one no-lightmap refusal stays pending");
    check(ui::classify_fit_attempts({none(1), none(2)}, false) == ui::FitOutcome::Refused, "attempts: a reproduced no-lightmap refusal is refused");
}

void manifest_round_trip() {
    solved_and_no_lightmap();
    Result<ui::FitManifest> m = ui::parse_fit_manifest(kManifest);
    check(m.ok(), "manifest: the sample parses (" + (m.ok() ? std::string() : m.diagnostics().front().message) + ")");
    if (!m.ok()) return;
    check(ui::fit_manifest_text(m.value()) == kManifest, "manifest: fit_manifest_text(read(x)) == x");
    check(m.value().rows.size() == 4 && m.value().fit_code_proof == "batch" && m.value().baker == 22, "manifest: the fields read");
    const auto refuses = [](std::string text, const std::string& want) {
        Result<ui::FitManifest> bad = ui::parse_fit_manifest(text);
        check(!bad.ok() && bad.diagnostics().front().message.find(want) != std::string::npos,
              "manifest: refuses with \"" + want + "\" (" + (bad.ok() ? std::string("it parsed") : bad.diagnostics().front().message) + ")");
    };
    std::string text = kManifest;
    refuses(text + "mpl_x\tfitted\tee\t-\t1\t1\t-\t-\t-\t-\n", "line 14 is fitted with no file");
    refuses(text + "mpl_x\tsolve\tee\t-\t1\t1\t-\t-\t-\t-\n", "line 14 has outcome \"solve\"");
    refuses(text + "mpl_x\tsolved\tee\t-\t1\t1\t-\t-\t-\t-\n", "line 14 is solved but does not name its solved lighting file mpl_x.tsv");
    refuses(text + "mpl_x\tfitted\n", "line 14 has 2 cells, not 10");
    refuses(text + "mpl_arena_a\tunsolved\taaaa\t-\t1\t3\t-\t-\t-\t-\n", "line 14 repeats level mpl_arena_a");
    refuses(text + "mpl_x\tfitted\taaaa\taaaa-m7-1111.lighting\t1\t1\t-\t-\tdddd\t-\n",
            "line 14 names file aaaa-m7-1111.lighting, which level mpl_arena_a already names");
    refuses(text + "mpl_x\tfitted\taaaa\tAAAA-M7-1111.lighting\t1\t1\t-\t-\tdddd\t-\n",
            "line 14 names file AAAA-M7-1111.lighting, which level mpl_arena_a already names");
    refuses(std::string(kManifest).replace(text.find("#fit_code_proof"), 15, "#fit_code_prooof"), "line 8 is not a known");
    std::string no_baker = kManifest;
    no_baker.erase(no_baker.find("#baker"), std::string("#baker\t22\n").size());
    refuses(no_baker, "has no #baker header");
}

ui::FitAttempt attempt(u32 n, std::string code, std::string reason = {}, std::string message = "m", std::string key = "K") {
    return {std::move(key), "S", n, std::move(code), std::move(reason), 1.0, std::move(message)};
}

void classifier() {
    using O = ui::FitOutcome;
    const std::string det(ui::kUnusableStockCode);
    const auto name = [](O o) { return o == O::Fitted ? "fitted" : o == O::Refused ? "refused" : o == O::Unsolved ? "unsolved" : "pending"; };
    const auto expect = [&](const std::vector<ui::FitAttempt>& as, bool file, O want, const std::string& what) {
        const O got = ui::classify_fit_attempts(ui::current_fit_attempts(as, "K", "S"), file);
        check(got == want, std::string("classify: ") + what + " is " + name(want) + ", not " + name(got));
    };
    expect({attempt(1, "BATCH.CRASH")}, false, O::Pending, "1 infra attempt");
    expect({attempt(1, "BATCH.CRASH"), attempt(2, "BATCH.TIMEOUT"), attempt(3, "BAKE.LIGHTING.DERIVE")}, false, O::Unsolved, "3 infra attempts");
    expect({attempt(1, det, "black_stock"), attempt(2, det, "black_stock")}, false, O::Refused, "2 identical deterministic attempts");
    expect({attempt(1, det, "black_stock", "97 %"), attempt(2, det, "black_stock", "96 %")}, false, O::Refused,
           "2 deterministic attempts whose messages differ only in numbers");
    expect({attempt(1, det, "black_stock"), attempt(2, "BATCH.CRASH")}, false, O::Pending, "1 deterministic + 1 infra attempt");
    expect({attempt(1, det, "black_stock"), attempt(2, det, "no_ambient_bake")}, false, O::Pending, "2 deterministic attempts with different reasons");
    expect({attempt(1, det, "black_stock"), attempt(1, det, "black_stock")}, false, O::Pending, "one deterministic attempt read twice");
    expect({attempt(1, "BATCH.CRASH")}, true, O::Fitted, "a valid file");
    expect({attempt(1, det, "black_stock"), attempt(2, det, "black_stock", "m", "OLD"), attempt(3, det, "black_stock", "m", "OLD")}, false,
           O::Pending, "1 current deterministic + 2 under another key");

    ui::FitAttemptRule rule;
    if (g_mutant == "single-attempt") rule.refusal_repeats = 1;
    if (ui::classify_fit_attempts({attempt(1, det, "black_stock")}, false, rule) == O::Refused)
        check(false, "classify: a single attempt became refused");

    const std::vector<ui::FitAttempt> old_key = {attempt(1, det, "black_stock", "m", "OLD:code"), attempt(2, det, "black_stock", "m", "OLD:code")};
    u32 ignored = 0;
    std::vector<ui::FitAttempt> counted = ui::current_fit_attempts(old_key, "K", "S", &ignored);
    check(ignored == 2, "classify: both attempts under another key are ignored and counted as such");
    if (g_mutant == "ignore-key") counted = old_key;
    if (ui::classify_fit_attempts(counted, false) != O::Pending) check(false, "classify: an attempt under another fit key counted");

    const fs::path dir = fs::temp_directory_path() / "lighting_ship_tooling_attempts";
    fs::remove_all(dir);
    const ui::FitAttempt a{"K:C", "S", 2, det, "black_stock", 41.25, "tab\there, newline\nthere"};
    write_file(dir / "lvl.tsv", ui::fit_attempt_line(a) + "\n" + "K:C\tS\t3\tcut sho" + "\n");
    u32 malformed = 0;
    const std::vector<ui::FitAttempt> read = ui::read_fit_attempts(dir / "lvl.tsv", &malformed);
    check(read.size() == 1 && malformed == 1 && read[0].attempt == 2 && read[0].reason_id == "black_stock" &&
              read[0].message == "tab here, newline there" && read[0].seconds == 41.2,   // "%.1f" writes the tie 41.25 as 41.2
          "attempts: a line round-trips and a cut line is counted malformed");
    fs::remove_all(dir);
}

void writer_and_tiers(const bakes::LightAssignment& law) {
    const fs::path root = fs::temp_directory_path() / "lighting_ship_tooling_tiers";
    fs::remove_all(root);
    const fs::path stage = root / "stage", empty = root / "empty";
    fs::create_directories(empty);
    ui::DerivedLighting d;
    d.assignment = law;
    d.assignment.source = "derived|" + std::string(64, 'a');
    d.level = "mpl_arena_a";
    d.stock_sha256 = std::string(64, 'a');
    d.law_sha256 = bakes::law_fit_key(law);
    d.samples = 10;
    d.gather_digest = std::string(64, 'd');
    d.even_ev = {{1, 0.25}};
    d.odd_ev = {{1, -0.125}};
    ui::stamp_fit_quality(d);
    const std::string name = ui::lighting_cache_name(d.level, d.stock_sha256, law);
    check(name == "mpl_arena_a-" + std::string(32, 'a') + "-m" + std::to_string(bakes::kLightFitMethodVersion) + "-" +
                      bakes::law_fit_key(law).substr(0, 16) + ".lighting",
          "names: <level>-<stock 32>-m<method>-<law key 16>.lighting (" + name + ")");
    check(ui::lighting_cache_name("MPL_Arena_A", d.stock_sha256, law) == name, "names: the level id is lowercased");
    check(ui::lighting_cache_name("template:mpl_arena_a", d.stock_sha256, law).empty() &&
              ui::lighting_cache_name("a b", d.stock_sha256, law).empty() && ui::lighting_cache_name("", d.stock_sha256, law).empty(),
          "names: a level id that is not a file-name-safe id has no name");
    write_file(stage / (name + ".tmp"), "planted half-write");
    check(ui::write_derived_lighting_file(stage, d).ok(), "writer: write_derived_lighting_file writes");
    check(!fs::exists(stage / (name + ".tmp")), "writer: the planted .tmp is replaced and gone");
    Result<ui::DerivedLighting> back = ui::parse_lighting_sidecar(read_file(stage / name));
    check(back.ok() && back.value().gather_digest == d.gather_digest && ui::lighting_is_current(back.value(), d.stock_sha256, law),
          "writer: the file parses, keeps its gather digest and is current");
    ui::DerivedLighting twin = d;   // a second level on the same stock lightmap and law
    twin.level = "mpl_lobby_b";
    twin.even_ev = {{1, 0.5}};
    const std::string twin_name = ui::lighting_cache_name(twin.level, twin.stock_sha256, law);
    check(ui::write_derived_lighting_file(stage, twin).ok() && twin_name != name && fs::exists(stage / name) && fs::exists(stage / twin_name),
          "writer: two levels that share a stock lightmap and law write two files");
    ui::DerivedLighting unnamed = d;
    unnamed.level = "template:mpl_arena_a";
    check(!ui::write_derived_lighting_file(stage, unnamed).ok(), "writer: a level id with no file name is refused");
    const fs::path swapped = root / "swapped";
    fs::create_directories(swapped);
    fs::copy_file(stage / name, swapped / twin_name);
    {
        const ui::ScopedLightingTiers tiers(stage, empty);
        check(ui::shipped_lighting(d.level, d.stock_sha256, law).has_value(), "tiers: the shipped tier hits");
        check(ui::cached_lighting(d.level, d.stock_sha256, law).has_value(), "tiers: cached_lighting takes the shipped tier");
        const std::optional<ui::DerivedLighting> a = ui::shipped_lighting(d.level, d.stock_sha256, law);
        const std::optional<ui::DerivedLighting> b = ui::shipped_lighting(twin.level, twin.stock_sha256, law);
        check(a && b && a->level == d.level && b->level == twin.level && b->even_ev == twin.even_ev,
              "tiers: each level that shares a stock lightmap reads its own fit");
        bakes::LightAssignment cosmetic = law;
        cosmetic.source = "*|" + std::string(64, 'f');
        check(ui::cached_lighting(d.level, d.stock_sha256, cosmetic).has_value(), "tiers: a law that differs only in provenance still hits");
        bakes::LightAssignment changed = law;
        changed.bounces += 1;
        check(!ui::cached_lighting(d.level, d.stock_sha256, changed).has_value(), "tiers: a changed law misses");
    }
    {
        const ui::ScopedLightingTiers tiers(swapped, empty);
        check(!ui::cached_lighting(twin.level, twin.stock_sha256, law).has_value(), "tiers: a file holding another level's fit misses");
    }
    {
        const ui::ScopedLightingTiers tiers(empty, stage);
        check(!ui::shipped_lighting(d.level, d.stock_sha256, law).has_value(), "tiers: an empty shipped tier misses");
        check(ui::cached_lighting(d.level, d.stock_sha256, law).has_value(), "tiers: cached_lighting falls back to the user tier");
        check(ui::lighting_cache_dir() == stage && ui::shipped_lighting_dir() == empty, "tiers: both directories redirect");
    }
    check(ui::lighting_cache_dir() != stage, "tiers: the redirection ends with its scope");
    fs::remove_all(root);
}

void miss_table(const bakes::LightAssignment& law) {
    using M = ui::LightingMiss;
    ui::FitManifest m = ui::parse_fit_manifest(kManifest).value();
    m.law_key = bakes::law_fit_key(law);
    m.baker = bakes::kBakerVersion;
    m.fit_method = bakes::kLightFitMethodVersion;
    const ui::LawLoad table{law, ui::LawLoad::Origin::Table, {}};
    const ui::LawLoad missing{law, ui::LawLoad::Origin::Missing, "no data\\bake_calibration.tsv beside the editor"};
    bakes::LightAssignment other = law;
    other.bounces += 1;
    const ui::LawLoad changed{other, ui::LawLoad::Origin::Table, {}};
    ui::FitManifest baker = m;
    baker.baker = bakes::kBakerVersion - 1;
    const ui::ShippedManifestState none{nullptr, "no fits.tsv", true}, unreadable{nullptr, "line 3", false};
    const ui::ShippedManifestState ok{&m, {}, false}, old_baker{&baker, {}, false};
    struct Row {
        int number;
        const ui::ShippedManifestState& shipped;
        const ui::LawLoad& law;
        std::string level, stock;
        M want;
        std::string text;
    };
    const std::string baker_text = "this EchoConstruct build bakes light differently from the one its shipped lighting was solved with (light baker " +
                                   std::to_string(bakes::kBakerVersion) + ", solved with " + std::to_string(bakes::kBakerVersion - 1) + ")";
    const std::vector<Row> rows = {
        {1, none, table, "mpl_arena_a", "aaaa", M::ShippedMissing,
         "the solved lighting that ships with EchoConstruct is missing from this installation; reinstall EchoConstruct"},
        {2, unreadable, table, "mpl_arena_a", "aaaa", M::ShippedUnreadable,
         "the solved lighting that ships with EchoConstruct could not be read. Open the map again, and reinstall EchoConstruct only if this comes back"},
        {3, old_baker, table, "mpl_arena_a", "aaaa", M::BuildMismatch, baker_text},
        {4, ok, missing, "mpl_arena_a", "aaaa", M::LawMissing,
         "the lighting law table data\\bake_calibration.tsv is missing or does not read (no data\\bake_calibration.tsv beside the editor)"},
        {5, ok, changed, "mpl_arena_a", "aaaa", M::LawChanged,
         "the lighting law in data\\bake_calibration.tsv was changed after the shipped lighting was solved"},
        {6, ok, table, "mpl_new_level", "eeee", M::NeverSolved, "no solved lighting ships for this level"},
        {7, ok, table, "mpl_arena_a", "ffff", M::GameFilesDiffer,
         "your game's lightmaps for this level differ from the ones its shipped lighting was solved for"},
        {8, ok, table, "mpl_combat_dyson", "cccc", M::NotSolvedAtBuild,
         "its lighting could not be solved when this EchoConstruct release was built"},
        {9, ok, table, "mpl_lobby_b", "bbbb", M::CannotCalibrate,
         "its original lightmap can't be used as a guide (it is 97 % black, so it has too few places to compare with)"},
        {10, ok, table, "mpl_arena_a", "aaaa", M::ShippedUnreadable,
         "the solved lighting that ships with EchoConstruct could not be read. Open the map again, and reinstall EchoConstruct only if this comes back"},
        {11, ok, table, "mpl_lobby_c", "dddd", M::MapWithoutValues, "this map was made without the light values that now ship for this level"},
    };
    m.rows.push_back({"mpl_lobby_c", "solved", "dddd", "mpl_lobby_c.tsv"});
    for (const Row& r : rows) {
        const M got = ui::classify_lighting_miss(r.shipped, r.law, r.level, r.stock);
        check(got == r.want, "miss: row " + std::to_string(r.number) + " classifies as its own miss");
        const std::string text = ui::lighting_miss_text(got, ui::lighting_miss_detail(got, r.shipped, r.law, r.level));
        check(text == r.text, "miss: row " + std::to_string(r.number) + " reads \"" + text + "\"");
    }
}

// The notice's refusal texts for the notes data/derived_lighting/fits.tsv ships: no level id, no fit jargon, and no
// full stop before the notice's ")".
void refusal_texts() {
    check(ui::plain_refusal_reason("mpl_combat_combustion",
                                   "mpl_combat_combustion: the stock lightmap cannot calibrate this level: no odd-chart samples.") ==
              "it has too few places to compare with",
          "refusal: \"no odd-chart samples\" reads as too few places to compare with");
    check(ui::plain_refusal_reason("mnu_master", "mnu_master: it has no stock lightmap: its lightmap resource names no texture, so the "
                                                 "game lights it with its engine defaults.") ==
              "there is none, so the game lights it with its engine defaults",
          "refusal: a level with no stock lightmap reads without its id or the resource");
    const Result<ui::FitManifest> m = ui::read_fit_manifest("data/derived_lighting/fits.tsv");
    if (!m.ok()) return check(false, "refusal: data/derived_lighting/fits.tsv reads");
    int refused = 0;
    for (const ui::FitManifestRow& row : m.value().rows) {
        if (row.outcome != "refused") continue;
        ++refused;
        const std::string text = ui::plain_refusal_reason(row.level, row.note);
        check(!text.empty() && text.find(row.level) == std::string::npos && text.find("chart") == std::string::npos &&
                  text.find("resource") == std::string::npos && !text.ends_with('.'),
              "refusal: " + row.level + "'s shipped note reads \"" + text + "\"");
        // A word of the game's insides turns the message on opening the level into "Something didn't work. The log says what."
        check(!ui::has_banned_problem_word(ui::lighting_miss_text(ui::LightingMiss::CannotCalibrate, text)),
              "refusal: " + row.level + "'s notice can be shown to a user: \"" + text + "\"");
    }
    check(refused > 0, "refusal: the shipped manifest has no refused level to read");
}

void approvals() {
    ui::FitManifest m = ui::parse_fit_manifest(kManifest).value();
    const auto failures = [&](const std::vector<ui::UnsolvedApproval>& as) { return ui::check_unsolved_approvals(m, as); };
    ui::ApprovalCheck c = failures({});
    check(c.failures.size() == 1 && c.failures[0].starts_with("mpl_combat_dyson is unsolved and not approved"),
          "approvals: an unapproved unsolved level fails");
    c = failures({{"mpl_combat_dyson", m.law_key, "2026-11-16", "dyson times out"}});
    check(c.failures.empty() && c.approved.size() == 1 && c.approved[0] == "mpl_combat_dyson ships unsolved (dyson times out)",
          "approvals: an approval under the manifest's key passes and is printed");
    c = failures({{"mpl_combat_dyson", std::string(64, '9'), "2026-11-16", "old"}});
    check(c.failures.size() == 1 && c.failures[0] == "approval for mpl_combat_dyson was given under another law key",
          "approvals: an approval under another law key fails");
    c = failures({{"mpl_combat_dyson", m.law_key, "d", "r"}, {"mpl_arena_a", m.law_key, "d", "r"}});
    check(c.failures.size() == 1 && c.failures[0] == "approval for mpl_arena_a names a level the manifest calls fitted, not unsolved",
          "approvals: an approval for a fitted level fails");

    const fs::path dir = fs::temp_directory_path() / "lighting_ship_tooling_approvals";
    fs::remove_all(dir);
    check(ui::read_unsolved_approvals(dir / "unsolved_approved.tsv").ok(), "approvals: a missing file is no approvals");
    write_file(dir / "unsolved_approved.tsv", "level\tlaw_key\tapproved_on\treason\nmpl_combat_dyson\tabc\t2026-11-16\twhy\n");
    Result<std::vector<ui::UnsolvedApproval>> read = ui::read_unsolved_approvals(dir / "unsolved_approved.tsv");
    check(read.ok() && read.value().size() == 1 && read.value()[0].law_key == "abc", "approvals: the file reads");
    write_file(dir / "unsolved_approved.tsv", "level\tapproved_on\treason\nmpl_combat_dyson\t2026-11-16\twhy\n");
    check(!ui::read_unsolved_approvals(dir / "unsolved_approved.tsv").ok(), "approvals: a file without the law_key column is refused");
    // The same rules as check_package.ps1's fits section.
    const std::string columns = "level\tlaw_key\tapproved_on\treason\n";
    write_file(dir / "unsolved_approved.tsv", columns + "mpl_combat_dyson\tabc\t16.11.2026\twhy\n");
    check(!ui::read_unsolved_approvals(dir / "unsolved_approved.tsv").ok(), "approvals: a date that is not YYYY-MM-DD is refused");
    write_file(dir / "unsolved_approved.tsv", columns + "mpl_combat_dyson\tabc\t2026-11-16\t \n");
    check(!ui::read_unsolved_approvals(dir / "unsolved_approved.tsv").ok(), "approvals: a blank reason is refused");
    write_file(dir / "unsolved_approved.tsv", columns + "mpl_combat_dyson\tabc\t2026-11-16\twhy\nmpl_combat_dyson\tabc\t2026-11-17\tagain\n");
    check(!ui::read_unsolved_approvals(dir / "unsolved_approved.tsv").ok(), "approvals: a level approved twice is refused");
    Result<std::vector<ui::UnsolvedApproval>> shipped =
        ui::read_unsolved_approvals(fs::path(ECHO_SOURCE_DIR) / "data" / "derived_lighting" / "unsolved_approved.tsv");
    check(shipped.ok() && shipped.value().empty(), "approvals: the tracked unsolved_approved.tsv is a header only");
    fs::remove_all(dir);
}

// Rev 3.4: the gather digest is the gathered data alone. A code-only change (another baker build fingerprint, as any
// edit to a header in the baker's include closure gives, or another kBakerVersion) must leave it alone, and a change
// to the gathered data must move it. The plant is live: the same edits move the bake cache's lighting key.
// --mutant digest-keyed-on-code puts the code identity back (the rev 3.3 form) and must FAIL here.
bool digest_is_data_only(const ui::ExportSnapshot& snapshot, const bakes::LightAssignment& law) {
    Result<bakes::BakeInputs> gathered = ui::gather_fit_inputs(snapshot, bakes::canonical_fit_law(law));
    Result<std::string> product = ui::gather_digest(snapshot, law);
    if (!gathered.ok() || !product.ok()) {
        std::printf("FAIL gather_digest data-only: %s does not gather\n", snapshot.level.c_str());
        return false;
    }
    bakes::BakeInputs& in = gathered.value();
    const auto digest_of = [](const bakes::BakeInputs& x) {
        return persist::sha256_hex(g_mutant == "digest-keyed-on-code" ? bakes::bake_keys(x).lighting : bakes::gather_data_key(x));
    };
    bool ok = true;
    const std::string base = digest_of(in);
    if (product.value() != base) {
        std::printf("FAIL gather_digest data-only: ui::gather_digest is not the digest of the gathered data\n");
        ok = false;
    }
    const model::Sha256 cache_key = bakes::bake_keys(in).lighting;
    in.baker_build ^= 0x5A5A5A5A5A5A5A5Aull;
    in.baker_version += 1;
    if (bakes::bake_keys(in).lighting == cache_key) {
        std::printf("FAIL gather_digest data-only: the planted code change did not reach the bake key (dead plant)\n");
        ok = false;
    }
    if (digest_of(in) != base) {
        std::printf("FAIL gather_digest data-only: a code-only change (baker build fingerprint, baker version) changed the digest\n");
        ok = false;
    }
    if (in.lights.empty() || in.meshes.empty() || in.meshes.front().positions.empty()) {
        std::printf("FAIL gather_digest data-only: %s gathered no light or mesh to plant a data change in\n", snapshot.level.c_str());
        return false;
    }
    in.lights.front().intensity += 1.f;
    const std::string light_moved = digest_of(in);
    in.lights.front().intensity -= 1.f;
    in.meshes.front().positions.front().x += 1.f;
    const std::string mesh_moved = digest_of(in);
    if (light_moved == base || mesh_moved == base) {
        std::printf("FAIL gather_digest data-only: a planted data change (light intensity %s, mesh position %s) left the digest\n",
                    light_moved == base ? "same" : "moved", mesh_moved == base ? "same" : "moved");
        ok = false;
    }
    if (ok) std::printf("PASS gather_digest data-only: %s: code-only plant keeps the digest, light and mesh plants move it\n", snapshot.level.c_str());
    return ok;
}

// --gather-digest: with --shipped, the shipped fits.tsv; else a manifest built from this corpus for --level (a planted
// mismatch with --mutant digest-mismatch).
int gather_digest_mode(const fs::path& corpus, const fs::path& shipped, std::vector<std::string> levels) {
    const fs::path src(ECHO_SOURCE_DIR);
    Result<std::vector<persist::RosterEntry>> roster = persist::read_level_roster(src / "registry" / "level_roster.tsv");
    if (!roster.has_value()) {
        std::printf("FAIL gather_digest: registry/level_roster.tsv does not read\n");
        return 1;
    }
    persist::install_level_roster(roster.value());
    ui::EditorSession session;
    (void)session.load_names(src / "recon/name_recovery/symbol_pool.txt");
    (void)session.add_level_roster(src / "recon/name_recovery/level_names.json");
    const bakes::LightAssignment law = source_law();
    ui::FitManifest manifest;
    if (!shipped.empty()) {
        Result<ui::FitManifest> m = ui::read_fit_manifest(shipped / "fits.tsv");
        if (!m.ok()) {
            std::printf("FAIL gather_digest: no shipped manifest (%s)\n", m.diagnostics().front().message.c_str());
            return 1;
        }
        manifest = std::move(m.value());
    } else {
        if (levels.empty()) levels.push_back("mpl_arena_a");
        for (const std::string& level : levels) {
            if (Status opened = session.open_stock_level(corpus, level); !opened.ok()) {
                std::printf("FAIL gather_digest: %s does not open (%s)\n", level.c_str(), opened.diagnostics().front().message.c_str());
                return 1;
            }
            if (!digest_is_data_only(ui::snapshot_for_export(session), law)) return 1;
            Result<std::string> digest = ui::gather_digest(ui::snapshot_for_export(session), law);
            if (!digest.ok()) {
                std::printf("FAIL gather_digest: %s does not gather (%s)\n", level.c_str(), digest.diagnostics().front().message.c_str());
                return 1;
            }
            std::string recorded = digest.value();
            if (g_mutant == "digest-mismatch") recorded.back() = recorded.back() == '0' ? '1' : '0';
            ui::FitManifestRow row;
            row.level = level;
            row.outcome = "fitted";
            row.gather_digest = recorded;
            manifest.rows.push_back(std::move(row));
        }
    }
    const ui::GatherDigestReport report = ui::check_gather_digests(session, corpus, manifest, law);
    if (!report.evaluable) {
        std::printf("NOT EVALUABLE gather_digest: %s\n", report.not_evaluable.c_str());
        return 1;
    }
    for (const std::string& f : report.failures) std::printf("FAIL gather_digest: %s\n", f.c_str());
    std::printf("%s gather_digest: %u fitted levels checked, %zu changed, %.2f s (%.2f s per level)\n",
                report.failures.empty() ? "PASS" : "FAIL", report.checked, report.failures.size(), report.seconds,
                report.seconds / report.checked);
    return report.failures.empty() ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    fs::path corpus, shipped;
    bool gather = false;
    std::vector<std::string> levels;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--mutant" && i + 1 < argc) g_mutant = argv[++i];
        else if (arg == "--gather-digest" && i + 1 < argc) gather = true, corpus = argv[++i];
        else if (arg == "--shipped" && i + 1 < argc) shipped = argv[++i];
        else if (arg == "--level" && i + 1 < argc) levels.push_back(argv[++i]);
        else {
            std::printf("usage: lighting_ship_tooling_tests [--mutant single-attempt|ignore-key] | --gather-digest <corpus> "
                        "[--shipped <dir> | --level L... [--mutant digest-mismatch|digest-keyed-on-code]]\n");
            return 2;
        }
    }
    if (gather) return gather_digest_mode(corpus, shipped, levels);
    const bakes::LightAssignment law = source_law();
    key_census(law);
    manifest_round_trip();
    classifier();
    writer_and_tiers(law);
    miss_table(law);
    refusal_texts();
    approvals();
    if (g_failures) {
        std::printf("FAIL lighting_ship_tooling: %d checks failed\n", g_failures);
        return 1;
    }
    std::printf("PASS lighting_ship_tooling\n");
    return 0;
}
