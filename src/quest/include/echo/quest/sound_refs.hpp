#pragma once
// CarryInputs::referenced_events for one level (QUEST_EXPORT_DESIGN C2): the events the level plays from each of its
// sound banks, in place of "every event the bank defines".
#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include <echo/quest/emit.hpp>

namespace echo::quest {

// `rows` is every row of the level, its CWWiseSoundBankResource rows included. A bank's referenced events are the
// events it defines that the level's other rows name: as a u32 at any byte offset (component fields, script
// immediates) or as the Wwise hash (FNV-1, lower case) of a [A-Za-z0-9_] run (an event named by its text). A bank none
// of whose events is named keeps every event it defines: nothing seen is not proof that nothing plays. A bank that is
// not among `rows` answers empty. The rows need only live for the call. `more`, when set, hands the scan further
// non-bank row bytes one at a time, as if they were in `rows` (rows too large to hold all at once).
using RowBytesVisitor = std::function<void(const std::function<void(std::span<const u8>)>&)>;
std::function<std::vector<u32>(u64 bank)> level_referenced_events(std::span<const EmitRow* const> rows, const RowBytesVisitor& more = {});

u32 wwise_name_id(std::string_view name);

}  // namespace echo::quest
