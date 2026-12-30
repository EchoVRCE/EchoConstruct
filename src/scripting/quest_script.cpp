#include <echo/scripting/quest_script.hpp>

#include <echo/scripting/build.hpp>

#include <cstring>
#include <limits>
#include <string>

namespace echo::script {
namespace {

constexpr std::size_t kIdSize = std::tuple_size_v<ScriptModuleId>;
constexpr std::size_t kImageOffset = kIdSize + 4;
constexpr u16 kElfTypeShared = 3;
constexpr u16 kElfMachineAarch64 = 183;

Diagnostic block(std::string code, std::string_view subject, std::string message) {
    return {Severity::Blocking, std::move(code), std::move(message), std::string(subject), {}};
}

template <class T>
T read_le(std::span<const u8> bytes, std::size_t at) {
    T v{};
    std::memcpy(&v, bytes.data() + at, sizeof v);
    return v;
}

template <class T>
void append_le(std::vector<u8>& out, T v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}

Status check_elf_header(std::span<const u8> image, std::string_view subject, detail::QuestScriptMutant mutant) {
    if (image.size() >= 2 && image[0] == 'M' && image[1] == 'Z') {
        return Status(std::vector{block("QUEST.EMIT.SCRIPT.PC_IMAGE", subject,
                             "The script module is a Windows DLL. The Quest build needs the module built for "
                             "Android (arm64).")});
    }
    if (image.size() < 64 || std::memcmp(image.data(), "\x7f" "ELF", 4) != 0) {
        return Status(std::vector{block("QUEST.EMIT.SCRIPT.NOT_ELF", subject, "The script module is not an ELF image.")});
    }
    if (mutant == detail::QuestScriptMutant::NoAbiCheck) return {};
    const u16 type = read_le<u16>(image, 16);
    const u16 machine = read_le<u16>(image, 18);
    if (image[4] != 2 || image[5] != 1 || type != kElfTypeShared || machine != kElfMachineAarch64) {
        return Status(std::vector{block("QUEST.EMIT.SCRIPT.WRONG_ABI", subject,
                             "The script module is not a 64-bit little-endian AArch64 shared object (class " +
                                 std::to_string(image[4]) + ", data " + std::to_string(image[5]) + ", e_type " +
                                 std::to_string(type) + ", e_machine " + std::to_string(machine) + ").")});
    }
    return {};
}

}  // namespace

Result<QuestScriptResource> unwrap_quest_script(std::span<const u8> resource, std::string_view subject,
                                                detail::QuestScriptMutant mutant) {
    if (resource.size() < kImageOffset + 4) {
        return std::vector{block("QUEST.EMIT.SCRIPT.TRUNCATED", subject,
                                 "The script resource is " + std::to_string(resource.size()) +
                                     " bytes, shorter than its id, size word and trailer.")};
    }
    const u64 declared = read_le<u32>(resource, kIdSize);
    const u64 available = resource.size() - kImageOffset - 4;
    const u64 elf_size = mutant == detail::QuestScriptMutant::NoSizeCheck ? available : declared;
    if (elf_size != available) {
        return std::vector{block("QUEST.EMIT.SCRIPT.SIZE", subject,
                                 "The script resource declares a " + std::to_string(declared) +
                                     "-byte module but holds " + std::to_string(available) + " bytes for it.")};
    }
    if (read_le<u32>(resource, kImageOffset + elf_size) != 0) {
        return std::vector{block("QUEST.EMIT.SCRIPT.TRAILER", subject,
                                 "The script resource's debug-blob size after the module is not zero.")};
    }
    const std::span<const u8> elf = resource.subspan(kImageOffset, elf_size);
    if (Status header = check_elf_header(elf, subject, mutant); !header.ok()) {
        return std::vector<Diagnostic>(header.diagnostics().begin(), header.diagnostics().end());
    }
    QuestScriptResource out;
    std::memcpy(out.id.data(), resource.data(), kIdSize);
    out.elf.assign(elf.begin(), elf.end());
    return out;
}

Result<std::vector<u8>> wrap_quest_script(const ScriptModuleId& id, std::span<const u8> elf, std::string_view subject,
                                          QuestElfCheck check, detail::QuestScriptMutant mutant) {
    if (elf.size() > std::numeric_limits<u32>::max()) {
        return std::vector{block("QUEST.EMIT.SCRIPT.TOO_LARGE", subject,
                                 "The script module is larger than the resource's 4 GB size word allows.")};
    }
    Status st = check_elf_header(elf, subject, mutant);
    if (st.ok() && check == QuestElfCheck::Full) st = elf_validate(elf, subject);
    if (!st.ok()) return std::vector<Diagnostic>(st.diagnostics().begin(), st.diagnostics().end());

    std::vector<u8> out;
    out.reserve(kImageOffset + elf.size() + 4);
    out.insert(out.end(), id.begin(), id.end());
    append_le<u32>(out, static_cast<u32>(elf.size()));
    out.insert(out.end(), elf.begin(), elf.end());
    append_le<u32>(out, 0);
    return out;
}

Result<ScriptModuleId> pc_script_module_id(std::span<const u8> container, std::string_view subject) {
    const auto refuse = [&](std::string why) {
        return std::vector{block("QUEST.EMIT.SCRIPT.PC_CONTAINER", subject, std::move(why))};
    };
    if (container.size() < kImageOffset + 2) return refuse("The PC script resource is too short to hold a module.");
    const u64 dll_size = read_le<u32>(container, kIdSize);
    const u64 pdb_word = kImageOffset + dll_size;
    if (pdb_word + 4 > container.size()) return refuse("The PC script resource's DLL size runs past its end.");
    if (container[kImageOffset] != 'M' || container[kImageOffset + 1] != 'Z') {
        return refuse("The PC script resource does not hold a Windows DLL.");
    }
    if (pdb_word + 4 + read_le<u32>(container, pdb_word) != container.size()) {
        return refuse("The PC script resource's PDB size does not close at its end.");
    }
    ScriptModuleId id{};
    std::memcpy(id.data(), container.data(), kIdSize);
    return id;
}

}  // namespace echo::script
