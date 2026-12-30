#pragma once

// Where a texture's subresources go in an upload buffer that several textures share. D3D12 requires
// every placed footprint to start on a 512-byte boundary and every row on a 256-byte pitch.
// GetCopyableFootprints gives both relative to the texture's own start, so the start itself must be
// 512-aligned; the end of the previous texture usually is not (a BC mip tail ends wherever its last
// block row ends). Every shared-buffer texture upload places through here.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>

namespace echo::render::dx {

constexpr UINT64 align_texture_placement(UINT64 offset) noexcept {
    return (offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64{D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1};
}

struct TexturePlacement {
    UINT64 base = 0;   // placement-aligned; the footprints' offsets already include it
    UINT64 end = 0;    // one past the last byte the copies read: the next texture's cursor
};

// Lays out `subresources` subresources of `desc` at the first placement-aligned offset at or after
// `cursor`. The three arrays receive `subresources` entries each.
inline TexturePlacement place_texture(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, UINT subresources,
                                      UINT64 cursor, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* footprints, UINT* row_counts,
                                      UINT64* row_bytes) {
    TexturePlacement placed;
    placed.base = align_texture_placement(cursor);
    UINT64 total = 0;
    device->GetCopyableFootprints(&desc, 0, subresources, 0, footprints, row_counts, row_bytes, &total);
    for (UINT s = 0; s < subresources; ++s) footprints[s].Offset += placed.base;
    placed.end = placed.base + total;
    return placed;
}

}  // namespace echo::render::dx
