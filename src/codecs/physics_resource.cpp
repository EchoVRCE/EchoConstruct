#include <echo/codecs/physics_resource.hpp>

#include <cstring>

namespace echo::codecs {
namespace {

constexpr std::size_t kFileHeaderBytes = 36;   // bone, fromLevel, 6 zone floats, body count
constexpr std::size_t kBodyCountOffset = 32;
constexpr std::size_t kGeoHeaderBytes = 648;
constexpr std::size_t kTailBytes = 880;        // 800 scalar + 80 transform
constexpr std::size_t kTrailerCounts = 9;
constexpr std::size_t kTrailerBytes = kTrailerCounts * 4;
constexpr std::size_t kChannelOffset = 0x10;   // inside the 800-byte scalar block
constexpr std::size_t kBodyTypeOffset = 0x1C;
constexpr std::size_t kExclusionOffset = 0x20;

std::uint32_t tail_word(const std::vector<std::uint8_t>& tail, std::size_t offset) noexcept {
    if (tail.size() < offset + 4) return 0;
    std::uint32_t v = 0;
    std::memcpy(&v, tail.data() + offset, 4);
    return v;
}

void set_tail_word(std::vector<std::uint8_t>& tail, std::size_t offset, std::uint32_t v) noexcept {
    if (tail.size() < offset + 4) return;
    std::memcpy(tail.data() + offset, &v, 4);
}

// The SPhGeoFull arrays in stream order, keyed by the offset of each 16-byte descriptor (the count is
// at +8). `<ECHO_ROOT>\types\COLLISION.md` lists sixteen of them, which only closes files whose other
// arrays are empty: every non-empty level body also carries +168 (84-byte rows, meaning unknown) and
// +616 (8 B per triangle, the CSymbol64 surface material), and the walk then desynced after its
// first body on 24 of 32 levels. This table is the one `<ECHO_ROOT>\types\collision_baker.py`
// (decode_cphysics_v2) reads in the engine's AttachToStream order; with it all 32 levels close.
constexpr PhysicsArraySpec kArrays[] = {
    {0, 12},     // vertices            f32 x,y,z, world space
    {16, 52},    // triangles           v0,v1,v2; 3 x -1; e0,e1,e2; -1,-1; material; pad
    {32, 48},    // edges
    {48, 40},
    {168, 84},
    {184, 12},   // per-vertex area-weighted normal
    {200, 12},   // rest-verts (vertices minus centroid)
    {216, 4},    // per-vertex owner triangle index
    {232, 4},    // per-edge owner triangle index
    {248, 4},    // triangle-hierarchy cluster records
    {264, 4},    // shared adjacency index list
    {280, 8},    // per-vertex adjacency span: verts
    {296, 8},    // ... edges
    {312, 8},    // ... triangles
    {328, 8},    // ... tets
    {344, 4},    // edges grouped by independent set
    {360, 8},    // (start, count) per independent edge set
    {392, 12},
    {408, 48},   // per-vertex 3x4 inverse skinning frame
    {424, 8},
    {440, 64},
    {456, 160},
    {472, 2},
    {488, 4},
    {504, 12},
    {520, 40},
    {536, 2},
    {552, 4},
    {568, 12},
    {584, 48},
    {600, 100},
    {616, 8},    // per-triangle surface material (CSymbol64; the CMaterialTypesBVH vocabulary)
    {632, 16},
};
constexpr std::size_t kArrayCount = sizeof(kArrays) / sizeof(kArrays[0]);

Diagnostic blocking(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CPhysicsResourceWin10";
    return d;
}

template <class T>
Result<T> refuse(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{blocking(std::move(code), std::move(message))});
}

std::uint32_t rd_u32(std::span<const std::uint8_t> b, std::size_t o) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + o, 4);
    return v;
}

std::uint64_t rd_u64(std::span<const std::uint8_t> b, std::size_t o) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, b.data() + o, 8);
    return v;
}

void append(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> b) {
    out.insert(out.end(), b.begin(), b.end());
}

// A count this large is a pointer or a float read as a length, not a count. Refusing here is what
// stops a desynced walk from allocating on garbage and reporting a confident wrong answer.
constexpr std::uint64_t kAbsurdCount = 1ull << 32;

}  // namespace

