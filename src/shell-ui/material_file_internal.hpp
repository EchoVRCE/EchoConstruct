#pragma once
// MATED P4, private to material_file.cpp and material_library_index.cpp: the .ecmat reader both use.
#include <ui/material_file.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::ui::ecmat_detail {
Diagnostic diag(Severity, std::string code, std::string message, std::string subject = {});
std::optional<u64> parse_hex(std::string_view);

enum class EntryKind : u8 { Json, Thumb, Map, Texture, Extra, Bad };
EntryKind entry_kind(std::string_view name);
bool image_extension_allowed(std::string_view ext);
std::string sha_of_texture_entry(std::string_view name);
std::vector<u8> ectex_bytes(const model::TextureBody&);
Result<model::TextureBody> ectex_body(std::span<const u8> bytes, const std::string& name);
std::vector<u8> decode_thumb_png(std::span<const u8> png);   // empty unless written by write_ecmat's PNG writer

struct ReadPackage {
    EcmatPackage package;
    u32 caps{};   // material.json "caps": what the library tile shows
};
// Every read limit of section 4.4. meta_only extracts material.json and thumb.png alone (the library scan).
Result<ReadPackage> read_package(std::span<const u8> bytes, bool meta_only);
Result<ReadPackage> read_package_file(const std::filesystem::path&, bool meta_only);
}  // namespace echo::ui::ecmat_detail
