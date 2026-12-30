#include <echo/codecs/skeleton_resource.hpp>

#include <cmath>
#include <cstring>
#include <limits>
#include <string>

namespace echo::codecs {

namespace {

enum class Kind : u8 { Raw, Scenes, BindPose, Joints, Names };

// One table per entry in CSkeletonData::Inspect order: the header word holding its payload byte size, and the
// alignment its payload takes in the stream. The descriptor's pointer word sits 8 bytes before the size word.
struct Slot {
    u16  size_field;
    u8   align;
    Kind kind;
};

constexpr u16 kMaterialPropertySizeField = 528;
static_assert(sizeof(SkeletonMaterialProperty) == 24);

constexpr Slot kLayout[] = {
    {72, 8, Kind::Scenes},      // CTableXT<SSkeletonScene>, nested scene payloads follow its rows
    {136, 4, Kind::Raw},        // CTable<float>
    {192, 4, Kind::BindPose},   // CTable<CTransfQ>
    {248, 4, Kind::Raw},        // CTable<CTransfQS>
    {304, 8, Kind::Raw},        // CTable<CSymbol64>
    {360, 8, Kind::Joints},     // CTable<SSkeletonJoint>
    {416, 8, Kind::Raw},        // camera
    {472, 8, Kind::Raw},        // blend shape
    {kMaterialPropertySizeField, 8, Kind::Raw},
    {584, 8, Kind::Raw},        // weighted mask
    {640, 8, Kind::Raw},        // weighted mask property
    {696, 4, Kind::Raw},        // light
    {752, 8, Kind::Raw},        // physics cluster
    {808, 8, Kind::Raw},        // foot predict
    {864, 8, Kind::Names},      // CMap<CSymbol64, u32>: joint name to index
    {928, 8, Kind::Raw},        // CMap<CSymbol64, u32>
    {992, 8, Kind::Raw},        // CMap<CPair<CSymbol64, CSymbol64>, u32>
    {1056, 8, Kind::Raw},
    {kSkeletonPoseBufferSizeField, 4, Kind::Raw},
    {1168, 8, Kind::Raw},
    {1232, 8, Kind::Raw},
    {1296, 8, Kind::Raw},
    {1352, 4, Kind::Raw},
    {1408, 8, Kind::Raw},
    {1464, 8, Kind::Raw},
};

constexpr std::size_t kSceneCountField = 104;
constexpr std::size_t kNestedSizeInRow = 72;
constexpr std::size_t kNestedPointerInRow = 64;
constexpr std::size_t kTransformSize = 32;
constexpr std::size_t kJointSize = 24;
constexpr std::size_t kNameEntrySize = 16;

bool g_lenient_size = false;

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CSkeletonResource";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

template <class T>
T load(const u8* p) {
    T v;
    std::memcpy(&v, p, sizeof v);
    return v;
}

template <class T>
void store(std::vector<u8>& out, T v) {
    const auto* p = reinterpret_cast<const u8*>(&v);
    out.insert(out.end(), p, p + sizeof v);
}

std::size_t align_up(std::size_t at, std::size_t align) { return (at + align - 1) / align * align; }

std::size_t typed_row_size(Kind kind) {
    switch (kind) {
        case Kind::Scenes: return kSkeletonSceneSize;
        case Kind::BindPose: return kTransformSize;
        case Kind::Joints: return kJointSize;
        case Kind::Names: return kNameEntrySize;
        case Kind::Raw: return 0;
    }
    return 0;
}

// Whether a typed table's descriptor holds exactly count == capacity rows of its row size.
bool typed_desc_closes(const u8* header, const Slot& s) {
    const u64 size = load<u64>(header + s.size_field);
    const u64 count = load<u64>(header + s.size_field + 32);
    const u64 capacity = load<u64>(header + s.size_field + 40);
    return count == capacity && size == count * typed_row_size(s.kind);
}

std::array<f32, 4> quat_mul(const std::array<f32, 4>& a, const std::array<f32, 4>& b) {
    return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
            a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
            a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}

std::array<f32, 3> rotate(const std::array<f32, 4>& q, const std::array<f32, 4>& v) {
    const f32 tx = 2 * (q[1] * v[2] - q[2] * v[1]);
    const f32 ty = 2 * (q[2] * v[0] - q[0] * v[2]);
    const f32 tz = 2 * (q[0] * v[1] - q[1] * v[0]);
    return {v[0] + q[3] * tx + (q[1] * tz - q[2] * ty), v[1] + q[3] * ty + (q[2] * tx - q[0] * tz),
            v[2] + q[3] * tz + (q[0] * ty - q[1] * tx)};
}

}  // namespace

void set_skeleton_lenient_size_for_test(bool on) noexcept { g_lenient_size = on; }

Result<SkeletonResource> SkeletonResource::decode(std::span<const u8> bytes) {
    if (bytes.size() < kSkeletonHeaderSize)
        return refuse<SkeletonResource>("skeleton.size", "the stream is shorter than the 1512-byte header");
    const u8* header = bytes.data();

    for (const Slot& s : kLayout) {
        if (load<u64>(header + s.size_field - 8) != 0)
            return refuse<SkeletonResource>("skeleton.pointer", "a table pointer is not 0 at header +" +
                                                                    std::to_string(s.size_field - 8));
        if (load<u64>(header + s.size_field) > std::numeric_limits<u32>::max())
            return refuse<SkeletonResource>("skeleton.table", "a table is larger than 4 GB");
        if (s.kind != Kind::Raw && !typed_desc_closes(header, s))
            return refuse<SkeletonResource>("skeleton.table", "a typed table's size is not its row size times its "
                                                              "count, or its count is not its capacity");
    }

    // The engine's strict size check: the payloads must end exactly where the stream does.
    const u64 scene_count = load<u64>(header + kSceneCountField);
    if (scene_count > bytes.size() / kSkeletonSceneSize)
        return refuse<SkeletonResource>("skeleton.size", "the stream ends inside the scene rows");
    std::size_t expected = kSkeletonHeaderSize + scene_count * kSkeletonSceneSize;
    if (expected > bytes.size())
        return refuse<SkeletonResource>("skeleton.size", "the stream ends inside the scene rows");
    for (u64 i = 0; i < scene_count; ++i) {
        const u8* row = header + kSkeletonHeaderSize + i * kSkeletonSceneSize;
        if (load<u64>(row + kNestedPointerInRow) != 0)
            return refuse<SkeletonResource>("skeleton.pointer", "a scene's nested table pointer is not 0");
        const u64 nested = load<u64>(row + kNestedSizeInRow);
        if (nested > std::numeric_limits<u32>::max())
            return refuse<SkeletonResource>("skeleton.table", "a scene's nested table is larger than 4 GB");
        expected += nested;
    }
    for (const Slot& s : kLayout) {
        if (s.kind == Kind::Scenes) continue;
        const u64 size = load<u64>(header + s.size_field);
        if (size != 0) expected = align_up(expected, s.align) + size;
    }
    if (bytes.size() < expected || (bytes.size() > expected && !g_lenient_size))
        return refuse<SkeletonResource>("skeleton.size", "the payloads close at byte " + std::to_string(expected) +
                                                             " but the stream holds " + std::to_string(bytes.size()));

    SkeletonResource out;
    std::memcpy(out.header_.data(), header, kSkeletonHeaderSize);
    out.raw_.resize(std::size(kLayout));

    std::size_t at = kSkeletonHeaderSize;
    out.scenes_.resize(scene_count);
    for (SkeletonScene& scene : out.scenes_) {
        std::memcpy(scene.row.data(), bytes.data() + at, kSkeletonSceneSize);
        at += kSkeletonSceneSize;
    }
    for (SkeletonScene& scene : out.scenes_) {
        const u64 nested = load<u64>(scene.row.data() + kNestedSizeInRow);
        scene.nested.assign(bytes.begin() + at, bytes.begin() + at + nested);
        at += nested;
    }

    for (std::size_t k = 0; k < std::size(kLayout); ++k) {
        const Slot& s = kLayout[k];
        if (s.kind == Kind::Scenes) continue;
        const u64 size = load<u64>(header + s.size_field);
        if (size == 0) continue;
        const std::size_t start = align_up(at, s.align);
        for (std::size_t p = at; p < start; ++p)
            if (bytes[p] != 0) return refuse<SkeletonResource>("skeleton.padding", "alignment padding is not zero");
        const u8* data = bytes.data() + start;
        at = start + size;
        switch (s.kind) {
            case Kind::BindPose:
                out.bind_pose_.resize(size / kTransformSize);
                for (std::size_t i = 0; i < out.bind_pose_.size(); ++i) {
                    std::memcpy(out.bind_pose_[i].rotation.data(), data + i * kTransformSize, 16);
                    std::memcpy(out.bind_pose_[i].translation.data(), data + i * kTransformSize + 16, 16);
                }
                break;
            case Kind::Joints:
                out.joints_.resize(size / kJointSize);
                for (std::size_t i = 0; i < out.joints_.size(); ++i) {
                    const u8* row = data + i * kJointSize;
                    SkeletonJoint& j = out.joints_[i];
                    j.name = load<u64>(row);
                    j.parent = load<i32>(row + 8);
                    for (std::size_t w = 0; w < 3; ++w) j.links[w] = load<u32>(row + 12 + 4 * w);
                }
                break;
            case Kind::Names:
                out.names_.resize(size / kNameEntrySize);
                for (std::size_t i = 0; i < out.names_.size(); ++i) {
                    const u8* row = data + i * kNameEntrySize;
                    out.names_[i] = {load<u64>(row), load<u32>(row + 8), load<u32>(row + 12)};
                }
                break;
            case Kind::Raw: out.raw_[k].assign(data, data + size); break;
            case Kind::Scenes: break;
        }
    }

    const std::size_t joint_count = out.joints_.size();
    if (!out.bind_pose_.empty() && out.bind_pose_.size() != joint_count)
        return refuse<SkeletonResource>("skeleton.joints", "the bind pose and the joint table differ in length");
    for (std::size_t i = 0; i < joint_count; ++i) {
        const i32 parent = out.joints_[i].parent;
        if (parent < -1 || parent >= static_cast<i32>(i))
            return refuse<SkeletonResource>("skeleton.joints", "a joint's parent does not precede it");
    }
    for (const SkeletonNameEntry& e : out.names_)
        if (e.joint >= joint_count)
            return refuse<SkeletonResource>("skeleton.names", "a name map entry points past the joint table");
    return Result<SkeletonResource>(std::move(out));
}

Result<std::vector<u8>> SkeletonResource::encode() const {
    std::vector<u8> out(header_.begin(), header_.end());
    for (const SkeletonScene& scene : scenes_) out.insert(out.end(), scene.row.begin(), scene.row.end());
    for (const SkeletonScene& scene : scenes_) {
        if (scene.nested.size() != load<u64>(scene.row.data() + kNestedSizeInRow))
            return refuse<std::vector<u8>>("skeleton.table", "a scene's nested payload differs from its row's size");
        out.insert(out.end(), scene.nested.begin(), scene.nested.end());
    }
    for (std::size_t k = 0; k < std::size(kLayout); ++k) {
        const Slot& s = kLayout[k];
        if (s.kind == Kind::Scenes) continue;
        const u64 size = load<u64>(header_.data() + s.size_field);
        if (size == 0) continue;
        out.resize(align_up(out.size(), s.align), 0);
        const std::size_t start = out.size();
        switch (s.kind) {
            case Kind::BindPose:
                for (const SkeletonTransform& t : bind_pose_) {
                    for (f32 v : t.rotation) store(out, v);
                    for (f32 v : t.translation) store(out, v);
                }
                break;
            case Kind::Joints:
                for (const SkeletonJoint& j : joints_) {
                    store(out, j.name);
                    store(out, j.parent);
                    for (u32 w : j.links) store(out, w);
                }
                break;
            case Kind::Names:
                for (const SkeletonNameEntry& e : names_) {
                    store(out, e.name);
                    store(out, e.joint);
                    store(out, e.extra);
                }
                break;
            case Kind::Raw: out.insert(out.end(), raw_[k].begin(), raw_[k].end()); break;
            case Kind::Scenes: break;
        }
        if (out.size() - start != size)
            return refuse<std::vector<u8>>("skeleton.table", "a table's payload differs from its header size");
    }
    return Result<std::vector<u8>>(std::move(out));
}

u64 SkeletonResource::symbol() const noexcept { return load<u64>(header_.data()); }

std::vector<SkeletonMaterialProperty> SkeletonResource::material_properties() const {
    const std::span<const u8> rows = payload(kMaterialPropertySizeField);
    std::vector<SkeletonMaterialProperty> out(rows.size() / sizeof(SkeletonMaterialProperty));
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = load<SkeletonMaterialProperty>(rows.data() + i * sizeof out[i]);
    return out;
}

std::optional<u32> SkeletonResource::joint_index(u64 bone_symbol) const noexcept {
    for (const SkeletonNameEntry& e : names_)
        if (e.name == bone_symbol) return e.joint;
    return std::nullopt;
}

std::optional<u32> SkeletonResource::joint_index_for_name(std::string_view bone_name) const noexcept {
    return joint_index(static_cast<u64>(rad_hash(bone_name)));
}

std::vector<SkeletonTransform> SkeletonResource::model_space_bind_pose() const {
    std::vector<SkeletonTransform> out(bind_pose_.size());
    for (std::size_t i = 0; i < bind_pose_.size(); ++i) {
        const SkeletonTransform& local = bind_pose_[i];
        const i32 parent = i < joints_.size() ? joints_[i].parent : -1;
        if (parent < 0) {
            out[i] = local;
            continue;
        }
        const SkeletonTransform& up = out[static_cast<std::size_t>(parent)];
        const std::array<f32, 3> offset = rotate(up.rotation, local.translation);
        out[i].rotation = quat_mul(up.rotation, local.rotation);
        out[i].translation = {up.translation[0] + offset[0], up.translation[1] + offset[1],
                              up.translation[2] + offset[2], local.translation[3]};
    }
    return out;
}

std::span<const u8> SkeletonResource::payload(std::size_t size_field) const noexcept {
    for (std::size_t k = 0; k < std::size(kLayout); ++k)
        if (kLayout[k].size_field == size_field) return raw_[k];
    return {};
}

}  // namespace echo::codecs
