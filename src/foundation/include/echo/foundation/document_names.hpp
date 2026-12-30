#pragma once
// The open documents' own names for id_name, in a host with no namer installed (PT-P7B B1). document-model's
// CommandStack installs the provider; every host that loads a level builds one, so no host has a call to remember.
// Display only: no key, recompile key or saved byte reads these names (FWR-172).

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <echo/foundation/id_name.hpp>

namespace echo::foundation {

struct DocumentNameProvider {
    // The name the documents edited on the calling thread give `id`, read in place; only that thread writes them.
    std::optional<std::string> (*live)(u64 id) = nullptr;
    // The same documents' names as (id, name) rows, copied on the calling thread when a launch takes its sources
    // (ScopedIdNamer::current), so workers read an immutable snapshot while the documents keep changing.
    std::vector<std::pair<u64, std::string>> (*snapshot)() = nullptr;
};

// Idempotent; the last provider wins. Without one, the game's names are the only fallback below the scopes.
void set_document_name_provider(DocumentNameProvider) noexcept;

}  // namespace echo::foundation
