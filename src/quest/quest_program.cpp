#include <echo/quest/quest_program.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#include <spirv_hlsl.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <utility>

namespace echo::quest {
namespace {

namespace sc = SPIRV_CROSS_NAMESPACE;

Diagnostic refusal(const char* code, std::string message) {
    return Diagnostic{Severity::Blocking, code, std::move(message), "quest PS", std::nullopt};
}

struct CbSlot { const char* name; u8 slot; };
constexpr CbSlot kCbSlots[] = {{"perframecb", 0}, {"perviewcb", 1}, {"transformcb", 3}, {"irradiancecb", 4},
                               {"reflectioncb", 5}, {"perpasscb", 6}, {"matparamcb", 7}, {"instancingcb", 8}};
constexpr const char* kSamplers[] = {"k_linear_clamp", "k_point_clamp", "k_variable_aniso_wrap", "k_variable_aniso_border",
                                     "k_variable_aniso_clamp", "k_point_wrap", "sampler_0", "sampler_1", "sampler_2"};
struct BufSlot { const char* block_struct; u8 reg; };
constexpr BufSlot kBufSlots[] = {{"type.StructuredBuffer.SGIrradianceSample", 0}, {"type.StructuredBuffer.SGInstanceDataPacked", 1}};

// QVSOut by FS input name (6.2). `synthesized`: E_quest writes a stand-in (QSH.IO.SYNTHESIZED).
struct Field { const char* input; const char* field; u8 comps; bool synthesized; };
constexpr Field kFields[] = {
    {"WORLDPOS", "worldpos", 3, false},   {"OBJECTPOS", "objectpos", 3, false},     {"COLOR", "color", 4, false},
    {"BLEND", "blend", 4, false},         {"UV0", "uv0", 2, false},                 {"UV1", "uv1", 2, false},
    {"UV2", "uv2", 2, true},              {"UV3", "uv3", 2, true},                  {"NORMAL", "normal", 3, false},
    {"TANGENT", "tangent", 4, false},     {"LIGHTUV", "lightuv", 3, false},         {"EYEIDX", "eyeidx", 1, true},
    {"ARRAYTEXIDX", "arraytexidx", 1, false}, {"LPIDX", "lpidx", 1, false},         {"FOGAMT", "fogamt", 1, true},
    {"IRRBUFFEROFFSET", "irrbufferoffset", 1, true}, {"NORMALWS", "normalws", 3, false},
    {"POSITIONWS", "positionws", 3, false}, {"PREVPOSITION", "prevposition", 3, false}};

u32 align16(u32 v) { return (v + 15u) & ~15u; }

u64 layout_hash(const std::vector<spv::Leaf>& leaves) {
    u64 h = 0xCBF29CE484222325ull;
    const auto mix = [&h](u32 v) {
        for (int i = 0; i < 4; ++i) { h ^= (v >> (8 * i)) & 0xFFu; h *= 0x100000001B3ull; }
    };
    for (const spv::Leaf& l : leaves) {
        mix(static_cast<u32>(l.index_chain.size()));
        for (const u32 i : l.index_chain) mix(i);
        mix(l.hlsl_offset);
        mix(l.size);
    }
    return h;
}

u32 strip_pointer(const sc::Compiler& c, u32 id) {
    while (c.get_type(id).pointer) id = c.get_type(id).parent_type;
    return id;
}

void collect_structs(const sc::Compiler& c, u32 id, std::set<u32>& out) {
    id = strip_pointer(c, id);
    while (!c.get_type(id).array.empty()) id = c.get_type(id).parent_type;
    const sc::SPIRType& t = c.get_type(id);
    if (t.basetype != sc::SPIRType::Struct || !out.insert(id).second) return;
    for (const auto m : t.member_types) collect_structs(c, m, out);
}

// D3: every member of the block tree gets C1's HLSL offset (relative to its parent struct) and every array its HLSL
// stride. A struct's start is its first leaf's offset, because C1 starts each struct on a fresh register.
bool repack(sc::CompilerHLSL& c, const spv::Resource& r, bool apply, std::set<u32>& structs, std::string& why) {
    std::map<std::vector<u32>, std::pair<u32, u32>> extent;   // chain prefix -> [start, end)
    for (const spv::Leaf& l : r.leaves) {
        std::vector<u32> prefix;
        for (std::size_t d = 0; d <= l.index_chain.size(); ++d) {
            const auto [it, fresh] = extent.try_emplace(prefix, l.hlsl_offset, l.hlsl_offset + l.size);
            if (!fresh) {
                it->second.first = std::min(it->second.first, l.hlsl_offset);
                it->second.second = std::max(it->second.second, l.hlsl_offset + l.size);
            }
            if (d < l.index_chain.size()) prefix.push_back(l.index_chain[d]);
        }
    }
    for (const spv::Leaf& l : r.leaves) {
        u32 id = strip_pointer(c, r.block_type);
        std::vector<u32> prefix;
        for (const u32 index : l.index_chain) {
            const sc::SPIRType& t = c.get_type(id);
            std::vector<u32> child = prefix;
            child.push_back(index);
            if (!t.array.empty()) {
                std::vector<u32> first = prefix;
                first.push_back(0);
                const auto e0 = extent.find(first);
                if (e0 == extent.end()) { why = r.name + "." + l.path + ": array without element 0"; return false; }
                if (apply) c.set_decoration(id, ::spv::DecorationArrayStride, align16(e0->second.second - e0->second.first));
                id = t.parent_type;
            } else if (t.basetype == sc::SPIRType::Struct && index < t.member_types.size()) {
                structs.insert(id);
                if (apply) c.set_member_decoration(id, index, ::spv::DecorationOffset, extent.at(child).first - extent.at(prefix).first);
                id = t.member_types[index];
            } else {
                why = r.name + "." + l.path + ": index chain does not follow the block's types";
                return false;
            }
            prefix = std::move(child);
        }
        if (apply && l.array_len) c.set_decoration(id, ::spv::DecorationArrayStride, l.array_stride_hlsl);
    }
    return true;
}

struct Member { std::string type, name, semantic; };

bool parse_struct(const std::string& text, const char* name, std::vector<Member>& out) {
    const std::string head = std::string("struct ") + name + "\n{\n";
    const std::size_t at = text.find(head);
    if (at == std::string::npos) return false;
    const std::size_t end = text.find("\n};", at);
    std::size_t line = at + head.size();
    while (line < end) {
        std::size_t stop = text.find('\n', line);
        if (stop == std::string::npos || stop > end) stop = end;
        std::string row = text.substr(line, stop - line);
        line = stop + 1;
        while (!row.empty() && (row.back() == ';' || row.back() == ' ' || row.back() == '\r')) row.pop_back();
        const std::size_t colon = row.find(" : ");
        if (colon == std::string::npos) continue;
        Member m;
        m.semantic = row.substr(colon + 3);
        std::string decl = row.substr(0, colon);
        const std::size_t name_at = decl.find_last_of(' ');
        if (name_at == std::string::npos) continue;
        m.name = decl.substr(name_at + 1);
        decl.resize(name_at);
        const std::size_t type_at = decl.find_last_of(' ');
        m.type = type_at == std::string::npos ? decl.substr(decl.find_first_not_of(' ')) : decl.substr(type_at + 1);
        out.push_back(std::move(m));
    }
    return true;
}

u32 components_of(const std::string& type) {
    const char last = type.empty() ? '\0' : type.back();
    return last >= '1' && last <= '4' ? static_cast<u32>(last - '0') : 1u;
}

// The qps_main(QVSOut) entry: SPIRV_Cross_Input filled by input NAME (the TEXCOORD numbers are per-module locations),
// and the colour-0 output returned.
Status append_wrapper(std::string& hlsl, BindPlan& plan, std::vector<Diagnostic>& notes) {
    std::vector<Member> inputs, outputs;
    const bool has_input = parse_struct(hlsl, "SPIRV_Cross_Input", inputs);
    parse_struct(hlsl, "SPIRV_Cross_Output", outputs);

    std::vector<Diagnostic> refusals;
    const Member* target0 = nullptr;
    for (const Member& o : outputs) {
        if (o.semantic == "SV_Target0") target0 = &o;
        else if (o.semantic == "SV_Target1") plan.writes_target1 = true;
        else refusals.push_back(refusal("QSH.SPV.UNSUPPORTED", "output " + o.name + " : " + o.semantic + " is not SV_Target0/1"));
    }
    if (!target0) refusals.push_back(refusal("QSH.IO.NO_TARGET", "the FS writes no colour output, so it is not a forward-colour shader"));

    std::string body;
    for (const Member& in : inputs) {
        std::string source;
        u32 field_comps = 0;
        if (in.semantic == "SV_Position") {
            source = "v.clip";
            field_comps = 4;
        } else if (in.name.rfind("in_var_", 0) == 0) {
            const std::string input = in.name.substr(7);
            const auto f = std::find_if(std::begin(kFields), std::end(kFields), [&](const Field& x) { return input == x.input; });
            if (f != std::end(kFields)) {
                source = std::string("v.") + f->field;
                field_comps = f->comps;
                if (f->synthesized) {
                    plan.synthesized_inputs.push_back(input);
                    notes.push_back(Diagnostic{Severity::Warning, "QSH.IO.SYNTHESIZED",
                                               input + " reads E_quest's stand-in value, not the engine's", "quest PS", std::nullopt});
                }
            }
        }
        const u32 comps = components_of(in.type);
        if (source.empty() || comps > field_comps) {
            refusals.push_back(refusal("QSH.IO.UNKNOWN", "input " + in.name + " (" + in.type + " : " + in.semantic + ") has no QVSOut field that holds it"));
            continue;
        }
        const std::string swizzle = comps == field_comps ? "" : std::string(".") + std::string("xyzw").substr(0, comps);
        body += "    i." + in.name + " = " + in.type + "(" + source + swizzle + ");\n";
    }
    if (!refusals.empty()) return Status(std::move(refusals));

    std::string wrapper = std::string(quest_vs_out_text()) + "\n" + hlsl + "\n" + target0->type + " qps_main(QVSOut v) : SV_Target0\n{\n";
    if (has_input) wrapper += "    SPIRV_Cross_Input i;\n" + body;
    wrapper += std::string("    return main(") + (has_input ? "i" : "") + ")." + target0->name + ";\n}\n";
    hlsl = std::move(wrapper);
    return {};
}

}  // namespace

QshTestSeams& qsh_test_seams() noexcept {
    static QshTestSeams seams;
    return seams;
}

std::string_view quest_vs_out_text() {
    static constexpr char text[] =
#include "quest_vs_out_text.inc"
        ;
    return {text, sizeof text - 1};
}

Result<std::string> generate_hlsl(std::span<const u32> fs_module, const spv::Reflection& refl, BindPlan* plan_out) {
    if (refl.stage != spv::Stage::Fragment) return std::vector{refusal("QSH.SPV.UNSUPPORTED", "the module is not a fragment shader")};
    BindPlan plan;
    std::vector<Diagnostic> refusals, notes;
    std::string hlsl;
    try {
        sc::CompilerHLSL c(fs_module.data(), fs_module.size());
        sc::CompilerHLSL::Options options = c.get_hlsl_options();
        options.shader_model = 51;
        options.point_coord_compat = false;
        options.point_size_compat = false;
        c.set_hlsl_options(options);

        const bool apply_repack = !qsh_test_seams().skip_repack;
        std::set<u32> cb_structs, buf_structs;
        for (const spv::Resource& r : refl.resources) {
            sc::HLSLResourceBinding b;
            b.stage = ::spv::ExecutionModelFragment;
            b.desc_set = r.set;
            b.binding = r.binding;
            switch (r.kind) {
            case spv::ResKind::CBuffer: {
                const auto s = std::find_if(std::begin(kCbSlots), std::end(kCbSlots), [&](const CbSlot& x) { return r.name == x.name; });
                if (s == std::end(kCbSlots)) { refusals.push_back(refusal("QSH.BIND.UNKNOWN_CB", "cbuffer " + r.name + " has no 6.1 register")); continue; }
                std::string why;
                if (!repack(c, r, apply_repack, cb_structs, why)) { refusals.push_back(refusal("QSH.XLATE.FAIL", "repack: " + why)); continue; }
                b.cbv = {kCbSpace, s->slot};
                plan.cbs.push_back({s->slot, r.name, r.leaves, r.hlsl_size, layout_hash(r.leaves)});
                break;
            }
            case spv::ResKind::Texture:
                if (r.set != 1) { refusals.push_back(refusal("QSH.BIND.TEX_SPACE", "texture " + r.name + " is in set " + std::to_string(r.set) + ", not 1")); continue; }
                if (r.binding >= kMaxTextureSlots) { refusals.push_back(refusal("QSH.BIND.TEX_RANGE", "texture " + r.name + " binds at " + std::to_string(r.binding) + ", past t47")); continue; }
                if (r.image_dim != 1 && r.image_dim != 2) { refusals.push_back(refusal("QSH.SPV.UNSUPPORTED", "texture " + r.name + " is 1-D or Cube")); continue; }
                b.srv = {kTexSpace, r.binding};
                plan.textures.push_back({static_cast<u8>(r.binding), r.name_key, r.name, r.binding, r.image_dim, r.image_arrayed,
                                         r.name.rfind("k_", 0) == 0, r.read});
                break;
            case spv::ResKind::Sampler: {
                const auto s = std::find_if(std::begin(kSamplers), std::end(kSamplers), [&](const char* x) { return r.name == x; });
                if (s == std::end(kSamplers)) { refusals.push_back(refusal("QSH.BIND.UNKNOWN_SAMPLER", "sampler " + r.name + " is not a 6.1 static sampler")); continue; }
                const u32 k = static_cast<u32>(s - std::begin(kSamplers));
                b.sampler = {kSamplerSpace, k};
                plan.sampler_mask |= 1u << k;
                break;
            }
            case spv::ResKind::StorageBuffer: {
                if (r.written) { refusals.push_back(refusal("QSH.BUF.WRITTEN", "storage buffer " + r.name + " is written")); continue; }
                const auto s = std::find_if(std::begin(kBufSlots), std::end(kBufSlots), [&](const BufSlot& x) { return r.block_struct == x.block_struct; });
                if (s == std::end(kBufSlots)) { refusals.push_back(refusal("QSH.BIND.UNKNOWN_BUF", "storage buffer " + r.name + " (" + r.block_struct + ") has no 6.1 register")); continue; }
                const u32 block = strip_pointer(c, r.block_type);
                const sc::SPIRType& t = c.get_type(block);
                const u32 record = t.member_types.empty() ? 0 : c.get_decoration(t.member_types[0], ::spv::DecorationArrayStride);
                if (!r.non_writable)
                    for (u32 m = 0; m < t.member_types.size(); ++m) c.set_member_decoration(block, m, ::spv::DecorationNonWritable);
                for (const auto m : t.member_types) collect_structs(c, m, buf_structs);
                b.srv = {kBufSpace, s->reg};
                plan.buffers.push_back({s->reg, r.block_struct, record});
                break;
            }
            case spv::ResKind::Unsupported:
                refusals.push_back(refusal("QSH.SPV.UNSUPPORTED", r.name + ": push constants, storage images and UAVs are not drawn"));
                continue;
            }
            c.add_hlsl_resource_binding(b);
        }
        for (const u32 s : cb_structs)
            if (buf_structs.count(s)) refusals.push_back(refusal("QSH.LAYOUT.SHARED", "struct " + c.get_name(s) + " is in a cbuffer and a storage buffer"));
        if (!refusals.empty()) return refusals;
        hlsl = c.compile();
    } catch (const sc::CompilerError& e) {
        return std::vector{refusal("QSH.XLATE.FAIL", std::string("SPIRV-Cross: ") + e.what())};
    }
    Status wrapped = append_wrapper(hlsl, plan, notes);
    if (!wrapped.ok()) return std::vector<Diagnostic>(wrapped.diagnostics().begin(), wrapped.diagnostics().end());
    if (plan_out) *plan_out = std::move(plan);
    Result<std::string> out(std::move(hlsl));
    for (Diagnostic& n : notes) out.add(std::move(n));
    return out;
}

Result<QuestProgram> build_quest_program(std::span<const u32> fs_module, IQuestCompiler& compiler) {
    require_no_driver_lock("build_quest_program");
    const Result<spv::Reflection> refl = spv::reflect(fs_module);
    if (!refl.ok()) return std::vector<Diagnostic>(refl.diagnostics().begin(), refl.diagnostics().end());

    QuestProgram program;
    const Result<std::string> hlsl = generate_hlsl(fs_module, refl.value(), &program.plan);
    if (!hlsl.ok()) return std::vector<Diagnostic>(hlsl.diagnostics().begin(), hlsl.diagnostics().end());
    program.notes.assign(hlsl.diagnostics().begin(), hlsl.diagnostics().end());

    const auto start = std::chrono::steady_clock::now();
    Result<std::vector<u8>> dxbc = compiler.compile_ps(hlsl.value(), "qps_main");
    program.compile_ms = std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!dxbc.ok()) return std::vector<Diagnostic>(dxbc.diagnostics().begin(), dxbc.diagnostics().end());

