// CDN E6: Test as CDN map (local). The dev key, its minisign signature (checked with the verifier that reads PC4's
// format), staging into a scratch nevr root's maps\local, ownership-checked cleanup and the journal sweep; the
// editor's StockFacts and its Publish refusal; clearing maps\.testmap. Scratch folders only: no game, no real nevr root.
//   local_maps_tests --scratch <dir> [--mutant ignore-ownership|legacy-signature|whole-file-block-check|publish-unready]
#include <echo/distribution/kfclvl_format.hpp>
#include <echo/distribution/play.hpp>
#include <echo/distribution/stock_index.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/nevr/local_maps.hpp>
#include <echo/nevr/nevr_trust.hpp>
#include <echo/platform/platform.hpp>
#include <echo/foundation/work_counters.hpp>
#include <ui/editor_stock_facts.hpp>

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "../scratch_guard.hpp"

using namespace echo;
namespace fs = std::filesystem;

namespace {

int g_failures = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "PASS " : "FAIL ") << what << "\n";
    if (!ok) ++g_failures;
}

void write_file(const fs::path& file, std::string_view text) {
    fs::create_directories(file.parent_path());
    const std::vector<u8> bytes(text.begin(), text.end());
    if (!fs_bytes::write_all_bytes(file, bytes).ok()) std::abort();
}

std::string read_text(const fs::path& file) {
    Result<std::vector<u8>> bytes = fs_bytes::read_all_bytes(file);
    return bytes.has_value() ? std::string(bytes.value().begin(), bytes.value().end()) : std::string();
}

bool has_code(std::span<const Diagnostic> diags, std::string_view code) {
    for (const Diagnostic& d : diags) if (d.code == code) return true;
    return false;
}

// A game extract names its manifest folders by 16 lowercase hex digits, no prefix (StockIndex::load).
std::string manifest_folder(u64 v) {
    char text[32];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(v));
    return text;
}

void key_and_signature(const fs::path& scratch) {
    const fs::path key_file = scratch / "settings" / "local_test_key.txt";
    Result<nevr::DevKey> made = nevr::DevKey::load_or_create(key_file);
    check(made.has_value() && fs::exists(key_file), "a dev key is made on first use, in the settings folder");
    if (!made.has_value()) return;
    Result<nevr::DevKey> again = nevr::DevKey::load_or_create(key_file);
    check(again.has_value() && again.value().public_key() == made.value().public_key() && again.value().key_id() == made.value().key_id(),
          "the second use reads the same key");

    const std::string secret_line = read_text(key_file).substr(read_text(key_file).find('\n') + 1, 56);
    const std::string pub = made.value().public_key_file();
    const std::vector<u8> file{'n', 'e', 'v', 'r', 'm', 'a', 'p'};
    std::string comment;
    const std::string sig = made.value().sign(file, "nevr-local demo");
    check(pub.find(secret_line) == std::string::npos && sig.find(secret_line) == std::string::npos, "neither the .pub nor the signature carries the secret");

    const std::size_t newline = pub.find('\n');
    Result<nevr::PinnedKey> pin = nevr::parse_minisign_public_key("dev", std::string_view(pub).substr(newline + 1, pub.size() - newline - 2));
    check(pin.has_value(), "dev_key.pub is a minisign public key");
    if (!pin.has_value()) return;
    const nevr::PinnedKey pins[] = {pin.value()};
    check(nevr::verify_minisign(file, sig, pins, {}, &comment) == nevr::SigCheck::Ok && comment == "nevr-local demo",
          "the signature verifies as minisign ED with its trusted comment");
    std::vector<u8> tampered = file;
    tampered[0] ^= 1;
    check(nevr::verify_minisign(tampered, sig, pins, {}, nullptr) == nevr::SigCheck::BadSignature, "a changed package fails the signature");

    const fs::path broken = scratch / "settings_broken" / "local_test_key.txt";
    write_file(broken, "not a key\n");
    Result<nevr::DevKey> refused = nevr::DevKey::load_or_create(broken);
    check(!refused.has_value() && has_code(refused.diagnostics(), "LOCALMAP.KEY") && read_text(broken) == "not a key\n",
          "a damaged key is refused and never replaced");
    check(!refused.has_value() && refused.diagnostics().front().message.find("not a key") == std::string::npos, "the refusal does not quote the key file");
}

