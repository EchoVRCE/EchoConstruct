#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>

#include <echo/foundation/primitives.hpp>

namespace echo::fs_bytes {

// Reads a file front to back in pieces of exactly `chunk_size` bytes (only the last may be shorter, and an empty
// file gives none), handing each to `sink` until it returns false. Holds one chunk at a time, so a file of any
// size is read in bounded memory. Opened as read_all_bytes opens it; refused FND.READ.OPEN or FND.READ.IO.
Status read_in_chunks(const std::filesystem::path&, std::size_t chunk_size, const std::function<bool(std::span<const u8>)>& sink);

}  // namespace echo::fs_bytes
