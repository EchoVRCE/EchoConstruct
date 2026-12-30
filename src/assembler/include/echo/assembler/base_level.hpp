#pragma once
// The stock level a map's indices are relative to. The PC provider is today's behaviour (it reads the PC
// corpus); the Quest provider (Q3) reads the parent's Quest twin through the PC codecs, which is legal because
// visibility and static instances are layout-identical. Q9 threads it into the visibility stage and the bake
// occluder input. How PC instance indices map onto the twin's instances is still open (audit M3').
#include <echo/codecs/visibility_resource.hpp>
#include <echo_contracts.hpp>

namespace echo {

struct StockInstanceTable;   // defined with the Quest provider (Q3)

class BaseLevelProvider {
public:
    virtual ~BaseLevelProvider() = default;
    virtual Result<codecs::VisibilityResource> visibility(u64 parent_level) const = 0;
    virtual Result<StockInstanceTable> instances(u64 parent_level) const = 0;   // bake occluders
};

}  // namespace echo
