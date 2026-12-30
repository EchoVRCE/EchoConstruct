#pragma once
// A Mint member copy's name (FWR-113 B1): its identity keeps today's bytes (K), and what a person reads goes through
// the display namer (N). P1 implements, P2 and P4 consume.

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <echo_contracts.hpp>

namespace echo::kits { struct Kit; }

namespace echo::persistence {

struct KitKey {   // a kit's identity; a stock kit is keyed by its stock actor
    enum class Stock : u8 { None, Kiosk, Button } stock = Stock::None;
    u64         actor = 0;   // Kiosk/Button
    std::string text;        // None: the authored key (e.g. "arena_match"), already a real name
};

struct MintedName {   // a Mint member copy's identity (row 13)
    std::string map;            // the export name at mint time; empty: unscoped
    KitKey      kit;
    std::string member_local;   // the source actor's local name; empty when it has none
    u64         member_nodeid = 0;   // spelled "actor_%016llx" when member_local is empty
    u32         counter = 1;         // "_(<n>)" from 2 on
};

// Identity (K): today's bytes, pinned by the legacy oracle. The kit key is "kiosk_%016llx" | "button_%016llx" | text;
// the minted name is "<map>/kit/<key>/<local>[_(<n>)]" through keys::map_scoped. THE listed R1 site (2.3).
Result<std::string> minted_identity(const MintedName&);
std::string kit_identity(const KitKey&);
void write_kit_key(std::ostream&, const KitKey&);
std::optional<KitKey> parse_kit_key(std::string_view key);             // parse_hex for the stock forms, else text
std::optional<MintedName> parse_minted(std::string_view actor_name);   // with or without the "<map>/" scope

// Display (N), never identity. Kit name: the Kit's title when given, else id_name(actor, Actor) for a stock key, else
// the key text. Member name: member_local, else id_name(member_nodeid, Actor). Minted: "<kit name> <member name>[ <n>]".
std::string kit_shown_name(const KitKey&, const kits::Kit* known = nullptr);
std::string minted_shown_name(const MintedName&, const kits::Kit* known = nullptr);

// THE one step from an actor's stored name (model::Actor::name, or a copy of it such as a subject) to the text a
// person or agent reads.
//   minted: is_minted_name(stored), parse_minted(stored) succeeds, and minted_identity(*m) == stored byte for byte
//           -> minted_shown_name(*m, known). Because of the round trip, a path or key that merely contains "kit/" is
//           never rewritten.
//   else:   the stored name unchanged. An empty name stays empty, and the caller keeps its own fallback words.
// Cost: a non-minted name costs one find of "kit/" and, in the draw form, no allocation. Only a minted copy is parsed
// and composed. It runs on the main thread, or on a worker under ScopedIdNamer, like minted_shown_name.
bool is_minted_name(std::string_view stored) noexcept;   // "kit/" at 0 or right after a '/': a prefilter, not a verdict

class ShownActorName;
// Draw form (tooltips, overlays, per-row labels): no allocation for a non-minted name. Use `.view()` inside the
// expression that draws it; `auto v = shown_actor_view(x).view();` dangles once x is minted (P0b's minted rule).
ShownActorName shown_actor_view(std::string_view stored, const kits::Kit* known = nullptr);
// Message and label form.
std::string shown_actor_name(std::string_view stored, const kits::Kit* known = nullptr);

// The draw form's result (FWR-114 mR2). Each call owns its own text, so any number of them in one full-expression
// never share a buffer. view() borrows `stored` for a non-minted name and the owned text for a minted one; it is valid
// while this object and `stored` live, which for a temporary is the end of the full-expression. Only
// shown_actor_view makes one, so a draw site cannot pick the owning constructor and allocate every frame.
class ShownActorName {
public:
    std::string_view view() const noexcept { return is_minted_ ? std::string_view(minted_) : stored_; }
    bool minted() const noexcept { return is_minted_; }   // the identity verdict: decide on this, never on view()'s text

private:
    friend ShownActorName shown_actor_view(std::string_view stored, const kits::Kit* known);
    explicit ShownActorName(std::string_view stored) noexcept : stored_(stored) {}
    explicit ShownActorName(std::string minted) noexcept : minted_(std::move(minted)), is_minted_(true) {}

    std::string_view stored_;
    std::string      minted_;
    bool             is_minted_ = false;
};

}  // namespace echo::persistence
