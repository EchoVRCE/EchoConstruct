#pragma once

// The Quest script resource, StreamingScriptAndroid. The Quest build carries each script module
// INSIDE the resource, exactly as the PC build carries its DLL, never as a loose file:
//
//     +0   16 bytes   module id, "%016x%016x", the PDB basename the script compiler emitted
//     +16  u32 elf_size
//     +20      elf_size bytes -- an AArch64 ELF shared object, the APK's lib<asset>.so byte for byte
//     +X   u32 0      (X = 20 + elf_size) a zero-length debug blob, where PC has u32 pdb_size + PDB
//     EOF             -- exact closure
//
// The id is a per-build name, not a platform-invariant key: 6 of 464 stock twins differ between PC
// and Quest. An authored module takes the id the PC export writes for the same graph.

#include <echo_contracts.hpp>

#include <array>
#include <span>
#include <string_view>
#include <vector>

namespace echo::script {

using ScriptModuleId = std::array<u8, 16>;

struct QuestScriptResource {
    ScriptModuleId  id{};
    std::vector<u8> elf;
};

enum class QuestElfCheck {
    Header,   // ELF64, little-endian, ET_DYN, AArch64: what every stock module satisfies
    Full,     // Header plus elf_validate: what an editor-built module must satisfy
};

namespace detail {
// Test-only defects, each one a must-fail in quest_script_tests.
enum class QuestScriptMutant { None, NoSizeCheck, NoAbiCheck };
}  // namespace detail

// Refuses (QUEST.EMIT.SCRIPT.*) a resource that does not close exactly as above, whose image is a
// PC DLL or not an AArch64 shared object.
Result<QuestScriptResource> unwrap_quest_script(std::span<const u8> resource, std::string_view subject,
                                                detail::QuestScriptMutant mutant = {});

// The resource for `elf` under `id`. Refuses an image that fails `check`, or one too large for the
// u32 size word.
Result<std::vector<u8>> wrap_quest_script(const ScriptModuleId& id, std::span<const u8> elf,
                                          std::string_view subject, QuestElfCheck check,
                                          detail::QuestScriptMutant mutant = {});

// The id a PC StreamingScriptWin10 container carries (its first 16 bytes), after checking that the
// container closes as id + u32 dll_size + PE + u32 pdb_size + PDB.
Result<ScriptModuleId> pc_script_module_id(std::span<const u8> container, std::string_view subject);

}  // namespace echo::script
