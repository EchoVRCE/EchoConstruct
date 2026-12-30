#pragma once
// The export target and its type identity. A type hash is rad_hash(<name><suffix>), and a GPU sidecar's is
// rad_hash(<name><suffix>gpu), so moving a row between platforms swaps the suffix. The swap table is
// generated from the Quest census (tools/gen_platform_types.py) and holds only types the Quest manifest
// witnesses: an unwitnessed type has no Android hash here, and retype says so with nullopt.
//
// This module sits below codecs, assembler and distribution so all of them can name a Platform.
// codecs::Platform (platform_types.hpp, Win10 only) predates it and is folded into this one when Q9 lands.
#include <optional>
#include <span>
#include <string_view>

#include <echo_contracts.hpp>

namespace echo::platform {

enum class Platform : u8 { Win10, Android };

struct TypeSwap {
    u64 win10;
    u64 android;
    std::string_view name;
};

std::string_view platform_suffix(Platform) noexcept;   // "Win10" | "Android"
std::string_view platform_dir(Platform) noexcept;      // "win10" | "android"

// win10_hash is a Win10 type hash. For Win10 it is returned unchanged.
std::optional<u64> retype(u64 win10_hash, Platform) noexcept;
std::optional<u64> retype_sidecar(u64 win10_gpu_hash, Platform) noexcept;

// The generated rows, sorted by the Win10 hash.
std::span<const TypeSwap> type_swaps() noexcept;
std::span<const TypeSwap> sidecar_swaps() noexcept;

}  // namespace echo::platform
