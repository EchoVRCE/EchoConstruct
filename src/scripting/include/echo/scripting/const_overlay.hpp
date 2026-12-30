#pragma once
// Values-only editing of a stock script (SCRIPTING_V3 §4.3, ladder rung 3). An edited constant is
// written in place when its site is an immediate, and otherwise the one instruction that loads it is
// redirected to a copy in a new section: MSVC pools float literals, so the pooled value belongs to
// every other use of it and is never written.
#include <echo/scripting/lift_facts.hpp>

#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace echo::script {

struct ConstEdit {
    u64         asset{};
    std::string node;      // "node_<hex>", as the lift names it
    std::string port;      // "targetpos.x" for one lane of a vector port
    u64         new_bits{};
};

struct ConstSiteCensus {
    u32 constants{};
    u32 imm{};
    u32 rdata{};
    u32 rdata_shared{};   // rdata sites whose bytes other instructions also reference
    u32 site_form{};      // no immediate and no RIP-relative load feeds the store
};

// Fills `site` on every constant of `facts` from the DLL the facts were lifted from.
ConstSiteCensus locate_const_sites(std::span<const u8> dll, LiftFacts& facts);

// The edit, if the constant's site can carry `new_bits`. Refuses SCR.PATCH.NO_CONSTANT,
// SCR.PATCH.SITE_FORM (naming node and port), SCR.PATCH.WIDTH or SCR.PATCH.IMM_RANGE.
Result<ConstEdit> author_const_edit(const LiftFacts&, u64 asset, std::string_view node, std::string_view port,
                                    u64 new_bits);

struct ConstPatchSite {
    ConstSite       site;
    std::vector<u8> bytes;   // imm: the new immediate. rdata: the whole new load block.
};
struct ConstPatchPlan {
    std::vector<ConstPatchSite> sites;   // one per distinct site, ascending file offset
};

Result<ConstPatchPlan> plan_const_edits(std::span<const u8> dll, const LiftFacts&, std::span<const ConstEdit>);
Result<std::vector<u8>> apply_const_plan(std::vector<u8> dll, const ConstPatchPlan&);

// Checks a patched copy against the image it was made from, independently of the writer:
//   SCR.PATCH.OTHER_USERS  a pooled block the plan redirected away from is no longer byte-identical;
//   SCR.PATCH.DIFF         a byte differs outside the planned immediates and disp32s (re-decoded from the
//                          patched code), the new section and the header fields, or a redirected load
//                          does not read the planned block.
Status verify_const_patch(std::span<const u8> before, std::span<const u8> after, const ConstPatchPlan&);

// plan, apply and verify. `dll` is the stock DLL, or the rekeyed copy of it when the level is also
// renamed: the rekey only rewrites imm64s in place, so the sites lifted from stock still hold.
Result<std::vector<u8>> apply_const_edits(std::vector<u8> dll, const LiftFacts&, std::span<const ConstEdit>);

}  // namespace echo::script