std::span<const PhysicsArraySpec> physics_array_specs() noexcept { return kArrays; }

std::uint32_t PhysicsBody::channel() const noexcept { return tail_word(tail, kChannelOffset); }
void PhysicsBody::set_channel(std::uint32_t word) noexcept { set_tail_word(tail, kChannelOffset, word); }
std::uint32_t PhysicsBody::body_type() const noexcept { return tail_word(tail, kBodyTypeOffset); }
void PhysicsBody::set_body_type(std::uint32_t mask) noexcept { set_tail_word(tail, kBodyTypeOffset, mask); }
std::uint32_t PhysicsBody::exclusion() const noexcept { return tail_word(tail, kExclusionOffset); }
void PhysicsBody::set_exclusion(std::uint32_t mask) noexcept { set_tail_word(tail, kExclusionOffset, mask); }

BodyFilter PhysicsBody::filter() const noexcept { return {channel(), body_type(), exclusion()}; }

void PhysicsBody::set_filter(const BodyFilter& f) noexcept {
    set_channel(f.flags);
    set_body_type(f.type_mask);
    set_exclusion(f.exclusion);
}

bool PhysicsBody::at_origin() const noexcept {
    constexpr std::size_t kTransform = 800;
    if (tail.size() < kTransform + 40) return false;
    float xf[10];
    std::memcpy(xf, tail.data() + kTransform, sizeof xf);
    const float untransformed[10] = {0, 0, 0, 1, 0, 0, 0, 1, 1, 1};
    return std::memcmp(xf, untransformed, sizeof xf) == 0;
}

Result<PhysicsResource> decode_physics_resource(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < kFileHeaderBytes + kTrailerBytes) {
        return refuse<PhysicsResource>(
            "PHYS.SHORT", "a CPhData is at least " + std::to_string(kFileHeaderBytes + kTrailerBytes)
                              + " bytes; this blob is " + std::to_string(bytes.size()));
    }
    PhysicsResource out;
    out.header.assign(bytes.begin(), bytes.begin() + kFileHeaderBytes);

    const std::uint32_t body_count = rd_u32(bytes, kBodyCountOffset);
    std::size_t o = kFileHeaderBytes;
    for (std::uint32_t i = 0; i < body_count; ++i) {
        if (o + 8 > bytes.size()) {
            return refuse<PhysicsResource>("PHYS.WALK",
                                           "body " + std::to_string(i) + "'s geo flag runs past EOF");
        }
        PhysicsBody body;
        body.geo_flag = rd_u64(bytes, o);
        o += 8;

        // ★ THE BODY DECLARES WHAT IT CARRIES. bit 0 means an SPhGeoFull follows; a body without it
        //   is 8 bytes of flag and a tail, and consuming 648 bytes for it desynced the whole walk
        //   on 64 stock bodies. A flag with any OTHER bit set is refused rather than assumed to
        //   mean the same thing.
        if ((body.geo_flag & 1u) != 0u) {
            if (o + kGeoHeaderBytes > bytes.size()) {
                return refuse<PhysicsResource>(
                    "PHYS.WALK", "body " + std::to_string(i) + "'s SPhGeoFull header runs past EOF");
            }
            const std::size_t g = o;
            body.geo_header.assign(bytes.begin() + g, bytes.begin() + g + kGeoHeaderBytes);
            o += kGeoHeaderBytes;
            for (std::size_t a = 0; a < kArrayCount; ++a) {
                PhysicsArray arr;
                arr.desc_offset = kArrays[a].desc_offset;
                arr.stride = kArrays[a].stride;
                arr.count = rd_u64(bytes, g + arr.desc_offset + 8);
                if (arr.count >= kAbsurdCount) {
                    return refuse<PhysicsResource>(
                        "PHYS.COUNT", "body " + std::to_string(i) + " array at +"
                                          + std::to_string(arr.desc_offset) + " declares "
                                          + std::to_string(arr.count) + " elements");
                }
                const std::size_t span = static_cast<std::size_t>(arr.count) * arr.stride;
                if (o + span > bytes.size()) {
                    return refuse<PhysicsResource>(
                        "PHYS.WALK", "body " + std::to_string(i) + " array at +"
                                         + std::to_string(arr.desc_offset) + " runs past EOF");
                }
                arr.bytes.assign(bytes.begin() + o, bytes.begin() + o + span);
                o += span;
                body.arrays.push_back(std::move(arr));
            }
        } else if (body.geo_flag != 0u) {
            return refuse<PhysicsResource>(
                "PHYS.GEOFLAG", "body " + std::to_string(i) + " declares geo flag 0x"
                                    + std::to_string(body.geo_flag)
                                    + ", which this codec does not model");
        }

        if (o + kTailBytes > bytes.size()) {
            return refuse<PhysicsResource>("PHYS.WALK",
                                           "body " + std::to_string(i) + "'s tail runs past EOF");
        }
        body.tail.assign(bytes.begin() + o, bytes.begin() + o + kTailBytes);
        o += kTailBytes;
        out.bodies.push_back(std::move(body));
    }

    // ★★ CLOSURE IS THE JUDGE. The trailer is nine table counts; when they are all zero it is the
    //    last 36 bytes and the walk lands exactly on EOF. A file whose nine counts are NOT all
    //    zero carries their payloads after them, which this codec does not model -- so it REFUSES
    //    rather than carrying a tail of unknown shape and reporting a byte-exact round-trip that
    //    only worked because nothing looked inside.
    if (o + kTrailerBytes > bytes.size()) {
        return refuse<PhysicsResource>("PHYS.WALK", "the trailer runs past EOF");
    }
    for (std::size_t t = 0; t < kTrailerCounts; ++t) {
        if (rd_u32(bytes, o + t * 4) != 0u) {
            return refuse<PhysicsResource>(
                "PHYS.TRAILER", "trailing table " + std::to_string(t) + " declares "
                                    + std::to_string(rd_u32(bytes, o + t * 4))
                                    + " rows; this codec models only the all-empty trailer");
        }
    }
    out.trailer.assign(bytes.begin() + o, bytes.begin() + o + kTrailerBytes);
    o += kTrailerBytes;
    if (o != bytes.size()) {
        return refuse<PhysicsResource>(
            "PHYS.CLOSURE", "the walk ended " + std::to_string(bytes.size() - o)
                                + " bytes short of EOF; a decoder that stops early and reports "
                                  "success has invented a file");
    }
    return Result<PhysicsResource>(std::move(out));
}

