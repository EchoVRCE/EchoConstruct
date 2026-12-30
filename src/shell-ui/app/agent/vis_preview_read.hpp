#pragma once
// The visibility_from read (VISZONES 5.13): the preview's answer for a point or a zone, as the assistant sees it.
#include <string>

#include <ui/vis_preview.hpp>
#include "json_util.hpp"

namespace echo::agent {

Result<std::string> visibility_from_json(const model::Document&, const ui::VisPreviewPlan&, const Json& args);

}  // namespace echo::agent
