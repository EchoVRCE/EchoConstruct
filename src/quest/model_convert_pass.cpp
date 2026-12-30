// QI2c (D3B_DESIGN §4 C3): a staged Quest model whose header the PC loader refuses, or a dynamic one whose rows name a
// Quest-only shaderset, is converted by codecs::convert_model before the shaderset retarget sees it. Every outcome is a
// Warning entry; a model that cannot be converted keeps its bytes, the open goes on, and the export names its refusal.
#include <echo/quest/quest_stage.hpp>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include <echo/assembler/mesh_stage.hpp>
#include <echo/codecs/mesh_encoder.hpp>
#include <echo/codecs/model_conform.hpp>
#include <echo/codecs/static_instance_resource.hpp>
#include <echo/foundation/primitives.hpp>
#include <echo/quest/rules_import.hpp>

namespace echo::quest {
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_dynamic_as_static{false};
std::atomic<bool> g_no_load_guard{false};

constexpr std::size_t kDynamicClassOffset = 880;   // header +880: 1 on a model CInstanceModelCR rows draw

u64 hash_of(std::string_view s) { return static_cast<u64>(rad_hash(s)); }

std::string hex16(u64 v) {
    char buf[19];
    std::snprintf(buf, sizeof buf, "0x%016llX", static_cast<unsigned long long>(v));
    return buf;
}

std::string hex32(u32 v) {
    char buf[11];
    std::snprintf(buf, sizeof buf, "0x%X", v);
    return buf;
}

bool read_into(const fs::path& p, std::vector<u8>& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool header_dynamic(std::span<const u8> header) {
    if (header.size() < kDynamicClassOffset + sizeof(u32)) return false;
    u32 v;
    std::memcpy(&v, header.data() + kDynamicClassOffset, sizeof v);
    return v == 1;
}

std::string_view tier_rule(codecs::ModelTier tier) {
    switch (tier) {
        case codecs::ModelTier::FlagRewrite: return "QI.MODEL.MESH_FLAGS";
        case codecs::ModelTier::Reauthor: return "QI.MODEL.REAUTHOR";
        case codecs::ModelTier::StandIn: return "QI.MODEL.STAND_IN";
    }
    return "QI.MODEL.LEFT";
}

std::string first_refusal(std::span<const Diagnostic> diags) {
    for (const Diagnostic& d : diags)
        if (d.severity == Severity::Blocking) return d.code + ": " + d.message;
    return diags.empty() ? std::string("no diagnostic") : diags.front().code;
}

// The SI run that places `model` first: its row count and each row's shaderset, for a header that does not walk.
struct RunFallback {
    u32 rows = 1;
    bool found = false;
};
RunFallback run_fallback(const StagedSet& set, u64 model) {
    const u64 table_type = hash_of("CGStaticInstanceResourceWin10");
    for (auto it = set.files.lower_bound(Win10Key{table_type, 0}); it != set.files.end() && it->first.type == table_type; ++it) {
        const Result<codecs::StaticInstanceResource> table = codecs::decode_static_instance_resource(it->second.bytes);
        if (!table.ok()) continue;
        for (const codecs::StaticInstanceAsset& asset : table.value().assets)
            if (asset.model == model && asset.shaderset_row_count > 0) return RunFallback{asset.shaderset_row_count, true};
    }
    return {};
}

class ModelConvertPass final : public LevelPass {
public:
    std::string_view name() const noexcept override { return "model convert"; }

    Status run(const StagePlan& plan, StagedSet& set, const ReverseContext& ctx, ConversionReport& report) const override {
        const u64 model_type = hash_of("CGInstancedModelResourceWin10");
        const u64 model_gpu_type = hash_of("CGInstancedModelResourceWin10gpu");
        const u64 shaderset_type = hash_of("CGShaderSetResourceWin10");
        std::unordered_set<u64> quest_only, pc_models;
        for (const StageItem& item : plan.items) {
            if (item.pc.type == shaderset_type && item.action == StageAction::Drop && item.rule == "QI.MAT.SHADERSET_QUEST") quest_only.insert(item.pc.name);
            if (item.pc.type == model_type && item.action == StageAction::PcShips) pc_models.insert(item.pc.name);
        }

        const fs::path corpus = ctx.pc_corpus;
        const StockFileFetch stock = [corpus](u64 type, u64 name, std::vector<u8>& out) {
            static const std::pair<u64, std::string_view> kFolders[] = {
                {hash_of("CGInstancedModelResourceWin10"), "CGInstancedModelResourceWin10"},
                {hash_of("CGMaterialResourceWin10"), "CGMaterialResourceWin10"},
                {hash_of("CGShaderSetResourceWin10"), "CGShaderSetResourceWin10"},
            };
            for (const auto& [t, folder] : kFolders)
                if (t == type) return read_into(corpus / folder / (hex16(name) + ".bin"), out);
            return false;
        };
        // lit_movable_source keeps only the stock dynamic models among the level's PC models; computed once, on demand.
        std::optional<std::optional<LitMovableSource>> movable;
        const auto movable_row = [&]() -> const std::optional<LitMovableSource>& {
            if (!movable) movable = lit_movable_source(stock, pc_models, {});
            return *movable;
        };

        Status failed;
        const auto add = [&](std::string_view rule, u64 name, std::string original, std::string replacement, std::string reason) {
            const RuleCode* code = find_import_rule_code(rule);
            ConversionEntry e;
            e.step = code->step;
            e.severity = code->severity;
            e.rule = std::string(rule);
            e.family = std::string(family_name(Family::F5));
            e.subject = "model " + hex16(name);
            e.type = model_type;
            e.name = name;
            e.original = std::move(original);
            e.replacement = std::move(replacement);
            e.reason = std::move(reason);
            if (Status s = report.add(std::move(e)); !s.ok() && failed.ok()) failed = std::move(s);
        };

        for (auto it = set.files.lower_bound(Win10Key{model_type, 0}); it != set.files.end() && it->first.type == model_type; ++it) {
            if (ctx.progress && ctx.progress->cancel.load()) return Status(std::vector<Diagnostic>{{Severity::Blocking, std::string(kStageCancelledCode), "the open was cancelled", "model convert", {}}});
            const u64 name = it->first.name;
            std::vector<u8>& header = it->second.bytes;
            const Result<codecs::ModelLoadFacts> facts = codecs::model_load_facts(header);
            const bool dynamic = header_dynamic(header);
            const bool quest_rows = facts.ok() && std::ranges::any_of(facts.value().shaderset_rows, [&](const auto& r) { return quest_only.contains(r.first); });
            if (facts.ok() && !(dynamic && quest_rows)) continue;

            const auto gpu = set.files.find(Win10Key{model_gpu_type, name});
            if (gpu == set.files.end()) {
                add("QI.MODEL.LEFT", name, "", "", "its gpu stream is not staged" + (facts.ok() ? std::string() : "; the header refuses " + first_refusal(facts.diagnostics())));
                continue;
            }
            codecs::ModelConformInput in;
            in.header = header;
            in.gpu = gpu->second.bytes;
            in.dynamic = dynamic && !g_dynamic_as_static.load();
            if (in.dynamic) {
                const std::optional<LitMovableSource>& source = movable_row();
                if (!source) {
                    add("QI.MODEL.LEFT", name, "", "", "a dynamic model needs a lit movable PC row, and neither the level's stock movables nor the fallback model give one");
                    continue;
                }
                in.movable_row = source->row;
            }
            const RunFallback fallback = run_fallback(set, name);
            in.fallback_rows = fallback.rows;

            Result<codecs::ModelConversion> converted = codecs::convert_model(in);
            if (!converted.ok()) {
                add("QI.MODEL.LEFT", name, "", "", "convert_model refused " + first_refusal(converted.diagnostics()));
                continue;
            }
            codecs::ModelConversion& c = converted.value();
            // A header that already loads drew before; only a flag rewrite keeps that look, so anything else stays with
            // the shaderset retarget, which reports its PC_ROW or FALLBACK row (D3B_DESIGN Rev 3a).
            if (facts.ok() && c.tier != codecs::ModelTier::FlagRewrite && !g_no_load_guard.load()) continue;
            // The conversion's own postcondition, checked again here: a header the loader still refuses is not staged.
            const Result<codecs::ModelLoadFacts> after = codecs::model_load_facts(c.files.header);
            if (!after.ok()) {
                add("QI.MODEL.LEFT", name, "", "", "the converted header still refuses " + first_refusal(after.diagnostics()));
                continue;
            }
            const std::size_t rows_before = facts.ok() ? facts.value().shadersets : fallback.found ? fallback.rows : after.value().shadersets;
            if (after.value().shadersets != rows_before) {
                add("QI.MODEL.LEFT", name, "", "", "the converted header has " + std::to_string(after.value().shadersets) + " shaderset rows, not " + std::to_string(rows_before));
                continue;
            }
            std::string reason = c.lost.empty() ? std::string("nothing dropped") : c.lost;
            if (c.rows_to_movable && in.movable_row)
                reason += "; its rows now name the PC movable row " + hex16(in.movable_row->shaderset) + "/" + std::to_string(in.movable_row->element);
            const codecs::ModelTier tier = c.tier;
            const std::string original = tier == codecs::ModelTier::FlagRewrite ? hex32(c.from_flags) : std::string();
            const std::string replacement = tier == codecs::ModelTier::FlagRewrite ? hex32(c.to_flags) : std::string();
            header = std::move(c.files.header);
            gpu->second.bytes = std::move(c.files.gpu);
            add(tier_rule(tier), name, original, replacement, std::move(reason));
        }
        return failed;
    }
};

}  // namespace

void set_stage_mutant_dynamic_as_static(bool on) noexcept { g_dynamic_as_static = on; }
bool stage_mutant_dynamic_as_static() noexcept { return g_dynamic_as_static; }
void set_stage_mutant_no_load_guard(bool on) noexcept { g_no_load_guard = on; }
bool stage_mutant_no_load_guard() noexcept { return g_no_load_guard; }
void set_stage_mutant_no_model_convert(bool on) noexcept { codecs::g_mutant_no_model_convert = on; }
bool stage_mutant_no_model_convert() noexcept { return codecs::g_mutant_no_model_convert; }

std::unique_ptr<LevelPass> make_model_convert_pass() { return std::make_unique<ModelConvertPass>(); }

}  // namespace echo::quest