void staging_and_cleanup(const fs::path& scratch) {
    Result<nevr::DevKey> key = nevr::DevKey::load_or_create(scratch / "settings" / "local_test_key.txt");
    if (!key.has_value()) return check(false, "key for staging");
    const fs::path nevr_root = scratch / "nevr";
    const fs::path journal = scratch / "settings" / "local_test_files.tsv";
    const fs::path package = scratch / "export" / "cdn_local" / "demo.windows-x86_64.nevrmap";
    write_file(package, "package bytes v1");

    Result<std::vector<nevr::WrittenFile>> missing = nevr::stage_local_map(package, scratch / "no_nevr", key.value(), "demo", journal);
    check(!missing.has_value() && has_code(missing.diagnostics(), "LOCALMAP.NO_NEVR") && !fs::exists(scratch / "no_nevr"),
          "a missing nevr root is refused with its fix, and nothing is created");

    fs::create_directories(nevr_root);
    const fs::path local = nevr::local_maps_folder(nevr_root);
    Result<std::vector<nevr::WrittenFile>> staged = nevr::stage_local_map(package, nevr_root, key.value(), "demo", journal);
    check(staged.has_value() && staged.value().size() == 2, "the package and its signature are staged");
    if (!staged.has_value()) return;
    const fs::path placed = local / "demo.windows-x86_64.nevrmap";
    check(read_text(placed) == "package bytes v1" && fs::exists(fs::path(placed) += L".minisig"), "both files are in maps\\local");
    check(read_text(local / "dev_key.pub") == key.value().public_key_file(), "dev_key.pub names the dev key");
    check(nevr::read_local_journal(journal).size() == 2, "the journal lists what was written");

    Result<std::vector<nevr::WrittenFile>> restaged = nevr::stage_local_map(package, nevr_root, key.value(), "demo", journal);
    check(restaged.has_value(), "a second test over the editor's own files is allowed");

    const nevr::LocalCleanup done = nevr::remove_local_files(staged.value(), journal);
    check(done.removed.size() == 2 && !fs::exists(placed) && fs::exists(local / "dev_key.pub"), "stopping removes the two files, the key stays");
    check(nevr::read_local_journal(journal).empty() && !fs::exists(journal), "the journal empties");

    write_file(placed, "somebody else's map");
    Result<std::vector<nevr::WrittenFile>> foreign = nevr::stage_local_map(package, nevr_root, key.value(), "demo", journal);
    check(!foreign.has_value() && has_code(foreign.diagnostics(), "LOCALMAP.NOT_OURS") && read_text(placed) == "somebody else's map",
          "a file the editor did not write is never overwritten");
    fs::remove(placed);

    Result<std::vector<nevr::WrittenFile>> second = nevr::stage_local_map(package, nevr_root, key.value(), "demo", journal);
    if (!second.has_value()) return check(false, "staged again");
    write_file(placed, "edited after the test started");
    const nevr::LocalCleanup changed = nevr::remove_local_files(second.value(), journal);
    check(changed.changed.size() == 1 && read_text(placed) == "edited after the test started", "a file changed after writing is left alone");
    check(changed.removed.size() == 1 && !fs::exists(fs::path(placed) += L".minisig"), "its unchanged signature is removed");
    fs::remove(placed);

    Result<std::vector<nevr::WrittenFile>> left = nevr::stage_local_map(package, nevr_root, key.value(), "demo", journal);
    check(left.has_value(), "staged for the sweep");
    const nevr::LocalCleanup swept = nevr::sweep_local_journal(journal);
    check(swept.removed.size() == 2 && !fs::exists(placed) && !fs::exists(journal), "a test that never cleaned up is swept next time");
}

