#include <echo/scripting/pe_section_writer.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::script {
namespace {

Diagnostic block(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.subject = "pe";
    d.message = std::move(message);
    return d;
}

u32 rd32(std::span<const u8> b, std::size_t at) {
    u32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}
u16 rd16(std::span<const u8> b, std::size_t at) {
    u16 v;
    std::memcpy(&v, b.data() + at, 2);
    return v;
}
void wr32(std::vector<u8>& b, std::size_t at, u32 v) { std::memcpy(b.data() + at, &v, 4); }
void wr16(std::vector<u8>& b, std::size_t at, u16 v) { std::memcpy(b.data() + at, &v, 2); }

u32 align_up(u32 v, u32 a) { return a == 0 ? v : (v + a - 1) / a * a; }

constexpr u32 kSectionHeaderSize = 40;
constexpr u32 kDirSecurity = 4;
constexpr u32 kDirBoundImport = 11;

struct Layout {
    u32 pe{};             // offset of "PE\0\0"
    u32 opt{};            // offset of the optional header
    u32 table{};          // offset of the section table
    u16 count{};
    u32 size_of_headers{};
};

std::optional<Layout> layout_of(std::span<const u8> b) {
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') return std::nullopt;
    Layout l;
    l.pe = rd32(b, 0x3C);
    if (std::size_t{l.pe} + 24 > b.size() || rd32(b, l.pe) != 0x00004550u) return std::nullopt;
    l.count = rd16(b, l.pe + 6);
    const u16 opt_size = rd16(b, l.pe + 20);
    l.opt = l.pe + 24;
    if (opt_size < 112 || std::size_t{l.opt} + opt_size > b.size() || rd16(b, l.opt) != 0x20B) return std::nullopt;
    l.table = l.opt + opt_size;
    l.size_of_headers = rd32(b, l.opt + 60);
    if (std::size_t{l.table} + std::size_t{l.count} * kSectionHeaderSize > b.size()) return std::nullopt;
    return l;
}

std::optional<std::pair<u32, u32>> data_directory(std::span<const u8> b, const Layout& l, u32 index) {
    const u32 count = rd32(b, l.opt + 108);
    if (index >= count || l.opt + 112 + (index + 1) * 8 > l.table) return std::nullopt;
    return std::pair{rd32(b, l.opt + 112 + index * 8), rd32(b, l.opt + 112 + index * 8 + 4)};
}

u32 room_of(std::span<const u8> b, const Layout& l, std::span<const PeSectionHeader> s) {
    u32 limit = l.size_of_headers;
    for (const PeSectionHeader& x : s)
        if (x.raw_size != 0) limit = std::min(limit, x.raw_offset);
    if (const auto bound = data_directory(b, l, kDirBoundImport); bound && bound->second != 0)
        limit = std::min(limit, bound->first);
    const u32 table_end = l.table + l.count * kSectionHeaderSize;
    return limit > table_end ? limit - table_end : 0;
}

// The PE checksum: a 16-bit folded sum of the image with the checksum field taken as zero, plus its length.
u32 pe_checksum(const std::vector<u8>& b, u32 checksum_at) {
    u64 sum = 0;
    for (std::size_t i = 0; i < b.size(); i += 2) {
        if (i == checksum_at || i == checksum_at + 2) continue;
        const u32 word = b[i] | (i + 1 < b.size() ? u32{b[i + 1]} << 8 : 0u);
        sum += word;
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    sum = (sum & 0xFFFF) + (sum >> 16);
    return static_cast<u32>(sum) + static_cast<u32>(b.size());
}

}  // namespace

std::optional<std::vector<PeSectionHeader>> pe_sections(std::span<const u8> image) {
    const auto l = layout_of(image);
    if (!l) return std::nullopt;
    std::vector<PeSectionHeader> out(l->count);
    for (u16 i = 0; i < l->count; ++i) {
        const u32 at = l->table + i * kSectionHeaderSize;
        PeSectionHeader& s = out[i];
        std::memcpy(s.name, image.data() + at, 8);
        s.virtual_size = rd32(image, at + 8);
        s.virtual_address = rd32(image, at + 12);
        s.raw_size = rd32(image, at + 16);
        s.raw_offset = rd32(image, at + 20);
        s.characteristics = rd32(image, at + 36);
        if (std::size_t{s.raw_offset} + s.raw_size > image.size()) return std::nullopt;
    }
    return out;
}

std::optional<u32> pe_rva_to_offset(std::span<const PeSectionHeader> sections, u32 rva) {
    for (const PeSectionHeader& s : sections)
        if (rva >= s.virtual_address && rva - s.virtual_address < s.raw_size)
            return s.raw_offset + (rva - s.virtual_address);
    return std::nullopt;
}

std::optional<u32> pe_offset_to_rva(std::span<const PeSectionHeader> sections, u32 file_offset) {
    for (const PeSectionHeader& s : sections)
        if (s.raw_size != 0 && file_offset >= s.raw_offset && file_offset - s.raw_offset < s.raw_size)
            return s.virtual_address + (file_offset - s.raw_offset);
    return std::nullopt;
}

std::optional<u32> pe_header_room(std::span<const u8> image) {
    const auto l = layout_of(image);
    const auto s = pe_sections(image);
    if (!l || !s) return std::nullopt;
    return room_of(image, *l, *s);
}

Result<SectionWriter> SectionWriter::open(std::vector<u8> dll_image) {
    const auto l = layout_of(dll_image);
    auto sections = pe_sections(dll_image);
    if (!l || !sections || sections->empty())
        return std::vector{block("SCR.PATCH.NOT_PE", "the script DLL is not a PE32+ image with sections.")};
    if (const auto sec = data_directory(dll_image, *l, kDirSecurity); sec && sec->second != 0)
        return std::vector{block("SCR.PATCH.SIGNED", "the script DLL carries a certificate; a patched copy would "
                                                     "invalidate it.")};
    SectionWriter w;
    w.section_alignment_ = rd32(dll_image, l->opt + 32);
    w.file_alignment_ = rd32(dll_image, l->opt + 36);
    w.image_ = std::move(dll_image);
    w.sections_ = std::move(*sections);
    return w;
}

Result<u16> SectionWriter::add_section(std::string_view name, bool executable) {
    if (name.empty() || name.size() > 8)
        return std::vector{block("SCR.PATCH.SECTION_NAME", "section name `" + std::string(name) + "` is not 1-8 bytes.")};
    u32 next = 0;
    for (const PeSectionHeader& s : sections_)
        next = std::max(next, align_up(s.virtual_address + std::max(s.virtual_size, s.raw_size), section_alignment_));
    if (!added_.empty())
        next = align_up(added_.back().rva + static_cast<u32>(added_.back().bytes.size()), section_alignment_);
    Added a;
    std::memcpy(a.name, name.data(), name.size());
    a.executable = executable;
    a.rva = next;
    added_.push_back(std::move(a));
    return static_cast<u16>(sections_.size() + added_.size() - 1);
}

u32 SectionWriter::append(u16 section, std::span<const u8> bytes, u32 align) {
    if (added_.empty() || section != sections_.size() + added_.size() - 1) return 0;
    Added& a = added_.back();
    const u32 at = align_up(static_cast<u32>(a.bytes.size()), std::max(align, 1u));
    a.bytes.resize(at, 0);
    a.bytes.insert(a.bytes.end(), bytes.begin(), bytes.end());
    return a.rva + at;
}

Status SectionWriter::redirect_disp32(u32 site_file_offset, u32 insn_end_rva, u32 target_rva) {
    const auto site_rva = pe_offset_to_rva(sections_, site_file_offset);
    const auto last_rva = pe_offset_to_rva(sections_, site_file_offset + 3);
    if (!site_rva || !last_rva || *last_rva != *site_rva + 3 || insn_end_rva < *site_rva + 4)
        return Status({block("SCR.PATCH.SITE_RANGE", "disp32 site at file offset " + std::to_string(site_file_offset) +
                                                         " is not inside one section, or ends past its instruction.")});
    const i64 rel = static_cast<i64>(target_rva) - static_cast<i64>(insn_end_rva);
    if (rel < INT32_MIN || rel > INT32_MAX)
        return Status({block("SCR.PATCH.REL32_RANGE", "redirect target is out of rel32 range of the site.")});
    wr32(image_, site_file_offset, static_cast<u32>(static_cast<i32>(rel)));
    return {};
}

Status SectionWriter::write_in_place(u32 file_offset, std::span<const u8> bytes) {
    const auto first = pe_offset_to_rva(sections_, file_offset);
    const auto last = bytes.empty() ? first : pe_offset_to_rva(sections_, file_offset + static_cast<u32>(bytes.size()) - 1);
    if (!first || !last || *last - *first != (bytes.empty() ? 0 : bytes.size() - 1))
        return Status({block("SCR.PATCH.SITE_RANGE", "in-place write at file offset " + std::to_string(file_offset) +
                                                         " is not inside one section.")});
    std::copy(bytes.begin(), bytes.end(), image_.begin() + file_offset);
    return {};
}

Result<std::vector<u8>> SectionWriter::finish() {
    std::erase_if(added_, [](const Added& a) { return a.bytes.empty(); });
    if (added_.empty()) return image_;
    const Layout l = *layout_of(image_);
    const u32 need = static_cast<u32>(added_.size()) * kSectionHeaderSize;
    if (const u32 room = room_of(image_, l, sections_); room < need)
        return std::vector{block("SCR.PATCH.NO_SECTION_ROOM",
                                 "the script DLL's headers have " + std::to_string(room) + " free bytes after the "
                                 "section table; " + std::to_string(need) + " are needed for the new section(s).")};
    std::vector<u8> out = image_;
    u32 header_at = l.table + l.count * kSectionHeaderSize;
    u32 image_end = 0;
    for (const Added& a : added_) {
        out.resize(align_up(static_cast<u32>(out.size()), file_alignment_), 0);
        const u32 raw_offset = static_cast<u32>(out.size());
        const u32 raw_size = align_up(static_cast<u32>(a.bytes.size()), file_alignment_);
        out.insert(out.end(), a.bytes.begin(), a.bytes.end());
        out.resize(raw_offset + raw_size, 0);
        std::memcpy(out.data() + header_at, a.name, 8);
        wr32(out, header_at + 8, static_cast<u32>(a.bytes.size()));
        wr32(out, header_at + 12, a.rva);
        wr32(out, header_at + 16, raw_size);
        wr32(out, header_at + 20, raw_offset);
        std::memset(out.data() + header_at + 24, 0, 12);
        wr32(out, header_at + 36, a.executable ? 0x60000020u : 0x40000040u);
        header_at += kSectionHeaderSize;
        image_end = a.rva + static_cast<u32>(a.bytes.size());
    }
    wr16(out, l.pe + 6, static_cast<u16>(l.count + added_.size()));
    wr32(out, l.opt + 56, align_up(image_end, section_alignment_));
    if (rd32(out, l.opt + 64) != 0) wr32(out, l.opt + 64, pe_checksum(out, l.opt + 64));
    return out;
}

}  // namespace echo::script
