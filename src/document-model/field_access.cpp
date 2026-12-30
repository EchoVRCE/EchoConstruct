// RP-2 — reading a component field BY NAME, for consumers that must not see the registry (14 §12).
//
// ★ WHY THE IMPLEMENTATION IS HERE AND NOT IN `spec-registry`. `renderer` needs
//   `CStaticInstanceModelCR.asset` and `.transformname`, but a `FieldId` IS a registry index and
//   `layers.txt` denies `renderer` the `spec-registry` row. Widening that row is REJECTED: the
//   registry also carries `SpecState`, so a renderer able to reach it could branch on how well we
//   currently DECODE a type, making preview fidelity a function of our decode progress — an
//   imported map rendering differently from an authored one for reasons unrelated to its content.
//   `document-model` already holds the registry dependency, so the lookup lives here and the
//   renderer only ever holds an opaque `FieldRef`.

#include <echo/document-model/document.hpp>
#include <echo/document-model/nested_access.hpp>

#include <echo/foundation/id_name.hpp>
#include <echo/spec-registry/registry.hpp>

#include <string>

namespace echo::model {

// ★ REFUSES, AND NAMES BOTH HALVES. This is the one moment the NAME still exists to put in the
//   diagnostic — after this the caller holds a `FieldRef` and the string is gone. A default here
//   would hand the renderer a ref that reads absent on every row, which is indistinguishable from
//   a level that legitimately has no such field.
Result<FieldRef> FieldAccess::resolve(CsNameHash system, std::string_view field_name) {
    const auto refuse = [&](std::string why) {
        return Result<FieldRef>(std::vector<Diagnostic>{
            {Severity::Blocking, "DM.FIELD.UNRESOLVED", std::move(why),
             std::string(field_name), {}}});
    };

    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr) {
        return refuse("no component system in this build is "
                      + foundation::id_name(static_cast<u64>(system), foundation::IdKind::Object) + ", so field '" + std::string(field_name)
                      + "' cannot be resolved against it.");
    }
    if (layout->record == nullptr) {
        return refuse("'" + std::string(layout->type_name)
                      + "' declares no record layout, so it has no field '"
                      + std::string(field_name) + "' to resolve.");
    }
    for (const registry::FieldSpec& field : layout->record->fields) {
        if (field.name == field_name) return Result<FieldRef>(FieldRef(static_cast<u32>(field.id)));
    }
    return refuse("'" + std::string(layout->type_name) + "' has no field named '"
                  + std::string(field_name)
                  + "'. Resolving is where an unknown name is caught, because after this point the "
                    "name is gone and a wrong ref reads as an absent value on every row.");
}

// ★ CANNOT FAIL, BY CONSTRUCTION: a `FieldRef` exists only because `resolve` returned one. A null
//   result means THIS INSTANCE omits the field, which is ordinary — a `Result` per read would hand
//   the caller a failure mid-extract that it cannot act on and will therefore swallow.
//
// ★ LINEAR, AND DELIBERATELY SO. `ComponentInstance::fields` is documented "canonical order: by
//   FieldId", but `DocumentEditor::set_field` APPENDS a field the instance did not already carry —
//   which is why `fields_in_canonical_order` sorts a copy rather than trusting the member. A binary
//   search here would read correctly on imported rows and silently miss a field the user just
//   added, which is precisely the edit the preview exists to show.
const FieldValue* FieldAccess::read(const ComponentInstance& instance, FieldRef ref) noexcept {
    if (ref.is_null()) return nullptr;
    for (const auto& field : instance.fields) {
        if (static_cast<u32>(field.first) == ref.id_) return &field.second;
    }
    return nullptr;
}

std::optional<registry::ValueKind> field_kind(CsNameHash system, FieldId field) {
    const registry::CrLayout* layout = registry::cr_layout_for_system(system);
    if (layout == nullptr || layout->record == nullptr) return std::nullopt;
    for (const registry::FieldSpec& spec : layout->record->fields)
        if (spec.id == field) return spec.kind;
    return std::nullopt;
}

}  // namespace echo::model
