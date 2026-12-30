#include <echo/foundation/file_chunks.hpp>

#include <cstdio>
#include <share.h>
#include <string>
#include <vector>

namespace echo::fs_bytes {

Status read_in_chunks(const std::filesystem::path& path, std::size_t chunk_size, const std::function<bool(std::span<const u8>)>& sink) {
    const auto refused = [&](std::string_view code, std::string_view what) {
        return Status(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::string(code), std::string(what) + echo::path_utf8(path), echo::path_utf8(path), {}}});
    };
    if (chunk_size == 0) return refused("FND.READ.IO", "read with a zero chunk size: ");
    std::FILE* handle = ::_wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (handle == nullptr) return refused("FND.READ.OPEN", "Could not open the file; check that it exists and that no other program has it locked: ");
    std::vector<u8> chunk(chunk_size);
    bool            failed = false;
    for (;;) {
        // fread fills the whole chunk unless the file ends or fails, so every chunk but the last is full.
        const std::size_t got = std::fread(chunk.data(), 1, chunk.size(), handle);
        if (got < chunk.size() && std::ferror(handle) != 0) {
            failed = true;
            break;
        }
        if (got != 0 && !sink(std::span<const u8>(chunk.data(), got))) break;
        if (got < chunk.size()) break;
    }
    std::fclose(handle);
    if (failed) return refused("FND.READ.IO", "Could not read the whole file; the drive or a network or cloud folder may have gone away. Try again: ");
    return {};
}

}  // namespace echo::fs_bytes