bool g_whole_file_block_check = false;   // --mutant whole-file-block-check: E6's old local-only fallback

std::string noise(std::size_t size, u32 seed) {
    std::string out(size, '\0');
    for (char& c : out) {
        seed = seed * 1664525u + 1013904223u;
        c = static_cast<char>(seed >> 24);
    }
    return out;
}

// The fallback the block index replaced: a whole-file sha256 match stood in for find_stock_block.
class WholeFileBlockCheck final : public nevrmap::StockFacts {
public:
    explicit WholeFileBlockCheck(const nevrmap::StockFacts& real) : real_(real) {}
    bool contains(u64 type, u64 name) const override { return real_.contains(type, name); }
    Result<bool> same_bytes(u64 type, u64 name, std::span<const u8> bytes) const override { return real_.same_bytes(type, name, bytes); }
    bool contains_bytes_sha256(const nevrmap::Sha256& sha) const override { return real_.contains_bytes_sha256(sha); }
    std::span<const u64> stock_scripts() const override { return real_.stock_scripts(); }
    std::optional<nevrmap::Sha256> stock_script_sha256(u64 asset) const override { return real_.stock_script_sha256(asset); }
    std::optional<u64> stock_parent(u64 level) const override { return real_.stock_parent(level); }
    Result<std::vector<u8>> stock_bytes(u64 type, u64 name) const override { return real_.stock_bytes(type, name); }
    Result<std::vector<u8>> stock_script_bytes(u64 asset) const override { return real_.stock_script_bytes(asset); }
    std::optional<u64> find_stock_block(std::span<const u8> bytes) const override {
        const std::string hex = dist::digest_hex(dist::Digest::Sha256, bytes);
        nevrmap::Sha256   sha{};
        for (std::size_t i = 0; i < sha.size() && 2 * i + 1 < hex.size(); ++i) sha[i] = static_cast<u8>(std::stoul(hex.substr(2 * i, 2), nullptr, 16));
        if (!real_.contains_bytes_sha256(sha)) return std::nullopt;
        return u64{0};
    }

private:
    const nevrmap::StockFacts& real_;
};

