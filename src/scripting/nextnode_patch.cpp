#include <echo/scripting/nextnode_patch.hpp>
#include <echo/scripting/pe_section_writer.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>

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

constexpr u32 kTableOffset = 96;   // the code below, padded to 16
constexpr u32 kCountImmAt = 20;

// Binary search over {node, pin, target} rows sorted unsigned by (node, pin). rcx = node, rdx = pin,
// rax = target or -1, the stock signature. Every register but rax is preserved: next_node is a local proc,
// so its callers were compiled against its actual register use and keep values live in r8-r11 across the
// call (08317e89cc3ae611+0x10EC5 holds a pointer in r11). No calls, so the pushes need no alignment.
constexpr std::array<u8, 91> kLookup = {
    0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,  // push r8, r9, r10, r11
    0x4C, 0x8D, 0x05, kTableOffset - 15, 0, 0, 0,    // lea r8, [rip + table]
    0x45, 0x31, 0xC9,                                // xor r9d, r9d            lo
    0x41, 0xBA, 0, 0, 0, 0,                          // mov r10d, count         hi
    0x4D, 0x39, 0xD1,                                // loop: cmp r9, r10
    0x73, 0x2E,                                      // jae miss
    0x4F, 0x8D, 0x1C, 0x11,                          // lea r11, [r9 + r10]
    0x49, 0xD1, 0xEB,                                // shr r11, 1              mid
    0x4B, 0x8D, 0x04, 0x5B,                          // lea rax, [r11 + r11*2]
    0x49, 0x3B, 0x0C, 0xC0,                          // cmp rcx, [r8 + rax*8]
    0x72, 0x12,                                      // jb left
    0x77, 0x15,                                      // ja right
    0x49, 0x3B, 0x54, 0xC0, 0x08,                    // cmp rdx, [r8 + rax*8 + 8]
    0x72, 0x09,                                      // jb left
    0x77, 0x0C,                                      // ja right
    0x49, 0x8B, 0x44, 0xC0, 0x10,                    // mov rax, [r8 + rax*8 + 16]
    0xEB, 0x12,                                      // jmp done
    0x4D, 0x89, 0xDA,                                // left: mov r10, r11
    0xEB, 0xD3,                                      // jmp loop
    0x4D, 0x8D, 0x4B, 0x01,                          // right: lea r9, [r11 + 1]
    0xEB, 0xCD,                                      // jmp loop
    0x48, 0xC7, 0xC0, 0xFF, 0xFF, 0xFF, 0xFF,        // miss: mov rax, -1
    0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58,  // done: pop r11, r10, r9, r8
    0xC3,                                            // ret
};

i32 read_i32(std::span<const u8> b, std::size_t at) {
    i32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

struct Reference {
    u32 disp_offset{};   // file offset of the disp32
    u32 insn_end_rva{};
};

// RIP-relative lea (REX.W) and rel32 call/jmp whose target is `target_rva`, inside [begin, end) of one
// executable section.
std::vector<Reference> references_to(std::span<const u8> image, const PeSectionHeader& s, u32 begin, u32 end,
                                     u32 target_rva) {
    std::vector<Reference> out;
    const u32 raw_end = s.raw_offset + std::min(s.raw_size, s.virtual_size);
    end = std::min(end, raw_end);
    for (u32 at = begin; at + 5 <= end; ++at) {
        const u32 rva = s.virtual_address + (at - s.raw_offset);
        const u8 op = image[at];
        if ((op == 0xE8 || op == 0xE9) && rva + 5 + read_i32(image, at + 1) == target_rva) {
            out.push_back({at + 1, rva + 5});
        } else if ((op == 0x48 || op == 0x4C) && at + 7 <= end && image[at + 1] == 0x8D &&
                   (image[at + 2] & 0xC7) == 0x05 && rva + 7 + read_i32(image, at + 3) == target_rva) {
            out.push_back({at + 3, rva + 7});
        }
    }
    return out;
}

}  // namespace

