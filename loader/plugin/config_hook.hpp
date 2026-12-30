#pragma once

// The JsonConfig key swap (P5L, D2c section 11): while a map with config_redirects is live, a query for
// `key` (e.g. mp_arena_rules) is answered with the map's own registered `alias`; if the alias is not
// registered, the original key is used. Nothing is swapped while no such map is live, so a stock level
// loaded later in the same process reads the stock entry.

#include <atomic>
#include <cstdint>

#include "echo_hook.hpp"
#include "map_loader_pins.hpp"
#include "redirect_index.hpp"

namespace echo::maploader {

// The hook request P2a appends to its one HookSet::install (the set is all-or-nothing and refuses a
// second install, so P5L contributes a request instead of installing). Only when some installed map
// has config_redirects. `original` receives the callable original (the trampoline, with the prologue's
// RIP-relative registry load relocated) that the detour and EngineProbe::json_entry use. `live` and
// `original` must outlive the hook.
loader::HookRequest config_hook_request(const std::atomic<const LiveTable*>& live, FnJsonConfigFind* original);

// The detour on the JsonConfig lookup. HOT: one acquire load and, while a table is live, at most
// kMaxLiveSwaps compares; no lock, no allocation, no logging.
void* __fastcall h_JsonConfigFind(std::uint64_t key);

}  // namespace echo::maploader
