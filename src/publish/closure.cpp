#include <echo/publish/upload.hpp>

#include <algorithm>
#include <unordered_set>
#include <yyjson.h>

#include "publish_internal.hpp"

// verify_channel's walk (manifest_merge.cpp) as data: the same thumbnails, indexes and members[].pieces[], read from
// the folder instead of re-hashed in the bucket.
namespace echo::publish {
using namespace detail;

namespace {

struct Doc {
    yyjson_doc* doc = nullptr;
    explicit Doc(std::span<const u8> bytes) : doc(yyjson_read(reinterpret_cast<const char*>(bytes.data()), bytes.size(), 0)) {}
    ~Doc() { if (doc) yyjson_doc_free(doc); }
    Doc(const Doc&) = delete;
    Doc& operator=(const Doc&) = delete;
    yyjson_val* root() const { return doc ? yyjson_doc_get_root(doc) : nullptr; }
};

bool is_blob_name(std::string_view s) {
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

Result<std::vector<BlobRef>> local_bad(std::string message, std::string subject = {}) {
    return fail<std::vector<BlobRef>>("PUBLISH.REMOTE_LOCAL_BAD", std::move(message), std::move(subject));
}

}  // namespace

Result<std::vector<BlobRef>> manifest_closure(std::span<const u8> manifest_body, const SmallGet& get) {
    const Doc manifest(manifest_body);
    yyjson_val* maps = yyjson_obj_get(manifest.root(), "maps");
    if (!yyjson_is_obj(maps)) return local_bad("The folder's manifest is not JSON with a maps object; publish again.");

    std::vector<BlobRef> closure;
    std::unordered_set<std::string> seen;
    // Returns false when the pin is not a blob name and size.
    const auto add = [&](yyjson_val* pin, BlobRef::Kind kind) -> std::optional<bool> {
        const char* sha = yyjson_get_str(yyjson_obj_get(pin, "sha256"));
        yyjson_val* size = yyjson_obj_get(pin, "size");
        if (!sha || !is_blob_name(sha) || !yyjson_is_uint(size)) return std::nullopt;
        const bool fresh = seen.insert(sha).second;
        if (fresh) closure.push_back({sha, yyjson_get_uint(size), kind});
        return fresh;
    };

    yyjson_val *map_key, *platform_key;
    yyjson_obj_iter map_iter = yyjson_obj_iter_with(maps);
    while ((map_key = yyjson_obj_iter_next(&map_iter)) != nullptr) {
        yyjson_val* map = yyjson_obj_iter_get_val(map_key);
        const std::string map_id = yyjson_get_str(map_key);
        if (yyjson_val* thumb = yyjson_obj_get(map, "thumbnail")) {
            if (!add(thumb, BlobRef::Kind::Thumbnail)) return local_bad("A thumbnail pin is not a sha256 and a size.", map_id);
        }
        yyjson_obj_iter platform_iter = yyjson_obj_iter_with(yyjson_obj_get(map, "platforms"));
        while ((platform_key = yyjson_obj_iter_next(&platform_iter)) != nullptr) {
            yyjson_val* platform = yyjson_obj_iter_get_val(platform_key);
            const auto fresh = add(yyjson_obj_get(platform, "index"), BlobRef::Kind::Index);
            if (!fresh) return local_bad("A package index pin is not a sha256 and a size.", map_id);
            if (!*fresh) continue;   // the same index was walked already, so its pieces are in
            const BlobRef index = closure.back();
            if (index.size > nevrmap::kMaxIndexBytes) return local_bad("A package index is over 8 MiB.", index.sha256);
            const auto object = get(blob_key(index.sha256));
            if (!object.ok()) return carry<std::vector<BlobRef>>(object.diagnostics());
            if (!object.value() || object.value()->bytes.size() != index.size
                || hex_of(sha256_of(object.value()->bytes)) != index.sha256)
                return local_bad("The folder's copy of a package index is missing or damaged; publish again.", index.sha256);
            const Doc parsed(object.value()->bytes);
            if (!parsed.doc) return local_bad("A package index is not JSON.", index.sha256);
            yyjson_val *member, *piece;
            yyjson_arr_iter members = yyjson_arr_iter_with(yyjson_obj_get(parsed.root(), "members"));
            while ((member = yyjson_arr_iter_next(&members)) != nullptr) {
                yyjson_arr_iter pieces = yyjson_arr_iter_with(yyjson_obj_get(member, "pieces"));
                while ((piece = yyjson_arr_iter_next(&pieces)) != nullptr) {
                    if (!add(piece, BlobRef::Kind::Piece)) return local_bad("A piece pin is not a sha256 and a size.", index.sha256);
                }
            }
        }
    }
    return closure;
}

}  // namespace echo::publish
