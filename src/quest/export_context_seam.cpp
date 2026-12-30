// The context's accessors belong to the frozen seam: P1 and P7 tests fill a context by hand and call them.
#include <echo/quest/export_context.hpp>

namespace echo::quest {

TypeClass TypeClassTable::of(u64 win10_type) const noexcept {
    const auto it = by_win10.find(win10_type);
    return it == by_win10.end() ? TypeClass::E0 : it->second;
}

EmitContext QuestExportContext::emit_context() const {
    return EmitContext{Platform::Android, *pc_stock, *quest_stock, *quest_corpus, *roster, classes, scope};
}

QuestPresence QuestExportContext::presence() const {
    return [stock = quest_stock](u64 android_type, u64 name) { return stock->contains(android_type, name); };
}

}  // namespace echo::quest
