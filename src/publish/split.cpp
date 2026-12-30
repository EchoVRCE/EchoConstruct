#include <echo/foundation/primitives.hpp>
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <miniz.h>
#include <yyjson.h>
#include <zstd.h>
#include <echo/distribution/nevrmap_format.hpp>
#include <echo/distribution/nevrmap_rules.hpp>
#include "publish_internal.hpp"

namespace echo::publish {
using namespace detail;

void SortedStockList::sort() {
    std::sort(keys.begin(), keys.end());
    std::sort(bytes.begin(), bytes.end());
    std::sort(script_hashes.begin(), script_hashes.end());
    std::sort(script_files.begin(), script_files.end());
}
bool SortedStockList::has_key(u64 type, u64 name) const { return std::binary_search(keys.begin(), keys.end(), std::pair{type, name}); }
bool SortedStockList::has_bytes(const Sha256& s) const { return std::binary_search(bytes.begin(), bytes.end(), s); }
bool SortedStockList::has_script_hash(u64 h) const { return std::binary_search(script_hashes.begin(), script_hashes.end(), h); }
bool SortedStockList::has_script_file(const Sha256& s) const { return std::binary_search(script_files.begin(), script_files.end(), s); }
std::optional<u64> SortedStockList::find_stock_block(std::span<const u8> piece) const {
    const std::optional<dist::BlockHit> hit = block_index.find_stock_block(piece);
    if (!hit) return std::nullopt;
    return block_index.resource_name(hit->resource);
}

namespace {

constexpr u64 kPackageJsonCap = nevrmap::kMaxIndexBytes;
constexpr u64 kScriptCap = nevrmap::kMaxScriptBytes;
constexpr u64 kPieceCap = nevrmap::kMaxPieceBytes;
using nevrmap::kPlatformPc;
using nevrmap::kPlatformQuest;

// NEVRRES1 (nevr sdk/include/nevr/resource_set.h): a 48-byte header, then record, chunk and override tables, then frames.
constexpr char kSetMagic[8] = {'N', 'E', 'V', 'R', 'R', 'E', 'S', '1'};
constexpr u32 kSetHeaderBytes = 48;
constexpr u32 kRecordBytes = 0x20;
constexpr u32 kChunkBytes = 0x10;

template <class T>
T load_le(const u8* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

struct Zip {
    mz_zip_archive archive{};
    std::FILE* file = nullptr;
    bool open = false;
    ~Zip() {
        if (open) mz_zip_reader_end(&archive);
        if (file) std::fclose(file);
    }
};

// miniz is built without stdio (MINIZ_NO_STDIO), so the zip is read through this callback, by offset.
size_t read_at(void* opaque, mz_uint64 offset, void* buf, size_t n) {
    auto* file = static_cast<std::FILE*>(opaque);
    if (_fseeki64(file, static_cast<long long>(offset), SEEK_SET) != 0) return 0;
    return std::fread(buf, 1, n, file);
}

struct ExtractSink { std::FILE* out; Sha256Hasher* hasher; bool failed; };
size_t write_and_hash(void* opaque, mz_uint64, const void* buf, size_t n) {
    auto* sink = static_cast<ExtractSink*>(opaque);
    sink->hasher->update(std::span(static_cast<const u8*>(buf), n));
    if (std::fwrite(buf, 1, n, sink->out) != n) sink->failed = true;
    return n;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}

std::optional<u64> parse_hex_hash(std::string_view s) {
    if (s.size() < 3 || s.size() > 18 || s[0] != '0' || s[1] != 'x') return std::nullopt;
    s.remove_prefix(2);
    if (s.find_first_not_of("0123456789abcdef") != std::string_view::npos) return std::nullopt;
    return std::strtoull(std::string(s).c_str(), nullptr, 16);
}

// The keys nevr's ReadPackage reads, per object (arrays are transparent), plus the title and author E2's fixtures
// carry. The signed index is a copy of package.json, so it may hold nothing E2 has not checked (CODE_AUDIT_EC2 N3):
// no other key, no key twice (yyjson reads the first, nevr refuses the index), no long string, no deep nesting.
constexpr std::size_t kIndexStringCap = 256;
constexpr int         kIndexDepthMax = 8;   // root, derived[], an entry, edits, ops[], an op, its [off,size]

std::span<const std::string_view> index_keys(std::string_view path) {
    static constexpr std::string_view kRoot[] = {"schema", "schema_version", "id", "version", "platform", "level", "level_name",
                                                 "parent", "game_build", "requires_stock_manifest_sha256", "stock_data_version",
                                                 "source_sha256", "title", "author", "members", "rekeyed", "derived", "config_aliases",
                                                 "standins"};
    static constexpr std::string_view kMember[] = {"path", "role", "hash", "size", "sha256", "pieces"};
    static constexpr std::string_view kPin[] = {"sha256", "size"};
    static constexpr std::string_view kRekeyed[] = {"hash", "stock_source", "stock_sha256", "edits", "result_sha256", "result_size"};
    static constexpr std::string_view kFieldOp[] = {"at", "width", "to"};
    static constexpr std::string_view kDerived[] = {"type", "name", "stock", "result", "edits"};
    static constexpr std::string_view kStock[] = {"type", "name", "sha256", "size"};
    static constexpr std::string_view kEdits[] = {"kind", "ops"};
    static constexpr std::string_view kOp[] = {"at", "width", "to", "copy", "insert"};
    static constexpr std::string_view kAlias[] = {"key", "key_name", "alias", "alias_name"};
    if (path.empty()) return kRoot;
    if (path == "members") return kMember;
    if (path == "members.pieces" || path == "derived.result") return kPin;
    if (path == "rekeyed") return kRekeyed;
    if (path == "rekeyed.edits") return kFieldOp;
    if (path == "derived") return kDerived;
    if (path == "derived.stock") return kStock;
    if (path == "derived.edits") return kEdits;
    if (path == "derived.edits.ops") return kOp;
    if (path == "config_aliases") return kAlias;
    return {};
}

std::optional<std::string> index_shape_fault(yyjson_val* v, const std::string& path, int depth) {
    const std::string where = path.empty() ? "the root" : path;
    if (depth > kIndexDepthMax) return "nesting deeper than nevr's index under " + where;
    if (yyjson_is_str(v)) {
        if (yyjson_get_len(v) > kIndexStringCap) return "a string over " + std::to_string(kIndexStringCap) + " bytes at " + where;
        return std::nullopt;
    }
    if (yyjson_is_arr(v)) {
        yyjson_val*     item;
        yyjson_arr_iter it = yyjson_arr_iter_with(v);
        while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
            if (auto fault = index_shape_fault(item, path, depth + 1)) return fault;
        }
        return std::nullopt;
    }
    if (!yyjson_is_obj(v)) return std::nullopt;
    const std::span<const std::string_view> allowed = index_keys(path);
    std::vector<std::string_view>           seen;
    yyjson_val*                             key;
    yyjson_obj_iter                         it = yyjson_obj_iter_with(v);
    while ((key = yyjson_obj_iter_next(&it)) != nullptr) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (std::find(allowed.begin(), allowed.end(), name) == allowed.end()) return "a key nevr does not read under " + where;
        const std::string at = path.empty() ? std::string(name) : path + "." + std::string(name);
        if (auto fault = index_shape_fault(yyjson_obj_iter_get_val(key), at, depth + 1)) return fault;
        seen.push_back(name);
    }
    std::sort(seen.begin(), seen.end());
    if (const auto twice = std::adjacent_find(seen.begin(), seen.end()); twice != seen.end()) {
        return "the key " + std::string(*twice) + " twice under " + where;
    }
    return std::nullopt;
}

// standins[]: each a hash in the form nevr's ParseHex64 reads, none twice (CODE_AUDIT_EC2 N1).
std::optional<std::string> standins_fault(yyjson_val* root) {
    yyjson_val* standins = yyjson_obj_get(root, "standins");
    if (standins == nullptr) return std::nullopt;
    if (!yyjson_is_arr(standins)) return "standins is not an array";
    std::vector<u64> names;
    yyjson_val*      item;
    yyjson_arr_iter  it = yyjson_arr_iter_with(standins);
    while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
        const std::optional<u64> name =
            yyjson_is_str(item) ? parse_hex_hash(std::string_view(yyjson_get_str(item), yyjson_get_len(item))) : std::nullopt;
        if (!name) return "a stand-in is not a 0x hash";
        names.push_back(*name);
    }
    std::sort(names.begin(), names.end());
    if (std::adjacent_find(names.begin(), names.end()) != names.end()) return "a stand-in is listed twice";
    return std::nullopt;
}