Result<std::vector<std::uint8_t>> author_physics_resource(const PhysicsResource& res) {
    if (res.header.size() != kFileHeaderBytes) {
        return refuse<std::vector<std::uint8_t>>(
            "PHYS.AUTHOR.HEADER", "the CPhData header must be " + std::to_string(kFileHeaderBytes)
                                      + " bytes; this one is " + std::to_string(res.header.size()));
    }
    if (res.trailer.size() != kTrailerBytes) {
        return refuse<std::vector<std::uint8_t>>(
            "PHYS.AUTHOR.TRAILER", "the trailer must be " + std::to_string(kTrailerBytes) + " bytes");
    }
    std::vector<std::uint8_t> out = res.header;
    // The body count is MODEL STATE, not a carried byte: it is rewritten from the body list, so a
    // caller that adds or removes a body cannot leave the header disagreeing with the payload.
    const auto count = static_cast<std::uint32_t>(res.bodies.size());
    std::memcpy(out.data() + kBodyCountOffset, &count, 4);

    for (std::size_t i = 0; i < res.bodies.size(); ++i) {
        const PhysicsBody& b = res.bodies[i];
        if (b.tail.size() != kTailBytes) {
            return refuse<std::vector<std::uint8_t>>(
                "PHYS.AUTHOR.TAIL", "body " + std::to_string(i) + "'s tail is "
                                        + std::to_string(b.tail.size()) + " bytes, not "
                                        + std::to_string(kTailBytes));
        }
        std::uint8_t flag[8];
        std::memcpy(flag, &b.geo_flag, 8);
        append(out, flag);
        if ((b.geo_flag & 1u) != 0u) {
            if (b.geo_header.size() != kGeoHeaderBytes) {
                return refuse<std::vector<std::uint8_t>>(
                    "PHYS.AUTHOR.GEO", "body " + std::to_string(i) + " declares an SPhGeoFull but "
                                           + "carries " + std::to_string(b.geo_header.size())
                                           + " header bytes");
            }
            if (b.arrays.size() != kArrayCount) {
                return refuse<std::vector<std::uint8_t>>(
                    "PHYS.AUTHOR.ARRAYS", "body " + std::to_string(i) + " carries "
                                              + std::to_string(b.arrays.size()) + " arrays, not "
                                              + std::to_string(kArrayCount));
            }
            // The geo header is carried, but every array's COUNT is written back into it from the
            // array's own byte length. A caller that edited an array without editing the descriptor
            // would otherwise emit a file whose header and payload disagree.
            std::vector<std::uint8_t> geo = b.geo_header;
            for (std::size_t a = 0; a < kArrayCount; ++a) {
                const PhysicsArray& arr = b.arrays[a];
                if (arr.desc_offset != kArrays[a].desc_offset || arr.stride != kArrays[a].stride) {
                    return refuse<std::vector<std::uint8_t>>(
                        "PHYS.AUTHOR.ARRAYSPEC",
                        "body " + std::to_string(i) + " array " + std::to_string(a)
                            + " does not match the declared descriptor table");
                }
                if (arr.bytes.size() != static_cast<std::size_t>(arr.count) * arr.stride) {
                    return refuse<std::vector<std::uint8_t>>(
                        "PHYS.AUTHOR.ARRAYLEN",
                        "body " + std::to_string(i) + " array at +"
                            + std::to_string(arr.desc_offset) + " declares "
                            + std::to_string(arr.count) + " elements but carries "
                            + std::to_string(arr.bytes.size()) + " bytes");
                }
                std::memcpy(geo.data() + arr.desc_offset + 8, &arr.count, 8);
            }
            append(out, geo);
            for (const PhysicsArray& arr : b.arrays) append(out, arr.bytes);
        } else if (b.geo_flag != 0u) {
            return refuse<std::vector<std::uint8_t>>(
                "PHYS.AUTHOR.GEOFLAG",
                "body " + std::to_string(i) + " declares a geo flag this codec does not model");
        }
        append(out, b.tail);
    }
    append(out, res.trailer);
    return Result<std::vector<std::uint8_t>>(std::move(out));
}

