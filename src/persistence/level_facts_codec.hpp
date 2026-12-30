#pragma once
// The level facts' byte layout, shared by the journal kind and the snapshot section (LS0).
#include <echo/persistence/project.hpp>

#include "bytes.hpp"

namespace echo::persist {

void write_level_facts(ByteWriter&, const model::LevelFacts&, bool with_post_effects = false);
// with_gametype: the layout ends with the gametype (schema 3.7 on).
bool read_level_facts(ByteReader&, model::LevelFacts&, bool with_gametype, bool with_post_effects = false);

}  // namespace echo::persist
