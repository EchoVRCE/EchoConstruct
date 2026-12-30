#pragma once
// Fixtures shared by publish_tests and e2_nevr_parse_tests: NEVRRES1 sets of raw-block zstd frames, .nevrmap zips
// written with miniz, and the PASS/FAIL printer. No compressor and no network.
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>
#include <miniz.h>
#include <echo/publish/publish.hpp>
#include "../../src/publish/publish_internal.hpp"
#include "../scratch_guard.hpp"

namespace fs = std::filesystem;
namespace pub = echo::publish;
using echo::u8;
using echo::u32;
using echo::u64;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}
template <class R>
std::string code_of(const R& r) {
    for (const auto& d : r.diagnostics()) {
        if (d.severity == echo::Severity::Blocking) return d.code;
    }
    return "";
}
template <class R>
void must_fail(const R& r, const char* code, const char* what) {
    const std::string got = code_of(r);
    std::printf("%s  %s (expected %s, got %s)\n", got == code ? "PASS" : "FAIL", what, code, got.empty() ? "success" : got.c_str());
    if (got != code) ++g_failures;
}

void put_le(std::vector<u8>& out, u64 v, int bytes) {
    for (int i = 0; i < bytes; ++i) out.push_back(static_cast<u8>(v >> (8 * i)));
}
void put_be32(std::vector<u8>& out, u32 v) {
    for (int i = 3; i >= 0; --i) out.push_back(static_cast<u8>(v >> (8 * i)));
}

// A zstd frame of raw blocks: valid for any decoder, and its bytes follow from the content alone.
std::vector<u8> raw_zstd_frame(const std::vector<u8>& content) {
    std::vector<u8> f = {0x28, 0xB5, 0x2F, 0xFD, 0xA0};   // single segment, 4-byte content size, no checksum
    put_le(f, content.size(), 4);
    std::size_t at = 0;
    do {
        const std::size_t n = std::min<std::size_t>(128 * 1024, content.size() - at);
        const bool last = at + n == content.size();
        put_le(f, (u64(n) << 3) | (last ? 1 : 0), 3);
        f.insert(f.end(), content.begin() + static_cast<std::ptrdiff_t>(at), content.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
    } while (at < content.size());
    return f;
}

// A skippable frame (magic 0x184D2A50): every decoder steps over it, so it could carry anything.
std::vector<u8> skippable_frame(const std::vector<u8>& payload) {
    std::vector<u8> f;
    put_le(f, 0x184D2A50, 4);
    put_le(f, payload.size(), 4);
    f.insert(f.end(), payload.begin(), payload.end());
    return f;
}

struct Rec { u64 type, name; std::vector<u8> bytes; };

// E0's index entry for one 4 KiB block: its fingerprint and the first 8 bytes of its sha256, read little-endian.
echo::dist::StockBlock stock_block_of(std::span<const u8> block) {
    const pub::Sha256 sha = pub::detail::sha256_of(block);
    u64 prefix = 0;
    for (int i = 7; i >= 0; --i) prefix = prefix << 8 | sha[i];
    return {echo::dist::stock_block_fingerprint(block.data()), prefix, echo::dist::kUnlistedResource};
}

std::vector<u8> record_bytes(u64 seed, std::size_t size) {
    std::vector<u8> b(size);
    u64 x = seed * 0x9E3779B97F4A7C15ull + 1;
    for (auto& c : b) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        c = static_cast<u8>(x);
    }
    return b;
}

// The smallest PNG container is_png takes: signature, IHDR, IEND, plus `filler` bytes in a private chunk.
std::vector<u8> minimal_png(const std::vector<u8>& filler = {}) {
    std::vector<u8> png = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    const auto chunk = [&](const char* type, const std::vector<u8>& data) {
        put_be32(png, static_cast<u32>(data.size()));
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        put_be32(png, 0);   // CRC: is_png does not read it
    };
    chunk("IHDR", {0, 0, 0, 1, 0, 0, 0, 1, 8, 0, 0, 0, 0});
    if (!filler.empty()) chunk("prVt", filler);
    chunk("IEND", {});
    return png;
}

