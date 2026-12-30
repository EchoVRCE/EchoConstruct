#include <echo/document-model/minted_name.hpp>

#include <echo/document-model/kit.hpp>
#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>
#include <echo/foundation/keys.hpp>

#include <charconv>
#include <ostream>
#include <sstream>

namespace echo::persistence {
namespace {

constexpr std::string_view kKitPart = "kit/";
constexpr std::string_view kKioskPrefix = "kiosk_";
constexpr std::string_view kButtonPrefix = "button_";
constexpr std::string_view kUnnamedMemberPrefix = "actor_";

void write_member_local(std::ostream& out, const MintedName& m) {
    if (m.member_local.empty()) {
        out << kUnnamedMemberPrefix << foundation::HexKey(m.member_nodeid, foundation::kHex16);
    } else {
        out << m.member_local;
    }
}

// "_(<n>)" with n >= 2 and no leading zero: the counter minted_identity writes; anything else is part of the local.
std::optional<u32> counter_suffix(std::string_view local, std::size_t& stem_length) {
    if (!local.ends_with(')')) return std::nullopt;
    const std::size_t open = local.rfind("_(");
    if (open == std::string_view::npos || open == 0) return std::nullopt;
    const std::string_view digits = local.substr(open + 2, local.size() - open - 3);
    if (digits.empty() || digits.front() == '0') return std::nullopt;
    u32 n = 0;
    const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
    if (ec != std::errc{} || end != digits.data() + digits.size() || n < 2) return std::nullopt;
    stem_length = open;
    return n;
}

bool kit_matches(const kits::Kit* known, const KitKey& key) {
    return known != nullptr && !known->title.empty() && known->key == kit_identity(key);
}

}  // namespace

void write_kit_key(std::ostream& out, const KitKey& key) {
    switch (key.stock) {
        case KitKey::Stock::Kiosk: out << kKioskPrefix << foundation::HexKey(key.actor, foundation::kHex16); return;
        case KitKey::Stock::Button: out << kButtonPrefix << foundation::HexKey(key.actor, foundation::kHex16); return;
        case KitKey::Stock::None: out << key.text; return;
    }
}

// A stock key is cut out of an unscoped "kit/<key>/<local>" identity, so minted_identity stays the one builder
// that spells a kit key into text (FWR-138). Unscoped, minted_identity cannot fail.
std::string kit_identity(const KitKey& key) {
    if (key.stock == KitKey::Stock::None) return key.text;
    constexpr std::string_view kLocal = "m";
    std::string identity = minted_identity({.kit = key, .member_local = std::string(kLocal)}).value();
    return identity.substr(kKitPart.size(), identity.size() - kKitPart.size() - 1 - kLocal.size());
}

Result<std::string> minted_identity(const MintedName& m) {
    std::ostringstream local;
    local << kKitPart;
    write_kit_key(local, m.kit);
    local << '/';
    write_member_local(local, m);
    if (m.counter > 1) local << "_(" << m.counter << ')';
    if (m.map.empty()) return Result<std::string>(std::move(local).str());
    Result<keys::MapScopedKey> scoped = keys::map_scoped(m.map, std::move(local).str());
    if (!scoped.has_value()) {
        return Result<std::string>(std::vector<Diagnostic>(scoped.diagnostics().begin(), scoped.diagnostics().end()));
    }
    return Result<std::string>(std::move(scoped.value().name));
}

std::optional<KitKey> parse_kit_key(std::string_view key) {
    if (key.empty()) return std::nullopt;
    const auto stock_form = [&](std::string_view prefix, KitKey::Stock stock) -> std::optional<KitKey> {
        if (!key.starts_with(prefix)) return std::nullopt;
        const std::string_view digits = key.substr(prefix.size());
        const std::optional<u64> actor = foundation::parse_hex(digits, foundation::kHex16);
        // Only the exact spelling kit_identity writes is a stock key; any other text stays the authored key.
        if (!actor || !foundation::HexKey(*actor, foundation::kHex16).spells(digits)) return std::nullopt;
        return KitKey{stock, *actor, {}};
    };
    if (std::optional<KitKey> kiosk = stock_form(kKioskPrefix, KitKey::Stock::Kiosk)) return kiosk;
    if (std::optional<KitKey> button = stock_form(kButtonPrefix, KitKey::Stock::Button)) return button;
    return KitKey{KitKey::Stock::None, 0, std::string(key)};
}

std::optional<MintedName> parse_minted(std::string_view actor_name) {
    MintedName m;
    std::string_view rest = actor_name;
    if (!rest.starts_with(kKitPart)) {
        const std::size_t slash = rest.find('/');
        if (slash == std::string_view::npos || !rest.substr(slash + 1).starts_with(kKitPart)) return std::nullopt;
        m.map = std::string(rest.substr(0, slash));
        rest.remove_prefix(slash + 1);
    }
    rest.remove_prefix(kKitPart.size());
    const std::size_t key_end = rest.find('/');
    if (key_end == std::string_view::npos || key_end == 0) return std::nullopt;
    std::optional<KitKey> kit = parse_kit_key(rest.substr(0, key_end));
    if (!kit) return std::nullopt;
    m.kit = std::move(*kit);
    std::string_view local = rest.substr(key_end + 1);
    if (local.empty() || local.find('/') != std::string_view::npos) return std::nullopt;
    std::size_t stem_length = local.size();
    if (const std::optional<u32> n = counter_suffix(local, stem_length)) {
        m.counter = *n;
        local = local.substr(0, stem_length);
    }
    if (local.starts_with(kUnnamedMemberPrefix)) {
        const std::string_view digits = local.substr(kUnnamedMemberPrefix.size());
        if (const std::optional<u64> nodeid = foundation::parse_hex(digits, foundation::kHex16);
            nodeid && foundation::HexKey(*nodeid, foundation::kHex16).spells(digits)) {
            m.member_nodeid = *nodeid;
            return m;
        }
    }
    m.member_local = std::string(local);
    return m;
}

std::string kit_shown_name(const KitKey& key, const kits::Kit* known) {
    if (kit_matches(known, key)) return known->title;
    if (key.stock != KitKey::Stock::None) return foundation::id_name(key.actor, foundation::IdKind::Actor);
    return key.text;
}

std::string minted_shown_name(const MintedName& m, const kits::Kit* known) {
    std::string shown = kit_shown_name(m.kit, known);
    shown += ' ';
    shown += m.member_local.empty() ? foundation::id_name(m.member_nodeid, foundation::IdKind::Actor) : m.member_local;
    if (m.counter > 1) {
        shown += ' ';
        shown += std::to_string(m.counter);
    }
    return shown;
}

bool is_minted_name(std::string_view stored) noexcept {
    for (std::size_t at = stored.find(kKitPart); at != std::string_view::npos; at = stored.find(kKitPart, at + 1)) {
        if (at == 0 || stored[at - 1] == '/') return true;
    }
    return false;
}

ShownActorName shown_actor_view(std::string_view stored, const kits::Kit* known) {
    if (!is_minted_name(stored)) return ShownActorName(stored);
    const std::optional<MintedName> m = parse_minted(stored);
    if (!m) return ShownActorName(stored);
    // A path or key that only contains "kit/" does not re-spell to itself, so it is shown as stored.
    const Result<std::string> identity = minted_identity(*m);
    if (!identity.has_value() || identity.value() != stored) return ShownActorName(stored);
    return ShownActorName(minted_shown_name(*m, known));
}

std::string shown_actor_name(std::string_view stored, const kits::Kit* known) {
    return std::string(shown_actor_view(stored, known).view());
}

}  // namespace echo::persistence
