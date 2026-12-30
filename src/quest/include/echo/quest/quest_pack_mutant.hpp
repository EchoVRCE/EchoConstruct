#pragma once
// Test-only switches that break one guard of the headset pack writer, so each must-fail row proves its check can fail.
#include <echo/foundation/primitives.hpp>

namespace echo::quest {

enum class QuestPackMutant : u8 {
    None,
    ReplaceWithoutAck,     // write_quest_pack accepts replace_level without the Replace / Cancel answer
    SilentStockSentence,   // quest_stock_replacement_message leaves out the replaced level and the row count
    AcceptZeroId,          // write_quest_pack writes a pack for stock manifest id 0
    ExtendedManifestOnly,  // the KEY_CONFLICT and replace checks ignore the Quest data's other stock manifests
};
void            set_quest_pack_mutant(QuestPackMutant) noexcept;
QuestPackMutant quest_pack_mutant() noexcept;

}  // namespace echo::quest