Result<NextNodePatch> patch_next_node(const ScriptModule& stock, std::span<const LiftedExitEntry> table) {
    const std::string subj = stock.asset();
    const auto& syms = stock.symbols();
    const auto nn = syms.find("next_node");
    const auto sb = syms.find("setup_bindings");
    if (nn == syms.end() || sb == syms.end())
        return std::vector{block("SCR.NEXTNODE.NO_SYMBOL", subj, "the PDB names no next_node or no setup_bindings.")};
    Result<std::span<const u8>> bindings_body = stock.function_body("setup_bindings");
    if (!bindings_body.ok())
        return std::vector<Diagnostic>(bindings_body.diagnostics().begin(), bindings_body.diagnostics().end());

    std::vector<LiftedExitEntry> rows(table.begin(), table.end());
    std::sort(rows.begin(), rows.end(), [](const LiftedExitEntry& a, const LiftedExitEntry& b) {
        return a.from != b.from ? a.from < b.from : a.pin_key < b.pin_key;
    });
    std::vector<LiftedExitEntry> unique;
    for (const LiftedExitEntry& r : rows) {
        if (!unique.empty() && unique.back().from == r.from && unique.back().pin_key == r.pin_key) {
            if (unique.back().to != r.to)
                return std::vector{block("SCR.NEXTNODE.CONFLICT", subj, "one (node, pin) has two targets in the lifted table.")};
            continue;
        }
        unique.push_back(r);
    }

    const std::span<const u8> image = stock.dll();
    const auto sections = pe_sections(image);
    if (!sections) return std::vector{block("SCR.NEXTNODE.NO_SYMBOL", subj, "the DLL's section table does not read.")};
    const auto bindings_at = pe_rva_to_offset(*sections, sb->second);

    NextNodePatch patch;
    patch.stock_rva = nn->second;
    patch.entries = static_cast<u32>(unique.size());
    std::vector<Reference> refs;
    for (const PeSectionHeader& s : *sections) {
        if (!s.executable()) continue;
        for (const Reference& r : references_to(image, s, s.raw_offset, s.raw_offset + s.raw_size, nn->second)) {
            const bool in_bindings = bindings_at && r.disp_offset >= *bindings_at &&
                                     r.disp_offset < *bindings_at + bindings_body.value().size();
            (in_bindings ? patch.binding_sites : patch.call_sites).push_back(r.disp_offset);
            refs.push_back(r);
        }
    }
    // Stock modules never bind next_node itself: it is a local proc that the bound entry points call directly.
    if (refs.empty())
        return std::vector{block("SCR.NEXTNODE.NO_REFERENCE", subj,
                                 "no lea or direct call/jmp in the executable sections resolves to next_node.")};

    std::vector<u8> blob(kTableOffset + unique.size() * 24, 0xCC);
    std::copy(kLookup.begin(), kLookup.end(), blob.begin());
    const u32 count = patch.entries;
    std::memcpy(blob.data() + kCountImmAt, &count, 4);
    for (std::size_t i = 0; i < unique.size(); ++i) {
        u8* row = blob.data() + kTableOffset + i * 24;
        std::memcpy(row, &unique[i].from, 8);
        std::memcpy(row + 8, &unique[i].pin_key, 8);
        std::memcpy(row + 16, &unique[i].to, 8);
    }

    Result<SectionWriter> opened = SectionWriter::open(std::vector<u8>(image.begin(), image.end()));
    if (!opened.ok()) return std::vector<Diagnostic>(opened.diagnostics().begin(), opened.diagnostics().end());
    SectionWriter& w = opened.value();
    Result<u16> section = w.add_section(".echox", true);
    if (!section.ok()) return std::vector<Diagnostic>(section.diagnostics().begin(), section.diagnostics().end());
    patch.generated_rva = w.append(section.value(), blob, 16);
    for (const Reference& r : refs) {
        if (Status s = w.redirect_disp32(r.disp_offset, r.insn_end_rva, patch.generated_rva); !s.ok())
            return std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end());
    }
    Result<std::vector<u8>> finished = w.finish();
    if (!finished.ok()) return std::vector<Diagnostic>(finished.diagnostics().begin(), finished.diagnostics().end());
    patch.image = std::move(finished.value());
    return patch;
}

Status verify_next_node_patch(std::span<const u8> stock, const NextNodePatch& patch) {
    Status st;
    const auto before = pe_sections(stock);
    const auto after = pe_sections(patch.image);
    if (!before || !after || after->size() != before->size() + 1) {
        st.add(block("SCR.NEXTNODE.DIFF", "pe", "the patched copy's section table is not the stock one plus one section."));
        return st;
    }
    std::vector<u32> sites = patch.binding_sites;
    sites.insert(sites.end(), patch.call_sites.begin(), patch.call_sites.end());
    std::sort(sites.begin(), sites.end());
    const auto in_site = [&](u32 at) {
        auto it = std::upper_bound(sites.begin(), sites.end(), at);
        return it != sites.begin() && at < *std::prev(it) + 4;
    };
    for (const PeSectionHeader& s : *before) {
        const u32 end = s.raw_offset + s.raw_size;
        if (end > stock.size() || end > patch.image.size()) {
            st.add(block("SCR.NEXTNODE.DIFF", s.name, "a section's raw data runs past the end of the file."));
            return st;
        }
        for (u32 at = s.raw_offset; at < end; ++at) {
            if (stock[at] != patch.image[at] && !in_site(at)) {
                st.add(block("SCR.NEXTNODE.DIFF", s.name,
                             "byte at file offset " + std::to_string(at) + " changed outside every redirected disp32."));
                return st;
            }
        }
    }
    for (u32 site : sites) {
        const auto rva = pe_offset_to_rva(*after, site);
        if (!rva || *rva + 4 + read_i32(patch.image, site) != patch.generated_rva) {
            st.add(block("SCR.NEXTNODE.DIFF", "site@" + std::to_string(site),
                         "a redirected reference does not resolve to the generated next_node."));
            return st;
        }
    }
    return st;
}

}  // namespace echo::script
