#include <ui/stock_copy.hpp>

#include <echo/document-model/document.hpp>
#include <echo/document-model/duplicate_resource.hpp>
#include <ui/controller.hpp>
#include <ui/duplicate_asset.hpp>
#include <ui/session.hpp>

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace echo::ui {

namespace detail {
bool g_copy_mutant_refuse   = false;   // must-fail (--copy-mutant refuse): the first edit of a game asset is refused
bool g_copy_mutant_rekey    = false;   // must-fail (rekey): a converted material's own copy is made, but the game's props go on drawing the game's key
bool g_copy_mutant_in_place = false;   // must-fail (copy-bytes): a converted material's own copy is made without the game's sha256
bool g_copy_mutant_unmarked = false;   // must-fail (--mattex6-mutant unmarked): copies of game assets are made without their mark
bool g_copy_mutant_refuse_late     = false;   // must-fail (refuse-late): the physics/scripted refusal comes after the copy, which stays
bool g_copy_mutant_refuse_unnamed  = false;   // must-fail (refuse-unnamed): the physics/scripted refusal names no prop

Status copy_mark(const EditorController& c, model::ResourceKind source_kind, u64 source, model::ResourceKind copy_kind, u64 copy,
                 std::vector<model::DerivedMark>& marks) {
    if (g_copy_mutant_unmarked) return {};
    std::optional<model::DerivedMark> mark;
    if (const model::DerivedMark* own = model::find_derived_mark(c.document(), source_kind, static_cast<ResourceNameHash>(source))) {
        mark = *own;   // a copy of the map's copy derives from the same game asset
    } else {
        Result<std::optional<model::DerivedMark>> game = stock_source_mark(c, source_kind, source);
        if (!game.has_value()) {
            const std::span<const Diagnostic> why = game.diagnostics();
            if (!why.empty() && why.front().code == "DUP.NO_CORPUS") return {};   // no game files were read, so none were copied
            return Status(std::vector<Diagnostic>(why.begin(), why.end()));
        }
        mark = game.value();
    }
    if (!mark) return {};
    mark->kind = copy_kind;
    mark->name = static_cast<ResourceNameHash>(copy);
    marks.push_back(*mark);
    return {};
}
}  // namespace detail

namespace {

using Mark = Result<std::optional<model::DerivedMark>>;

Mark refused(std::string code, std::string message) {
    return Mark(std::vector<Diagnostic>{{Severity::Blocking, std::move(code), std::move(message), {}, {}}});
}

}  // namespace

Mark game_edit_mark(const EditorController& c, ResourceId id) {
    const Mark none{std::optional<model::DerivedMark>{}};
    const model::Resource* r = model::find_resource(c.document(), id);
    if (r == nullptr) return none;   // the caller's own lookup names what is missing
    switch (r->kind) {
        case model::ResourceKind::Texture:
        case model::ResourceKind::Material: break;
        case model::ResourceKind::Mesh:
        case model::ResourceKind::ModelEdit:
            return refused("MAT.COPY.MODEL", "A model's own copy is not made by editing it. Replace the model, or use Make unique on the selected props.");
        default: return none;
    }
    if (model::find_derived_mark(c.document(), r->kind, r->name) != nullptr) return none;
    if (detail::g_copy_mutant_refuse) return refused("MAT.COPY.GAME_ASSET", "This is a game asset; make a copy first.");
    const u64                       name = static_cast<u64>(r->name);
    std::vector<model::DerivedMark> marks;
    if (const Status s = detail::copy_mark(c, r->kind, name, r->kind, name, marks); !s.ok()) {
        return Mark(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    }
    if (marks.empty()) return none;   // the map's own, or no game files to tell: edited as it is
    return Mark(std::optional<model::DerivedMark>(marks.front()));
}

Diagnostic game_edit_notice(const EditorController& c, const model::DerivedMark& mark) {
    const bool  texture = mark.kind == model::ResourceKind::Texture;
    std::string name(c.session().names().lookup(mark.stock_name));
    if (name.empty()) name = texture ? "This texture" : "This material";
    return {Severity::Info, "MAT.GAME.EDITED",
            name + " is the game's " + (texture ? "texture" : "material") + ". Your edit changes it wherever this map draws it; the game's own "
            "files are not changed.", {}, {}};
}

}  // namespace echo::ui
