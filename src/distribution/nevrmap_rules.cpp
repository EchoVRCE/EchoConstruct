#include <echo/distribution/nevrmap_rules.hpp>

#include <algorithm>
#include <bit>
#include <cstring>
#include <string>
#include <string_view>

#include <echo/distribution/nevrres_writer.hpp>

namespace echo::nevrmap {
namespace {

using detail::WriterMutant;

bool mutant(WriterMutant m) noexcept { return detail::writer_mutant() == m; }

u64 read_le(std::span<const u8> bytes, std::size_t at, std::size_t width) {
    u64 v = 0;
    std::memcpy(&v, bytes.data() + at, width);
    return v;
}

// One op per changed aligned 8-byte word (a tail under 8 bytes is split 4/2/1), each narrowed to the smallest
// aligned power-of-two span holding every changed byte of it.
std::optional<std::vector<FieldEdit>> build_fields(std::span<const u8> stock, std::span<const u8> result) {
    std::vector<FieldEdit> edits;
    const auto add = [&](std::size_t at, u8 width) {
        std::size_t first = width, last = 0;
        for (std::size_t k = 0; k < width; ++k) {
            if (stock[at + k] == result[at + k]) continue;
            if (first == width) first = k;
            last = k;
        }
        if (first == width) return true;
        u8 narrow = 1;
        while (first / narrow != last / narrow) narrow = static_cast<u8>(narrow * 2);
        const std::size_t edit_at = at + first / narrow * narrow;
        edits.push_back({edit_at, narrow, read_le(result, edit_at, narrow)});
        return edits.size() <= kRecipeOpsMax;
    };
    std::size_t at = 0;
    for (; at + 8 <= result.size(); at += 8) {
        if (!add(at, 8)) return std::nullopt;
    }
    for (const u8 width : {u8{4}, u8{2}, u8{1}}) {
        if (at + width > result.size()) continue;
        if (!add(at, width)) return std::nullopt;
        at += width;
    }
    return edits;
}

constexpr std::size_t kWindow = 32;
constexpr std::size_t kStride = 16;

constexpr u64 window_power() {
    u64 p = 1;
    for (std::size_t i = 0; i < kWindow; ++i) p *= kStockFingerprintPrime;
    return p;
}
constexpr u64 kWindowPower = window_power();   // P^32: what the byte leaving a rolled window weighs

u64 window_hash(const u8* bytes) {
    u64 h = 0;
    for (std::size_t k = 0; k < kWindow; ++k) h = h * kStockFingerprintPrime + bytes[k];
    return h;
}

// The lowest stock offset of each 16-byte-aligned 32-byte window, by hash (open addressing, linear probing).
class WindowTable {
public:
    explicit WindowTable(std::span<const u8> stock) {
        const std::size_t windows = stock.size() < kWindow ? 0 : (stock.size() - kWindow) / kStride + 1;
        const std::size_t slots = std::bit_ceil(std::max<std::size_t>(16, windows * 2));
        mask_ = slots - 1;
        hashes_.resize(slots);
        offsets_.assign(slots, kEmpty);
        for (std::size_t w = 0; w < windows; ++w) {
            const std::size_t offset = w * kStride;
            const u64 h = window_hash(stock.data() + offset);
            std::size_t slot = mix64(h) & mask_;
            while (offsets_[slot] != kEmpty && hashes_[slot] != h) slot = (slot + 1) & mask_;
            if (offsets_[slot] == kEmpty) {
                hashes_[slot] = h;
                offsets_[slot] = offset;
            }
        }
    }
    std::optional<std::size_t> find(u64 h) const {
        for (std::size_t slot = mix64(h) & mask_; offsets_[slot] != kEmpty; slot = (slot + 1) & mask_) {
            if (hashes_[slot] == h) return offsets_[slot];
        }
        return std::nullopt;
    }

private:
    static constexpr std::size_t kEmpty = ~std::size_t{0};
    std::vector<u64>         hashes_;
    std::vector<std::size_t> offsets_;
    std::size_t              mask_{};
};

std::optional<Recipe> build_diff(std::span<const u8> stock, std::span<const u8> result) {
    const std::size_t n = result.size(), cap = recipe_insert_cap(n);
    const WindowTable table(stock);
    Recipe            recipe{EditKind::Diff, {}, {}, {}};
    std::size_t       pending = 0;   // the first result byte no op covers yet
    const auto        insert_until = [&](std::size_t end) {
        if (end > pending) {
            recipe.diff.push_back({true, recipe.inserts.size(), end - pending});
            recipe.inserts.insert(recipe.inserts.end(), result.begin() + static_cast<std::ptrdiff_t>(pending),
                                  result.begin() + static_cast<std::ptrdiff_t>(end));
        }
        return recipe.inserts.size() <= cap && recipe.diff.size() <= kRecipeOpsMax;
    };
    std::size_t p = 0;
    u64         h = 0;
    bool        hashed = false;
    while (p + kWindow <= n) {
        if (recipe.inserts.size() + (p - pending) > cap) return std::nullopt;
        if (!hashed) {
            h = window_hash(result.data() + p);
            hashed = true;
        }
        const std::optional<std::size_t> found = table.find(h);
        if (found && std::memcmp(stock.data() + *found, result.data() + p, kWindow) == 0) {
            std::size_t at = p, from = *found;
            while (at > pending && from > 0 && result[at - 1] == stock[from - 1]) {
                --at;
                --from;
            }
            std::size_t size = p - at + kWindow;
            while (at + size < n && from + size < stock.size() && result[at + size] == stock[from + size]) ++size;
            if (!insert_until(at)) return std::nullopt;
            recipe.diff.push_back({false, from, size});
            pending = p = at + size;
            hashed = false;
            continue;
        }
        if (p + kWindow < n) h = h * kStockFingerprintPrime - result[p] * kWindowPower + result[p + kWindow];
        ++p;
    }
    if (!insert_until(n)) return std::nullopt;
    return recipe;
}

constexpr u64 run_power() {
    u64 p = 1;
    for (std::size_t i = 0; i < kStructureRunBytes; ++i) p *= kStockFingerprintPrime;
    return p;
}
constexpr u64 kRunPower = run_power();

// visit(hash, offset) for every kStructureRunBytes-byte window in order, until it returns false.
template <class Visit>
void each_run(std::span<const u8> bytes, Visit&& visit) {
    if (bytes.size() < kStructureRunBytes) return;
    u64 h = 0;
    for (std::size_t k = 0; k < kStructureRunBytes; ++k) h = h * kStockFingerprintPrime + bytes[k];
    for (std::size_t at = 0;; ++at) {
        if (!visit(h, at) || at + kStructureRunBytes == bytes.size()) return;
        h = h * kStockFingerprintPrime - bytes[at] * kRunPower + bytes[at + kStructureRunBytes];
    }
}

bool padding_run(const u8* run) { return std::memcmp(run, run + 8, kStructureRunBytes - 8) == 0; }

// A set of hashes with false positives (about 6% at 16 bits per item), capped at 128 MiB.
class HashBits {
public:
    explicit HashBits(std::size_t items)
        : mask_(std::bit_ceil(std::clamp<std::size_t>(items * 16, std::size_t{1} << 12, std::size_t{1} << 30)) - 1), words_((mask_ >> 6) + 1) {}
    void set(u64 h) {
        const u64 bit = mix64(h) & mask_;
        words_[bit >> 6] |= u64{1} << (bit & 63);
    }
    bool test(u64 h) const {
        const u64 bit = mix64(h) & mask_;
        return (words_[bit >> 6] >> (bit & 63) & 1) != 0;
    }

private:
    u64              mask_;
    std::vector<u64> words_;
};

bool same_offset_share_too_high(std::span<const u8> stock, std::span<const u8> result) {
    const std::size_t n = std::min(stock.size(), result.size());
    std::size_t       equal = 0;
    for (std::size_t i = 0; i < n; ++i) equal += stock[i] == result[i] ? 1 : 0;
    return equal * kStructureSameOffsetDivisor > result.size();
}

// Exact: every non-padding window of `result` the stock's hash set may hold is confirmed against the stock bytes,
// in batches so the candidates stay bounded whatever the sizes.
bool shares_stock_run(std::span<const u8> stock, std::span<const u8> result) {
    if (stock.size() < kStructureRunBytes || result.size() < kStructureRunBytes) return false;
    HashBits in_stock(stock.size() - kStructureRunBytes + 1);
    each_run(stock, [&](u64 h, std::size_t) {
        in_stock.set(h);
        return true;
    });
    struct Candidate {
        u64         hash{};
        std::size_t at{};
    };
    constexpr std::size_t  kBatch = std::size_t{1} << 22;   // 64 MiB of candidates per pass over the stock
    std::vector<Candidate> batch;
    const auto by_hash = [](const Candidate& a, const Candidate& b) { return a.hash < b.hash; };
    const auto batch_in_stock = [&] {
        std::sort(batch.begin(), batch.end(), by_hash);
        HashBits in_batch(batch.size());
        for (const Candidate& c : batch) in_batch.set(c.hash);
        bool found = false;
        each_run(stock, [&](u64 h, std::size_t at) {
            if (!in_batch.test(h)) return true;
            const auto [first, last] = std::equal_range(batch.begin(), batch.end(), Candidate{h, 0}, by_hash);
            found = std::any_of(first, last, [&](const Candidate& c) {
                return std::memcmp(stock.data() + at, result.data() + c.at, kStructureRunBytes) == 0;
            });
            return !found;
        });
        batch.clear();
        return found;
    };
    bool found = false;
    each_run(result, [&](u64 h, std::size_t at) {
        if (!in_stock.test(h) || padding_run(result.data() + at)) return true;
        batch.push_back({h, at});
        found = batch.size() == kBatch && batch_in_stock();
        return !found;
    });
    return found || (!batch.empty() && batch_in_stock());
}

struct RawRange {
    std::size_t begin{}, end{};
};

// The raw-data ranges of a PE image's executable sections, as script_rekey reads them.
std::optional<std::vector<RawRange>> executable_ranges(std::span<const u8> pe) {
    constexpr u32 kExecute = 0x20000000u;   // IMAGE_SCN_MEM_EXECUTE
    if (pe.size() < 0x40 || pe[0] != 'M' || pe[1] != 'Z') return std::nullopt;
    const std::size_t nt = static_cast<std::size_t>(read_le(pe, 0x3C, 4));
    if (nt + 24 > pe.size() || std::memcmp(pe.data() + nt, "PE\0\0", 4) != 0) return std::nullopt;
    const std::size_t sections = static_cast<std::size_t>(read_le(pe, nt + 6, 2));
    const std::size_t table = nt + 24 + static_cast<std::size_t>(read_le(pe, nt + 20, 2));
    if (table + sections * 40 > pe.size()) return std::nullopt;
    std::vector<RawRange> out;
    for (std::size_t i = 0; i < sections; ++i) {
        const std::size_t s = table + i * 40;
        const std::size_t raw_size = static_cast<std::size_t>(read_le(pe, s + 16, 4));
        const std::size_t raw_pointer = static_cast<std::size_t>(read_le(pe, s + 20, 4));
        const u64         characteristics = read_le(pe, s + 36, 4);
        if (raw_pointer + raw_size > pe.size()) return std::nullopt;
        if ((characteristics & kExecute) != 0 && raw_size != 0) out.push_back({raw_pointer, raw_pointer + raw_size});
    }
    return out;
}

bool is_mov_imm64(std::span<const u8> pe, std::size_t imm) {
    return imm >= 2 && (pe[imm - 2] == 0x48 || pe[imm - 2] == 0x49) && pe[imm - 1] >= 0xB8 && pe[imm - 1] <= 0xBF;
}

Diagnostic rekey_refusal(std::string message, std::string_view subject) {
    return {Severity::Blocking, std::string(kFindingRekeySite), std::move(message), std::string(subject), {}};
}

}  // namespace

std::size_t recipe_insert_cap(std::size_t result_size) noexcept {
    return static_cast<std::size_t>(std::min<u64>(result_size / kRecipeInsertDivisor, kRecipeInsertMax));
}

std::size_t recipe_insert_bytes(const Recipe& recipe) noexcept {
    if (recipe.kind == EditKind::Diff) return recipe.inserts.size();
    std::size_t bytes = 0;
    for (const FieldEdit& e : recipe.fields) bytes += e.width;
    return bytes;
}

std::vector<u8> recipe_payload(const Recipe& recipe) {
    if (recipe.kind == EditKind::Diff) return recipe.inserts;
    std::vector<u8> out;
    out.reserve(recipe_insert_bytes(recipe));
    for (const FieldEdit& e : recipe.fields) {
        const std::size_t size = out.size();
        out.resize(size + e.width);
        std::memcpy(out.data() + size, &e.to, e.width);
    }
    return out;
}

std::optional<Recipe> build_recipe(std::span<const u8> stock, std::span<const u8> result) {
    if (mutant(WriterMutant::NoRecipe) || result.size() > kRecipeResultMax || stock.empty()) return std::nullopt;
    if (stock.size() == result.size()) {
        if (std::optional<std::vector<FieldEdit>> fields = build_fields(stock, result)) {
            Recipe recipe{EditKind::Fields, std::move(*fields), {}, {}};
            if (recipe_insert_bytes(recipe) > recipe_insert_cap(result.size())) return std::nullopt;
            return recipe;
        }
    }
    return build_diff(stock, result);
}

std::optional<std::vector<u8>> apply_field_edits(std::span<const u8> stock, std::span<const FieldEdit> edits) {
    std::vector<u8> out(stock.begin(), stock.end());
    std::size_t     next_free = 0;
    for (const FieldEdit& e : edits) {
        const bool width_ok = e.width == 1 || e.width == 2 || e.width == 4 || e.width == 8;
        if (!width_ok || e.at < next_free || e.at > out.size() || out.size() - e.at < e.width) return std::nullopt;
        std::memcpy(out.data() + e.at, &e.to, e.width);
        next_free = e.at + e.width;
    }
    return out;
}

std::optional<std::vector<u8>> apply_recipe(std::span<const u8> stock, const Recipe& recipe) {
    if (recipe.kind == EditKind::Fields) return apply_field_edits(stock, recipe.fields);
    std::vector<u8> out;
    for (const DiffOp& op : recipe.diff) {
        const std::span<const u8> source = op.insert ? std::span<const u8>(recipe.inserts) : stock;
        if (op.size == 0 || op.offset > source.size() || source.size() - op.offset < op.size) return std::nullopt;
        const auto first = source.begin() + static_cast<std::ptrdiff_t>(op.offset);
        out.insert(out.end(), first, first + static_cast<std::ptrdiff_t>(op.size));
    }
    return out;
}

ShipDecision classify_shipped(std::span<const u8> bytes, std::optional<std::span<const u8>> stock, const StockBlockFinder& find_stock_block,
                              std::size_t& map_insert_used) {
    if (bytes.size() < kStockBytesMinSize) return {ShipRoute::Authored, {}, std::nullopt, std::nullopt, false};
    const auto authored_unless_stock = [&](std::string_view code, bool over_cap) -> ShipDecision {
        if (!mutant(WriterMutant::UncheckedAuthored)) {
            if (const std::optional<u64> source = find_stock_block(bytes)) return {ShipRoute::Refused, code, source, std::nullopt, over_cap};
        }
        return {ShipRoute::Authored, {}, std::nullopt, std::nullopt, over_cap};
    };
    if (!stock) return authored_unless_stock(kFindingStockBlocks, false);
    if (std::optional<Recipe> recipe = build_recipe(*stock, bytes)) {
        const std::optional<std::vector<u8>> rebuilt = apply_recipe(*stock, *recipe);
        if (!rebuilt || !std::equal(rebuilt->begin(), rebuilt->end(), bytes.begin(), bytes.end())) {
            return {ShipRoute::Refused, kFindingRecipeVerify, std::nullopt, std::nullopt, false};
        }
        if (!mutant(WriterMutant::UncheckedPayload)) {
            if (const std::optional<u64> source = find_stock_block(recipe_payload(*recipe))) {
                return {ShipRoute::Refused, kFindingStockBlocks, source, std::nullopt, false};
            }
        }
        const std::size_t carried = recipe_insert_bytes(*recipe);
        if (carried <= kRecipeMapInsertMax - map_insert_used) {
            map_insert_used += carried;
            return {ShipRoute::Recipe, {}, std::nullopt, std::move(recipe), false};
        }
    }
    ShipDecision fallback = authored_unless_stock(kFindingRecipeCap, true);
    if (fallback.route == ShipRoute::Authored && !mutant(WriterMutant::UncheckedStructure) && keeps_stock_structure(*stock, bytes)) {
        fallback = {ShipRoute::Refused, kFindingRecipeCap, std::nullopt, std::nullopt, true, true};
    }
    return fallback;
}

bool keeps_stock_structure(std::span<const u8> stock, std::span<const u8> result) {
    return same_offset_share_too_high(stock, result) || shares_stock_run(stock, result);
}

std::string_view ship_route_name(ShipRoute route) noexcept {
    switch (route) {
        case ShipRoute::Authored: return "authored";
        case ShipRoute::Recipe: return "recipe";
        case ShipRoute::Refused: return "refused";
    }
    return "refused";
}

Result<std::vector<FieldEdit>> rekey_edits(std::span<const u8> stock_dll, std::span<const u8> rekeyed_dll, std::span<const u64> allowed_to,
                                           std::string_view subject) {
    const std::string who = "Script " + std::string(subject);
    if (stock_dll.size() != rekeyed_dll.size()) {
        return std::vector{rekey_refusal(who + " is a re-keyed copy of a game script but differs from it in size, so it is more than re-keyed constants.",
                                         subject)};
    }
    const std::optional<std::vector<RawRange>> code = executable_ranges(stock_dll);
    if (!code) return std::vector{rekey_refusal(who + ": the game script it re-keys is not a readable PE image.", subject)};
    const auto in_code = [&](std::size_t at) {
        return std::any_of(code->begin(), code->end(), [&](const RawRange& r) { return at >= r.begin && at + 8 <= r.end; });
    };
    std::vector<FieldEdit> edits;
    std::size_t            next_free = 0;   // past the last site, its 2-byte opcode included
    for (std::size_t i = 0; i < rekeyed_dll.size(); ++i) {
        if (stock_dll[i] == rekeyed_dll[i]) continue;
        std::optional<FieldEdit> site;
        for (std::size_t at = i >= 7 ? i - 7 : 0; at <= i && !site; ++at) {
            if (at < 2 || at - 2 < next_free || at + 8 > rekeyed_dll.size() || !in_code(at) || !is_mov_imm64(stock_dll, at)) continue;
            const u64 to = read_le(rekeyed_dll, at, 8);
            if (std::binary_search(allowed_to.begin(), allowed_to.end(), to)) site = FieldEdit{at, 8, to};
        }
        if (!site) {
            return std::vector{rekey_refusal(who + " changes its game script at byte " + std::to_string(i) +
                                                 ", which is not the constant of a mov r64, imm64 in its code naming this map's level or one "
                                                 "of its own files. Only those constants may be re-keyed.",
                                             subject)};
        }
        edits.push_back(*site);
        next_free = site->at + 8;
        i = next_free - 1;
    }
    const std::optional<std::vector<u8>> rebuilt = apply_field_edits(stock_dll, edits);
    if (!rebuilt || !std::equal(rebuilt->begin(), rebuilt->end(), rekeyed_dll.begin(), rekeyed_dll.end())) {
        return std::vector{rekey_refusal(who + ": its re-key edits do not rebuild it from the game script.", subject)};
    }
    if (mutant(WriterMutant::RekeyDropEdit) && !edits.empty()) edits.pop_back();
    return edits;
}

bool is_png_container(std::span<const u8> b) {
    static constexpr u8 kSignature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    if (b.size() < 8 + 25 + 12 || std::memcmp(b.data(), kSignature, 8) != 0) return false;
    std::size_t at    = 8;
    bool        first = true;
    while (b.size() - at >= 12) {
        const u32              length = u32(b[at]) << 24 | u32(b[at + 1]) << 16 | u32(b[at + 2]) << 8 | b[at + 3];
        const std::string_view type(reinterpret_cast<const char*>(&b[at + 4]), 4);
        if (length > b.size() - at - 12) return false;
        if (first && (type != "IHDR" || length != 13)) return false;
        first = false;
        at += 12 + std::size_t(length);
        if (type == "IEND") return length == 0 && at == b.size();
    }
    return false;
}

}  // namespace echo::nevrmap
