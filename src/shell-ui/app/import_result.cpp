#include "import_result.hpp"

#include <algorithm>

namespace echo::shell {
namespace {

ImportResultMutant g_mutant = ImportResultMutant::None;

// A note is about the material its Diagnostic::subject names (C-O1); a note with no subject names it in its text as
// '<name>'. Each note is claimed once, in material order, so two materials sharing a name share its notes one each.
bool claim(std::span<const Diagnostic> notes, std::vector<bool>& claimed, std::string_view code, const std::string& name) {
    const std::string quoted = "'" + name + "'";
    const bool subject_first = g_mutant != ImportResultMutant::QuoteOnly;
    for (const bool by_subject : {true, false}) {
        for (std::size_t i = 0; i < notes.size(); ++i) {
            const Diagnostic& note = notes[i];
            if (claimed[i] || note.code != code) continue;
            const bool about = by_subject ? subject_first && note.subject == name
                                          : (!subject_first || note.subject.empty()) && note.message.find(quoted) != std::string::npos;
            if (!about) continue;
            claimed[i] = true;
            return true;
        }
    }
    return false;
}

std::string counted(std::size_t n, std::string_view what) {
    return std::to_string(n) + " " + std::string(what);
}

}  // namespace

void set_import_result_mutant(ImportResultMutant mutant) noexcept { g_mutant = mutant; }

bool import_uses_default_material(const importers::ImportedModel& model) {
    if (model.materials.empty()) return true;
    for (const std::vector<int>& part : model.part_submesh_materials) {
        if (std::ranges::any_of(part, [&](int m) { return m < 0 || static_cast<std::size_t>(m) >= model.materials.size(); })) return true;
    }
    return false;
}

ImportResult summarize_import(std::string_view model_name, std::span<const importers::ImportedMaterial> materials,
                              bool uses_default, const Status& placed, std::span<const CreatedMaterial> made) {
    ImportResult out;
    out.model = std::string(model_name);
    out.uses_default = uses_default;
    const std::span<const Diagnostic> notes =
        g_mutant == ImportResultMutant::DropNotes ? std::span<const Diagnostic>{} : placed.diagnostics();
    std::vector<bool> claimed(notes.size(), false);

    const importers::ImportedMaterial fallback = importers::default_imported_material();
    const std::size_t count = materials.size() + (uses_default ? 1 : 0);
    for (std::size_t i = 0; i < count; ++i) {
        const importers::ImportedMaterial& m = i < materials.size() ? materials[i] : fallback;
        ImportedMaterialResult r;
        r.label = i < made.size() && !made[i].label.empty() ? made[i].label : m.name;
        r.key = i < made.size() ? made[i].key : 0;
        if (claim(notes, claimed, "UI.IMPORT.NO_FAMILY", m.name)) {
            r.outcome = MaterialOutcome::NoFamily;
        } else if (m.file.texture_missing) {
            r.outcome = MaterialOutcome::TextureMissing;
        } else if (!m.file.base_texture.empty()) {
            r.outcome = MaterialOutcome::Textured;
        }
        r.drawn_opaque = claim(notes, claimed, "UI.IMPORT.ALPHA_OPAQUE", m.name) || claim(notes, claimed, "UI.IMPORT.TRANSMISSION", m.name);
        r.normal_scaled = claim(notes, claimed, "UI.IMPORT.NORMAL_SCALE", m.name);
        switch (r.outcome) {
            case MaterialOutcome::Textured: ++out.textured; break;
            case MaterialOutcome::NoFamily: ++out.no_family; break;
            case MaterialOutcome::TextureMissing: ++out.texture_missing; break;
            case MaterialOutcome::PlainColour: ++out.plain; break;
        }
        out.drawn_opaque += r.drawn_opaque ? 1 : 0;
        out.normal_scaled += r.normal_scaled ? 1 : 0;
        out.materials.push_back(std::move(r));
    }

    out.line = "Imported '" + out.model + "': ";
    if (materials.empty()) {
        out.line += "uses the default material";
    } else {
        std::vector<std::string> parts{counted(out.materials.size(), out.materials.size() == 1 ? "material" : "materials")};
        if (out.textured != 0) parts.push_back(counted(out.textured, "textured"));
        if (out.no_family != 0) parts.push_back(counted(out.no_family, "untextured (no shaderset in this level takes a base colour texture)"));
        if (out.texture_missing != 0) parts.push_back(counted(out.texture_missing, "untextured (the file's texture could not be read)"));
        if (out.plain != 0) parts.push_back(counted(out.plain, "plain colour (no texture in the file)"));
        if (out.drawn_opaque != 0) parts.push_back(counted(out.drawn_opaque, "drawn solid (no see-through game material fits)"));
        if (out.normal_scaled != 0) parts.push_back(counted(out.normal_scaled, "with the normal map at full strength (its game shader has no strength setting)"));
        for (std::size_t i = 0; i < parts.size(); ++i) out.line += (i == 0 ? "" : ", ") + parts[i];
        if (uses_default) out.line += "; parts the file gives no material use the default material";
    }
    out.line += ".";
    out.offer_pick_materials = placed.ok() && !out.materials.empty();
    return out;
}

}  // namespace echo::shell
