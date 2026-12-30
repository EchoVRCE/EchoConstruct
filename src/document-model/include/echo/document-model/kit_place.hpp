#pragma once
// How a kit placement moves a member's world-frame fields (FROMSCRATCH_PLAN §10.3, K-13;
// data/kits/frames.tsv). Insertion (persist::author_add_kit) and KT's tube splines call it.
#include <span>
#include <string_view>

#include <echo/document-model/kit.hpp>
#include <echo_contracts.hpp>

namespace echo::kits {

// The rigid map a placement applies: p' = rot * p + pos, i.e. at * anchor^-1 (scale is not placed).
struct KitPlacement {
    Quat rot;
    Vec3 pos;
};
KitPlacement kit_placement(const Trs& anchor, const Trs& at);
Vec3 place_point(const KitPlacement&, const Vec3&);
Quat place_rotation(const KitPlacement&, const Quat&);
// Moves one component's world-frame fields (record and nested) by frames.tsv: WorldPoint fields rigidly,
// WorldDirection fields by the rotation only. KIT.FRAME_UNKNOWN when a Vec3 or Quat field has no applying
// row. A component of a system with no record layout is left as it is, with a KIT.FRAME_UNREAD warning. host_at_identity: the owner sits at the
// identity pose in the source and once placed (FrameContext).
Status apply_kit_frames(model::ComponentInstance&, std::span<const FrameRow>, const KitPlacement&, bool owner_has_parent,
                        bool host_at_identity);
// "CEventCRWin10"; empty for a system with no record layout.
std::string_view cr_type_name(CsNameHash) noexcept;

}  // namespace echo::kits
