#pragma once
// QSH C1: SPIR-V reflection of the Quest shader modules and the HLSL cbuffer packing of their blocks.
// Pure: no I/O, no GPU, no translator. Refusal: QSH.SPV.DECODE.

#include <echo_contracts.hpp>

#include <span>
#include <string>
#include <vector>

namespace echo::quest::spv {

enum class Stage : u8 { Vertex, Fragment, Other };
enum class ResKind : u8 { CBuffer, Texture, Sampler, StorageBuffer, Unsupported };
enum class Scalar : u8 { F32, I32, U32, Bool, F16, Other };

inline constexpr u32 kUndecorated = ~0u;   // Resource::set/binding with no DescriptorSet/Binding decoration

struct Leaf {                        // one flattened cbuffer member; path relative to the block struct
    std::string path;                // "emissive.tintcolor", "k_irradiance_dir_lights[3].color"
    std::vector<u32> index_chain;    // member indices from the block root: the comparison key (names may be renamed)
    u64 key;                         // rad_hash(path) -- the material property key (QUEST_Q6); 0 for _pad_* members
    u32 spv_offset;                  // as decorated (Vulkan), from the block start
    u32 hlsl_offset;                 // C1's HLSL cbuffer packing of the same tree, from the block start
    u32 size;                        // HLSL byte span: arrays (len-1)*stride + element, matrices (regs-1)*16 + register
    Scalar scalar;
    u8 rows, cols;                   // SPIR-V shape: scalar 1x1, vecN Nx1, matrix = column size x column count
    bool row_major;                  // SPIR-V RowMajor decoration present (matrices only)
    u32 matrix_stride;               // SPIR-V MatrixStride (matrices only)
    u32 array_len, array_stride_hlsl;   // 0, 0 when the leaf is not an array
    bool read;                       // an OpAccessChain/OpInBoundsAccessChain reaches it, or a whole-block/whole-struct OpLoad covers it
};

struct Resource {
    std::string name;                // OpName with the DXC "_decl" suffix stripped, then "_cb" (cbuffers) or "_sampler" (samplers)
    u64 name_key;                    // rad_hash(name)
    u32 var_id; ResKind kind; u32 set, binding;
    u8 image_dim; bool image_arrayed; // SPIR-V Dim (0 1D, 1 2D, 2 3D, 3 Cube)
    bool read;                       // any load or sample reaches it
    bool written;                    // any OpStore/OpAtomic* through it (storage buffers): written -> refused (C3)
    bool non_writable;               // every member decorated NonWritable
    u32 block_type; std::string block_struct;   // cbuffers and storage buffers
    std::vector<Leaf> leaves;        // cbuffers only
    u32 hlsl_size;                   // cbuffers: C1 packing size rounded up to 16
};

struct Interface { std::string semantic; u32 var_id; i32 location, builtin; Scalar scalar; u8 components; bool used; bool flat; };

struct Reflection {
    Stage stage; std::string entry; std::vector<u32> capabilities;
    std::vector<Resource> resources; std::vector<Interface> inputs, outputs;
    bool closed;                     // the walk ended exactly at the module end
};

Result<Reflection> reflect(std::span<const u32> module_words);   // refusal: QSH.SPV.DECODE

// HLSL cbuffer packing. One function, two consumers: C3 tells SPIRV-Cross these offsets, and C6 writes at them.
void pack_hlsl(Resource& cbuffer);

struct PackRules { bool tail_packing = true; };   // test seam for the no-tail-packing mutant
void pack_hlsl(Resource& cbuffer, const PackRules& rules);

}  // namespace echo::quest::spv