// One record per chunk, frames after the tables: the NEVRRES1 layout of nevr's resource_set.h. `skip_in_first` goes
// in front of chunk 0's frame inside its span; `trailing` follows the last frame.
std::vector<u8> make_set(const std::vector<Rec>& recs, u32 overrides = 0, const std::vector<u8>& skip_in_first = {},
                         const std::vector<u8>& trailing = {}) {
    std::vector<std::vector<u8>> frames;
    for (const auto& r : recs) frames.push_back(raw_zstd_frame(r.bytes));
    if (!skip_in_first.empty() && !frames.empty()) {
        std::vector<u8> span = skippable_frame(skip_in_first);
        span.insert(span.end(), frames[0].begin(), frames[0].end());
        frames[0] = std::move(span);
    }
    const u64 record_at = 48, chunk_at = record_at + recs.size() * 0x20, override_at = chunk_at + recs.size() * 0x10;
    u64 frame_at = override_at + overrides * 0x18;
    std::vector<u8> set = {'N', 'E', 'V', 'R', 'R', 'E', 'S', '1'};
    put_le(set, 48, 4);
    put_le(set, recs.size(), 4);
    put_le(set, recs.size(), 4);
    put_le(set, overrides, 4);
    put_le(set, record_at, 8);
    put_le(set, chunk_at, 8);
    put_le(set, override_at, 8);
    for (u32 i = 0; i < recs.size(); ++i) {
        put_le(set, recs[i].type, 8);
        put_le(set, recs[i].name, 8);
        put_le(set, i, 4);
        put_le(set, 0, 4);
        put_le(set, recs[i].bytes.size(), 4);
        put_le(set, 16, 4);
    }
    for (u32 i = 0; i < recs.size(); ++i) {
        put_le(set, 0, 4);
        put_le(set, frame_at, 4);
        put_le(set, frames[i].size(), 4);
        put_le(set, recs[i].bytes.size(), 4);
        frame_at += frames[i].size();
    }
    set.insert(set.end(), std::size_t(overrides) * 0x18, u8{0});
    for (const auto& f : frames) set.insert(set.end(), f.begin(), f.end());
    set.insert(set.end(), trailing.begin(), trailing.end());
    return set;
}

std::string sha_hex(const std::vector<u8>& b) { return pub::hex_of(pub::detail::sha256_of(b)); }

std::string hash_text(u64 h) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(h));
    return buf;
}

struct Package {
    std::string id = "testmap", version = "1.0.0", platform = "windows-x86_64", source = std::string(64, 'a');
    std::vector<Rec> records;
    std::vector<std::pair<u64, std::vector<u8>>> scripts;
    u32 overrides = 0;
    std::vector<std::pair<std::string, std::vector<u8>>> extra_entries;
    std::vector<u8> skip_in_first, trailing;   // see make_set
    std::vector<u8> thumbnail = minimal_png();
    std::vector<u8> recipe;                    // the recipe member's bytes; empty: no member
    int recipe_listings = 1;                   // how often package.json lists the recipe member
    std::string rekeyed = "[]", derived;       // JSON arrays; derived empty: no derived key
};

std::string member_json(const std::string& path, const std::string& role, const std::vector<u8>& bytes, const std::string& extra = {}) {
    return "{\"path\":\"" + path + "\",\"role\":\"" + role + "\"" + extra + ",\"size\":" + std::to_string(bytes.size()) + ",\"sha256\":\""
           + sha_hex(bytes) + "\",\"pieces\":[{\"sha256\":\"" + sha_hex(bytes) + "\",\"size\":" + std::to_string(bytes.size()) + "}]}";
}