std::string str_field(yyjson_val* obj, const char* key) {
    const char* s = yyjson_get_str(yyjson_obj_get(obj, key));
    return s ? s : "";
}

struct Frame { u32 offset = 0, compressed = 0, decompressed = 0; u32 chunk = 0; };

// The cut rule (§4.4): tables first, then frames grouped; a cut after a frame once the piece is at least min_piece and
// the frame's sha256 starts below anchor_below, and before a frame that would take the piece past max_piece.
std::vector<std::pair<u64, u64>> cut(u64 table_end, const std::vector<u64>& span_starts, u64 file_size,
                                     const std::vector<u8>& frame_first_byte, const PieceRule& rule) {
    std::vector<std::pair<u64, u64>> pieces;
    if (span_starts.empty()) {
        pieces.emplace_back(0, file_size);
        return pieces;
    }
    pieces.emplace_back(0, table_end);
    u64 start = table_end, length = 0;
    for (std::size_t f = 0; f < span_starts.size(); ++f) {
        const u64 span = (f + 1 < span_starts.size() ? span_starts[f + 1] : file_size) - span_starts[f];
        if (length > 0 && length + span > rule.max_piece) {
            pieces.emplace_back(start, length);
            start += length;
            length = 0;
        }
        length += span;
        if (length > rule.max_piece || (length >= rule.min_piece && frame_first_byte[f] < rule.anchor_below)) {
            pieces.emplace_back(start, length);
            start += length;
            length = 0;
        }
    }
    if (length > 0) pieces.emplace_back(start, length);
    return pieces;
}

