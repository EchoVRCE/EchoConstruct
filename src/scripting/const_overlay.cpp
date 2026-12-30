#include <echo/scripting/const_overlay.hpp>

#include <echo/scripting/pe_section_writer.hpp>

#include <algorithm>
#include <cstring>
#include <map>
#include <optional>
#include <unordered_map>

namespace echo::script {
namespace {

Diagnostic block(std::string code, std::string subject, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = std::move(subject);
    d.message = std::move(message);
    return d;
}

u64 read_le(std::span<const u8> b, std::size_t at, u32 width) {
    u64 v = 0;
    std::memcpy(&v, b.data() + at, width);
    return v;
}

// Enough of x86-64 to find the immediate or the RIP-relative disp32 of the move forms MSVC stores
// script constants with. Anything else decodes to nullopt and the site refuses.
struct Insn {
    u32  len{};
    u8   rex{};
    bool p66{}, pf2{}, pf3{};
    u16  op{};          // 0x0Fxx for two-byte opcodes
    bool has_modrm{};
    u8   mod{}, reg{}, rm{};
    bool rip{};
    u32  disp_at{};     // offset of the disp32 inside the instruction, when `rip`
    u32  imm_at{};
    u8   imm_size{};
    bool rex_w() const { return (rex & 8) != 0; }
    u8   reg_full() const { return static_cast<u8>(reg | ((rex & 4) << 1)); }
};

bool one_byte_has_modrm(u8 op) {
    if (op < 0x40) return (op & 7) < 4;
    return op == 0x63 || op == 0x69 || op == 0x6B || (op >= 0x80 && op <= 0x8F) || op == 0xC0 || op == 0xC1 ||
           op == 0xC6 || op == 0xC7 || (op >= 0xD0 && op <= 0xD3) || op == 0xF6 || op == 0xF7 || op == 0xFE ||
           op == 0xFF;
}

std::optional<Insn> decode(std::span<const u8> b, std::size_t at) {
    Insn x;
    std::size_t p = at;
    const auto more = [&](std::size_t n) { return p + n <= b.size() && p + n - at <= 15; };
    while (more(1)) {
        const u8 c = b[p];
        if (c == 0x66) x.p66 = true;
        else if (c == 0xF2) x.pf2 = true;
        else if (c == 0xF3) x.pf3 = true;
        else if (c != 0x2E && c != 0x3E && c != 0x26 && c != 0x36 && c != 0x64 && c != 0x65 && c != 0xF0) break;
        ++p;
    }
    if (more(1) && (b[p] & 0xF0) == 0x40) x.rex = b[p++];
    if (!more(1)) return std::nullopt;
    u8 op = b[p++];
    if (op == 0x0F) {
        if (!more(1)) return std::nullopt;
        op = b[p++];
        x.op = static_cast<u16>(0x0F00 | op);
        if (op == 0x38 || op == 0x3A) {
            if (!more(1)) return std::nullopt;
            ++p;
            x.imm_size = op == 0x3A ? 1 : 0;
            x.has_modrm = true;
        } else if (op >= 0x80 && op <= 0x8F) {
            x.imm_size = 4;
        } else if (op == 0x05 || op == 0x0B || op == 0x31 || op == 0xA2) {
        } else {
            x.has_modrm = true;
            if (op == 0x70 || op == 0x71 || op == 0x72 || op == 0x73 || op == 0xBA || op == 0xC2 || op == 0xC4 ||
                op == 0xC5 || op == 0xC6)
                x.imm_size = 1;
        }
    } else {
        x.op = op;
        if (op >= 0xB8 && op <= 0xBF) {
            x.imm_size = x.rex_w() ? 8 : 4;
        } else if (one_byte_has_modrm(op)) {
            x.has_modrm = true;
            if (op == 0x6B || op == 0x80 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) x.imm_size = 1;
            if (op == 0x69 || op == 0x81 || op == 0xC7) x.imm_size = x.p66 ? 2 : 4;
        } else {
            return std::nullopt;
        }
    }
    if (x.has_modrm) {
        if (!more(1)) return std::nullopt;
        const u8 m = b[p++];
        x.mod = m >> 6;
        x.reg = (m >> 3) & 7;
        x.rm = m & 7;
        if ((x.op == 0xF6 || x.op == 0xF7) && x.reg == 0) x.imm_size = x.op == 0xF6 ? 1 : (x.p66 ? 2 : 4);
        u32 disp = x.mod == 1 ? 1 : x.mod == 2 ? 4 : 0;
        if (x.mod != 3 && x.rm == 4) {
            if (!more(1)) return std::nullopt;
            const u8 sib = b[p++];
            if (x.mod == 0 && (sib & 7) == 5) disp = 4;
        } else if (x.mod == 0 && x.rm == 5) {
            x.rip = true;
            disp = 4;
            x.disp_at = static_cast<u32>(p - at);
        }
        if (!more(disp)) return std::nullopt;
        p += disp;
    }
    x.imm_at = static_cast<u32>(p - at);
    if (!more(x.imm_size)) return std::nullopt;
    p += x.imm_size;
    x.len = static_cast<u32>(p - at);
    return x;
}

// Bytes an xmm/gpr load from memory reads, or 0 when `x` is not one of the plain loads.
u8 load_width(const Insn& x) {
    switch (x.op) {
    case 0x8B: return x.rex_w() ? 8 : 4;
    case 0x0F10: return x.pf3 ? 4 : x.pf2 ? 8 : 16;
    case 0x0F28: return 16;
    case 0x0F6F: return (x.p66 || x.pf3) ? 16 : 0;
    case 0x0F7E: return x.pf3 ? 8 : 0;
    case 0x0F6E: return x.p66 ? (x.rex_w() ? 8 : 4) : 0;
    default: return 0;
    }
}

bool is_reg_store(const Insn& x) {
    if (x.mod == 3) return false;
    switch (x.op) {
    case 0x88: case 0x89: case 0x0F11: case 0x0F29: case 0x0F7F: case 0x0FD6: return true;
    case 0x0F7E: return x.p66;
    default: return false;
    }
}
bool is_xmm_op(u16 op) { return op >= 0x0F00; }

struct Image {
    std::span<const u8>    bytes;
    std::vector<PeSectionHeader> sections;
    std::optional<std::span<const u8>> at_rva(u32 rva, u32 n) const {
        const auto off = pe_rva_to_offset(sections, rva);
        const auto last = n == 0 ? off : pe_rva_to_offset(sections, rva + n - 1);
        if (!off || !last || *last - *off != (n == 0 ? 0 : n - 1)) return std::nullopt;
        return bytes.subspan(*off, n);
    }
    std::optional<Insn> decode_at(u32 rva) const {
        const auto off = pe_rva_to_offset(sections, rva);
        if (!off) return std::nullopt;
        return decode(bytes, *off);
    }
};

// RIP-relative targets of every disp32 behind a mod=00 rm=101 ModRM byte in executable sections, as a
// count per target RVA. Over-counts a stray byte pattern rather than missing a real reference.
std::unordered_map<u32, u32> rip_targets(const Image& img) {
    std::unordered_map<u32, u32> out;
    for (const PeSectionHeader& s : img.sections) {
        if (!s.executable() || s.raw_size < 5) continue;
        for (u32 i = 1; i + 4 <= s.raw_size; ++i) {
            if ((img.bytes[s.raw_offset + i - 1] & 0xC7) != 0x05) continue;
            const i32 disp = static_cast<i32>(read_le(img.bytes, s.raw_offset + i, 4));
            ++out[static_cast<u32>(static_cast<i64>(s.virtual_address) + i + 4 + disp)];
        }
    }
    return out;
}

std::string_view port_base(std::string_view port) { return port.substr(0, port.find('.')); }

// Bytes before the store searched for the instruction that formed its value. A pooled load can sit far ahead of
// its store (MSVC hoists it above unrelated setup); the lifted address must fall inside the load, so the wider
// window cannot match a stranger. A small immediate such as 0 or 1 can, so that window stays short.
constexpr u32 kImmBackSearch  = 96;
constexpr u32 kLoadBackSearch = 1024;

ConstSite locate_one(const Image& img, const LiftedConstant& c, const std::unordered_map<u32, u32>& targets) {
    ConstSite site;
    const auto refuse = [&](std::string why) {
        site.kind = ConstSiteKind::Unresolved;
        site.why_not = "SCR.PATCH.SITE_FORM " + c.dst_node + "." + c.dst_port + ": " + why;
        return site;
    };
    const auto store = img.decode_at(c.store_rva);
    if (!store) return refuse("the store instruction does not decode");
    const auto store_off = *pe_rva_to_offset(img.sections, c.store_rva);

    if (!c.is_rdata && (store->op == 0xC7 || store->op == 0xC6) && store->mod != 3) {
        const bool sx = store->op == 0xC7 && store->rex_w();
        u64 imm = read_le(img.bytes, store_off + store->imm_at, store->imm_size);
        if (sx) imm = static_cast<u64>(static_cast<i64>(static_cast<i32>(imm)));
        if (imm != c.bits) return refuse("the store's immediate is not the lifted value");
        site.kind = ConstSiteKind::Imm;
        site.insn_rva = c.store_rva;
        site.insn_end_rva = c.store_rva + store->len;
        site.file_offset = store_off + store->imm_at;
        site.width = store->imm_size;
        site.imm_sign_extended = sx;
        return site;
    }
    if (!is_reg_store(*store)) return refuse("the value is not stored by a plain move");
    const u8 src = store->reg_full();
    const bool xmm = is_xmm_op(store->op);

    // The nearest instruction before the store that writes `src` with the value decides the site.
    const u32 window = c.is_rdata ? kLoadBackSearch : kImmBackSearch;
    for (u32 back = 1; back <= window && back <= c.store_rva; ++back) {
        const u32 rva = c.store_rva - back;
        const auto x = img.decode_at(rva);
        if (!x || rva + x->len > c.store_rva) continue;
        const u32 off = *pe_rva_to_offset(img.sections, rva);
        if (!c.is_rdata && !xmm) {
            const bool mov_imm = x->op >= 0xB8 && x->op <= 0xBF &&
                                 static_cast<u8>((x->op - 0xB8) | ((x->rex & 1) << 3)) == src;
            const bool mov_simm = x->op == 0xC7 && x->mod == 3 && x->rex_w() &&
                                  static_cast<u8>(x->rm | ((x->rex & 1) << 3)) == src;
            if (!mov_imm && !mov_simm) continue;
            u64 imm = read_le(img.bytes, off + x->imm_at, x->imm_size);
            if (mov_simm) imm = static_cast<u64>(static_cast<i64>(static_cast<i32>(imm)));
            if (imm != c.bits) continue;
            site.kind = ConstSiteKind::Imm;
            site.insn_rva = rva;
            site.insn_end_rva = rva + x->len;
            site.file_offset = off + x->imm_at;
            site.width = x->imm_size;
            site.imm_sign_extended = mov_simm;
            return site;
        }
        if (c.is_rdata && x->rip && x->reg_full() == src && is_xmm_op(x->op) == xmm) {
            const u8 width = load_width(*x);
            if (width == 0) continue;
            const i32 disp = static_cast<i32>(read_le(img.bytes, off + x->disp_at, 4));
            const u32 target = static_cast<u32>(static_cast<i64>(rva) + x->len + disp);
            if (c.bits < target || c.bits >= target + width) continue;
            site.kind = ConstSiteKind::Rdata;
            site.insn_rva = rva;
            site.insn_end_rva = rva + x->len;
            site.file_offset = off + x->disp_at;
            site.target_rva = target;
            site.load_width = width;
            site.lane = static_cast<u8>(c.bits - target);
            site.width = static_cast<u8>(c.dst_port.find('.') != std::string::npos ? std::min(4, width - site.lane) : width - site.lane);
            for (u32 t = target > 15 ? target - 15 : 0; t < target + width; ++t)
                if (const auto it = targets.find(t); it != targets.end()) site.rdata_refs += it->second;
            return site;
        }
    }
    return refuse(c.is_rdata ? "no RIP-relative load of the constant feeds the store (its address is formed in a "
                               "register)"
                             : "no immediate feeds the store (the value is computed in a register)");
}

const LiftedConstant* find_constant(const LiftFacts& f, std::string_view node, std::string_view port) {
    for (const LiftedConstant& c : f.constants)
        if (c.dst_node == node && c.dst_port == port) return &c;
    return nullptr;
}

}  // namespace

ConstSiteCensus locate_const_sites(std::span<const u8> dll, LiftFacts& facts) {
    ConstSiteCensus census;
    census.constants = static_cast<u32>(facts.constants.size());
    Image img{dll, {}};
    if (auto s = pe_sections(dll)) img.sections = std::move(*s);
    const auto targets = rip_targets(img);
    for (LiftedConstant& c : facts.constants) {
        c.site = img.sections.empty() ? ConstSite{ConstSiteKind::Unresolved, {}, {}, {}, {}, {}, {}, {}, {}, {},
                                                  "SCR.PATCH.SITE_FORM the script DLL is not a PE32+ image"}
                                      : locate_one(img, c, targets);
    }
    // A load or immediate that feeds two different ports cannot be edited for one of them alone. Lanes
    // of one port read from one packed load share a site by design.
    std::map<u32, std::vector<LiftedConstant*>> by_site;
    for (LiftedConstant& c : facts.constants)
        if (c.site && c.site->kind != ConstSiteKind::Unresolved) by_site[c.site->file_offset].push_back(&c);
    for (auto& [offset, users] : by_site) {
        const bool one_port = std::all_of(users.begin(), users.end(), [&](const LiftedConstant* u) {
            return u->dst_node == users[0]->dst_node && port_base(u->dst_port) == port_base(users[0]->dst_port);
        });
        if (one_port) continue;
        for (LiftedConstant* u : users) {
            u->site->kind = ConstSiteKind::Unresolved;
            u->site->why_not = "SCR.PATCH.SITE_FORM " + u->dst_node + "." + u->dst_port + ": its load also feeds " +
                               std::to_string(users.size() - 1) + " other port(s)";
        }
    }
    for (const LiftedConstant& c : facts.constants) {
        if (!c.site || c.site->kind == ConstSiteKind::Unresolved) ++census.site_form;
        else if (c.site->kind == ConstSiteKind::Imm) ++census.imm;
        else {
            ++census.rdata;
            if (c.site->rdata_refs > 1) ++census.rdata_shared;
        }
    }
    return census;
}

Result<ConstEdit> author_const_edit(const LiftFacts& facts, u64 asset, std::string_view node, std::string_view port,
                                    u64 new_bits) {
    const std::string subject = std::string(node) + "." + std::string(port);
    const LiftedConstant* c = find_constant(facts, node, port);
    if (c == nullptr)
        return std::vector{block("SCR.PATCH.NO_CONSTANT", subject, "the lift recorded no constant for this port.")};
    if (!c->site || c->site->kind == ConstSiteKind::Unresolved)
        return std::vector{block("SCR.PATCH.SITE_FORM", subject,
                                 c->site ? c->site->why_not : "the constant's site was not located.")};
    const ConstSite& s = *c->site;
    if (s.width == 0 || s.width > 8)
        return std::vector{block("SCR.PATCH.WIDTH", subject,
                                 "the constant is " + std::to_string(s.width) + " bytes; a value edit carries 1 to 8.")};
    bool fits = s.width == 8 || new_bits >> (8 * s.width) == 0;
    if (s.imm_sign_extended) fits = static_cast<i64>(new_bits) == static_cast<i64>(static_cast<i32>(new_bits));
    if (!fits)
        return std::vector{block("SCR.PATCH.IMM_RANGE", subject,
                                 "the immediate holds " + std::to_string(s.width) + " bytes" +
                                     (s.imm_sign_extended ? " sign-extended" : "") + "; the new value does not fit.")};
    return ConstEdit{asset, std::string(node), std::string(port), new_bits};
}

Result<ConstPatchPlan> plan_const_edits(std::span<const u8> dll, const LiftFacts& facts,
                                        std::span<const ConstEdit> edits) {
    Image img{dll, {}};
    if (auto s = pe_sections(dll)) img.sections = std::move(*s);
    std::map<u32, ConstPatchSite> sites;
    std::vector<Diagnostic> refused;
    for (const ConstEdit& e : edits) {
        Result<ConstEdit> ok = author_const_edit(facts, e.asset, e.node, e.port, e.new_bits);
        if (!ok.ok()) {
            refused.insert(refused.end(), ok.diagnostics().begin(), ok.diagnostics().end());
            continue;
        }
        const ConstSite& s = *find_constant(facts, e.node, e.port)->site;
        auto [it, fresh] = sites.try_emplace(s.file_offset);
        ConstPatchSite& p = it->second;
        if (fresh) {
            p.site = s;
            if (s.kind == ConstSiteKind::Imm) {
                p.bytes.resize(s.width);
            } else {
                const auto block_bytes = img.at_rva(s.target_rva, s.load_width);
                if (!block_bytes) {
                    refused.push_back(block("SCR.PATCH.SITE_FORM", e.node + "." + e.port,
                                            "the pooled block the load reads is not in the image."));
                    sites.erase(it);
                    continue;
                }
                p.bytes.assign(block_bytes->begin(), block_bytes->end());
            }
        }
        const u32 at = s.kind == ConstSiteKind::Imm ? 0 : s.lane;
        std::memcpy(p.bytes.data() + at, &e.new_bits, s.width);
    }
    if (!refused.empty()) return refused;
    ConstPatchPlan plan;
    for (auto& [offset, p] : sites) plan.sites.push_back(std::move(p));
    return plan;
}

Result<std::vector<u8>> apply_const_plan(std::vector<u8> dll, const ConstPatchPlan& plan) {
    Result<SectionWriter> opened = SectionWriter::open(std::move(dll));
    if (!opened.ok()) return std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end());
    SectionWriter& w = opened.value();
    std::optional<u16> data;
    for (const ConstPatchSite& p : plan.sites) {
        Status written;
        if (p.site.kind == ConstSiteKind::Imm) {
            written = w.write_in_place(p.site.file_offset, p.bytes);
        } else {
            if (!data) {
                Result<u16> added = w.add_section(".echov", false);
                if (!added.ok()) return std::vector<Diagnostic>(added.diagnostics().begin(), added.diagnostics().end());
                data = added.value();
            }
            const u32 rva = w.append(*data, p.bytes, p.bytes.size() >= 16 ? 16 : static_cast<u32>(p.bytes.size()));
            written = w.redirect_disp32(p.site.file_offset, p.site.insn_end_rva, rva);
        }
        if (!written.ok()) return std::vector<Diagnostic>(written.diagnostics().begin(), written.diagnostics().end());
    }
    return w.finish();
}

