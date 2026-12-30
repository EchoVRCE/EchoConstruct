#pragma once

// CSkeletonResource (CSkeletonResourceWin10\<model>.bin), the joint hierarchy a skinned model binds to. F16 C0c
// (gate G4). Read-only by design decision: bodies keep their bone data, so this codec exposes the skeleton for binding
// imported rigged cosmetics (C5) and never edits it.
//
// On disk: a 1512-byte header of table descriptors (CSkeletonResource::Attach attaches exactly 1512 bytes and errors
// unless the pointer-fixup walk consumes the whole stream), then each table's payload in CSkeletonData::Inspect order.
// Each SSkeletonScene row heads a nested table whose payload follows the scene rows. Payloads are packed, each
// aligned to its element's natural alignment (4 for float rows, 8 for rows holding a u64), not to the descriptor's
// 0x20, with zero padding. Measured closing exactly on 135 of 135 stock files.
//
// What the stock data shows (tests/skeleton_resource_main.cpp checks each on all 135 files):
//   joints     24 bytes {CSymbol64 name, i32 parent (-1 = root), three u32 links}; every parent precedes its child
//   bind pose  one CTransfQ per joint: unit quaternion (x, y, z, w), then the translation (x, y, z, w), parent-relative
//   name map   one {name, joint index, u32} entry per joint, the CMap at header +856

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <echo_contracts.hpp>

namespace echo::codecs {

inline constexpr std::size_t kSkeletonHeaderSize = 1512;
inline constexpr std::size_t kSkeletonSceneSize = 120;
// The header word holding the byte size of the joint-length CTransfQ buffer after the name maps (not walked further).
inline constexpr std::size_t kSkeletonPoseBufferSizeField = 1136;

struct SkeletonTransform {
    std::array<f32, 4> rotation{0, 0, 0, 1};
    std::array<f32, 4> translation{};
};

struct SkeletonJoint {
    u64                name{};
    i32                parent = -1;
    std::array<u32, 3> links{};  // child / sibling / order words, roles not established
};

struct SkeletonNameEntry {
    u64 name{};
    u32 joint{};
    u32 extra{};
};

// A material property the pose drives (CSkinningFeature::InitializeMaterials, libr15 0x195321c). The game looks it up in the
// material of the mesh's draw, and a material without it ends the level's load.
struct SkeletonMaterialProperty {
    u64 property{};
    u32 mesh{};      // row of the model's CGMeshListResource
    u32 draw{};      // among that mesh's draws
    u32 channel{};   // of the pose
    u32 spare{};
};

struct SkeletonScene {
    std::array<u8, kSkeletonSceneSize> row{};  // +8 is the scene's joint usage count; +64 its nested table descriptor
    std::vector<u8>                    nested;
};

class SkeletonResource {
public:
    // Refuses (skeleton.size) unless the payloads close exactly on the stream's end, as the engine does.
    static Result<SkeletonResource> decode(std::span<const u8> bytes);
    Result<std::vector<u8>>         encode() const;

    u64                                symbol() const noexcept;
    std::span<const SkeletonScene>     scenes() const noexcept { return scenes_; }
    std::span<const SkeletonJoint>     joints() const noexcept { return joints_; }
    std::span<const SkeletonTransform> bind_pose() const noexcept { return bind_pose_; }
    std::span<const SkeletonNameEntry> name_map() const noexcept { return names_; }

    std::vector<SkeletonMaterialProperty> material_properties() const;

    // The joint the name map gives a bone symbol (CSymbol64, i.e. rad_hash of the bone name).
    std::optional<u32> joint_index(u64 bone_symbol) const noexcept;
    std::optional<u32> joint_index_for_name(std::string_view bone_name) const noexcept;

    // The bind pose in model space: each joint's transform composed through its parents.
    std::vector<SkeletonTransform> model_space_bind_pose() const;

    // The raw payload of the table whose byte size the header holds at `size_field` (empty if none).
    std::span<const u8> payload(std::size_t size_field) const noexcept;

private:
    std::array<u8, kSkeletonHeaderSize> header_{};
    std::vector<SkeletonScene>          scenes_;
    std::vector<SkeletonTransform>      bind_pose_;
    std::vector<SkeletonJoint>          joints_;
    std::vector<SkeletonNameEntry>      names_;
    std::vector<std::vector<u8>>        raw_;  // one per layout slot; empty for the typed tables
};

// Test hook: accept bytes past the last payload (the strict size check then only refuses short files).
void set_skeleton_lenient_size_for_test(bool on) noexcept;

}  // namespace echo::codecs