fs::path write_package(const fs::path& dir, const Package& p) {
    const std::vector<u8> set = make_set(p.records, p.overrides, p.skip_in_first, p.trailing);
    const std::string set_path = "set/" + p.platform + ".nevrres";
    const std::string level_name = p.platform == "windows-x86_64" ? p.id : p.id + "_lowspec";
    std::string json = "{\"schema\":\"nevr-map-package\",\"schema_version\":1,\"id\":\"" + p.id + "\",\"version\":\"" + p.version
                       + "\",\"platform\":\"" + p.platform + "\",\"level\":\"" + hash_text(static_cast<u64>(echo::rad_hash(level_name)))
                       + "\",\"level_name\":\"" + level_name + "\",\"parent\":\"0x3f9915d3001dc28e\","
                       + "\"game_build\":\"echovr.exe 34.4.631547\",\"source_sha256\":\"" + p.source + "\",\"title\":\"Test map\","
                       + "\"author\":\"tester\",\"members\":[" + member_json(set_path, "set", set);
    std::vector<std::pair<std::string, std::vector<u8>>> entries = {{set_path, set}};
    for (const auto& [hash, bytes] : p.scripts) {
        char h16[17];
        std::snprintf(h16, sizeof h16, "%016llx", static_cast<unsigned long long>(hash));
        const std::string path = std::string("scripts/") + h16 + ".dll";
        json += "," + member_json(path, "script", bytes, ",\"hash\":\"0x" + std::string(h16) + "\"");
        entries.emplace_back(path, bytes);
    }
    if (!p.recipe.empty()) {
        const std::string path = "recipe/" + p.platform + ".bin";
        for (int i = 0; i < p.recipe_listings; ++i) json += "," + member_json(path, "recipe", p.recipe);
        entries.emplace_back(path, p.recipe);
    }
    json += "],\"rekeyed\":" + p.rekeyed + (p.derived.empty() ? "" : ",\"derived\":" + p.derived) + ",\"config_aliases\":[]}";
    if (!p.thumbnail.empty()) entries.emplace_back("thumbnail.png", p.thumbnail);
    for (const auto& e : p.extra_entries) entries.push_back(e);

    fs::create_directories(dir);
    const fs::path out = dir / (p.id + "." + p.platform + ".nevrmap");
    fs::remove(out);
    mz_zip_archive zip{};
    mz_zip_writer_init_heap(&zip, 0, 0);
    mz_zip_writer_add_mem(&zip, "package.json", json.data(), json.size(), MZ_NO_COMPRESSION);
    for (const auto& [name, bytes] : entries) mz_zip_writer_add_mem(&zip, name.c_str(), bytes.data(), bytes.size(), MZ_NO_COMPRESSION);
    void* buf = nullptr;
    size_t len = 0;
    mz_zip_writer_finalize_heap_archive(&zip, &buf, &len);
    std::FILE* f = nullptr;
    _wfopen_s(&f, out.c_str(), L"wb");
    std::fwrite(buf, 1, len, f);
    std::fclose(f);
    mz_zip_writer_end(&zip);
    return out;
}

std::vector<Rec> base_records() {
    std::vector<Rec> recs;
    for (u64 i = 0; i < 48; ++i) recs.push_back({0x1000 + i % 3, 0x5000 + i, record_bytes(i, 60 * 1024 + (i * 7919) % (30 * 1024))});
    return recs;
}

// A diff recipe over a 16 KiB stock file: copy 8 KiB, insert `insert_size` authored bytes from the recipe member, copy 8 KiB.
std::string diff_recipe_json(const std::vector<u8>& stock, u64 insert_size, u64 type = 0x7000, u64 name = 0x7101) {
    return "{\"type\":\"" + hash_text(type) + "\",\"name\":\"" + hash_text(name) + "\",\"stock\":{\"type\":\"" + hash_text(type)
           + "\",\"name\":\"" + hash_text(0x7001) + "\",\"sha256\":\"" + sha_hex(stock) + "\",\"size\":" + std::to_string(stock.size())
           + "},\"result\":{\"sha256\":\"" + std::string(64, 'c') + "\",\"size\":" + std::to_string(stock.size() + insert_size)
           + "},\"edits\":{\"kind\":\"diff\",\"ops\":[{\"copy\":[0,8192]},{\"insert\":[0," + std::to_string(insert_size)
           + "]},{\"copy\":[8192," + std::to_string(stock.size() - 8192) + "]}]}}";
}

std::vector<u8> read_file(const fs::path& p) {
    std::vector<u8> b;
    pub::detail::read_range(p, 0, fs::file_size(p), &b);
    return b;
}
void write_file(const fs::path& p, const std::vector<u8>& b) {
    std::FILE* f = nullptr;
    _wfopen_s(&f, p.c_str(), L"wb");
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
}

fs::path test_root(const char* name) {
    const char* tmp_env = std::getenv("ECHO_TEST_TMP");
    const fs::path root = (tmp_env ? fs::path(tmp_env) : fs::temp_directory_path()) / name;
    if (!echo::test::claim_scratch(root)) std::exit(2);
    return root;
}

}  // namespace
