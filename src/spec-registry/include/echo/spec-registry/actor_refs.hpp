#pragma once
// Typed actor-reference fields declared beside their layouts (FS_SEAMS1.md §7).
// Each names a Sym field (registry::ValueKind::Sym, a full 64-bit nodeid) at a measured offset. The model's
// is_actor_reference_field / gameplay_references include them, so classify_source_value, author_link_copies
// and kit_closure step 3 treat them as references. Never a blind 8-byte scan.
#include <span>
#include <string_view>

namespace echo::registry {

struct ActorRefDecl {
    std::string_view type_name;    // e.g. "CR15NetGunCRWin10"
    std::string_view field_name;   // the registry field name at the measured offset
};
std::span<const ActorRefDecl> actor_reference_decls() noexcept;   // every group's, in group ordinal order

}  // namespace echo::registry