void stock_facts(const fs::path& scratch) {
    const fs::path extract = scratch / "extract";
    const fs::path main = extract / manifest_folder(kfclvl::kStockManifestMain);
    const std::string stock_text(200, 's');
    const std::string stock_art = noise(9000, 7);
    write_file(main / "0x00000000000000AA" / "0x0000000000000001.bin", stock_text);
    write_file(main / "0x00000000000000AA" / "0x0000000000000003.bin", stock_art);
    Result<dist::StockIndex> index = dist::StockIndex::load(extract, platform::Platform::Android);
    if (!index.has_value()) return check(false, "stock fixture loads");
    index.value().use_stock_scripts(scratch / "install");

    // An authored asset that embeds one 4 KiB block of stock art at an unaligned offset.
    std::string embedding = noise(12000, 8);
    embedding.replace(1001, 4096, stock_art, 4096, 4096);
    const std::vector<u8> embedded(embedding.begin(), embedding.end());
    const std::string     clean_text = noise(12000, 8);
    const std::vector<u8> clean(clean_text.begin(), clean_text.end());

    Result<std::unique_ptr<nevrmap::StockFacts>> publish = ui::make_editor_stock_facts(index.value(), ui::StockFactsUse::Publish);
    check(publish.has_value(), "a publishable export gets the editor's stock facts");
    if (!publish.has_value()) return;
    const WholeFileBlockCheck   fallback(*publish.value());
    const nevrmap::StockFacts&  published = g_whole_file_block_check ? static_cast<const nevrmap::StockFacts&>(fallback) : *publish.value();
    check(published.find_stock_block(embedded) == std::optional<u64>{3} && !published.find_stock_block(clean).has_value(),
          "a publishable export's block check catches a stock block embedded in an authored asset");

    Result<std::unique_ptr<nevrmap::StockFacts>> local = ui::make_editor_stock_facts(index.value(), ui::StockFactsUse::LocalTest);
    check(local.has_value(), "a local test gets the editor's stock facts");
    if (!local.has_value()) return;
    const nevrmap::StockFacts& facts = *local.value();
    const std::vector<u8> copy(stock_text.begin(), stock_text.end());
    check(facts.find_stock_block(embedded) == std::optional<u64>{3}, "a local test's block check is the same index");
    const std::string sha_hex = dist::digest_hex(dist::Digest::Sha256, copy);
    nevrmap::Sha256   copy_sha{};
    for (std::size_t i = 0; i < copy_sha.size() && 2 * i + 1 < sha_hex.size(); ++i) copy_sha[i] = static_cast<u8>(std::stoul(sha_hex.substr(2 * i, 2), nullptr, 16));
    check(facts.contains_bytes_sha256(copy_sha), "a whole copy of a stock file too small for a block is still stock by its sha256");
    Result<std::vector<u8>> bytes = facts.stock_bytes(0xAA, 1);
    check(bytes.has_value() && bytes.value() == copy, "stock_bytes reads the corpus file");
    check(facts.contains(0xAA, 1) && !facts.contains(0xAA, 2), "contains answers from the index");

    // A stock check that cannot run refuses Publish: here a corpus file nothing can read.
    const fs::path           art = main / "0x00000000000000AA" / "0x0000000000000003.bin";
    const HANDLE             held = CreateFileW(art.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Result<dist::StockIndex> locked = dist::StockIndex::load(extract, platform::Platform::Android);
    const bool refused = locked.has_value() && !ui::make_editor_stock_facts(locked.value(), ui::StockFactsUse::Publish).has_value();
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    check(held != INVALID_HANDLE_VALUE && refused, "Publish is refused while the stock hashes cannot be built");
}

void testmap_clear(const fs::path& scratch) {
    const fs::path maps = scratch / "loader" / "maps";
    write_file(maps / ".testmap" / "demo.kfclvl", "old test map");
    write_file(maps / ".testmap" / "notes.txt", "kept");
    write_file(maps / "demo.kfclvl", "installed map");
    check(dist::clear_test_maps(maps).ok() && !fs::exists(maps / ".testmap" / "demo.kfclvl"), "the staged test map is cleared");
    check(fs::exists(maps / ".testmap" / "notes.txt") && fs::exists(maps / "demo.kfclvl"), "nothing else is touched");
    check(dist::clear_test_maps(scratch / "loader" / "absent").ok(), "a missing test folder is already clear");
}

}  // namespace

int main(int argc, char** argv) {
    fs::path scratch;
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view arg(argv[i]), value(argv[i + 1]);
        if (arg == "--scratch") scratch = value;
        if (arg == "--mutant" && value == "ignore-ownership") nevr::detail::set_local_maps_mutant(nevr::detail::LocalMapsMutant::IgnoreOwnership);
        if (arg == "--mutant" && value == "legacy-signature") nevr::detail::set_local_maps_mutant(nevr::detail::LocalMapsMutant::LegacySignature);
        if (arg == "--mutant" && value == "whole-file-block-check") g_whole_file_block_check = true;
        if (arg == "--mutant" && value == "publish-unready") perf::set_mutants("publish-unready");
    }
    if (scratch.empty()) {
        std::cout << "FAIL --scratch <dir> is required\n";
        return 1;
    }
    std::error_code ec;
    if (!echo::test::claim_scratch(scratch)) return 2;
    key_and_signature(scratch);
    staging_and_cleanup(scratch);
    stock_facts(scratch);
    testmap_clear(scratch);
    std::cout << (g_failures == 0 ? "ALL PASS\n" : "FAILURES: " + std::to_string(g_failures) + "\n");
    return g_failures == 0 ? 0 : 1;
}
