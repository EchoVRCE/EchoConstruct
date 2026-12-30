#pragma once
// The hook for the community's Quest combat work (QUEST_EXPORT_DESIGN §11, §12.4). The registry is empty until a
// provider is added; every combat row then carries as QS.F3.COMBAT_CARRY.
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/quest/rules.hpp>

namespace echo::quest {

class CombatPortProvider {
public:
    virtual ~CombatPortProvider() = default;
    virtual std::string_view name() const noexcept = 0;
    virtual std::span<const u64> win10_types() const noexcept = 0;
    // nullopt: no proven form, the row carries (QS.F3.COMBAT_CARRY). Otherwise the Quest rows and the reason text.
    virtual std::optional<Result<EmitGroup>> port(const EmitGroup&, const EmitContext&) const = 0;
};
class CombatPortRegistry {
public:
    void add(std::unique_ptr<CombatPortProvider>);   // a null provider is ignored
    // The first added provider that lists the type; nullptr when none does.
    const CombatPortProvider* find(u64 win10_type) const noexcept;

private:
    std::vector<std::unique_ptr<CombatPortProvider>> providers_;
};
CombatPortRegistry& combat_ports();   // empty by default; add providers before the first export

// One row of quest_combat_port.inc, filled only from evidence (R3). Only Proven rows are listed by the provider's
// win10_types(); a Carried row documents what was checked and keeps the part on QS.F3.COMBAT_CARRY.
enum class CombatProof : u8 { Carried, Proven };
struct CombatEvidenceRow {
    u64              win10_type;
    CombatProof      proof;
    std::string_view runtime;    // the runtime build the evidence is for
    std::string_view evidence;   // where the proof is: a headset run, a commit, a capture
};
// Adds "nevr-runtime combat (evidence table)" to combat_ports(). The app calls it once at startup. It is consulted
// only for a request whose Quest runtime is nevr.
void register_evidence_combat_port();

}  // namespace echo::quest
