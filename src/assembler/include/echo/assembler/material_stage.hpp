#pragma once

// The material stage. Every `ResourceKind::Material` in the Document becomes the
// CGMaterialResourceWin10 the engine loads under the material's own name, which is the name the
// mesh stage writes into the model's material table. One writer: codecs::author_material, the same
// bytes the viewport draws from.

#include <memory>
#include <utility>
#include <vector>

#include <echo_contracts.hpp>
#include <echo/assembler/package.hpp>

namespace echo {

std::unique_ptr<AssemblerStage> make_material_stage();

// (type, name) of the files the Document's movables draw that no Resource of it names: the materials written again for a
// movable row (movable_wear), and the game textures only those bind. The load list must name them.
std::vector<std::pair<u64, u64>> movable_material_files(const model::Document&, const StockFileFetch& stock);

}  // namespace echo
