#include "readers.hpp"

namespace echo::importers::mesh {

std::string_view packed_gltf_label(std::string_view extension) {
    if (extension == "KHR_draco_mesh_compression") return "Draco compression";
    if (extension == "EXT_meshopt_compression" || extension == "KHR_meshopt_compression") return "meshopt compression";
    if (extension == "KHR_mesh_quantization") return "quantized vertex data";
    return {};
}

}  // namespace echo::importers::mesh