Status verify_const_patch(std::span<const u8> before, std::span<const u8> after, const ConstPatchPlan& plan) {
    Status st;
    const auto sb = pe_sections(before);
    const auto sa = pe_sections(after);
    if (!sb || !sa || sa->size() < sb->size()) {
        st.add(block("SCR.PATCH.DIFF", "pe", "the patched copy's section table does not extend the original's."));
        return st;
    }
    const Image ib{before, *sb}, ia{after, *sa};

    for (const ConstPatchSite& p : plan.sites) {
        if (p.site.kind != ConstSiteKind::Rdata) continue;
        const auto old_block = ib.at_rva(p.site.target_rva, p.site.load_width);
        const auto now_block = ia.at_rva(p.site.target_rva, p.site.load_width);
        if (!old_block || !now_block || !std::equal(old_block->begin(), old_block->end(), now_block->begin()))
            st.add(block("SCR.PATCH.OTHER_USERS", p.site.why_not.empty() ? "rdata" : p.site.why_not,
                         "the pooled block at RVA " + std::to_string(p.site.target_rva) + " changed; its " +
                             std::to_string(p.site.rdata_refs) + " reference(s) would all read the edit."));
    }

    std::vector<std::pair<u32, u32>> allowed;   // [first, last) file ranges re-decoded from the patched code
    for (const ConstPatchSite& p : plan.sites) {
        const auto x = ia.decode_at(p.site.insn_rva);
        const auto insn_off = pe_rva_to_offset(ia.sections, p.site.insn_rva);
        const u32 field_at = !x ? 0 : insn_off.value() + (p.site.kind == ConstSiteKind::Imm ? x->imm_at : x->disp_at);
        const bool same_shape = x && x->len == p.site.insn_end_rva - p.site.insn_rva && field_at == p.site.file_offset &&
                                (p.site.kind == ConstSiteKind::Imm ? x->imm_size == p.site.width : x->rip);
        bool reads_plan = false;
        if (same_shape && p.site.kind == ConstSiteKind::Imm) {
            reads_plan = std::equal(p.bytes.begin(), p.bytes.end(), after.begin() + field_at);
        } else if (same_shape) {
            const i32 disp = static_cast<i32>(read_le(after, field_at, 4));
            const auto target = ia.at_rva(static_cast<u32>(static_cast<i64>(p.site.insn_end_rva) + disp),
                                          static_cast<u32>(p.bytes.size()));
            reads_plan = target && std::equal(p.bytes.begin(), p.bytes.end(), target->begin());
        }
        if (!reads_plan) {
            st.add(block("SCR.PATCH.DIFF", "site@" + std::to_string(p.site.file_offset),
                         "the patched instruction at RVA " + std::to_string(p.site.insn_rva) +
                             " does not read the planned value through the planned field."));
            continue;
        }
        allowed.emplace_back(field_at, field_at + (p.site.kind == ConstSiteKind::Imm ? p.site.width : 4u));
    }

    u32 stray = 0, first_stray = 0;
    for (const PeSectionHeader& s : *sb) {
        for (u32 i = s.raw_offset; i < s.raw_offset + s.raw_size; ++i) {
            if (before[i] == after[i]) continue;
            const bool ok = std::any_of(allowed.begin(), allowed.end(),
                                        [&](const auto& r) { return i >= r.first && i < r.second; });
            if (!ok && stray++ == 0) first_stray = i;
        }
    }
    if (stray != 0)
        st.add(block("SCR.PATCH.DIFF", "pe",
                     std::to_string(stray) + " byte(s) of the original sections changed outside the planned fields, "
                     "first at file offset " + std::to_string(first_stray) + "."));
    for (std::size_t i = 0; i < sb->size(); ++i)
        if (const PeSectionHeader &x = (*sb)[i], &y = (*sa)[i];
            std::memcmp(x.name, y.name, 8) != 0 || x.virtual_address != y.virtual_address ||
            x.virtual_size != y.virtual_size || x.raw_offset != y.raw_offset || x.raw_size != y.raw_size ||
            x.characteristics != y.characteristics)
            st.add(block("SCR.PATCH.DIFF", "pe", "original section header " + std::to_string(i) + " changed."));
    return st;
}

Result<std::vector<u8>> apply_const_edits(std::vector<u8> dll, const LiftFacts& facts,
                                          std::span<const ConstEdit> edits) {
    Result<ConstPatchPlan> plan = plan_const_edits(dll, facts, edits);
    if (!plan.ok()) return std::vector<Diagnostic>(plan.diagnostics().begin(), plan.diagnostics().end());
    const std::vector<u8> before = dll;
    Result<std::vector<u8>> patched = apply_const_plan(std::move(dll), plan.value());
    if (!patched.ok()) return patched;
    if (Status checked = verify_const_patch(before, patched.value(), plan.value()); !checked.ok())
        return std::vector<Diagnostic>(checked.diagnostics().begin(), checked.diagnostics().end());
    return patched;
}

}  // namespace echo::script
