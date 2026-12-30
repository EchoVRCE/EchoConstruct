#pragma once
// F11 v2.1 P2: the layer stack, a fixed-order view over a material graph's sockets (MATERIALS_DESIGN §4.2, §5.2).
// The game has no user-orderable layers; a layer is only a group of existing sockets. No ImGui.
#include <ui/material_api.hpp>
#include <cstddef>
#include <string>
#include <vector>

namespace echo::ui {
enum class LayerId : u8 { Base, Normal, Surface, Emission, Alpha, Advanced };
// in_use: a socket of the layer is set by the material itself (Socket::edited). drawable: one of its sockets is
// enabled; otherwise `why` is the first disabled socket's reason.
struct Layer { LayerId id{}; std::string label; bool in_use{}; bool drawable{}; std::string why; std::vector<std::size_t> sockets; };
// All six layers in order, empty ones included. "Both sides" belongs to none: it is a mesh action (F8).
std::vector<Layer> material_layers(const MaterialGraph&);
// The layer's header toggle off: resets every value and map the material sets in that layer, one undo entry. An
// imported material keeps its file's values, which are its base.
Status set_layer_off(EditorController&, ResourceId, LayerId);
}  // namespace echo::ui