struct SetScan { std::vector<std::pair<u64, u64>> ranges; };

// Re-checks the set against the stock list (R2 and F1) and returns its piece ranges.
Result<SetScan> scan_set(const std::filesystem::path& path, u64 size, const StockList& stock, const PieceRule& rule) {
    const auto bad = [&](std::string why) { return fail<SetScan>("PUBLISH.SET_MALFORMED", "The set is not a valid NEVRRES1: " + why, echo::path_utf8(path.filename())); };
    std::vector<u8> header;
    if (size < kSetHeaderBytes || !read_range(path, 0, kSetHeaderBytes, &header) || std::memcmp(header.data(), kSetMagic, 8) != 0
        || load_le<u32>(&header[8]) != kSetHeaderBytes) {
        return bad("the header");
    }
    const u32 record_count = load_le<u32>(&header[0x0c]), chunk_count = load_le<u32>(&header[0x10]),
              override_count = load_le<u32>(&header[0x14]);
    const u64 record_at = load_le<u64>(&header[0x18]), chunk_at = load_le<u64>(&header[0x20]);
    if (override_count != 0) {
        return fail<SetScan>("PUBLISH.OVERRIDE", "The set has an override table; a map only adds resources (R2).", echo::path_utf8(path.filename()));
    }
    if (record_count == 0 || record_at > size || u64(record_count) * kRecordBytes > size - record_at || chunk_at > size
        || u64(chunk_count) * kChunkBytes > size - chunk_at) {
        return bad("a table lies outside the file");
    }
    std::vector<u8> records, chunks;
    if (!read_range(path, record_at, u64(record_count) * kRecordBytes, &records) || !read_range(path, chunk_at, u64(chunk_count) * kChunkBytes, &chunks)) {
        return bad("the tables could not be read");
    }
    std::vector<std::vector<u32>> by_chunk(chunk_count);
    for (u32 r = 0; r < record_count; ++r) {
        const u8* rec = &records[std::size_t(r) * kRecordBytes];
        const u64 type = load_le<u64>(rec), name = load_le<u64>(rec + 8);
        if (stock.has_key(type, name)) {
            return fail<SetScan>("PUBLISH.STOCK_KEY", "The set holds a stock key; a map may not replace a stock resource (R2).",
                                 nevrmap::hash_hex(type) + "/" + nevrmap::hash_hex(name));
        }
        const u32 chunk = load_le<u32>(rec + 16);
        if (chunk >= chunk_count) return bad("a record names a missing chunk");
        by_chunk[chunk].push_back(r);
    }
    std::vector<Frame> frames(chunk_count);
    for (u32 c = 0; c < chunk_count; ++c) {
        const u8* ch = &chunks[std::size_t(c) * kChunkBytes];
        frames[c] = {load_le<u32>(ch + 4), load_le<u32>(ch + 8), load_le<u32>(ch + 12), c};
        if (load_le<u32>(ch) != 0 || frames[c].compressed == 0 || u64(frames[c].offset) + frames[c].compressed > size) {
            return bad("a frame lies outside the file");
        }
    }
    std::sort(frames.begin(), frames.end(), [](const Frame& a, const Frame& b) { return a.offset < b.offset; });
    const auto block_in = [&](std::span<const u8> bytes, const std::string& where) -> std::optional<Result<SetScan>> {
        if (const std::optional<u64> source = stock.find_stock_block(bytes)) {
            return fail<SetScan>("PUBLISH.STOCK_BLOCKS", "The set's " + where + " holds a whole 4 KiB block of the game file " + nevrmap::hash_hex(*source)
                                 + "; game files never travel, even in part (5.4).", echo::path_utf8(path.filename()));
        }
        return std::nullopt;
    };
    // Every uploaded byte is checked: the header and tables before the first frame, then frames that tile to the end.
    std::vector<u8> head;
    if (frames.empty() || !read_range(path, 0, frames.front().offset, &head)) return bad("the tables could not be read");
    if (auto hit = block_in(head, "header and tables")) return std::move(*hit);
    std::vector<u64> span_starts;
    std::vector<u8> first_bytes, compressed, plain;
    Sha256Hasher hasher;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const Frame& f = frames[i];
        if (f.offset < kSetHeaderBytes || (i > 0 && f.offset != u64(frames[i - 1].offset) + frames[i - 1].compressed)) {
            return bad("the frames do not tile the file from the first frame on (a gap, an overlap, or a frame in the header)");
        }
        if (!read_range(path, f.offset, f.compressed, &compressed)) return bad("a frame could not be read");
        // ZSTD_decompress would skip a skippable frame or run on into a second one; neither may carry bytes.
        if (compressed.size() < 4 || load_le<u32>(compressed.data()) != ZSTD_MAGICNUMBER
            || ZSTD_findFrameCompressedSize(compressed.data(), compressed.size()) != compressed.size()) {
            return bad("a chunk's span is not exactly one zstd frame");
        }
        if (auto hit = block_in(compressed, "compressed chunk " + std::to_string(f.chunk))) return std::move(*hit);
        hasher.update(compressed);
        first_bytes.push_back(hasher.finish()[0]);
        span_starts.push_back(f.offset);
        plain.resize(f.decompressed);
        const size_t got = ZSTD_decompress(plain.data(), plain.size(), compressed.data(), compressed.size());
        if (ZSTD_isError(got) || got != f.decompressed) return bad("a frame does not decompress to its stated size");
        if (auto hit = block_in(plain, "chunk " + std::to_string(f.chunk))) return std::move(*hit);
        for (const u32 r : by_chunk[f.chunk]) {
            const u8* rec = &records[std::size_t(r) * kRecordBytes];
            const u32 at = load_le<u32>(rec + 20), len = load_le<u32>(rec + 24);
            if (u64(at) + len > plain.size()) return bad("a record lies outside its chunk");
            const std::span<const u8> record(plain.data() + at, len);
            hasher.update(record);
            if (stock.has_bytes(hasher.finish())) {
                return fail<SetScan>("PUBLISH.STOCK_BYTES", "A record's bytes equal a stock resource; game files never travel (F1).",
                                     nevrmap::hash_hex(load_le<u64>(rec)) + "/" + nevrmap::hash_hex(load_le<u64>(rec + 8)));
            }
        }
    }
    if (u64(frames.back().offset) + frames.back().compressed != size) return bad("bytes follow the last frame");
    const u64 table_end = frames.front().offset;
    SetScan scan{cut(table_end, span_starts, size, first_bytes, rule)};
    for (const auto& [at, len] : scan.ranges) {
        if (len > kPieceCap) return bad("a piece is over 128 MiB");
    }
    return scan;
}

}  // namespace

