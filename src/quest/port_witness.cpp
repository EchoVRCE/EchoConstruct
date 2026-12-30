#include "port_witness.hpp"
#include "export_context_internal.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string_view>

namespace echo::quest::detail {
namespace {

constexpr std::size_t kResourceHeader = 20;   // 16-byte module id, u32 ELF size
constexpr u32 kShtSymtab = 2, kShtNobits = 8, kShtDynsym = 11;
constexpr u64 kShfExec = 4;
constexpr u16 kEmAarch64 = 183;

template <class T>
std::optional<T> load(std::span<const u8> b, u64 at) {
    if (at > b.size() || sizeof(T) > b.size() - at) return std::nullopt;
    T v;
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

struct Section { u32 type{}; u64 flags{}, addr{}, offset{}, size{}; u32 link{}; };

class Elf {
public:
    static std::optional<Elf> open(std::span<const u8> b) {
        if (b.size() < 64 || std::memcmp(b.data(), "\x7f" "ELF\x02\x01", 6) != 0 || load<u16>(b, 0x12) != kEmAarch64) return std::nullopt;
        const u64 shoff = *load<u64>(b, 0x28);
        const u16 entsize = *load<u16>(b, 0x3a), count = *load<u16>(b, 0x3c);
        if (entsize != 64) return std::nullopt;
        Elf elf(b);
        for (u16 i = 0; i < count; ++i) {
            const u64 at = shoff + u64{i} * 64;
            if (!load<u64>(b, at + 56)) return std::nullopt;
            Section s{*load<u32>(b, at + 4), *load<u64>(b, at + 8), *load<u64>(b, at + 16), *load<u64>(b, at + 24),
                      *load<u64>(b, at + 32), *load<u32>(b, at + 40)};
            if (s.type != kShtNobits && (s.offset > b.size() || s.size > b.size() - s.offset)) return std::nullopt;
            elf.sections_.push_back(s);
        }
        return elf;
    }

    std::span<const Section> sections() const { return sections_; }
    std::span<const u8> bytes(const Section& s) const { return s.type == kShtNobits ? std::span<const u8>{} : b_.subspan(s.offset, s.size); }

    // The file bytes from `vaddr` to the end of its section; `exec` picks code sections or data sections.
    std::span<const u8> at(u64 vaddr, bool exec) const {
        for (const Section& s : sections_) {
            if (s.type == kShtNobits || s.addr == 0 || vaddr < s.addr || vaddr - s.addr >= s.size) continue;
            if (((s.flags & kShfExec) != 0) != exec) continue;
            return bytes(s).subspan(vaddr - s.addr);
        }
        return {};
    }

    std::optional<std::string> port_string(u64 vaddr) const {
        const std::span<const u8> b = at(vaddr, false);
        const auto end = std::find(b.begin(), b.end(), u8{0});
        const std::size_t n = static_cast<std::size_t>(end - b.begin());
        if (end == b.end() || n == 0 || n > 255) return std::nullopt;
        if (!std::all_of(b.begin(), end, [](u8 c) { return c >= 0x20 && c < 0x7f; })) return std::nullopt;
        return std::string(reinterpret_cast<const char*>(b.data()), n);
    }

private:
    explicit Elf(std::span<const u8> b) : b_(b) {}
    std::span<const u8>  b_;
    std::vector<Section> sections_;
};

// `_ZN<n><CLASS>4BindE...`: a static member `Bind` of a class at namespace scope.
bool is_bind_symbol(std::string_view m) {
    if (!m.starts_with("_ZN")) return false;
    std::size_t i = 3, n = 0;
    while (i < m.size() && m[i] >= '0' && m[i] <= '9' && n < 4096) n = n * 10 + static_cast<std::size_t>(m[i++] - '0');
    return n > 0 && i + n <= m.size() && m.substr(i + n).starts_with("4BindE");
}

i64 sign_extend(u32 v, int bits) { return static_cast<i64>(static_cast<u64>(v) << (64 - bits)) >> (64 - bits); }

// What one Bind body leaves in x0/x1 at each indirect call. Registers and spill slots (sp- and x29-based, the -O0
// shape the stock modules have) hold a value only while nothing unknown has overwritten them.
class BindDecoder {
public:
    BindDecoder(const Elf& elf, bool track_slots) : elf_(elf), track_slots_(track_slots) {}

    void run(u64 vaddr, std::span<const u8> code) {
        for (std::size_t i = 0; i + 4 <= code.size(); i += 4) {
            u32 w;
            std::memcpy(&w, code.data() + i, 4);
            step(vaddr + i, w);
        }
    }

    std::set<u64>                          typehashes;   // every known x0 at an indirect call
    std::vector<std::pair<u64, std::string>> ports;      // (x0, the string x1 points to)

private:
    using Slots = std::map<i64, u64>;

    void set(u32 r, std::optional<u64> v) {
        if (r == 29) slots_[1].clear();
        if (r < 31) x_[r] = v;
    }
    Slots* base(u32 rn) { return !track_slots_ ? nullptr : rn == 31 ? &slots_[0] : rn == 29 ? &slots_[1] : nullptr; }
    void moved(u32 rn) {
        if (rn == 31) slots_[0].clear();
        else set(rn, std::nullopt);
    }
    static void erase(Slots& s, i64 off, i64 size) {
        for (auto it = s.lower_bound(off - 7); it != s.end() && it->first < off + size;) it = s.erase(it);
    }
    void clobber_call() {
        for (u32 r = 0; r <= 18; ++r) x_[r].reset();
        x_[30].reset();
    }

    void store(Slots* s, i64 off, i64 size, u32 rt, bool gpr64) {
        if (s == nullptr) return;
        erase(*s, off, size);
        if (gpr64 && rt < 31 && x_[rt]) (*s)[off] = *x_[rt];
        if (gpr64 && rt == 31) (*s)[off] = 0;   // xzr
    }
    std::optional<u64> slot(Slots* s, i64 off) const {
        if (s == nullptr) return std::nullopt;
        const auto it = s->find(off);
        return it == s->end() ? std::nullopt : std::optional<u64>(it->second);
    }

    void pair(u32 w) {
        const bool v = (w >> 26) & 1, is_load = (w >> 22) & 1;
        const u32  opc = w >> 30, idx = (w >> 23) & 3, rt = w & 31, rt2 = (w >> 10) & 31, rn = (w >> 5) & 31;
        const i64  size = v ? (4 << opc) : (opc == 2 ? 8 : 4);
        const i64  off = idx == 1 ? 0 : sign_extend((w >> 15) & 0x7f, 7) * size;
        Slots*     s = base(rn);
        const bool gpr64 = !v && opc == 2;
        if (is_load) {
            if (!v) {
                set(rt, gpr64 ? slot(s, off) : std::nullopt);
                set(rt2, gpr64 ? slot(s, off + 8) : std::nullopt);
            }
        } else {
            store(s, off, size, rt, gpr64);
            store(s, off + size, size, rt2, gpr64);
        }
        if (idx == 1 || idx == 3) moved(rn);
    }

    void single(u32 w, i64 off, bool writeback) {
        const bool v = (w >> 26) & 1;
        const u32  size_bits = w >> 30, opc = (w >> 22) & 3, rt = w & 31, rn = (w >> 5) & 31;
        Slots*     s = base(rn);
        if (v) {
            if ((opc & 1) == 0) store(s, off, (opc & 2) ? 16 : i64{1} << size_bits, rt, false);
        } else if (opc == 0) {
            store(s, off, i64{1} << size_bits, rt, size_bits == 3);
        } else {
            set(rt, size_bits == 3 && opc == 1 ? slot(s, off) : std::nullopt);
        }
        if (writeback) moved(rn);
    }

    void step(u64 pc, u32 w) {
        const u32 rd = w & 31, rn = (w >> 5) & 31;
        if ((w & 0xff800000) == 0xd2800000) {   // movz x
            set(rd, u64{(w >> 5) & 0xffff} << (((w >> 21) & 3) * 16));
        } else if ((w & 0xff800000) == 0x92800000) {   // movn x
            set(rd, ~(u64{(w >> 5) & 0xffff} << (((w >> 21) & 3) * 16)));
        } else if ((w & 0xff800000) == 0xf2800000) {   // movk x
            const u32 shift = ((w >> 21) & 3) * 16;
            if (rd < 31 && x_[rd]) set(rd, (*x_[rd] & ~(u64{0xffff} << shift)) | (u64{(w >> 5) & 0xffff} << shift));
        } else if ((w & 0x9f000000) == 0x90000000) {   // adrp
            const u32 imm = ((w >> 29) & 3) | (((w >> 5) & 0x7ffff) << 2);
            set(rd, (pc & ~u64{0xfff}) + static_cast<u64>(sign_extend(imm, 21) << 12));
        } else if ((w & 0xff800000) == 0x91000000) {   // add x, imm
            const u64 imm = u64{(w >> 10) & 0xfff} << (((w >> 22) & 1) ? 12 : 0);
            if (rd == 31) slots_[0].clear();
            else set(rd, rn < 31 && x_[rn] ? std::optional<u64>(*x_[rn] + imm) : std::nullopt);
        } else if ((w & 0xffe0ffe0) == 0xaa0003e0) {   // mov x, x
            const u32 rm = (w >> 16) & 31;
            set(rd, rm == 31 ? std::optional<u64>(0) : x_[rm]);
        } else if ((w & 0xfffffc1f) == 0xd63f0000 || (w & 0xfffffc1f) == 0xd61f0000) {   // blr, br
            if (x_[0]) {
                typehashes.insert(*x_[0]);
                if (x_[1])
                    if (std::optional<std::string> name = elf_.port_string(*x_[1])) ports.emplace_back(*x_[0], std::move(*name));
            }
            clobber_call();
        } else if ((w & 0xfc000000) == 0x94000000) {   // bl
            clobber_call();
        } else if ((w & 0x0a000000) == 0x08000000) {   // loads and stores
            if ((w & 0x3a000000) == 0x28000000) {
                pair(w);
            } else if ((w & 0x3b000000) == 0x39000000) {   // unsigned offset
                const u32 size_bits = w >> 30, opc = (w >> 22) & 3;
                const i64 scale = ((w >> 26) & 1) && (opc & 2) ? 16 : i64{1} << size_bits;
                single(w, static_cast<i64>((w >> 10) & 0xfff) * scale, false);
            } else if ((w & 0x3b200000) == 0x38000000) {   // unscaled, pre-, post-index
                const u32 idx = (w >> 10) & 3;
                single(w, idx == 1 ? 0 : sign_extend((w >> 12) & 0x1ff, 9), idx == 1 || idx == 3);
            } else if ((w & 0x3b200c00) == 0x38200800) {   // register offset: the address is not known
                if (Slots* s = base(rn); s != nullptr && ((w >> 22) & 1) == 0) s->clear();
                if (((w >> 26) & 1) == 0 && ((w >> 22) & 3) != 0) set(rd, std::nullopt);
            } else {   // literal loads, exclusives, atomics
                set(rd, std::nullopt);
                set((w >> 16) & 31, std::nullopt);
                if (Slots* s = base(rn)) s->clear();
            }
        } else {
            if ((w & 0x1f000000) == 0x11000000 && rd == 31) slots_[0].clear();   // add/sub imm to sp
            if ((w & 0x1f200000) == 0x0b200000 && rd == 31) slots_[0].clear();   // add/sub extended to sp
            set(rd, std::nullopt);
        }
    }

    const Elf&                           elf_;
    bool                                 track_slots_;
    std::array<std::optional<u64>, 31>   x_{};
    std::array<Slots, 2>                 slots_;   // sp, x29
};

}  // namespace

void witness_bind_ports(std::span<const u8> module_resource, PortWitness& out) {
    const std::optional<u32> elf_size = load<u32>(module_resource, 16);
    if (!elf_size || *elf_size > module_resource.size() - kResourceHeader) return;
    const std::optional<Elf> elf = Elf::open(module_resource.subspan(kResourceHeader, *elf_size));
    if (!elf) return;
    const bool track_slots = !context_switches().witness_ignores_spills;
    const std::span<const Section> sections = elf->sections();
    for (const Section& symtab : sections) {
        if (symtab.type != kShtDynsym && symtab.type != kShtSymtab) continue;
        if (symtab.link >= sections.size()) continue;
        const std::span<const u8> syms = elf->bytes(symtab), names = elf->bytes(sections[symtab.link]);
        for (std::size_t at = 0; at + 24 <= syms.size(); at += 24) {
            const u32 name = *load<u32>(syms, at);
            const u8  info = syms[at + 4];
            const u64 value = *load<u64>(syms, at + 8), size = *load<u64>(syms, at + 16);
            if ((info & 0xf) != 2 || size == 0 || name >= names.size()) continue;   // STT_FUNC
            const auto* text = reinterpret_cast<const char*>(names.data() + name);
            if (!is_bind_symbol(std::string_view(text, strnlen(text, names.size() - name)))) continue;
            const std::span<const u8> code = elf->at(value, true);
            if (code.size() < size) continue;
            BindDecoder bind(*elf, track_slots);
            bind.run(value, code.first(size));
            if (bind.typehashes.size() != 1 || *bind.typehashes.begin() == 0) continue;
            std::vector<std::string>& ports = out[*bind.typehashes.begin()];
            for (auto& [hash, port] : bind.ports) ports.push_back(std::move(port));
        }
    }
}

void finish_witness(PortWitness& witness) {
    for (auto& [hash, ports] : witness) {
        std::ranges::sort(ports);
        ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
    }
}

}  // namespace echo::quest::detail
