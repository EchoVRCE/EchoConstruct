#pragma once
// Helpers the QS1 step rules share (steps_material.cpp, steps_carry.cpp). Not a public header.
#include <cstdio>
#include <string>
#include <string_view>

#include <echo/foundation/id_name.hpp>
#include <echo/quest/report.hpp>
#include <echo/quest/rules.hpp>

namespace echo::quest {
using foundation::id_name;
using foundation::IdKind;
}  // namespace echo::quest

namespace echo::quest::detail {

struct IdSubject {   // 2.2: a refusal about one object keeps it as an id beside its name
    u64    id{};
    IdKind kind{IdKind::Object};
};

inline Diagnostic stop_about(std::string code, std::string message, IdSubject s) {
    return Diagnostic{Severity::Blocking, std::move(code), std::move(message), id_name(s.id, s.kind), std::nullopt, s.id, s.kind};
}

inline Status blocking(std::string code, std::string message, std::string subject) {
    Status status;
    status.add(Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt});
    return status;
}

inline Status blocking(std::string code, std::string message, IdSubject subject) {
    Status status;
    status.add(stop_about(std::move(code), std::move(message), subject));
    return status;
}

// The CPU (or sidecar) Win10 hash of a census type name; 0 when the census has no such type.
inline u64 family_type_hash(std::string_view name, bool sidecar = false) {
    for (const FamilyType& t : quest_family_types())
        if (t.sidecar == sidecar && t.name == name) return t.win10;
    return 0;
}

// The sidecar (GPU) hash paired with a CPU census type; 0 for a sidecar or unknown type.
inline u64 family_sidecar_type(u64 win10) {
    for (const FamilyType& t : quest_family_types())
        if (t.win10 == win10) return t.sidecar ? 0 : family_type_hash(t.name, true);
    return 0;
}

inline std::string family_type_name(u64 win10) {
    for (const FamilyType& t : quest_family_types())
        if (t.win10 == win10) return std::string(t.name) + (t.sidecar ? " (GPU)" : "");
    return id_name(win10, IdKind::Object);
}

// Step and severity come from the rule code, so an entry can never disagree with its template row.
inline ConversionEntry make_entry(std::string_view code, Family family, std::string_view subject, const EmitRow& row,
                                  std::string original, std::string replacement, std::string reason, bool unverified) {
    ConversionEntry e;
    const RuleCode* rule = find_rule_code(code);
    e.step = rule != nullptr ? rule->step : Step::Same;
    e.severity = rule != nullptr ? rule->severity : Severity::Blocking;
    e.unverified = unverified;
    e.rule = std::string(code);
    e.family = std::string(family_name(family));
    e.subject = std::string(subject);
    e.type = row.type;
    e.name = row.name;
    e.original = std::move(original);
    e.replacement = std::move(replacement);
    e.reason = std::move(reason);
    return e;
}

inline Status no_dropped_step(Family family, std::string_view subject) {
    return blocking("QUEST.EMIT.NO_RULE",
                    std::string(family_name(family)) + " has no (c) step: the (b) step always finds a candidate, so reaching (c) is a defect",
                    std::string(subject));
}

}  // namespace echo::quest::detail
