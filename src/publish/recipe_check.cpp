#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <yyjson.h>
#include <echo/distribution/nevrmap_format.hpp>
#include "publish_internal.hpp"

// The publisher's own reading of derived[] and rekeyed[] (CDN_DESIGN 5.4, CODE_AUDIT_EC1 M2/M3): the same structure
// and caps nevr's PC4 parser enforces, plus the stock checks only the publisher can make. No `from` field is accepted
// (ruling B1): a `from` run is the stock bytes themselves.
namespace echo::publish::detail {
namespace {

using nevrmap::kRecipeInsertDivisor;
using nevrmap::kRecipeInsertMax;
using nevrmap::kRecipeMapInsertMax;
using nevrmap::kRecipeOpsMax;
using nevrmap::kRecipeResultMax;
using nevrmap::kStockBytesMinSize;

std::optional<u64> hex_at(yyjson_val* obj, const char* key) {
    const char* s = yyjson_get_str(yyjson_obj_get(obj, key));
    if (!s) return std::nullopt;
    const std::string_view v(s);
    if (v.size() < 3 || v.size() > 18 || v[0] != '0' || v[1] != 'x' || v.find_first_not_of("0123456789abcdef", 2) != std::string_view::npos) {
        return std::nullopt;
    }
    return std::strtoull(s + 2, nullptr, 16);
}

std::optional<u64> uint_at(yyjson_val* obj, const char* key) {
    yyjson_val* v = yyjson_obj_get(obj, key);
    return yyjson_is_uint(v) ? std::optional<u64>(yyjson_get_uint(v)) : std::nullopt;
}

std::optional<Sha256> sha_at(yyjson_val* obj, const char* key) {
    const char* s = yyjson_get_str(yyjson_obj_get(obj, key));
    if (!s || std::strlen(s) != 64) return std::nullopt;
    Sha256 out{};
    for (std::size_t i = 0; i < 32; ++i) {
        const auto nibble = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
        const int hi = nibble(s[2 * i]), lo = nibble(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out[i] = static_cast<u8>(hi << 4 | lo);
    }
    return out;
}

void append_le(std::vector<u8>& out, u64 value, u64 width) {
    for (u64 i = 0; i < width; ++i) out.push_back(static_cast<u8>(value >> (8 * i)));
}

struct Budget { u64 map_carried = 0; bool inserts = false; };

Status refuse(std::string why, std::string subject) {
    return fail_status("PUBLISH.RECIPE", "A recipe in package.json is not one nevr can rebuild: " + why, std::move(subject));
}

Status check_payload(const std::vector<u8>& payload, const StockList& shipped, const std::string& subject) {
    if (const std::optional<u64> source = shipped.find_stock_block(payload)) {
        return fail_status("PUBLISH.STOCK_BLOCKS", "A recipe's edits hold a whole 4 KiB block of the game file " + nevrmap::hash_hex(*source)
                           + "; game files never travel, even in part (5.4).", subject);
    }
    return {};
}

Status charge(u64 carried, u64 result_size, Budget& budget, const std::string& subject) {
    if (carried > std::min<u64>(result_size / kRecipeInsertDivisor, kRecipeInsertMax)) return refuse("it carries over its cap", subject);
    if (carried > kRecipeMapInsertMax - budget.map_carried) return refuse("the map's recipes carry over 64 MiB", subject);
    budget.map_carried += carried;
    return {};
}

// Width-8 imm64 edits at `at` (the mov's opcode bytes sit at at-2), sorted and apart, as nevr's ReadRekeyed takes them.
Status check_rekeyed(yyjson_val* item, const StockList& shipped, const StockList& own, std::set<u64>& script_hashes, Budget& budget) {
    const std::optional<u64> hash = hex_at(item, "hash"), source = hex_at(item, "stock_source");
    const std::optional<Sha256> stock_sha = sha_at(item, "stock_sha256");
    const std::string subject = hash ? nevrmap::hash_hex(*hash) : "rekeyed";
    if (!yyjson_is_obj(item) || !hash || !source || !stock_sha) return refuse("a rekeyed entry lacks hash, stock_source or stock_sha256", subject);
    if (!own.has_script_file(*stock_sha)) {
        return fail_status("PUBLISH.REKEY_UNKNOWN_STOCK", "A rekeyed script's stock_sha256 is not a stock script of this platform.", subject);
    }
    if (shipped.has_script_hash(*hash)) return fail_status("PUBLISH.STOCK_SCRIPT", "A rekeyed script takes a stock script hash.", subject);
    if (!script_hashes.insert(*hash).second) return fail_status("PUBLISH.DUP_SCRIPT", "Two scripts of the package share a hash.", subject);
    yyjson_val* edits = yyjson_obj_get(item, "edits");
    if (!edits || (yyjson_is_arr(edits) && yyjson_arr_size(edits) == 0)) return {};
    if (!yyjson_is_arr(edits) || yyjson_arr_size(edits) > kRecipeOpsMax) return refuse("its edits are not a list of at most 65536", subject);
    const std::optional<u64> result_size = uint_at(item, "result_size");
    if (!sha_at(item, "result_sha256") || !result_size) return refuse("edited, but no result_sha256 and result_size", subject);
    if (*result_size > kRecipeResultMax || *result_size < kStockBytesMinSize) return refuse("its result size is out of range", subject);
    std::vector<u8> payload;
    u64 next_free = 0;
    yyjson_val* e;
    yyjson_arr_iter it = yyjson_arr_iter_with(edits);
    while ((e = yyjson_arr_iter_next(&it)) != nullptr) {
        const std::optional<u64> at = uint_at(e, "at"), width = uint_at(e, "width"), to = hex_at(e, "to");
        if (yyjson_obj_get(e, "from")) return refuse("an edit carries `from`, which is stock bytes", subject);
        if (!at || !width || !to || *width != 8 || *at < 2 || *at - 2 < next_free) return refuse("an edit is not a sorted 8-byte imm64", subject);
        if (*at > *result_size || *result_size - *at < 8) return refuse("an edit lies outside the result", subject);
        next_free = *at + 8;
        append_le(payload, *to, 8);
    }
    if (auto s = charge(payload.size(), *result_size, budget, subject); !s.ok()) return s;
    return check_payload(payload, shipped, subject);
}

Status check_derived(yyjson_val* item, std::span<const u8> recipe_member, bool has_recipe_member, const StockList& shipped,
                     const StockList& own, std::set<std::pair<u64, u64>>& targets, Budget& budget) {
    yyjson_val* stock = yyjson_obj_get(item, "stock");
    yyjson_val* result = yyjson_obj_get(item, "result");
    yyjson_val* edits = yyjson_obj_get(item, "edits");
    const std::optional<u64> type = hex_at(item, "type"), name = hex_at(item, "name");
    const std::string subject = type && name ? nevrmap::hash_hex(*type) + "/" + nevrmap::hash_hex(*name) : "derived";
    const std::optional<u64> stock_type = hex_at(stock, "type"), stock_name = hex_at(stock, "name"), stock_size = uint_at(stock, "size"),
                             result_size = uint_at(result, "size");
    const std::optional<Sha256> stock_sha = sha_at(stock, "sha256"), result_sha = sha_at(result, "sha256");
    const char* kind = yyjson_get_str(yyjson_obj_get(edits, "kind"));
    yyjson_val* ops = yyjson_obj_get(edits, "ops");
    if (!type || !name || !stock_type || !stock_name || !stock_size || !result_size || !stock_sha || !result_sha || !kind || !yyjson_is_arr(ops)) {
        return refuse("a derived entry lacks a field", subject);
    }
    if (*type == *stock_type && *name == *stock_name) return refuse("it keeps the stock key", subject);
    if (shipped.has_key(*type, *name)) return fail_status("PUBLISH.STOCK_KEY", "A derived row takes a stock key.", subject);
    if (!targets.emplace(*type, *name).second) return refuse("two derived rows build the same key", subject);
    if (!own.has_bytes(*stock_sha)) {
        return fail_status("PUBLISH.DERIVED_UNKNOWN_STOCK", "A derived row's stock source is not a stock file of this platform.", subject);
    }
    if (*result_size > kRecipeResultMax || *result_size < kStockBytesMinSize || *stock_size == 0 || yyjson_arr_size(ops) > kRecipeOpsMax) {
        return refuse("its sizes or op count are out of range", subject);
    }
    std::vector<u8> payload;
    yyjson_val* op;
    yyjson_arr_iter it = yyjson_arr_iter_with(ops);
    if (std::string_view(kind) == "fields") {
        if (*result_size != *stock_size) return refuse("a fields recipe changes the size", subject);
        if (yyjson_arr_size(ops) == 0 && *result_sha != *stock_sha) return refuse("no ops, yet the result is not the stock file", subject);
        u64 next_free = 0;
        while ((op = yyjson_arr_iter_next(&it)) != nullptr) {
            const std::optional<u64> at = uint_at(op, "at"), width = uint_at(op, "width"), to = hex_at(op, "to");
            if (yyjson_obj_get(op, "from")) return refuse("an op carries `from`, which is stock bytes", subject);
            if (!at || !width || !to || (*width != 1 && *width != 2 && *width != 4 && *width != 8) || *at < next_free
                || (*width < 8 && (*to >> (8 * *width)) != 0)) {
                return refuse("a field op is malformed or out of order", subject);
            }
            if (*at > *result_size || *result_size - *at < *width) return refuse("a field op lies outside the result", subject);
            next_free = *at + *width;
            append_le(payload, *to, *width);
        }
    } else if (std::string_view(kind) == "diff") {
        u64 produced = 0;
        while ((op = yyjson_arr_iter_next(&it)) != nullptr) {
            if (!yyjson_is_obj(op) || yyjson_obj_size(op) != 1) return refuse("a diff op is not one copy or insert", subject);
            const bool insert = yyjson_obj_get(op, "insert") != nullptr;
            yyjson_val* range = yyjson_obj_get(op, insert ? "insert" : "copy");
            yyjson_val* at_v = yyjson_arr_get(range, 0);
            yyjson_val* size_v = yyjson_arr_get(range, 1);
            if (!yyjson_is_arr(range) || yyjson_arr_size(range) != 2 || !yyjson_is_uint(at_v) || !yyjson_is_uint(size_v) || yyjson_get_uint(size_v) == 0) {
                return refuse("a diff op is not [offset, size]", subject);
            }
            const u64 at = yyjson_get_uint(at_v), size = yyjson_get_uint(size_v);
            if (insert && !has_recipe_member) {
                return fail_status("PUBLISH.RECIPE_MEMBER", "A diff recipe inserts bytes, but the package has no recipe member.", subject);
            }
            const u64 source = insert ? recipe_member.size() : *stock_size;
            if (at > source || source - at < size) return refuse("a diff range lies outside its source", subject);
            if (size > *result_size - produced) return refuse("the ops build more than the result", subject);
            produced += size;
            if (insert) {
                payload.insert(payload.end(), recipe_member.begin() + static_cast<std::ptrdiff_t>(at),
                               recipe_member.begin() + static_cast<std::ptrdiff_t>(at + size));
                budget.inserts = true;
            }
        }
        if (produced != *result_size) return refuse("the ops do not build the result size", subject);
    } else {
        return refuse("edits.kind is neither fields nor diff", subject);
    }
    if (auto s = charge(payload.size(), *result_size, budget, subject); !s.ok()) return s;
    return check_payload(payload, shipped, subject);
}

}  // namespace

Status check_recipes(yyjson_val* root, std::span<const u8> recipe_member, bool has_recipe_member, const StockList& shipped,
                     const StockList& own, std::set<u64>& script_hashes) {
    Budget budget;
    yyjson_val* item;
    if (yyjson_val* rekeyed = yyjson_obj_get(root, "rekeyed")) {
        if (!yyjson_is_arr(rekeyed)) return refuse("rekeyed is not a list", "rekeyed");
        yyjson_arr_iter it = yyjson_arr_iter_with(rekeyed);
        while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
            if (auto s = check_rekeyed(item, shipped, own, script_hashes, budget); !s.ok()) return s;
        }
    }
    std::set<std::pair<u64, u64>> targets;
    if (yyjson_val* derived = yyjson_obj_get(root, "derived")) {
        if (!yyjson_is_arr(derived)) return refuse("derived is not a list", "derived");
        yyjson_arr_iter it = yyjson_arr_iter_with(derived);
        while ((item = yyjson_arr_iter_next(&it)) != nullptr) {
            if (auto s = check_derived(item, recipe_member, has_recipe_member, shipped, own, targets, budget); !s.ok()) return s;
        }
    }
    if (has_recipe_member && !budget.inserts) {
        return fail_status("PUBLISH.RECIPE_MEMBER", "The package has a recipe member, but no diff recipe inserts from it.", "recipe");
    }
    return {};
}

}  // namespace echo::publish::detail
