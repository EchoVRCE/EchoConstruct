// Roles, the `why` taxonomy and singletons.tsv.
#include <echo/document-model/kit.hpp>

#include <echo/foundation/hex_key.hpp>

#include <charconv>
#include <ostream>
#include <system_error>
#include <string>
#include <vector>

namespace echo::kits {
namespace {

struct RoleName {
    Role             role;
    std::string_view token;
};
constexpr RoleName kRoles[] = {
    {Role::Spawn, "spawn"},
    {Role::Goal, "goal"},
    {Role::Disc, "disc"},
    {Role::EventZone, "event-zone"},
    {Role::Launcher, "launcher"},
    {Role::CaptureVolume, "capture-volume"},
    {Role::Payload, "payload"},
    {Role::TrackPoint, "track-point"},
    {Role::TrackMover, "track-mover"},
    {Role::LoadoutTerminal, "loadout-terminal"},
    {Role::SoundHost, "sound-host"},
    {Role::RulesActor, "rules-actor"},
    {Role::NetSettings, "netsettings"},
    {Role::ScriptHost, "script-host"},
    {Role::ModeLogicHost, "mode-logic-host"},
    {Role::SwapHost, "swap-host"},
    {Role::BalanceOwner, "balance-owner"},
    {Role::GunPool, "gun-pool"},
    {Role::SpectatorCamera, "spectator-camera"},
};

bool lower_hex(std::string_view s) {
    if (s.empty()) return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::optional<u64> parse_hex16(std::string_view s) {
    if (s.size() != 16 || !lower_hex(s)) return std::nullopt;
    u64 v = 0;
    std::from_chars(s.data(), s.data() + s.size(), v, 16);
    return v;
}

// 0x + 1..8 lowercase hex digits, no leading zero unless the value is 0 (one spelling per value).
std::optional<u32> parse_offset(std::string_view s) {
    if (s.size() < 3 || s.size() > 10 || s.substr(0, 2) != "0x") return std::nullopt;
    const std::string_view d = s.substr(2);
    if (!lower_hex(d) || (d.size() > 1 && d[0] == '0')) return std::nullopt;
    u32 v = 0;
    std::from_chars(d.data(), d.data() + d.size(), v, 16);
    return v;
}

bool name_chars(std::string_view s, bool dots) {
    if (s.empty()) return false;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'
                        || (dots && c == '.');
        if (!ok) return false;
    }
    return true;
}

Result<Why> unknown(std::string_view text) {
    return Result<Why>(std::vector<Diagnostic>{Diagnostic{
        Severity::Blocking, "KIT.WHY.UNKNOWN",
        "'" + std::string(text) + "' is not a kit member reason (root:<role>, ref:<from>.<field>, parent-of, child-of, "
            "script-host:<asset>, alias:<hash>, tail-ref:<table>+<offset>, balance-owner)",
        std::string(text), {}}});
}

}  // namespace

std::string_view role_token(Role r) noexcept {
    for (const RoleName& n : kRoles) {
        if (n.role == r) return n.token;
    }
    return {};
}

std::optional<Role> role_from_token(std::string_view token) noexcept {
    for (const RoleName& n : kRoles) {
        if (n.token == token) return n.role;
    }
    return std::nullopt;
}

void write_why(std::ostream& out, const Why& w) {
    using foundation::HexKey;
    switch (w.kind) {
        case WhyKind::Root: out << "root:" << role_token(w.role); return;
        case WhyKind::Ref: out << "ref:" << HexKey(w.from) << '.' << w.field; return;
        case WhyKind::ParentOf: out << "parent-of"; return;
        case WhyKind::ChildOf: out << "child-of"; return;
        case WhyKind::ScriptHost: out << "script-host:" << HexKey(w.asset); return;
        case WhyKind::Alias: out << "alias:" << HexKey(w.hash); return;
        case WhyKind::TailRef: out << "tail-ref:" << w.table << '+' << HexKey(w.offset, foundation::k0xHexShort); return;
        case WhyKind::BalanceOwner: out << "balance-owner"; return;
    }
}

Result<Why> parse_why(std::string_view s) {
    Why w;
    if (s == "parent-of") { w.kind = WhyKind::ParentOf; return Result<Why>(w); }
    if (s == "child-of") { w.kind = WhyKind::ChildOf; return Result<Why>(w); }
    if (s == "balance-owner") { w.kind = WhyKind::BalanceOwner; return Result<Why>(w); }
    if (s.starts_with("root:")) {
        const std::optional<Role> role = role_from_token(s.substr(5));
        if (!role) return unknown(s);
        w.kind = WhyKind::Root;
        w.role = *role;
        return Result<Why>(w);
    }
    if (s.starts_with("ref:")) {
        const std::string_view rest = s.substr(4);
        const std::optional<u64> from = rest.size() > 17 && rest[16] == '.' ? parse_hex16(rest.substr(0, 16)) : std::nullopt;
        if (!from || !name_chars(rest.substr(17), true)) return unknown(s);
        w.kind = WhyKind::Ref;
        w.from = *from;
        w.field = std::string(rest.substr(17));
        return Result<Why>(w);
    }
    if (s.starts_with("script-host:") || s.starts_with("alias:")) {
        const bool host = s.starts_with("script-host:");
        const std::optional<u64> v = parse_hex16(s.substr(host ? 12 : 6));
        if (!v) return unknown(s);
        w.kind = host ? WhyKind::ScriptHost : WhyKind::Alias;
        (host ? w.asset : w.hash) = *v;
        return Result<Why>(w);
    }
    if (s.starts_with("tail-ref:")) {
        const std::string_view rest = s.substr(9);
        const std::size_t plus = rest.rfind('+');
        if (plus == std::string_view::npos || !name_chars(rest.substr(0, plus), false)) return unknown(s);
        const std::optional<u32> offset = parse_offset(rest.substr(plus + 1));
        if (!offset) return unknown(s);
        w.kind = WhyKind::TailRef;
        w.table = std::string(rest.substr(0, plus));
        w.offset = *offset;
        return Result<Why>(w);
    }
    return unknown(s);
}

// Header, verbatim: table levels max_rows. `table` is the CR type name without the CRWin10 suffix,
// `levels` the stock levels holding the table (>= 1), `max_rows` its largest row count in any of them (<= 1).
Result<std::vector<std::string>> parse_singletons(std::string_view tsv) {
    constexpr std::string_view kHeader = "table\tlevels\tmax_rows";
    std::vector<std::string> tables;
    std::size_t line_no = 0;
    auto refuse = [&](std::string why) {
        return Result<std::vector<std::string>>(std::vector<Diagnostic>{Diagnostic{
            Severity::Blocking, "KIT.SINGLETONS.PARSE", "singletons.tsv line " + std::to_string(line_no) + ": " + why,
            {}, {}}});
    };
    while (!tsv.empty()) {
        const std::size_t eol = tsv.find('\n');
        std::string_view line = tsv.substr(0, eol);
        tsv = eol == std::string_view::npos ? std::string_view{} : tsv.substr(eol + 1);
        ++line_no;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line_no == 1) {
            if (line != kHeader) return refuse("the header must be 'table<TAB>levels<TAB>max_rows'");
            continue;
        }
        if (line.empty()) continue;
        std::vector<std::string_view> cols;
        for (std::size_t start = 0;;) {
            const std::size_t tab = line.find('\t', start);
            cols.push_back(line.substr(start, tab - start));
            if (tab == std::string_view::npos) break;
            start = tab + 1;
        }
        if (cols.size() != 3) return refuse("expected 3 columns, found " + std::to_string(cols.size()));
        if (!name_chars(cols[0], false) || cols[0].ends_with("CRWin10")) return refuse("'" + std::string(cols[0]) + "' is not a CR type name");
        u32 levels = 0, max_rows = 0;
        const auto lv = std::from_chars(cols[1].data(), cols[1].data() + cols[1].size(), levels);
        const auto mr = std::from_chars(cols[2].data(), cols[2].data() + cols[2].size(), max_rows);
        if (lv.ec != std::errc{} || lv.ptr != cols[1].data() + cols[1].size() || levels == 0) return refuse("levels must be a positive count");
        if (mr.ec != std::errc{} || mr.ptr != cols[2].data() + cols[2].size() || max_rows > 1) return refuse("max_rows must be 0 or 1");
        for (const std::string& t : tables) {
            if (t == cols[0]) return refuse("'" + t + "' is listed twice");
        }
        tables.emplace_back(cols[0]);
    }
    if (line_no == 0) return refuse("the file is empty");
    return Result<std::vector<std::string>>(std::move(tables));
}

bool holds_gun_pool(const Kit& kit) {
    for (const Member& m : kit.members) {
        if (root_role(m.why) == Role::GunPool) return true;
    }
    return false;
}

}  // namespace echo::kits