Result<Split> split_nevrmap(const std::filesystem::path& nevrmap, const StockList& stock, const std::filesystem::path& scratch_dir,
                            const PieceRule& rule, const StockList* own_platform) {
    const StockList& own = own_platform ? *own_platform : stock;
    const std::string subject = echo::path_utf8(nevrmap.filename());
    if (rule.min_piece == 0 || rule.max_piece < rule.min_piece || rule.max_piece > kPieceCap) {
        return fail<Split>("PUBLISH.ARGS", "The piece rule needs 0 < min_piece <= max_piece <= 128 MiB.");
    }
    Zip zip;
    std::error_code ec;
    const auto zip_size = std::filesystem::file_size(nevrmap, ec);
    if (!ec) _wfopen_s(&zip.file, nevrmap.c_str(), L"rb");
    if (!ec && zip.file) {
        zip.archive.m_pRead = read_at;
        zip.archive.m_pIO_opaque = zip.file;
        zip.open = mz_zip_reader_init(&zip.archive, zip_size, 0);
    }
    if (!zip.open) {
        return fail<Split>("PUBLISH.ZIP", "The package is missing or is not a zip.", subject);
    }
    std::map<std::string, mz_uint> entries;
    std::set<std::string> folded;
    const mz_uint count = mz_zip_reader_get_num_files(&zip.archive);
    for (mz_uint i = 0; i < count; ++i) {
        char name[512];
        const mz_uint n = mz_zip_reader_get_filename(&zip.archive, i, name, sizeof name);
        if (n == 0 || n >= sizeof name || mz_zip_reader_is_file_a_directory(&zip.archive, i) || mz_zip_reader_is_file_encrypted(&zip.archive, i)) {
            return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "The package holds a directory entry, an encrypted entry or an over-long name.", subject);
        }
        if (!folded.insert(lower_ascii(name)).second) {
            return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "Two package entries differ only by case.", name);
        }
        entries.emplace(name, i);
    }

    const auto index_entry = entries.find("package.json");
    mz_zip_archive_file_stat stat{};
    if (index_entry == entries.end() || !mz_zip_reader_file_stat(&zip.archive, index_entry->second, &stat) || stat.m_uncomp_size > kPackageJsonCap) {
        return fail<Split>("PUBLISH.INDEX", "The package has no package.json, or it is over 8 MiB.", subject);
    }
    std::vector<u8> index_bytes(static_cast<std::size_t>(stat.m_uncomp_size));
    if (!index_bytes.empty() && !mz_zip_reader_extract_to_mem(&zip.archive, index_entry->second, index_bytes.data(), index_bytes.size(), 0)) {
        return fail<Split>("PUBLISH.INDEX", "package.json could not be read.", subject);
    }
    struct DocFree { void operator()(yyjson_doc* d) const { yyjson_doc_free(d); } };
    std::unique_ptr<yyjson_doc, DocFree> doc(yyjson_read(reinterpret_cast<const char*>(index_bytes.data()), index_bytes.size(), 0));
    yyjson_val* root = doc ? yyjson_doc_get_root(doc.get()) : nullptr;
    if (!yyjson_is_obj(root) || str_field(root, "schema") != "nevr-map-package" || yyjson_get_uint(yyjson_obj_get(root, "schema_version")) != 1) {
        return fail<Split>("PUBLISH.INDEX", "package.json is not a nevr-map-package v1.", subject);
    }

    Split split;
    split.id = str_field(root, "id");
    split.version = str_field(root, "version");
    split.platform = str_field(root, "platform");
    split.level = str_field(root, "level");
    split.level_name = str_field(root, "level_name");
    split.game_build = str_field(root, "game_build");
    split.title = str_field(root, "title");
    split.author = str_field(root, "author");
    split.source_sha256 = str_field(root, "source_sha256");
    const bool pc = split.platform == kPlatformPc;
    if (!nevrmap::is_valid_map_id(split.id)) return fail<Split>("PUBLISH.ID", "The map id must match [a-z][a-z0-9_]{0,54}.", split.id);
    if (!pc && split.platform != kPlatformQuest) return fail<Split>("PUBLISH.INDEX", "Unknown platform.", split.platform);
    if (split.level_name != (pc ? split.id : split.id + std::string(nevrmap::kQuestLevelSuffix)) || !parse_hex_hash(split.level)) {
        return fail<Split>("PUBLISH.INDEX", "level_name must be <id> on PC and <id>_lowspec on Quest, and level a 0x hash.", split.id);
    }
    // nevr refuses the whole manifest over one bad entry, so every field it checks is checked here first.
    if (*parse_hex_hash(split.level) != static_cast<u64>(rad_hash(split.level_name))) {
        return fail<Split>("PUBLISH.INDEX", "level is not rad_hash(level_name).", split.id);
    }
    if (!is_valid_version(split.version)) {
        return fail<Split>("PUBLISH.VERSION", "The version must be 1 to 4 dotted numbers of 1 to 9 digits, with no leading zero.", split.version);
    }
    if (split.source_sha256.size() != 64 || split.source_sha256.find_first_not_of("0123456789abcdef") != std::string::npos
        || !parse_hex_hash(str_field(root, "parent")) || !yyjson_is_str(yyjson_obj_get(root, "game_build"))) {
        return fail<Split>("PUBLISH.INDEX", "package.json needs source_sha256 (64 lowercase hex), parent (a 0x hash) and game_build.", split.id);
    }
    // The pin E1 writes into the owner JSON; 0 means "no map" to nevr (CDN_DESIGN 6.5, finding 4).
    if (static_cast<u64>(rad_hash(split.id + "@" + split.version + "@" + split.source_sha256.substr(0, 16))) == 0) {
        return fail<Split>("PUBLISH.PIN_ZERO", "This id, version and source hash to the reserved pin 0; bump the version.", split.id);
    }

    const std::string set_path = std::string(nevrmap::kSetDir) + split.platform + std::string(nevrmap::kSetExtension);
    std::filesystem::create_directories(scratch_dir, ec);
    yyjson_val* members = yyjson_obj_get(root, "members");
    if (!yyjson_is_arr(members) || yyjson_arr_size(members) == 0) return fail<Split>("PUBLISH.INDEX", "package.json lists no members.", subject);
    std::set<std::string> listed = {"package.json", "thumbnail.png"};
    const std::string recipe_path = std::string(nevrmap::kRecipeDir) + split.platform + std::string(nevrmap::kRecipeExtension);
    std::set<u64> script_hashes;
    std::vector<u8> recipe_bytes;
    int recipes = 0;
    std::vector<std::vector<Piece>> member_pieces;
    Sha256Hasher hasher;
    int sets = 0;
    yyjson_val* member;
    yyjson_arr_iter it = yyjson_arr_iter_with(members);
    while ((member = yyjson_arr_iter_next(&it)) != nullptr) {
        const std::string path = str_field(member, "path"), role = str_field(member, "role"), sha = str_field(member, "sha256");
        const u64 size = yyjson_get_uint(yyjson_obj_get(member, "size"));
        if (role == "set") {
            if (path != set_path || ++sets > 1) return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "The set member must be exactly one " + set_path + ".", path);
        } else if (role == "script") {
            const auto hash = parse_hex_hash(str_field(member, "hash"));
            const std::string expected = hash ? (pc ? "scripts/" + nevrmap::hash_digits(*hash) + ".dll" : "scripts/lib" + nevrmap::hash_digits(*hash) + ".so") : "";
            if (!hash || path != expected || !script_hashes.insert(*hash).second) {
                return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "A script member's path must be its unique hash: " + expected, path);
            }
            if (stock.has_script_hash(*hash)) {
                return fail<Split>("PUBLISH.STOCK_SCRIPT", "A script hash is a stock script; stock scripts are never shipped.", path);
            }
            if (size > kScriptCap) return fail<Split>("PUBLISH.SCRIPT_SIZE", "A script is over 16 MiB.", path);
        } else if (role == "recipe") {
            if (path != recipe_path) return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "The recipe member must be " + recipe_path + ".", path);
            if (++recipes > 1) return fail<Split>("PUBLISH.RECIPE_MEMBER", "The package lists more than one recipe member.", path);
            if (size == 0 || size > nevrmap::kRecipeMapInsertMax) return fail<Split>("PUBLISH.RECIPE", "The recipe member is empty or over 64 MiB.", path);
        } else {
            return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "A member's role is neither set, script nor recipe.", path);
        }
        const auto entry = entries.find(path);
        if (entry == entries.end() || !listed.insert(path).second) {
            return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "A listed member is missing from the zip or listed twice.", path);
        }
        if (!mz_zip_reader_file_stat(&zip.archive, entry->second, &stat) || stat.m_uncomp_size != size) {
            return fail<Split>("PUBLISH.MEMBER_MISMATCH", "A member's size differs from package.json.", path);
        }
        const auto out_path = scratch_dir / std::filesystem::path(path);
        std::filesystem::create_directories(out_path.parent_path(), ec);
        {
            File out(out_path, L"wb");
            ExtractSink sink{out.f, &hasher, !out};
            if (!out || !mz_zip_reader_extract_to_callback(&zip.archive, entry->second, write_and_hash, &sink, 0) || sink.failed) {
                return fail<Split>("PUBLISH.EXTRACT", "A member could not be extracted to the scratch directory.", path);
            }
        }
        const Sha256 actual = hasher.finish();
        if (hex_of(actual) != sha) return fail<Split>("PUBLISH.MEMBER_MISMATCH", "A member's sha256 differs from package.json.", path);
        if (role == "script" && stock.has_script_file(actual)) {
            return fail<Split>("PUBLISH.STOCK_SCRIPT", "A script's bytes equal a stock script file.", path);
        }
        if (role == "script") {
            std::vector<u8> script;
            if (!read_range(out_path, 0, size, &script)) return fail<Split>("PUBLISH.EXTRACT", "A script member could not be read back.", path);
            if (const std::optional<u64> source = stock.find_stock_block(script)) {
                return fail<Split>("PUBLISH.STOCK_BLOCKS",
                                   "A script holds a whole 4 KiB block of the game file " + nevrmap::hash_hex(*source) + "; game files never travel, even in part (5.4).",
                                   path);
            }
        }
        if (role == "recipe") {
            if (!read_range(out_path, 0, size, &recipe_bytes)) return fail<Split>("PUBLISH.EXTRACT", "The recipe member could not be read back.", path);
            if (stock.has_bytes(actual)) return fail<Split>("PUBLISH.STOCK_BYTES", "The recipe member equals a stock file.", path);
            if (const std::optional<u64> source = stock.find_stock_block(recipe_bytes)) {
                return fail<Split>("PUBLISH.STOCK_BLOCKS",
                                   "The recipe member holds a whole 4 KiB block of the game file " + nevrmap::hash_hex(*source) + "; game files never travel (5.4).",
                                   path);
            }
        }
        split.member_sha256.push_back(sha);
        split.bytes += size;

        std::vector<std::pair<u64, u64>> ranges = {{0, size}};
        if (role == "set") {
            auto scan = scan_set(out_path, size, stock, rule);
            if (!scan.ok()) return carry<Split>(scan.diagnostics());
            ranges = std::move(scan.value().ranges);
        }
        std::vector<Piece> pieces;
        std::vector<u8> buffer;
        for (const auto& [at, len] : ranges) {
            if (!read_range(out_path, at, len, &buffer)) return fail<Split>("PUBLISH.EXTRACT", "A piece could not be re-read.", path);
            pieces.push_back({hex_of(sha256_of(buffer)), len, out_path, at});
        }
        member_pieces.push_back(std::move(pieces));
    }
    if (sets != 1) return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "The package has no set member.", subject);
    for (const auto& [name, index] : entries) {
        if (!listed.count(name)) return fail<Split>("PUBLISH.UNKNOWN_MEMBER", "The zip holds a file package.json does not list.", name);
    }
    if (auto s = check_recipes(root, recipe_bytes, recipes == 1, stock, own, script_hashes); !s.ok()) return carry<Split>(s.diagnostics());
    split.script_hashes.assign(script_hashes.begin(), script_hashes.end());

    if (const auto thumb = entries.find("thumbnail.png"); thumb != entries.end()) {
        if (!mz_zip_reader_file_stat(&zip.archive, thumb->second, &stat) || stat.m_uncomp_size == 0 || stat.m_uncomp_size > nevrmap::kThumbnailMaxBytes) {
            return fail<Split>("PUBLISH.THUMBNAIL", "thumbnail.png is empty or over 4 MiB.", subject);
        }
        const auto out_path = scratch_dir / "thumbnail.png";
        {
            File out(out_path, L"wb");
            ExtractSink sink{out.f, &hasher, !out};
            if (!out || !mz_zip_reader_extract_to_callback(&zip.archive, thumb->second, write_and_hash, &sink, 0) || sink.failed) {
                return fail<Split>("PUBLISH.EXTRACT", "thumbnail.png could not be extracted.", subject);
            }
        }
        const Sha256 thumb_sha = hasher.finish();
        std::vector<u8> png;
        if (!read_range(out_path, 0, stat.m_uncomp_size, &png)) return fail<Split>("PUBLISH.EXTRACT", "thumbnail.png could not be read back.", subject);
        if (!nevrmap::is_png_container(png)) return fail<Split>("PUBLISH.THUMBNAIL", "thumbnail.png is not a PNG.", subject);
        if (stock.has_bytes(thumb_sha)) return fail<Split>("PUBLISH.STOCK_BYTES", "thumbnail.png equals a stock file.", subject);
        if (const std::optional<u64> source = stock.find_stock_block(png)) {
            return fail<Split>("PUBLISH.STOCK_BLOCKS", "thumbnail.png holds a whole 4 KiB block of the game file " + nevrmap::hash_hex(*source) + ".", subject);
        }
        split.thumbnail = Piece{hex_of(thumb_sha), stat.m_uncomp_size, out_path, 0};
    }
    if (const std::optional<std::string> fault = standins_fault(root)) return fail<Split>("PUBLISH.STANDINS", "package.json: " + *fault + ".", subject);
    if (const std::optional<std::string> fault = index_shape_fault(root, {}, 0)) {
        return fail<Split>("PUBLISH.INDEX_SHAPE", "package.json holds " + *fault + "; the signed index carries only what nevr reads.", subject);
    }

    // The index is package.json with every member's pieces replaced; key order is kept, so the bytes are deterministic.
    struct MutFree { void operator()(yyjson_mut_doc* d) const { yyjson_mut_doc_free(d); } };
    std::unique_ptr<yyjson_mut_doc, MutFree> out(yyjson_doc_mut_copy(doc.get(), nullptr));
    yyjson_mut_val* out_members = yyjson_mut_obj_get(yyjson_mut_doc_get_root(out.get()), "members");
    std::size_t m = 0;
    yyjson_mut_val* out_member;
    yyjson_mut_arr_iter mit = yyjson_mut_arr_iter_with(out_members);
    while ((out_member = yyjson_mut_arr_iter_next(&mit)) != nullptr) {
        yyjson_mut_val* arr = yyjson_mut_arr(out.get());
        for (const Piece& p : member_pieces[m]) {
            yyjson_mut_val* pin = yyjson_mut_obj(out.get());
            yyjson_mut_obj_add_strcpy(out.get(), pin, "sha256", p.sha256.c_str());
            yyjson_mut_obj_add_uint(out.get(), pin, "size", p.size);
            yyjson_mut_arr_append(arr, pin);
            split.pieces.push_back(p);
        }
        yyjson_mut_obj_put(out_member, yyjson_mut_strcpy(out.get(), "pieces"), arr);
        ++m;
    }
    std::size_t len = 0;
    char* text = yyjson_mut_write(out.get(), 0, &len);
    if (!text) return fail<Split>("PUBLISH.INDEX", "The package index could not be serialized.", subject);
    split.index_json.assign(text, len);
    std::free(text);
    if (split.index_json.size() > nevrmap::kMaxIndexBytes) return fail<Split>("PUBLISH.INDEX_SIZE", "The re-cut package index is over 8 MiB.", subject);
    split.index_sha256 = hex_of(sha256_of(std::span(reinterpret_cast<const u8*>(split.index_json.data()), split.index_json.size())));
    return split;
}

}  // namespace echo::publish
