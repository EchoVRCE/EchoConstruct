#pragma once
// A hand-built Android script module: what elf_validate accepts, and one defect at a time.
#include <echo_contracts.hpp>

#include <cstring>
#include <string>
#include <vector>

namespace echo::test_elf {

struct Image {
    bool        export_setup = true;
    bool        second_export = false;
    const char* needed = "libc.so";
    bool        textrel = false;
    u16         machine = 183;   // EM_AARCH64
};

template <class T>
void put(std::vector<u8>& b, std::size_t at, T v) {
    if (b.size() < at + sizeof v) b.resize(at + sizeof v);
    std::memcpy(b.data() + at, &v, sizeof v);
}

inline void align8(std::vector<u8>& b) { b.resize((b.size() + 7) & ~std::size_t{7}); }

// Sections: null, .text (alloc + exec, at 0x1000), .dynstr, .dynsym (link .dynstr), .dynamic (link .dynstr).
inline std::vector<u8> build(const Image& m) {
    std::vector<u8> b(64);
    const std::size_t text_off = b.size();
    put<u32>(b, text_off, 0xD65F03C0);   // ret
    align8(b);

    const std::string strings = std::string("\0setup_bindings\0", 16) + m.needed + std::string(1, '\0') + "second_export";
    const u32 name_setup = 1, name_needed = 16, name_second = static_cast<u32>(16 + std::strlen(m.needed) + 1);
    const std::size_t str_off = b.size();
    b.insert(b.end(), strings.begin(), strings.end());
    b.push_back(0);
    const std::size_t str_size = b.size() - str_off;
    align8(b);

    const std::size_t sym_off = b.size();
    b.resize(b.size() + 24);   // the null symbol
    const auto add_symbol = [&](u32 name) {
        const std::size_t at = b.size();
        put<u32>(b, at, name);
        put<u8>(b, at + 4, 0x12);   // STB_GLOBAL, STT_FUNC
        put<u8>(b, at + 5, 0);      // STV_DEFAULT
        put<u16>(b, at + 6, 1);     // .text
        put<u64>(b, at + 8, 0x1000);
        put<u64>(b, at + 16, 4);
    };
    if (m.export_setup) add_symbol(name_setup);
    if (m.second_export) add_symbol(name_second);
    const std::size_t sym_size = b.size() - sym_off;

    const std::size_t dyn_off = b.size();
    const auto add_dynamic = [&](u64 tag, u64 value) {
        const std::size_t at = b.size();
        put<u64>(b, at, tag);
        put<u64>(b, at + 8, value);
    };
    add_dynamic(1, name_needed);   // DT_NEEDED
    if (m.textrel) add_dynamic(22, 0);
    add_dynamic(0, 0);
    const std::size_t dyn_size = b.size() - dyn_off;

    const std::size_t sh_off = b.size();
    const auto add_section = [&](u32 type, u64 flags, u64 addr, std::size_t off, std::size_t size, u32 link) {
        const std::size_t at = b.size();
        b.resize(at + 64);
        put<u32>(b, at + 4, type);
        put<u64>(b, at + 8, flags);
        put<u64>(b, at + 16, addr);
        put<u64>(b, at + 24, off);
        put<u64>(b, at + 32, size);
        put<u32>(b, at + 40, link);
    };
    add_section(0, 0, 0, 0, 0, 0);
    add_section(1, 0x6, 0x1000, text_off, 4, 0);   // SHF_ALLOC | SHF_EXECINSTR
    add_section(3, 0x2, 0, str_off, str_size, 0);
    add_section(11, 0x2, 0, sym_off, sym_size, 2);
    add_section(6, 0x3, 0, dyn_off, dyn_size, 2);

    std::memcpy(b.data(), "\x7f" "ELF", 4);
    b[4] = 2;   // ELFCLASS64
    b[5] = 1;   // little-endian
    b[6] = 1;
    put<u16>(b, 16, 3);   // ET_DYN
    put<u16>(b, 18, m.machine);
    put<u32>(b, 20, 1);
    put<u64>(b, 0x28, sh_off);
    put<u16>(b, 0x34, 64);
    put<u16>(b, 0x3a, 64);
    put<u16>(b, 0x3c, 5);
    return b;
}

}  // namespace echo::test_elf
