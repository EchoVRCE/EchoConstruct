#pragma once
// The verdicts EchoConstruct ships on its stock script rebuilds (data/scripts/lift_verdicts.tsv), so opening a
// script needs no compiler. A verdict holds only for the exact stock DLL and generated C++ it was judged on, built
// the way this editor builds scripts. Anything else reads as "no verdict", never as a match by script id alone.
#include <echo/scripting/graph_commands.hpp>

#include <filesystem>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace echo::script {

// SHA-256 of the DLL inside a stock script container, without its debug data; empty when the container is malformed.
std::string stock_dll_sha256(std::span<const u8> container);

// SHA-256 of the C++ the editor generates when it rebuilds a script (recompile_source). No shown name enters that
// C++, so the editor and mod_load agree on it.
std::string generated_cpp_sha256(std::string_view cpp);

// SHA-256 of everything else that decides a rebuilt DLL: the pinned compiler, its switches and the runtime source.
std::string script_build_basis();

enum class LiftOutcome { Equivalent, Differs, Refused };

struct LiftVerdict {
    u64         asset{};
    std::string stock_dll;   // stock_dll_sha256
    std::string cpp;         // generated_cpp_sha256
    LiftOutcome outcome{LiftOutcome::Refused};
};

class LiftVerdicts {
public:
    // Malformed rows and scripts listed twice are left out. A table judged under another script_build_basis() holds
    // no rows. `problem` says what was left out.
    static LiftVerdicts parse(std::string_view text, std::string_view build_basis, std::string* problem = nullptr);
    static LiftVerdicts load(const std::filesystem::path& file, std::string* problem = nullptr);

    std::optional<LiftOutcome> find(u64 asset, std::string_view stock_dll, std::string_view cpp) const;
    // The row whatever its hashes: for reporting what changed, never for trusting it.
    const LiftVerdict* row(u64 asset) const;
    std::size_t        size() const noexcept { return rows_.size(); }

private:
    std::unordered_map<u64, LiftVerdict> rows_;
};

// `judged_by` names the compiler and oracle for a reader; nothing checks it.
void write_lift_verdicts(std::ostream&, std::vector<LiftVerdict> verdicts, std::string_view build_basis, std::string_view judged_by);

}  // namespace echo::script
