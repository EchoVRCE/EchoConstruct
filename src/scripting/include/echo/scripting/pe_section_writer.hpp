#pragma once
// Frozen at S4's first commit (SCRIPTING_V3 §4.3); S4, X1a and X2 build against it. Changes after that
// are additive only.
#include <echo_contracts.hpp>

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace echo::script {

struct PeSectionHeader {
    char name[9]{};
    u32  virtual_address{};
    u32  virtual_size{};
    u32  raw_offset{};
    u32  raw_size{};
    u32  characteristics{};
    bool executable() const noexcept { return (characteristics & 0x20000000u) != 0; }
};

// The section table of a PE32+ image, or nullopt when the bytes are not one.
std::optional<std::vector<PeSectionHeader>> pe_sections(std::span<const u8> image);
std::optional<u32> pe_rva_to_offset(std::span<const PeSectionHeader>, u32 rva);
std::optional<u32> pe_offset_to_rva(std::span<const PeSectionHeader>, u32 file_offset);

// Bytes free between the end of the section table and the first section's raw data (and
// SizeOfHeaders): one more section header needs 40.
std::optional<u32> pe_header_room(std::span<const u8> image);

class SectionWriter {
public:
    static Result<SectionWriter> open(std::vector<u8> dll_image);          // a copy of the stock (or rekeyed) DLL
    Result<u16> add_section(std::string_view name, bool executable);       // ".echov" data, ".echox" code
    // Returns the RVA of the bytes, or 0 when `section` is not the last one added (adding a section
    // seals the one before it, so RVAs already handed out never move).
    u32    append(u16 section, std::span<const u8> bytes, u32 align);
    Status redirect_disp32(u32 site_file_offset, u32 insn_end_rva, u32 target_rva); // checks rel32 range
    Status write_in_place(u32 file_offset, std::span<const u8> bytes);     // imm32/imm64 sites
    Result<std::vector<u8>> finish();   // header room, section table, SizeOfImage; refuses SCR.PATCH.NO_SECTION_ROOM

private:
    struct Added {
        char            name[8]{};
        bool            executable{};
        u32             rva{};
        std::vector<u8> bytes;
    };
    std::vector<u8>        image_;
    std::vector<PeSectionHeader> sections_;
    std::vector<Added>     added_;
    u32                    section_alignment_{};
    u32                    file_alignment_{};
};

}  // namespace echo::script
