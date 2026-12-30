#include "d2c_hooks.hpp"

#include <exception>
#include <string>

#include <intrin.h>

#include <utility>

namespace echo::maploader {

D2cDetourState g_d2c;

D2cHooks::D2cHooks(LevelSession& session, ResidencyProbe& probe, std::uintptr_t image_base, LogSink log)
    : session_(session), probe_(probe), origins_(log), image_base_(image_base), log_(std::move(log)) {}

void D2cHooks::set_submode_gate(submode::Gate* gate, std::span<const InstalledMap> maps) noexcept {
    gate_ = gate;
    maps_ = maps;
}

void D2cHooks::sync_submode() noexcept {
    if (gate_ == nullptr) return;
    try {
        const std::optional<std::size_t> play = session_.play_map();
        gate_->sync(play && *play < maps_.size() ? submode::want_of(maps_[*play]) : std::nullopt);
    } catch (const std::exception& e) {
        log_(std::string("loader.submode.error ") + e.what());
    }
}

void D2cHooks::on_level_request(std::uint64_t level, std::uintptr_t return_address) noexcept {
#ifdef EMK2_MUTANT_ORIGIN_IGNORED
    (void)return_address;
    origins_.record(level, Origin::Api);
#else
    origins_.record(level, origin_of(return_address, image_base_));
#endif
}

Verdict D2cHooks::before_load(const void* gs, std::uint64_t level) {
    Verdict verdict = session_.on_fire(Fire{level, origins_.take(level), gs}, probe_);
    sync_submode();
    return verdict;
}

void D2cHooks::after_load(const void* gs) {
#ifndef EMK2_MUTANT_NO_FIRE_DONE
    session_.on_fire_done(gs, probe_);
#else
    (void)gs;
#endif
}

void D2cHooks::after_unload(const void* gs, std::uint32_t rc) noexcept {
#ifndef EMK2_MUTANT_UNLOAD_IGNORES_RC
    if (rc != 0) return;
#else
    (void)rc;
#endif
#ifndef EMK2_MUTANT_UNLOAD_NO_WITHDRAW
    if (const std::uint64_t level = session_.on_unload(gs)) origins_.drop(level);
    sync_submode();
#else
    (void)gs;
#endif
}

std::optional<BlockInfo> D2cHooks::disabled_fire(std::uint64_t level) noexcept {
    session_.disable();
    sync_submode();
    return session_.disabled_fire_check(level);
}

std::uint32_t __fastcall h_IndexLookup(void* rm, std::uint64_t type, std::uint64_t name, std::uint64_t a4,
                                       std::uint64_t a5, void* a6_res, std::uint64_t a7_index, void* a8_desc) {
#ifdef EMK2_MUTANT_LOOKUP_PASSTHROUGH
    return g_d2c.index_lookup(rm, type, name, a4, a5, a6_res, a7_index, a8_desc);
#else
    return redirected_lookup(*g_d2c.live, g_d2c.index_lookup, rm, type, name, a4, a5, a6_res, a7_index, a8_desc);
#endif
}

std::uint64_t __fastcall h_LevelRequest(void* world, void* req, std::uint64_t nowait) {
    // The detour is entered by a jmp from the patched prologue, so this is the engine caller's return site.
    const auto return_address = reinterpret_cast<std::uintptr_t>(_ReturnAddress());
    if (D2cHooks* hooks = g_d2c.hooks.load(std::memory_order_acquire); hooks != nullptr && req != nullptr) {
        hooks->on_level_request(*static_cast<const std::uint64_t*>(req), return_address);
    }
    return g_d2c.level_request(world, req, nowait);
}

std::uint32_t __fastcall h_GsUnload(void* gs) {
    const std::uint32_t rc = g_d2c.gs_unload(gs);
    if (D2cHooks* hooks = g_d2c.hooks.load(std::memory_order_acquire)) hooks->after_unload(gs, rc);
    return rc;
}

}  // namespace echo::maploader
