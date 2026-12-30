#include <algorithm>

#include <echo/quest/material_quest.hpp>
#include <echo/quest/quest_source.hpp>
#include <echo/quest/quest_stage.hpp>
#include <echo/quest/steps_smalldiff.hpp>
#include <echo/quest/texture_quest_import.hpp>

namespace echo::quest {

// QI1: a Quest-only texture becomes its PC resource and gpu stream with every level resident, so its packfiles
// are folded in and none is staged. Twins never reach here: the plan gives them PcShips.
Result<std::vector<StagedFile>> stage_texture_files(const QuestSource& quest, QuestTextureCache* cache, u64 name,
                                                    std::span<const u8> quest_bytes, bool provisional) {
    auto read = [&](u64 win10_type, u64 asset) -> std::optional<std::vector<u8>> {
        const std::optional<AndroidKey> key = to_android(Win10Key{win10_type, asset});
        if (!key || !quest.has(*key)) return std::nullopt;
        Result<std::vector<u8>> bytes = quest.read(*key);
        if (!bytes.has_value()) return std::nullopt;
        return std::move(bytes.value());
    };
    const std::vector<u8>     gpu      = read(kPcTextureGpuType, name).value_or(std::vector<u8>{});
    const QuestPackfileReader packfile = [&](u64 asset) { return read(kPcTexturePackType, asset); };
    std::optional<QuestTextureConversion> stand_in = provisional ? preview_quest_texture(name, quest_bytes, gpu, packfile) : std::nullopt;
    QuestTextureConversion c;
    if (stand_in) {
        c = std::move(*stand_in);
    } else {
        c = convert_quest_texture(name, quest_bytes, gpu, packfile, {}, cache);
    }
    if (c.path != QuestTexturePath::Converted) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = "QUEST.TEXTURE.UNSUPPORTED";
        d.message = c.reason;
        d.subject = "cgtextureresource";
        return Result<std::vector<StagedFile>>(std::vector<Diagnostic>{d});
    }
    const bool              listed = stand_in.has_value();
    std::vector<StagedFile> files;
    files.push_back(StagedFile{Win10Key{kPcTextureType, name}, std::move(c.resource), false, listed});
    files.push_back(StagedFile{Win10Key{kPcTextureGpuType, name}, std::move(c.gpu), false, listed});
    return files;
}

namespace {

Result<std::vector<StagedFile>> convert_texture(const StageItem& item, std::span<const u8> quest_bytes, const ReverseContext& ctx,
                                                ConversionReport&) {
    std::optional<QuestTextureCache> own;
    QuestTextureCache* const cache =
        ctx.texture_cache ? ctx.texture_cache : &own.emplace(ctx.cache_dir.empty() ? std::filesystem::path{} : ctx.cache_dir / "quest_textures");
    return stage_texture_files(ctx.quest, cache, item.quest.name, quest_bytes, ctx.defer_texture_encode);
}

// QI2a: a Quest-only material back to the PC constant layout. Its Quest bytes are kept for the Quest re-export.
Result<std::vector<StagedFile>> convert_material(const StageItem& item, std::span<const u8> quest_bytes, const ReverseContext& ctx,
                                                 ConversionReport&) {
    if (!ctx.quest_layouts) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = "QUEST.MATERIAL.NO_SHADERSETS";
        d.message = "the import was given no Quest shader layouts";
        d.subject = "CGMaterialResource";
        return Result<std::vector<StagedFile>>(std::vector<Diagnostic>{d});
    }
    Result<QuestMaterial> m = inverse_material(quest_bytes, *ctx.quest_layouts);
    if (!m.ok()) return Result<std::vector<StagedFile>>(std::vector<Diagnostic>(m.diagnostics().begin(), m.diagnostics().end()));
    return std::vector<StagedFile>{StagedFile{item.pc, std::move(m.value().bytes), true}};
}

Status keep_quest_row(const StageItem& item, SmallDiffKind kind, std::string reason, ConversionReport& report) {
    ConversionEntry e;
    e.step = Step::Converted;
    e.rule = "QI.KEEP_QUEST_ROW";
    e.family = std::string(family_name(item.family));
    e.subject = std::string(small_diff_type_name(kind));
    e.type = item.pc.type;
    e.name = item.pc.name;
    e.original = std::string(small_diff_type_name(kind));
    e.reason = std::move(reason);
    e.severity = Severity::Warning;
    return report.add(std::move(e));
}

