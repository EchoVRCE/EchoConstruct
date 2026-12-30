#pragma once
// The export context's seams for its own tests (quest_context_tests): the cache file format, the fingerprint, the
// installed-pack check, and the mutant switches. Nothing else includes this.
#include <array>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::quest::detail {

struct ContextSwitches {
    bool trust_cache_bytes = false;           // cache-trusts-corrupt
    bool fingerprint_without_quest = false;   // fingerprint-ignores-quest-manifest
    bool skip_pack_check = false;             // pack-taken-as-stock
    bool witness_ignores_spills = false;      // port-witness-ignores-spills
    bool ignore_install_record = false;       // install-record-ignored
};
ContextSwitches& context_switches();

// Runs on the worker thread at the start of every QuestContextCache load; a test holds a load open with it.
void set_context_load_hook(std::function<void()>);

std::array<u8, 32> context_fingerprint(std::span<const u8> quest_part, std::span<const u8> pc_part);

// "EQXC", u32 kQuestExportContextVersion, payload, sha256 of all before it. Written to a temp file, then renamed.
Status                         write_cache_file(const std::filesystem::path&, std::span<const u8> payload);
std::optional<std::vector<u8>> read_cache_file(const std::filesystem::path&);   // nothing on any damage

// An android folder (holding manifests/) that holds an EchoConstruct pack: the stock manifest copy to read instead
// (manifests/<id>.stock), or nothing for a stock folder. Refuses QUEST.CORPUS.NOT_STOCK for pack markers without a copy.
Result<std::optional<std::filesystem::path>> installed_stock_copy(const std::filesystem::path& android);

}  // namespace echo::quest::detail
