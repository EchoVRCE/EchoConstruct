#include <ui/fix_registry.hpp>

#include <array>
#include <map>

namespace echo::ui {
namespace {

struct HandlerRow {
    FixHandler handler{};
    FixSafety  safety{FixSafety::Unsafe};
};

struct Registry {
    std::array<HandlerRow, 256>              handlers{};
    std::map<std::string, KnownFix, std::less<>> exact;
    std::vector<KnownFix>                    prefixes;   // code without its '*'
    std::map<std::string, std::pair<KnownFix, FixApplies>, std::less<>> narrow;
    std::vector<std::string>                 errors;
};

// Function-local: registrations run during static initialisation, in no fixed order across files.
Registry& registry() {
    static Registry r;
    return r;
}

std::string fix_name(PreflightFix fix) {
    const std::string_view id = preflight_fix_id(fix);
    return id.empty() ? "#" + std::to_string(static_cast<unsigned>(fix)) : std::string(id);
}

}  // namespace

FixHandlerRegistration::FixHandlerRegistration(PreflightFix fix, FixHandler handler, FixSafety safety) {
    Registry& r = registry();
    if (fix == PreflightFix::None || handler == nullptr) {
        r.errors.push_back("fix " + fix_name(fix) + ": a handler must name a fix and a function");
        return;
    }
    HandlerRow& row = r.handlers[static_cast<std::size_t>(fix)];
    if (row.handler != nullptr) {
        r.errors.push_back("fix " + fix_name(fix) + ": registered twice");
        return;
    }
    row = {handler, safety};
}

FixHandler fix_handler(PreflightFix fix) noexcept { return registry().handlers[static_cast<std::size_t>(fix)].handler; }

bool registered_fix_is_safe(PreflightFix fix) noexcept {
    const HandlerRow& row = registry().handlers[static_cast<std::size_t>(fix)];
    return row.handler != nullptr && row.safety == FixSafety::Safe;
}

KnownFixRegistration::KnownFixRegistration(std::string_view code, PreflightFix fix, std::string_view label) {
    Registry& r = registry();
    const bool prefix = code.ends_with('*');
    const std::string_view key = prefix ? code.substr(0, code.size() - 1) : code;
    if (fix == PreflightFix::None || key.empty()) {
        r.errors.push_back("code " + std::string(code) + ": a known fix must name a code and a fix");
        return;
    }
    KnownFix row{std::string(key), fix, std::string(label)};
    if (prefix) {
        for (const KnownFix& p : r.prefixes) {
            if (p.code == key) {
                r.errors.push_back("code " + std::string(code) + ": registered twice");
                return;
            }
        }
        r.prefixes.push_back(std::move(row));
    } else if (!r.exact.try_emplace(row.code, row).second) {
        r.errors.push_back("code " + std::string(code) + ": registered twice");
    }
}

const KnownFix* known_fix(std::string_view code) noexcept {
    const Registry& r = registry();
    if (const auto it = r.exact.find(code); it != r.exact.end()) return &it->second;
    const KnownFix* best = nullptr;
    for (const KnownFix& p : r.prefixes) {
        if (!code.starts_with(p.code) || (best != nullptr && best->code.size() >= p.code.size())) continue;
        best = &p;
        if (detail::g_fix_registry_mutant == detail::FixRegistryMutant::FirstPrefix) break;
    }
    return best;
}

std::size_t attach_registered_fixes(std::span<PreflightFinding> findings) {
    std::size_t given = 0;
    for (PreflightFinding& f : findings) {
        if (f.fix != PreflightFix::None) continue;
        const KnownFix* row = known_fix(f.code);
        if (row == nullptr) continue;
        f.fix = row->fix;
        f.fix_label = row->label;
        ++given;
    }
    return given;
}

std::optional<PreflightFinding> known_fix_finding(const Issue& issue) {
    const KnownFix* row = known_fix(issue.code);
    if (row == nullptr) return std::nullopt;
    PreflightFinding f;
    f.severity = issue.severity;
    f.code = issue.code;
    f.message = issue.message;
    f.details = issue.details;
    f.go_to = issue.go_to;
    if (issue.actor) f.actors.push_back(*issue.actor);
    f.fix = row->fix;
    f.fix_label = row->label;
    return f;
}

NarrowFixRegistration::NarrowFixRegistration(std::string_view code, PreflightFix fix, std::string_view label, FixApplies applies) {
    Registry& r = registry();
    if (fix == PreflightFix::None || code.empty() || code.ends_with('*') || applies == nullptr) {
        r.errors.push_back("code " + std::string(code) + ": a narrow fix must name an exact code, a fix and its test");
        return;
    }
    KnownFix row{std::string(code), fix, std::string(label)};
    if (!r.narrow.try_emplace(row.code, row, applies).second) r.errors.push_back("code " + std::string(code) + ": narrow fix registered twice");
}

std::size_t attach_narrow_fixes(std::span<PreflightFinding> findings, const model::Document& doc) {
    const Registry& r = registry();
    if (r.narrow.empty()) return 0;
    const bool ignore_applies = detail::g_fix_registry_mutant == detail::FixRegistryMutant::NarrowIgnoresApplies;
    std::size_t given = 0;
    for (PreflightFinding& f : findings) {
        const auto it = r.narrow.find(f.code);
        if (it == r.narrow.end()) continue;
        const auto& [row, applies] = it->second;
        if (f.fix == row.fix || f.alt_fix == row.fix) continue;
        if (f.fix != PreflightFix::None && f.alt_fix != PreflightFix::None) continue;
        if (!ignore_applies && !applies(doc, f)) continue;
        if (f.fix == PreflightFix::None) {
            f.fix = row.fix;
            f.fix_label = row.label;
        } else {
            f.alt_fix = row.fix;
            f.alt_fix_label = row.label;
        }
        ++given;
    }
    return given;
}

std::vector<std::string> fix_registry_errors() { return registry().errors; }

}  // namespace echo::ui
