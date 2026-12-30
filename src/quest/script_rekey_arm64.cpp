#include <echo/quest/script_rekey_arm64.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <iterator>
#include <string>

namespace echo::quest {
namespace {

constexpr std::size_t kNowhere = ~std::size_t{0};

Diagnostic refuse(std::string_view subject, std::string why) {
    return {Severity::Blocking, "QUEST.SCRIPT.REKEY", std::move(why), std::string(subject), std::nullopt};
}

template <class T>
std::optional<T> read(std::span<const u8> b, u64 at) {
    if (at > b.size() || b.size() - at < sizeof(T)) return std::nullopt;
    T v;
    std::memcpy(&v, b.data() + at, sizeof v);
    return v;
}

struct FileRange { std::size_t begin{}, end{}; };
enum class SectionUse { Code, Constants };

// The file ranges of the module's code, or of the data it can only read.
std::vector<FileRange> section_ranges(std::span<const u8> elf, SectionUse use) {
    std::vector<FileRange> out;
    const auto table = read<u64>(elf, 0x28);
    const auto count = read<u16>(elf, 0x3c);
    if (!table || !count) return out;
    for (u64 i = 0; i < *count; ++i) {
        const u64  at = *table + i * 64;
        const auto type = read<u32>(elf, at + 4);
        const auto flags = read<u64>(elf, at + 8), offset = read<u64>(elf, at + 24), size = read<u64>(elf, at + 32);
        if (!type || !flags || !offset || !size) return {};
        constexpr u32 kProgbits = 1;
        constexpr u64 kWritable = 1, kLoaded = 2, kExecutable = 4;
        const u64 wanted = use == SectionUse::Code ? kLoaded | kExecutable : kLoaded;
        if (*type != kProgbits || (*flags & (kWritable | kLoaded | kExecutable)) != wanted) continue;
        if (*offset > elf.size() || *size > elf.size() - *offset) return {};
        out.push_back({static_cast<std::size_t>(*offset), static_cast<std::size_t>(*offset + *size)});
    }
    return out;
}

// The value of a logical immediate (ORR xd, xzr, #imm), as the Arm manual's DecodeBitMasks gives it.
std::optional<u64> bitmask_immediate(u32 w) {
    const u32 n = (w >> 22) & 1, immr = (w >> 16) & 63, imms = (w >> 10) & 63;
    const u32 length_bits = (n << 6) | (~imms & 63);
    if (length_bits < 2) return std::nullopt;
    const u32 size = 1u << (std::bit_width(length_bits) - 1);
    const u32 ones = (imms & (size - 1)) + 1, rotate = immr & (size - 1);
    if (ones == size) return std::nullopt;
    const u64 mask = size == 64 ? ~u64{0} : (u64{1} << size) - 1;
    u64 element = (u64{1} << ones) - 1;
    if (rotate != 0) element = ((element >> rotate) | (element << (size - rotate))) & mask;
    for (u32 filled = size; filled < 64; filled *= 2) element |= element << filled;
    return element;
}

// One register's constant and, per 16-bit half, the instruction that set it (kNowhere: implied by the first one).
struct Chain {
    bool                       known{};
    bool                       spent{};    // already read as one of the hashes searched for
    bool                       copied{};   // another register was copied from it
    u64                        value{};
    std::array<std::size_t, 4> set_at{kNowhere, kNowhere, kNowhere, kNowhere};
};

struct Use {
    std::size_t                rename{};
    std::array<std::size_t, 4> set_at{};
    u64                        value{};
};

struct Scan {
    std::vector<Use> uses;
    bool             entangled{};   // a hash shares instructions with another constant
};

bool is_move_wide(u32 w) { return (w & 0x1f800000) == 0x12800000 && ((w >> 29) & 3) != 1; }

// Move-wide chains are followed in file order: a compiler builds each one from its own first move.
Scan scan_code(std::span<const u8> elf, std::span<const FileRange> code, std::span<const u64> hashes) {
    Scan out;
    for (const FileRange& range : code) {
        std::array<Chain, 32> regs{};
        for (std::size_t at = range.begin; at + 4 <= range.end; at += 4) {
            const u32 w = *read<u32>(elf, at);
            const u32 rd = w & 31;
            const bool wide = (w >> 31) != 0;
            if (is_move_wide(w)) {
                const u32 half = (w >> 21) & 3, form = (w >> 29) & 3;   // form 0 MOVN, 2 MOVZ, 3 MOVK
                const u64 imm = u64{(w >> 5) & 0xffff} << (16 * half);
                if (form == 3) {
                    Chain& c = regs[rd];
                    if (!c.known) continue;
                    out.entangled |= c.spent;
                    c.spent = false;
                    c.value = (c.value & ~(u64{0xffff} << (16 * half))) | imm;
                    c.set_at[half] = at;
                } else {
                    regs[rd] = {};
                    regs[rd].known = true;
                    regs[rd].value = form == 0 ? ~imm : imm;
                    regs[rd].set_at[half] = at;
                }
                if (!wide) regs[rd].value &= 0xffffffffu;
            } else if ((w & 0xff8003e0) == 0xb20003e0) {   // orr xd, xzr, #bitmask
                const std::optional<u64> value = bitmask_immediate(w);
                regs[rd] = {};
                regs[rd].known = value.has_value();
                regs[rd].value = value.value_or(0);
            } else if ((w & 0xffe0ffe0) == 0xaa0003e0) {   // mov xd, xm
                Chain& from = regs[(w >> 16) & 31];
                from.copied = true;
                regs[rd] = from;
                continue;
            } else {
                continue;
            }
            Chain& c = regs[rd];
            const auto hit = c.known ? std::ranges::find(hashes, c.value) : hashes.end();
            if (hit == hashes.end()) continue;
            out.entangled |= c.copied;
            c.spent = true;
            out.uses.push_back({static_cast<std::size_t>(hit - hashes.begin()), c.set_at, c.value});
        }
    }
    return out;
}

// Where the 8 bytes of `hash` sit in the file. beaac7bfb1ce12bd compares the combat levels two at a time against a
// constant table that holds nothing but their names.
std::vector<std::size_t> stored_at(std::span<const u8> elf, u64 hash) {
    std::array<u8, 8> needle;
    std::memcpy(needle.data(), &hash, needle.size());
    std::vector<std::size_t> out;
    for (auto at = std::search(elf.begin(), elf.end(), needle.begin(), needle.end()); at != elf.end();
         at = std::search(at + 1, elf.end(), needle.begin(), needle.end()))
        out.push_back(static_cast<std::size_t>(at - elf.begin()));
    return out;
}

bool is_table_entry(std::span<const FileRange> constants, std::size_t at) {
    return at % 8 == 0 && std::ranges::any_of(constants, [&](const FileRange& r) { return at >= r.begin && at + 8 <= r.end; });
}

std::vector<u64> old_hashes(std::span<const std::pair<u64, u64>> renames) {
    std::vector<u64> out;
    for (const auto& [from, to] : renames) out.push_back(from);
    return out;
}

std::vector<u64> new_hashes(std::span<const std::pair<u64, u64>> renames) {
    std::vector<u64> out;
    for (const auto& [from, to] : renames) out.push_back(to);
    return out;
}

}  // namespace

std::optional<HashRenames> renamed_immediates(std::span<const u8> stock, std::span<const u8> shipped) {
    if (stock.size() != shipped.size()) return std::nullopt;
    HashRenames out;
    for (std::size_t at = 0; at < stock.size(); ++at) {
        if (stock[at] == shipped[at]) continue;
        // The first differing byte lies in the 8 immediate bytes of a `mov r64, imm64` (REX.W B8+r).
        std::optional<std::size_t> immediate;
        for (std::size_t back = 0; back < 8 && at >= back + 2 && !immediate; ++back) {
            const std::size_t start = at - back;
            if ((stock[start - 2] == 0x48 || stock[start - 2] == 0x49) && (stock[start - 1] & 0xf8) == 0xb8) immediate = start;
        }
        if (!immediate) return std::nullopt;
        const auto from = read<u64>(stock, *immediate), to = read<u64>(shipped, *immediate);
        if (!from || !to) return std::nullopt;
        const auto known = std::ranges::find(out, *from, &std::pair<u64, u64>::first);
        if (known == out.end()) out.emplace_back(*from, *to);
        else if (known->second != *to) return std::nullopt;
        at = *immediate + 7;
    }
    return out;
}

Result<std::vector<u8>> rekey_arm64(std::vector<u8> elf, std::span<const std::pair<u64, u64>> renames, std::string_view subject) {
    const std::vector<FileRange> code = section_ranges(elf, SectionUse::Code), constants = section_ranges(elf, SectionUse::Constants);
    if (code.empty()) return std::vector{refuse(subject, "the Quest module's code could not be found")};
    std::vector<u8> out = elf;
    std::vector<u8> found(renames.size(), 0);
    for (std::size_t r = 0; r < renames.size(); ++r) {
        for (const std::size_t at : stored_at(elf, renames[r].first)) {
            if (!is_table_entry(constants, at)) return std::vector{refuse(subject, "the Quest module keeps the level's name where the editor cannot change it")};
            std::memcpy(out.data() + at, &renames[r].second, 8);
            found[r] = 1;
        }
    }
    const Scan scan = scan_code(elf, code, old_hashes(renames));
    if (scan.entangled) return std::vector{refuse(subject, "the Quest module builds the level's name together with another value")};
    for (const Use& use : scan.uses) found[use.rename] = 1;
    if (std::ranges::find(found, u8{0}) != found.end())
        return std::vector{refuse(subject, "the Quest module does not name the level the way the PC one does")};
    for (const Use& use : scan.uses) {
        const u64 to = renames[use.rename].second;
        for (u32 half = 0; half < 4; ++half) {
            const u32 wanted = static_cast<u32>(to >> (16 * half)) & 0xffff;
            if (use.set_at[half] == kNowhere) {
                if (((use.value >> (16 * half)) & 0xffff) != wanted)
                    return std::vector{refuse(subject, "the Quest module has no room for this map name; another name may work")};
                continue;
            }
            u32 w = *read<u32>(elf, use.set_at[half]);
            const bool inverted = ((w >> 29) & 3) == 0;
            w = (w & ~(0xffffu << 5)) | ((inverted ? ~wanted & 0xffff : wanted) << 5);
            std::memcpy(out.data() + use.set_at[half], &w, sizeof w);
        }
    }
    if (Status ok = check_rekeyed_arm64(elf, out, renames, subject); !ok.ok())
        return std::vector<Diagnostic>(ok.diagnostics().begin(), ok.diagnostics().end());
    return out;
}

Status check_rekeyed_arm64(std::span<const u8> before, std::span<const u8> after, std::span<const std::pair<u64, u64>> renames,
                           std::string_view subject) {
    const auto wrong = [&](std::string why) { return Status(std::vector{refuse(subject, std::move(why))}); };
    if (before.size() != after.size()) return wrong("the renamed Quest module changed size");
    const std::vector<FileRange> code = section_ranges(before, SectionUse::Code);
    const std::vector<u64>       from = old_hashes(renames), to = new_hashes(renames);
    const Scan was = scan_code(before, code, from), left = scan_code(after, code, from), now = scan_code(after, code, to);
    std::vector<std::size_t> entries;
    for (const u64 hash : from) {
        std::ranges::copy(stored_at(before, hash), std::back_inserter(entries));
        if (!stored_at(after, hash).empty()) return wrong("the renamed Quest module still names the old level");
    }
    if (!left.uses.empty()) return wrong("the renamed Quest module still names the old level");
    for (const Use& use : was.uses) {
        const bool renamed = std::ranges::any_of(now.uses, [&](const Use& n) { return to[n.rename] == to[use.rename] && n.set_at == use.set_at; });
        if (!renamed) return wrong("the renamed Quest module does not name the new level everywhere");
    }
    for (std::size_t at = 0; at < before.size(); ++at) {
        if (before[at] == after[at]) continue;
        const bool planned = std::ranges::any_of(entries, [&](std::size_t entry) { return at >= entry && at < entry + 8; }) ||
                             std::ranges::any_of(was.uses, [&](const Use& use) {
            return std::ranges::any_of(use.set_at, [&](std::size_t set) { return set != kNowhere && at >= set && at < set + 4; });
        });
        if (!planned) return wrong("the renamed Quest module changed outside the level's name");
    }
    return {};
}

}  // namespace echo::quest
