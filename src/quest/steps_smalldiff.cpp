#include <echo/quest/steps_smalldiff.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/lightmap_resource.hpp>
#include <echo/codecs/physics_resource.hpp>
#include <echo/codecs/probe_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/platform/platform.hpp>
#include <echo/quest/texture_quest_encode.hpp>

namespace echo::quest {

namespace {

constexpr std::string_view kTypeNames[] = {"CGLightMapResource", "CGReflectionProbeResource", "CPhysicsResource",
                                           "CUICanvasResource"};

u32 read_u32(std::span<const u8> b, std::size_t at) {
    u32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

void write_u32(std::vector<u8>& b, std::size_t at, u32 v) { std::memcpy(b.data() + at, &v, 4); }

std::string hex32(u32 v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%x", v);
    return buf;
}

SmallDiffResult keep(std::span<const u8> pc, std::string reason) {
    return {true, {pc.begin(), pc.end()}, {}, std::move(reason)};
}

SmallDiffResult unchanged(std::span<const u8> pc) { return {false, {pc.begin(), pc.end()}, {}, {}}; }

// Page slots: GI, AO0, AO1, directional-light occlusion, punctual-light occlusion. The Quest twins of the lit stock
// levels keep GI alone, and no Quest shader has an input for any of the other four.
SmallDiffResult light_map(std::span<const u8> pc) {
    auto decoded = codecs::read_light_map_resource(pc);
    if (!decoded.has_value()) return keep(pc, "the lightmap table does not decode");
    codecs::LightMapResource lm = std::move(decoded.value());
    bool changed = false;
    for (auto& page : lm.pages)
        for (std::size_t slot = 1; slot < page.size(); ++slot)
            if (page[slot] != codecs::kLightMapNoTexture) {
                page[slot] = codecs::kLightMapNoTexture;
                changed = true;
            }
    if (!changed) return unchanged(pc);
    return {false, codecs::encode_light_map_resource(lm), std::string(kRuleLightMapAoCleared),
            "Quest lightmap pages carry no occlusion textures"};
}

// Six 56-B table descriptors, gpumemsize and textureformat: the whole file of a probe set with no probes.
constexpr std::size_t kProbeHeaderOnlyBytes = 344;
constexpr std::size_t kProbeTextureFormatAt = 340;

SmallDiffResult reflection_probe(std::span<const u8> pc) {
    if (pc.size() != kProbeHeaderOnlyBytes)
        return keep(pc, "the probe set holds probes, and their BC6H cubes have no proven Quest form");
    const u32 format = read_u32(pc, kProbeTextureFormatAt);
    if (format == kQuestProbeTextureFormat) return unchanged(pc);
    if (format != codecs::kProbeTextureFormatBc6hUf) return keep(pc, "texture format " + std::to_string(format) + " is not BC6H");
    SmallDiffResult out{false, {pc.begin(), pc.end()}, std::string(kRuleProbeEmptyFormat),
                        "Quest probe sets name the Quest cube format"};
    write_u32(out.bytes, kProbeTextureFormatAt, kQuestProbeTextureFormat);
    return out;
}

// SUICanvasData: the prim table's count sits in its descriptor (+80) at +48, and its 224-B rows start at +432.
// The word at prim +12 is a mask. The twins change it on the first two prims only.
constexpr std::size_t kCanvasPrimCountAt = 128;
constexpr std::size_t kCanvasPrimsAt = 432;
constexpr std::size_t kCanvasPrimBytes = 224;
constexpr std::size_t kCanvasMaskAt = 12;
constexpr u32         kMaskAll = 0x7fff;
constexpr u32         kMaskAllButBit0 = 0x7ffe;
constexpr u32         kMaskAllButBit2 = 0x7ffb;

SmallDiffResult ui_canvas(std::span<const u8> pc) {
    if (pc.size() < kCanvasPrimsAt) return keep(pc, "the canvas header is truncated");
    u64 count;
    std::memcpy(&count, pc.data() + kCanvasPrimCountAt, 8);
    if (count > (pc.size() - kCanvasPrimsAt) / kCanvasPrimBytes) return keep(pc, "the prim table runs past the file");
    auto mask = [&](std::size_t prim) { return read_u32(pc, kCanvasPrimsAt + prim * kCanvasPrimBytes + kCanvasMaskAt); };
    auto unknown = [&](std::size_t prim) {
        return keep(pc, "prim " + std::to_string(prim) + " mask " + hex32(mask(prim)) + " is outside the measured values");
    };
    const u32 root = count > 0 ? mask(0) : 0;
    for (std::size_t prim = 0; prim < count; ++prim) {
        const u32 m = mask(prim);
        if (m == 0 || m == kMaskAllButBit2) {
            if (prim == 1 && m == 0 && root == kMaskAllButBit2)
                return keep(pc, "prim 1 mask 0 under a 0x7ffb root: the Quest twins set it to 0x7ffb on some canvases of this shape");
            continue;
        }
        if (m != kMaskAll || prim > 1) return unknown(prim);
        if (prim == 1) return keep(pc, "prim 1 mask 0x7fff: the Quest twins rewrite it to 0x7ffe on some canvases and 0 on others");
    }
    if (root != kMaskAll) return unchanged(pc);
    SmallDiffResult out{false, {pc.begin(), pc.end()}, std::string(kRuleCanvasRootMask), "Quest canvases clear bit 0 of the root mask"};
    write_u32(out.bytes, kCanvasPrimsAt + kCanvasMaskAt, kMaskAllButBit0);
    return out;
}

// QI3 inverses. The Quest lightmap is the PC layout with its AO slots cleared; nothing on Quest holds the AO, so the
// PC form is the same bytes.
SmallDiffResult pc_light_map(std::span<const u8> quest) {
    if (!codecs::read_light_map_resource(quest).has_value()) return keep(quest, "the lightmap table does not decode");
    return unchanged(quest);
}

SmallDiffResult pc_reflection_probe(std::span<const u8> quest) {
    if (quest.size() != kProbeHeaderOnlyBytes) return keep(quest, "the probe set holds probes; its cubes convert with the sidecar");
    const u32 format = read_u32(quest, kProbeTextureFormatAt);
    if (format == codecs::kProbeTextureFormatBc6hUf) return unchanged(quest);
    if (format != kQuestProbeTextureFormat) return keep(quest, "texture format " + std::to_string(format) + " is not the Quest cube format");
    SmallDiffResult out{false, {quest.begin(), quest.end()}, std::string(kRuleProbeFormatRestored), "PC probe sets name BC6H UF16"};
    write_u32(out.bytes, kProbeTextureFormatAt, codecs::kProbeTextureFormatBc6hUf);
    return out;
}

// The twins differ only in cooked collision words the PC reader takes as they are, so the Quest cook is carried
// once the file walks as the PC layout.
SmallDiffResult pc_physics(std::span<const u8> quest) {
    if (!codecs::decode_physics_resource(quest).has_value()) return keep(quest, "the collision does not decode as the PC layout");
    return unchanged(quest);
}

// Measured on the 229 twins (Quest root, Quest prim 1 -> PC): the root's 0x7ffe is always 0x7fff, prim 1's 0x7ffe
// is 0x7fff; prim 1 under a 0x7ffe root reading 0 was 0 once and 0x7fff seven times, and prim 1 0x7ffb under a
// 0x7ffb root was 0 eighteen times and 0x7ffb thirteen. Those two keep the Quest value.
SmallDiffResult pc_ui_canvas(std::span<const u8> quest) {
    if (quest.size() < kCanvasPrimsAt) return keep(quest, "the canvas header is truncated");
    u64 count;
    std::memcpy(&count, quest.data() + kCanvasPrimCountAt, 8);
    if (count > (quest.size() - kCanvasPrimsAt) / kCanvasPrimBytes) return keep(quest, "the prim table runs past the file");
    auto mask_at = [](std::size_t prim) { return kCanvasPrimsAt + prim * kCanvasPrimBytes + kCanvasMaskAt; };
    for (std::size_t prim = 2; prim < count; ++prim) {
        const u32 m = read_u32(quest, mask_at(prim));
        if (m != 0 && m != kMaskAllButBit2)
            return keep(quest, "prim " + std::to_string(prim) + " mask " + hex32(m) + " is outside the measured values");
    }
    const u32 root = count > 0 ? read_u32(quest, mask_at(0)) : 0;
    const u32 second = count > 1 ? read_u32(quest, mask_at(1)) : 0;
    const bool root_known = root == 0 || root == kMaskAllButBit2 || root == kMaskAllButBit0;
    if (!root_known) return keep(quest, "root mask " + hex32(root) + " is outside the measured values");
    if (root == kMaskAllButBit2 && second == kMaskAllButBit2)
        return keep(quest, "prim 1 mask 0x7ffb under a 0x7ffb root is 0 on some PC twins and 0x7ffb on others");
    if (root != kMaskAllButBit0) {
        if (second != 0 && second != kMaskAllButBit2) return keep(quest, "prim 1 mask " + hex32(second) + " is outside the measured values");
        return unchanged(quest);
    }
    SmallDiffResult out{false, {quest.begin(), quest.end()}, std::string(kRuleCanvasRootMaskRestored), "PC canvases set bit 0 of the root mask"};
    write_u32(out.bytes, mask_at(0), kMaskAll);
    if (count > 1) {
        if (second == kMaskAllButBit0) write_u32(out.bytes, mask_at(1), kMaskAll);
        else if (second == 0) {
            out.kept = true;
            out.reason = "prim 1 mask 0 under a 0x7ffe root is 0x7fff on most PC twins and 0 on one; the root is restored";
        } else return keep(quest, "prim 1 mask " + hex32(second) + " is outside the measured values");
    }
    return out;
}

constexpr u32 kProbeFaceSize = 256, kProbeMips = 9;
constexpr std::size_t kQuestProbeCubeBytes = std::size_t(kQuestProbeFaceBytes) * 6;

template <class T>
Result<T> probe_refusal(std::string code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{Diagnostic{Severity::Blocking, std::move(code), std::move(message), "CGReflectionProbeResource", std::nullopt}});
}

// A probe level stage encodes ~12 M texels; DirectXTex's BC6H search runs minutes on that, so the cubes take one
// mode-11 fit per block (one region, 10-bit endpoints, 4-bit indices), the precision LDR Quest radiance carries.
constexpr u8 kBc6hWeights[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

u32 bc6h_unquantize(u32 q) { return q == 0 ? 0 : q == 1023 ? 0xFFFF : ((q << 16) + 0x8000) >> 10; }
u32 bc6h_finish(u32 v) { return (v * 31) >> 6; }

u32 bc6h_quantize(u32 half) {
    const u32 guess = std::min<u32>(1023, half / 31);
    u32 best = guess, best_err = ~0u;
    for (u32 q = guess > 0 ? guess - 1 : 0; q <= std::min<u32>(1023, guess + 2); ++q) {
        const u32 v = bc6h_finish(bc6h_unquantize(q)), err = v > half ? v - half : half - v;
        if (err < best_err) best = q, best_err = err;
    }
    return best;
}

void encode_bc6h_mode11(const u16 (&px)[16][3], u8* out) {
    int lo[3], hi[3];
    double mean[3] = {};
    for (int c = 0; c < 3; ++c) {
        lo[c] = hi[c] = px[0][c];
        for (int i = 0; i < 16; ++i) lo[c] = std::min<int>(lo[c], px[i][c]), hi[c] = std::max<int>(hi[c], px[i][c]), mean[c] += px[i][c] / 16.0;
    }
    int widest = 0;
    for (int c = 1; c < 3; ++c)
        if (hi[c] - lo[c] > hi[widest] - lo[widest]) widest = c;
    u32 q[2][3], unq[2][3];
    for (int c = 0; c < 3; ++c) {
        double cov = 0;
        for (int i = 0; i < 16; ++i) cov += (px[i][c] - mean[c]) * (px[i][widest] - mean[widest]);
        q[0][c] = bc6h_quantize(u32(cov < 0 ? hi[c] : lo[c]));
        q[1][c] = bc6h_quantize(u32(cov < 0 ? lo[c] : hi[c]));
        for (int e = 0; e < 2; ++e) unq[e][c] = bc6h_unquantize(q[e][c]);
    }
    u8 index[16];
    for (int i = 0; i < 16; ++i) {
        double best_err = 1e300;
        for (u8 k = 0; k < 16; ++k) {
            double err = 0;
            for (int c = 0; c < 3; ++c) {
                const u32 w = kBc6hWeights[k];
                const double d = double(bc6h_finish((unq[0][c] * (64 - w) + unq[1][c] * w + 32) >> 6)) - px[i][c];
                err += d * d;
            }
            if (err < best_err) best_err = err, index[i] = k;
        }
    }
    if (index[0] >= 8) {   // the anchor index stores 3 bits, so its top bit must be 0
        std::swap(q[0], q[1]);
        for (u8& k : index) k = u8(15 - k);
    }
    std::memset(out, 0, 16);
    std::size_t bit = 0;
    const auto put = [&](u32 value, u32 bits) {
        for (u32 b = 0; b < bits; ++b, ++bit)
            if (value >> b & 1) out[bit / 8] |= u8(1u << (bit % 8));
    };
    put(0x03, 5);
    for (int e = 0; e < 2; ++e)
        for (int c = 0; c < 3; ++c) put(q[e][c], 10);
    put(index[0], 3);
    for (int i = 1; i < 16; ++i) put(index[i], 4);
}

// One face's ASTC mip chain as its BC6H chain; the 2x2 and 1x1 mips repeat their edge texels to a whole block.
Status transcode_face(std::span<const u8> astc, std::vector<u8>& out) {
    std::size_t at = 0;
    for (u32 mip = 0; mip < kProbeMips; ++mip) {
        const u32 size = kProbeFaceSize >> mip, padded = std::max(size, 4u);
        const std::size_t bytes = std::size_t((size + 7) / 8) * ((size + 7) / 8) * 16;
        Result<QuestSourceLevel> level = decode_quest_astc(astc.subspan(at, bytes), Footprint{8, 8}, false, size, size);
        if (!level.has_value()) {
            Status s;
            for (const Diagnostic& d : level.diagnostics()) s.add(d);
            return s;
        }
        at += bytes;
        const std::vector<u8>& rgba8 = level.value().rgba8;
        for (u32 by = 0; by < padded; by += 4)
            for (u32 bx = 0; bx < padded; bx += 4) {
                u16 px[16][3];
                for (u32 i = 0; i < 16; ++i) {
                    const u32 x = std::min(bx + i % 4, size - 1), y = std::min(by + i / 4, size - 1);
                    const u8* texel = &rgba8[(std::size_t(y) * size + x) * 4];
                    for (int c = 0; c < 3; ++c) px[i][c] = codecs::float_to_half(texel[c] / 255.0f * texel[3] / 255.0f * kQuestProbeRange);
                }
                out.resize(out.size() + 16);
                encode_bc6h_mode11(px, out.data() + out.size() - 16);
            }
    }
    return {};
}

bool family_owned(Family f) { return f == Family::F8 || f == Family::F11 || f == Family::F12; }

std::string_view same_code(Family f) {
    switch (f) {
        case Family::F8: return "QS.F8.LIGHTING";
        case Family::F11: return "QS.F11.PHYSICS";
        default: return "QS.F12.CANVAS";
    }
}

Status blocking(std::string code, std::string message, std::string subject) {
    Status status;
    status.add(Diagnostic{Severity::Blocking, std::move(code), std::move(message), std::move(subject), std::nullopt});
    return status;
}

ConversionEntry entry(Step step, std::string_view code, Family f, std::string_view subject, const EmitRow& row,
                      SmallDiffKind kind, std::string replacement, std::string reason) {
    ConversionEntry e;
    e.step = step;
    e.unverified = step == Step::Same;
    e.rule = std::string(code);
    e.family = std::string(family_name(f));
    e.subject = std::string(subject);
    e.type = row.type;
    e.name = row.name;
    e.original = std::string(small_diff_type_name(kind));
    e.replacement = std::move(replacement);
    e.reason = std::move(reason);
    e.severity = step == Step::Same ? Severity::Info : Severity::Warning;
    return e;
}

class SmallDiffRule final : public StepRule {
public:
    SmallDiffRule(Family f, std::string subject) : family_(f), subject_(std::move(subject)) {}

    Family family() const noexcept override { return family_; }

    bool same(const EmitRow& row, const EmitContext&) const override {
        const auto kind = small_diff_kind(row.type);
        return !kind || !quest_small_diff(*kind, row.bytes).kept;
    }

    Status apply_same(EmitGroup& group, const EmitContext&) const override {
        for (EmitRow& row : group)
            if (const auto kind = small_diff_kind(row.type)) row.bytes = quest_small_diff(*kind, row.bytes).bytes;
        return {};
    }

    std::optional<Status> convert(EmitGroup& group, const EmitContext&, ConversionReport& report) const override {
        for (EmitRow& row : group) {
            const auto kind = small_diff_kind(row.type);
            if (!kind) continue;
            SmallDiffResult r = quest_small_diff(*kind, row.bytes);
            if (r.kept) {
                if (Status s = report.add(entry(Step::Converted, "QS.KEEP_PC_ROW", family_, subject_, row, *kind, "", r.reason)); !s.ok())
                    return s;
                continue;
            }
            row.bytes = std::move(r.bytes);
        }
        return Status{};
    }

    Status drop(EmitGroup&, const EmitContext&, ConversionReport&) const override {
        return blocking("QUEST.EMIT.NO_RULE", std::string(family_name(family_)) + " has no drop step", subject_);
    }

private:
    Family      family_;
    std::string subject_;
};

}  // namespace

std::optional<SmallDiffKind> small_diff_kind(u64 win10_type) noexcept {
    for (u8 k = 0; k < std::size(kTypeNames); ++k)
        if (small_diff_type_hash(static_cast<SmallDiffKind>(k)) == win10_type) return static_cast<SmallDiffKind>(k);
    return std::nullopt;
}

std::string_view small_diff_type_name(SmallDiffKind kind) noexcept { return kTypeNames[static_cast<u8>(kind)]; }

u64 small_diff_type_hash(SmallDiffKind kind) noexcept {
    static const u64 hashes[] = {
        static_cast<u64>(rad_hash(std::string(kTypeNames[0]) + std::string(platform::platform_suffix(platform::Platform::Win10)))),
        static_cast<u64>(rad_hash(std::string(kTypeNames[1]) + std::string(platform::platform_suffix(platform::Platform::Win10)))),
        static_cast<u64>(rad_hash(std::string(kTypeNames[2]) + std::string(platform::platform_suffix(platform::Platform::Win10)))),
        static_cast<u64>(rad_hash(std::string(kTypeNames[3]) + std::string(platform::platform_suffix(platform::Platform::Win10)))),
    };
    return hashes[static_cast<u8>(kind)];
}

SmallDiffResult quest_small_diff(SmallDiffKind kind, std::span<const u8> pc) {
    switch (kind) {
        case SmallDiffKind::LightMap: return light_map(pc);
        case SmallDiffKind::ReflectionProbe: return reflection_probe(pc);
        case SmallDiffKind::UiCanvas: return ui_canvas(pc);
        case SmallDiffKind::Physics: break;
    }
    return keep(pc, "the Quest twins re-cook collision words that the PC bytes do not determine");
}

SmallDiffResult pc_small_diff(SmallDiffKind kind, std::span<const u8> quest) {
    switch (kind) {
        case SmallDiffKind::LightMap: return pc_light_map(quest);
        case SmallDiffKind::ReflectionProbe: return pc_reflection_probe(quest);
        case SmallDiffKind::UiCanvas: return pc_ui_canvas(quest);
        case SmallDiffKind::Physics: break;
    }
    return pc_physics(quest);
}

Result<PcProbeSet> pc_probe_set(std::span<const u8> quest_resource, std::span<const u8> quest_sidecar) {
    Result<codecs::ReflectionProbeResource> decoded = codecs::decode_probe_resource(quest_resource);
    if (!decoded.has_value()) return Result<PcProbeSet>(std::vector<Diagnostic>(decoded.diagnostics().begin(), decoded.diagnostics().end()));
    codecs::ReflectionProbeResource set = std::move(decoded.value());
    if (set.gpuoffsets.empty()) {
        SmallDiffResult r = pc_reflection_probe(quest_resource);
        if (r.kept) return probe_refusal<PcProbeSet>("QUEST.PROBE.FORMAT", r.reason);
        return PcProbeSet{std::move(r.bytes), {}, std::move(r.rule)};
    }
    if (set.textureformat != kQuestProbeTextureFormat)
        return probe_refusal<PcProbeSet>("QUEST.PROBE.FORMAT", "texture format " + std::to_string(set.textureformat) + " is not the Quest cube format");
    const std::size_t n = set.gpuoffsets.size();
    bool shaped = quest_sidecar.size() == n * kQuestProbeCubeBytes && set.gpumemsize == quest_sidecar.size();
    for (std::size_t i = 0; i < n && shaped; ++i)
        shaped = set.gpuoffsets[i] == i * kQuestProbeCubeBytes && i < set.mipcounts.size() && set.mipcounts[i] == kProbeMips;
    if (!shaped)
        return probe_refusal<PcProbeSet>("QUEST.PROBE.SIDECAR", std::to_string(n) + " probes over " + std::to_string(quest_sidecar.size()) +
                                                                    " sidecar bytes are not 256^2 x 9-mip ASTC 8x8 cubes back to back");
    PcProbeSet out;
    out.sidecar.reserve(n * codecs::kProbeCubeBytes);
    for (std::size_t face = 0; face < n * 6; ++face) {
        const std::size_t before = out.sidecar.size();
        if (Status s = transcode_face(quest_sidecar.subspan(face * kQuestProbeFaceBytes, kQuestProbeFaceBytes), out.sidecar); !s.ok())
            return Result<PcProbeSet>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
        if (out.sidecar.size() - before != codecs::kProbeFaceBytes)
            return probe_refusal<PcProbeSet>("QUEST.PROBE.SIDECAR", "a transcoded face is not " + std::to_string(codecs::kProbeFaceBytes) + " bytes");
    }
    for (std::size_t i = 0; i < n; ++i) set.gpuoffsets[i] = static_cast<u32>(i * codecs::kProbeCubeBytes);
    set.gpumemsize = static_cast<u32>(n * codecs::kProbeCubeBytes);
    set.textureformat = codecs::kProbeTextureFormatBc6hUf;
    Result<std::vector<u8>> resource = codecs::encode_probe_resource(set);
    if (!resource.has_value()) return Result<PcProbeSet>(std::vector<Diagnostic>(resource.diagnostics().begin(), resource.diagnostics().end()));
    out.resource = std::move(resource.value());
    out.rule = std::string(kRuleProbeCubesTranscoded);
    return out;
}

std::unique_ptr<StepRule> make_small_diff_rule(Family f, std::string subject) {
    if (!family_owned(f)) return nullptr;
    return std::make_unique<SmallDiffRule>(f, std::move(subject));
}

Status run_small_diff_steps(EmitGroup& group, const EmitContext& ctx, ConversionReport& report, std::string_view subject) {
    if (group.empty()) return {};
    const auto family = quest_family_of(group.front().type);
    if (!family || !family_owned(*family))
        return blocking("QUEST.EMIT.NO_RULE", "the group is not an F8, F11 or F12 group", std::string(subject));

    struct Converted { std::size_t row; SmallDiffKind kind; std::string rule, reason; };
    std::vector<Converted> converted;
    for (std::size_t i = 0; i < group.size(); ++i) {
        if (quest_family_of(group[i].type) != family)
            return blocking("QUEST.EMIT.NO_RULE", "the group mixes families", std::string(subject));
        const auto kind = small_diff_kind(group[i].type);
        if (!kind) continue;
        SmallDiffResult r = quest_small_diff(*kind, group[i].bytes);
        if (!r.kept && !r.rule.empty()) converted.push_back({i, *kind, std::move(r.rule), std::move(r.reason)});
    }

    const SmallDiffRule rule(*family, std::string(subject));
    if (Status s = run_steps(rule, group, ctx, report); !s.ok()) return s;
    for (const Converted& c : converted)
        if (Status s = report.add(entry(Step::Same, same_code(*family), *family, subject, group[c.row], c.kind, c.rule, c.reason)); !s.ok())
            return s;
    return {};
}

}  // namespace echo::quest