    const Result<CompiledReflection> compiled = compiler.reflect(dxbc.value());
    if (!compiled.ok()) return std::vector<Diagnostic>(compiled.diagnostics().begin(), compiled.diagnostics().end());

    std::vector<Diagnostic> mismatches;
    const auto mismatch = [&](const std::string& what) {
        if (mismatches.size() < 8) mismatches.push_back(refusal("QSH.LAYOUT.MISMATCH", what));
    };
    for (const CompiledCBuffer& cb : compiled.value().cbuffers) {
        if (cb.space != kCbSpace) continue;
        const auto planned = std::find_if(program.plan.cbs.begin(), program.plan.cbs.end(), [&](const BindPlan::CB& x) { return x.slot == cb.bind_point; });
        if (planned == program.plan.cbs.end()) { mismatch("FXC kept cbuffer " + cb.name + " at b" + std::to_string(cb.bind_point) + ", which the plan does not bind"); continue; }
        std::map<std::vector<u32>, const spv::Leaf*> by_chain;
        for (const spv::Leaf& l : planned->leaves) by_chain.emplace(l.index_chain, &l);
        for (const CompiledVar& v : cb.vars) {
            const auto leaf = by_chain.find(v.index_chain);
            if (leaf == by_chain.end()) { mismatch(planned->name + "." + v.name + ": FXC has a member C1 does not"); continue; }
            const spv::Leaf& l = *leaf->second;
            if (v.offset != l.hlsl_offset || v.size != l.size)
                mismatch(planned->name + "." + l.path + ": FXC offset " + std::to_string(v.offset) + " size " + std::to_string(v.size) +
                         ", C1 offset " + std::to_string(l.hlsl_offset) + " size " + std::to_string(l.size));
            // HLSL indexes matrices transposed from SPIR-V: a ColMajor SPIR-V matrix reads correctly as HLSL row_major.
            if (l.cols >= 2 && v.svc_class != (l.row_major ? kSvcMatrixColumns : kSvcMatrixRows))
                mismatch(planned->name + "." + l.path + ": FXC matrix class " + std::to_string(v.svc_class) + " reads the wrong orientation");
        }
    }
    if (!mismatches.empty()) return mismatches;

    program.key = QuestShaderCache::key_of(fs_module, compiler.identity());
    program.dxbc = std::move(dxbc.value());
    if (program.compile_ms > 100.f)
        program.notes.push_back(Diagnostic{Severity::Info, "QSH.COMPILE.SLOW", "compile took " + std::to_string(program.compile_ms) + " ms", "quest PS", std::nullopt});
    return program;
}

}  // namespace echo::quest
