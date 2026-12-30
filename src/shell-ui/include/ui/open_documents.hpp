#pragma once
#include <echo/foundation/primitives.hpp>

namespace echo::model {
struct Actor;
struct Document;
}

namespace echo::ui {

class NameTable;

// Bumped by note_document_edited (every structure edit): what a cache of labels derived from a whole document
// keys on, beside the document and its actor array.
u64 structure_revision() noexcept;

// The open document (the shown one, else any open EditorSession's) that names through `names` and holds `actor`;
// nullptr when none does. Main thread only, like the rest of naming.
const model::Document* open_document_holding(const NameTable& names, const model::Actor& actor);

}  // namespace echo::ui
