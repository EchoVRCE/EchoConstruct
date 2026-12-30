#include "submode_gate.hpp"

#include <windows.h>

#include <cstring>
#include <utility>
#include <vector>

#include "arbitration.hpp"
#include "engine_limits.hpp"
#include "map_manifest.hpp"

namespace echo::maploader::submode {
namespace {

std::string hex(std::uint64_t value) { return "0x" + hash16(value); }

std::string describe(std::string_view map, std::string_view submode, const Slot& slot) {
    return "map=" + std::string(map) + " submode=" + std::string(submode) + " slot=" + slot.name;
}

}  // namespace

const Slot* slot_for(std::string_view submode) noexcept {
    if (submode == kfclvl::kSubmodePayload) return &kPayload;
    if (submode == kfclvl::kSubmodeCapturePoint) return &kCapturePoint;
    return nullptr;
}

std::optional<Want> want_of(const InstalledMap& map) {
    if (map.manifest.submode.empty()) return std::nullopt;
    return Want{map.file_name, map.manifest.submode, map.manifest.level_hash};
}

bool needs_level_hooks(std::span<const InstalledMap> maps, bool any_redirects) {
    if (any_redirects) return true;
    for (const InstalledMap& m : maps) {
        if (want_of(m)) return true;
    }
    return false;
}

bool pinned_write(std::uintptr_t at, std::uint64_t value, std::string& error, std::string& warning) {
    limits::Write write{0, std::vector<std::uint8_t>(8), std::vector<std::uint8_t>(8), false, "submode qword"};
    std::memcpy(write.bytes.data(), &value, 8);
    std::memcpy(write.original.data(), reinterpret_cast<const void*>(at), 8);
    limits::Plan plan;
    plan.outcome = limits::Outcome::Apply;
    plan.writes.push_back(std::move(write));
    std::vector<std::string> warnings;
    if (!limits::apply(plan, at, error, warnings)) return false;
    for (const std::string& w : warnings) warning += (warning.empty() ? "" : "; ") + w;
    return true;
}

Gate::Gate(std::uintptr_t image_base, LogSink log, WriteQword write)
    : base_(image_base), log_(std::move(log)), write_(write) {}

std::uint64_t Gate::read(const Slot& slot) const noexcept {
    std::uint64_t value = 0;
    std::memcpy(&value, reinterpret_cast<const void*>(base_ + slot.rva), sizeof value);
    return value;
}

void Gate::sync(const std::optional<Want>& want) {
    const Slot* slot = want ? slot_for(want->submode) : nullptr;
    if (armed_ && slot == armed_->slot && want->level_hash == armed_->value && want->map == armed_->map) return;
    if (armed_ && !restore()) return;
    if (slot) arm(*want, *slot);
}

void Gate::arm(const Want& want, const Slot& slot) {
    const std::string what = describe(want.map, want.submode, slot);
    if (want.level_hash == slot.stock) {
        log_("loader.submode.native " + what + ": the map's own level name already selects it");
        return;
    }
    const std::uint64_t held = read(slot);
    if (held != slot.stock) {
        log_("loader.submode.refused " + what + ": the slot holds " + hex(held) + ", not the stock " + hex(slot.stock) +
             "; this echovr.exe is not the build the loader knows, so the map plays without its sub-mode");
        return;
    }
    std::string error;
    std::string warning;
    if (!write_(base_ + slot.rva, want.level_hash, error, warning)) {
        log_("loader.submode.failed " + what + ": " + error);
        return;
    }
    if (!warning.empty()) log_("loader.submode.protection " + warning);
    armed_ = Armed{&slot, want.level_hash, want.map, want.submode};
    log_("loader.submode.armed " + what + " " + hex(slot.stock) + " -> " + hex(want.level_hash));
}

bool Gate::restore() {
    const std::string   what = describe(armed_->map, armed_->submode, *armed_->slot);
    const std::uint64_t held = read(*armed_->slot);
    if (held != armed_->value) {
        log_("loader.submode.restore_skipped " + what + ": the slot holds " + hex(held) + ", not the " + hex(armed_->value) +
             " the loader wrote; left as is");
        armed_.reset();
        return true;
    }
    std::string error;
    std::string warning;
    if (!write_(base_ + armed_->slot->rva, armed_->slot->stock, error, warning)) {
        // Still armed: the next fire retries, and nothing else is armed over a slot not yet restored.
        log_("loader.submode.restore_failed " + what + ": " + error);
        return false;
    }
    if (!warning.empty()) log_("loader.submode.protection " + warning);
    log_("loader.submode.restored " + what + " " + hex(armed_->value) + " -> " + hex(armed_->slot->stock));
    armed_.reset();
    return true;
}

}  // namespace echo::maploader::submode
