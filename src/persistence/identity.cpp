#include <echo/document-model/command_stack.hpp>
#include <echo_contracts.hpp>

namespace echo {

// ★ THE SOLE MINT for a level identity (04 §5.1, ruling R5). It is defined in `persistence`, and
//   `contracts/layers.txt` forbids `assembler`, `bakes`, `codecs` and `renderer` from linking it —
//   so `if (doc.identity.self == mint("mpl_arena_a"))` inside the export path is a LINK ERROR, not
//   a review finding. The human-readable name lives here and in persist::ProjectSettings and never
//   enters the Document.
model::LevelToken IdentityFactory::mint(std::string_view level_name) {
    return model::LevelToken{static_cast<u64>(rad_hash(level_name))};
}

namespace model {

// ★ D-26 — `DocumentEditor::set_level_name` IS DEFINED HERE, AND THAT IS NOT AN ACCIDENT.
//
//   The frozen contract puts it on `DocumentEditor` (module `document-model`) so an identity change
//   goes through the single write path and can be journalled. But it has to MINT, the only mint is
//   `IdentityFactory`, and layers.txt puts `IdentityFactory` in `persistence` — which already
//   depends on `document-model`, so `document-model -> persistence` would close a cycle. There is
//   no legal implementation inside `document-model`, and `LevelToken`'s constructor is private and
//   friended to `IdentityFactory` alone, so it cannot mint one itself either.
//
//   A member function may be defined in any translation unit, so the declaration stays where the
//   contract puts it and the DEFINITION sits beside the mint it needs. `linkprobe-document-model`
//   stays green because nothing in that module calls it; every caller (shell, importers,
//   persistence) already links this one. The identity firewall is unchanged: `assembler`, `bakes`,
//   `codecs` and `renderer` still cannot reach either symbol.
//
//   It takes the NAME, not the token, and that is the point: a LevelToken is opaque with no
//   accessor, so it cannot be written into a journal at all — a name replays deterministically.
void DocumentEditor::set_level_name(std::string_view level_name) {
    CommandStack::Bound& b = CommandStack::bind(*this);
    if (level_name.empty()) {
        b.reject("DM.EDIT.EMPTY_LEVEL_NAME",
                 "a level's identity is minted from its name; the empty string hashes to the seed "
                 "rather than to nothing, so it is a name, not an absence",
                 {});
        return;
    }
    b.doc->identity.self = IdentityFactory::mint(level_name);
    b.record(DeltaKind::LevelChanged, {});
}

}  // namespace model

}  // namespace echo