// QI3: F8, F11 and F12 rows through the inverse of their Q8 rule. A row no inverse places keeps its Quest bytes,
// which the PC reader takes, with a Warning.
template <SmallDiffKind Kind>
Result<std::vector<StagedFile>> convert_small_diff(const StageItem& item, std::span<const u8> quest_bytes, const ReverseContext&,
                                                   ConversionReport& report) {
    SmallDiffResult r = pc_small_diff(Kind, quest_bytes);
    if (r.kept)
        if (Status s = keep_quest_row(item, Kind, r.reason, report); !s.ok())
            return Result<std::vector<StagedFile>>(std::vector<Diagnostic>(s.diagnostics().begin(), s.diagnostics().end()));
    const bool changed = r.bytes.size() != quest_bytes.size() || !std::equal(r.bytes.begin(), r.bytes.end(), quest_bytes.begin());
    return std::vector<StagedFile>{StagedFile{item.pc, std::move(r.bytes), changed}};
}

constexpr u64 kPcProbeSidecarType = 0x5004F0B9F6645271ull;

// The probe set and its cube sidecar convert together; the sidecar's own item is then a raw copy this replaces.
Result<std::vector<StagedFile>> convert_probe_set(const StageItem& item, std::span<const u8> quest_bytes, const ReverseContext& ctx,
                                                  ConversionReport&) {
    std::vector<u8> sidecar;
    if (const std::optional<AndroidKey> key = to_android(Win10Key{kPcProbeSidecarType, item.quest.name}); key && ctx.quest.has(*key)) {
        Result<std::vector<u8>> bytes = ctx.quest.read(*key);
        if (!bytes.has_value()) return Result<std::vector<StagedFile>>(std::vector<Diagnostic>(bytes.diagnostics().begin(), bytes.diagnostics().end()));
        sidecar = std::move(bytes.value());
    }
    Result<PcProbeSet> set = pc_probe_set(quest_bytes, sidecar);
    if (!set.has_value()) return Result<std::vector<StagedFile>>(std::vector<Diagnostic>(set.diagnostics().begin(), set.diagnostics().end()));
    std::vector<StagedFile> files;
    files.push_back(StagedFile{item.pc, std::move(set.value().resource), true});
    if (!set.value().sidecar.empty()) files.push_back(StagedFile{Win10Key{kPcProbeSidecarType, item.pc.name}, std::move(set.value().sidecar), false});
    return files;
}

// QI4a, §6 F14: a Quest-only animset is kept under its PC type in its Quest bytes. The plan lists it
// QI.SAME.UNVERIFIED, as the export lists a PC-only one: no animset reader proves the layout on either side.
Result<std::vector<StagedFile>> convert_animset(const StageItem& item, std::span<const u8> quest_bytes, const ReverseContext&,
                                                ConversionReport&) {
    if (quest_bytes.empty()) {
        Diagnostic d;
        d.severity = Severity::Blocking;
        d.code = "QUEST.ANIMSET.EMPTY";
        d.message = "the Quest animset has no bytes";
        d.subject = "canimsetresource";
        return Result<std::vector<StagedFile>>(std::vector<Diagnostic>{d});
    }
    return std::vector<StagedFile>{StagedFile{item.pc, std::vector<u8>(quest_bytes.begin(), quest_bytes.end()), false}};
}

}  // namespace

ReverseRegistry make_reverse_registry() {
    ReverseRegistry registry;
    registry.converters[std::size_t(ConvertKind::Texture)] = convert_texture;
    registry.converters[std::size_t(ConvertKind::Material)] = convert_material;
    registry.converters[std::size_t(ConvertKind::Physics)] = convert_small_diff<SmallDiffKind::Physics>;
    registry.converters[std::size_t(ConvertKind::LightmapCpu)] = convert_small_diff<SmallDiffKind::LightMap>;
    registry.converters[std::size_t(ConvertKind::Canvas)] = convert_small_diff<SmallDiffKind::UiCanvas>;
    registry.converters[std::size_t(ConvertKind::ProbeCpu)] = convert_probe_set;
    registry.converters[std::size_t(ConvertKind::Animset)] = convert_animset;
    registry.converters[std::size_t(ConvertKind::TexturePack)] = [](const StageItem&, std::span<const u8>, const ReverseContext&,
                                                                    ConversionReport&) { return Result<std::vector<StagedFile>>(std::vector<StagedFile>{}); };
    registry.passes.push_back(make_model_convert_pass());       // QI2c
    registry.passes.push_back(make_shaderset_retarget_pass());   // QI2b
    registry.passes.push_back(make_streaming_list_pass());   // QI0c
    registry.passes.push_back(make_load_list_pass());        // QI0c
    registry.passes.push_back(make_level_info_pass());       // QI0c
    return registry;
}

}  // namespace echo::quest