namespace {
constexpr std::uint32_t kLevelChannels[] = {
    kChannelBlockAll, kChannelQueriesOnly, kChannelMovementOnly, kChannelNoPhysics, kChannelBlockAllTriSide,
};

// Every exclusion mask a static (bit2) body carries in the shipped corpus; physics_resource_tests
// re-derives this set from the corpus and fails if they differ.
constexpr std::uint32_t kLevelExclusions[] = {
    0x00000000u, 0x00000005u, 0x00008000u, 0x00008004u, 0x00100000u, 0x0003FFFDu, 0x0003FFFFu,
    0x80000002u, 0x8000000Au, 0x80000802u, 0x80001002u, 0x80001800u, 0x80004000u,
};

constexpr CollisionPresetSpec kPresets[] = {
    {CollisionPreset::BlockAll, {kChannelBlockAll, 0, 0}, true, true, true},
    {CollisionPreset::None, {}, false, false, true},
    {CollisionPreset::OverlapGrabbable, {kChannelQueriesOnly, 0, 0}, true, true, true},
    {CollisionPreset::SolidBulletsPass, {kChannelMovementOnly, 0, 0}, true, false, false},
    {CollisionPreset::PlayersPass, {kChannelBlockAll, 0, kExclusionPlayers}, true, true, true},
    {CollisionPreset::DiscOnly, {kChannelBlockAll, 0, kExclusionDiscOnly}, true, false, true},
    {CollisionPreset::TeamedPlayersOnly, {kChannelBlockAll, 0, kExclusionTeamedOnly}, true, true, true},
    {CollisionPreset::BlueTeamPasses, {kChannelMovementOnly, 0, kExclusionBluePasses}, true, false, true},
    {CollisionPreset::OrangeTeamPasses, {kChannelMovementOnly, 0, kExclusionOrangePasses}, true, false, true},
    {CollisionPreset::ShotsOnly, {kChannelBlockAll, kTypeBulletBarrier, kExclusionShotsOnly}, true, true, true},
};
}  // namespace

