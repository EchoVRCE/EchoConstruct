#pragma once
// What each cell of a planned visibility file lists: the zone's own string, then what the zones around the player say.
//
// The invariant, for every point a player can stand on: whatever any zone holding the player says is visible, is
// visible. A zone the user drew says so of itself and of every drawn zone it is not set to hide; one of the level's own
// zones only of what the user set it to see. Only when no zone says so does the hide of another zone count.
#include <array>
#include <optional>
#include <utility>
#include <vector>

#include <echo/visbuild/vis_build.hpp>

#include "vis_boxes.hpp"

namespace echo::visbuild {

using Words = std::vector<u32>;
using Categories = std::array<codecs::VisibilityCategory, codecs::kVisibilityCategories>;

const BuildFaults& build_faults() noexcept;

inline void set_bit(Words& w, u32 bit) { w[bit / 32] |= 1u << (bit % 32); }
inline bool get_bit(const u32* w, u32 bit) { return (w[bit / 32] >> (bit % 32) & 1u) != 0; }
inline void or_into(Words& d, const Words& s) {
    for (std::size_t i = 0; i < d.size(); ++i) d[i] |= s[i];
}
inline u64 grid_cells(const codecs::VisibilityGrid& g) { return static_cast<u64>(g.x) * g.y * g.z; }
inline bool baked_carried(const PlanZone& z) {
    return z.kind == ZoneKind::Stock && z.mode == VisZoneMode::Baked && z.geometry_as_carried;
}
inline bool sees_all(const PlanZone& z) { return z.mode == VisZoneMode::AllVisible; }

// Carries a string of the remapped (carried) layout into the output layout, category by category.
struct Relayout {
    const Categories& from;
    const Categories& to;
    u32               from_words, to_words;
    bool              same;
    Relayout(const Categories& f, const Categories& t, u32 fw, u32 tw);
    void operator()(u32* dst, const u32* src) const;
};

// OR of the remapped strings over one stock volume's carried cells.
Words carried_union(const codecs::VisibilityResource& baked, u32 volume, u64 first_cell);

// The user hid the drawn zone `to` from `from`. What goes with it is zone_hides' to say, object by object.
bool hides_room(const VisPlan&, u32 from, u32 to);

// What rule zone `a` says of an object to a player standing in it.
bool zone_hides(const VisPlan&, u32 a, const PlanObject&);
bool zone_keeps(const VisPlan&, u32 a, const PlanObject&);   // visible: no other zone's hide counts
bool zone_shows(const VisPlan&, u32 a, const PlanObject&);   // the user's own See: drawn even where the level leaves it out

// The same as strings, a word at a time. A row several objects share may be off: decide_row has the answer there.
class CellStrings {
public:
    explicit CellStrings(const VisPlan&);

    struct Says {
        Words hides, keeps, shows;
        bool  hides_any{}, shows_any{};
    };
    const Says& says(u32 rule_zone) const { return says_[rule_zone]; }
    bool        anything_said() const { return anything_said_; }

    // The string of one uncut cell of a zone, before the zones around the player have their say.
    void base(u32 zone, u64 source_cell, Words& out);
    // Rows hidden from, and shown to, a player anywhere in a space that `held_by` hold and `meets` meet.
    void around(const std::vector<u32>& held_by, const std::vector<u32>& meets, Words& hidden, Words& shown) const;

    const std::vector<std::pair<u8, u32>>& shared_rows() const { return shared_; }   // category, index

private:
    struct ZoneBase {
        Words keep, add;   // (carried string & keep) | add
        bool  carried{};
    };
    const ZoneBase& zone_base(u32 zone);

    const VisPlan&                       p_;
    u32                                  words_;
    Relayout                             relayout_;
    Words                                valid_, trailing_, baked_rows_, always_, unlocated_;
    Words                                carried_lights_, new_lights_, lights_elsewhere_, region_carried_, region_new_, region_all_;
    std::vector<Words>                   located_, tied_, unions_;   // per rule zone
    std::vector<Says>                    says_;
    std::vector<std::pair<u8, u32>>      shared_;
    std::vector<std::optional<ZoneBase>> bases_;
    bool                                 anything_said_ = false;
};

// Which piece of a zone holds its cell, and the cell of the uncut zone it was cut from.
struct PieceCell {
    const PlanPiece* piece{};
    u64              source{};
};
PieceCell piece_at(const PlanZone&, u64 cell_in_zone) noexcept;

PlanPiece whole_zone(const VisPlan&, u32 zone);

// Cuts the cells that a user's zone meets where that zone hides or shows something, along the zone's faces. The other
// cells stay as they are. `room` is how many volumes may be added.
void cut_cells(VisPlan&, std::size_t room);

}  // namespace echo::visbuild
