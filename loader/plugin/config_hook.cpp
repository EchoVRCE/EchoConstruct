#include "config_hook.hpp"

namespace echo::maploader {
namespace {

const std::atomic<const LiveTable*>* g_live = nullptr;
const FnJsonConfigFind*              g_original = nullptr;

}  // namespace

loader::HookRequest config_hook_request(const std::atomic<const LiveTable*>& live, FnJsonConfigFind* original) {
    g_live = &live;
    g_original = original;
    return {kJsonConfigFindPatch, reinterpret_cast<void*>(&h_JsonConfigFind), reinterpret_cast<void**>(original)};
}

void* __fastcall h_JsonConfigFind(std::uint64_t key) {
    const FnJsonConfigFind find = *g_original;
#ifndef EMK2_MUTANT_CONFIG_NO_SWAP
    if (const LiveTable* table = g_live->load(std::memory_order_acquire)) {
        if (const std::uint64_t alias = table->config_alias(key)) {
#ifndef EMK2_MUTANT_CONFIG_NO_FALLBACK
            if (void* entry = find(alias)) return entry;
#else
            return find(alias);
#endif
        }
    }
#endif
    return find(key);
}

}  // namespace echo::maploader