std::span<const CollisionPresetSpec> collision_presets() noexcept { return kPresets; }

const CollisionPresetSpec* collision_preset_spec(std::uint32_t preset) noexcept {
    for (const CollisionPresetSpec& spec : kPresets) {
        if (static_cast<std::uint32_t>(spec.preset) == preset) return &spec;
    }
    return nullptr;
}

bool is_collision_preset(std::uint32_t preset) noexcept {
    return preset == static_cast<std::uint32_t>(CollisionPreset::Custom) || collision_preset_spec(preset) != nullptr;
}

CollisionPresetSpec custom_collision_spec(const BodyFilter& filter) noexcept {
    if (filter == BodyFilter{kChannelOldPlayersPass, 0, 0}) return custom_collision_spec({kChannelBlockAll, 0, kExclusionPlayers});
    const CollisionPresetSpec* fixed = preset_with_filter(filter);
    return {CollisionPreset::Custom, filter, true, fixed != nullptr ? fixed->raycast : (filter.flags & kChannelBitQueryVisible) != 0, true};
}

const CollisionPresetSpec* preset_with_filter(const BodyFilter& filter) noexcept {
    for (const CollisionPresetSpec& spec : kPresets) {
        if (spec.solver && spec.filter == filter) return &spec;
    }
    return nullptr;
}

CollisionMatrix collision_matrix(const CollisionPresetSpec& spec) noexcept {
    if (!spec.solver) return {.hands_and_shots = spec.raycast};
    constexpr std::uint32_t kSolid = kChannelBitSolverActive | kChannelBitPlainDynamicCollides;
    const std::uint32_t exclusion = spec.filter.exclusion;
    const auto stops = [&](std::uint32_t type) {
        return (spec.filter.flags & kSolid) == kSolid && ((exclusion & kExclusionWhitelist) != 0) == ((exclusion & type) != 0);
    };
    return {.blue_team = stops(kTypePlayer | kTypeBlue),
            .orange_team = stops(kTypePlayer | kTypeOrange),
            .no_team = stops(kTypePlayer | kTypeNoTeam),
            .disc = stops(kTypeProp),
            .hands_and_shots = spec.raycast};
}

CollisionPresetSpec collision_spec_of(const CollisionMatrix& matrix) noexcept {
    for (const CollisionPresetSpec& spec : kPresets) {
        if (collision_matrix(spec) == matrix) return spec;
    }
    BodyFilter filter{matrix.hands_and_shots ? kChannelBlockAll : kChannelMovementOnly, 0, kExclusionWhitelist};
    if (matrix.blue_team && matrix.orange_team && matrix.no_team) {
        filter.exclusion |= kTypePlayer;
    } else {
        filter.exclusion |= (matrix.blue_team ? kTypeBlue : 0) | (matrix.orange_team ? kTypeOrange : 0) | (matrix.no_team ? kTypeNoTeam : 0);
    }
    if (matrix.disc) filter.exclusion |= kTypeProp;
    return custom_collision_spec(filter);
}

std::span<const std::uint32_t> shipped_level_exclusions() noexcept { return kLevelExclusions; }

bool is_shipped_level_exclusion(std::uint32_t exclusion) noexcept {
    for (std::uint32_t e : kLevelExclusions) {
        if (e == exclusion) return true;
    }
    return false;
}

std::span<const std::uint32_t> shipped_level_channels() noexcept { return kLevelChannels; }

bool is_shipped_level_channel(std::uint32_t word) noexcept {
    for (std::uint32_t w : kLevelChannels) {
        if (w == word) return true;
    }
    return false;
}

std::vector<std::uint8_t> author_empty_cbvh() {
    // Byte-identical to the six 80-byte CBVH files stock ships (mnu_master, mnu_master_mp_ingame,
    // mpl_tutorial_master, r14_glb_global_mp/_root/_tutorial -- all six identical to each other).
    // Two CMemBlock descriptors, everything zero except `flags = 1` at +28 and +60.
    std::vector<std::uint8_t> out(kEmptyCbvhBytes, 0);
    const std::uint32_t one = 1;
    std::memcpy(out.data() + 28, &one, 4);
    std::memcpy(out.data() + 60, &one, 4);
    return out;
}

}  // namespace echo::codecs
