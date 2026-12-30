#include "call_tracker.hpp"
#include <echo/scripting/lift_switches.hpp>
#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <set>
#include <vector>
#include <cstdint>

namespace echo::script::flow {
using namespace tracking;

namespace {

bool calls(const BodyCtx& body, const Decoded& d, std::string_view symbol) {
    if (d.insn.mnemonic != ZYDIS_MNEMONIC_CALL) return false;
    for (std::string_view name : body.call_symbols(d))
        if (name == symbol) return true;
    return false;
}

using ArgParts = std::vector<std::pair<std::string_view, FactValue>>;

void append_json_arg(FactValue& args, std::int64_t offset, u8 size, ArgParts parts) {
    // keys in sorted order: computed|const|fparam|member, offset, size, text|var
    FactValue arg = FactValue::object();
    for (auto& [key, value] : parts) {
        if (key < "offset") arg.add(std::string(key), std::move(value));
    }
    arg.add("offset", FactValue::integer(offset)).add("size", FactValue::integer(size));
    for (auto& [key, value] : parts) {
        if (key > "size") arg.add(std::string(key), std::move(value));
    }
    args.add(std::move(arg));
}

bool same_gpr(const ZydisDecodedOperand& op, ZydisRegister r) {
    return is_reg(op) && gpr_index(op.reg.value) >= 0 && gpr_index(op.reg.value) == gpr_index(r);
}

bool writes_gpr(const Decoded& d, ZydisRegister r) {
    for (int k = 0; k < d.insn.operand_count; ++k) {
        const ZydisDecodedOperand& op = d.ops[k];
        if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 &&
            gpr_index(op.reg.value) == gpr_index(r))
            return true;
    }
    return false;
}

constexpr std::size_t kTextLimit = 0x3F;   // stock copies at most 63 characters into a 64-byte text parameter

// Stock's copy of an image string into a text parameter, with d the parameter's address and s the string:
//   s = text; ...; if d == s skip; p = d - s;
//   L: b = byte [s]; if !b leave; ++n; [p+s] = b; ++s; while n < 3Fh;
//   then byte [d+n] = 0
// The terminator may store a register still zero from the head (2ac65d95).
// MSVC may zero n while p is formed instead of before the compare, and
// pads to the loop head L with an alignment nop (af1fb0ae).
// The text may instead be what the node's own params accessor returned in rax just before the compare:
// `computed` is then set and `text` left empty.
// With `returned`, the copy is instead of a text in the parameter block (at *returned) into the calling function's
// own block (at `offset`).
// Returns the index past the terminator store, or 0 when the code at i (the cmp) is not this copy.
std::size_t param_text_copy(const BodyCtx& body, const Tracker& regs, std::size_t i, std::int64_t& offset, std::string& text,
                            bool& computed, std::int64_t* returned = nullptr) {
    const auto& code = body.code;
    const bool skip_nops = !lift_kind_off("funcall_text_copy_nops");
    // The node's own params accessor inlined leaves its text in the frame. The guard compares that address, and the
    // copy loads it again: into s, and into a second register for `sub p,s` (674f3b71's c9187576).
    std::optional<std::int64_t> framed;
    if (const ZydisDecodedOperand& s = code[i].ops[1]; !returned && code[i].insn.mnemonic == ZYDIS_MNEMONIC_CMP && is_reg(s) &&
                                                       regs.reg(s.reg.value).sym == Sym::Stack && !lift_kind_off("funcall_text_inlined"))
        framed = regs.reg(s.reg.value).off;
    std::vector<ZydisRegister> reloaded;
    std::vector<std::size_t> at;   // the copy's instructions from the cmp on
    for (std::size_t k = i; k < code.size() && at.size() < 15; ++k) {
        if (skip_nops && code[k].insn.mnemonic == ZYDIS_MNEMONIC_NOP) continue;
        if (framed && at.size() >= 2 && at.size() <= 5 && code[at.back()].insn.mnemonic != ZYDIS_MNEMONIC_MOVZX && code[k].insn.mnemonic == ZYDIS_MNEMONIC_LEA) {
            const Value* base = regs.base_of(code[k].ops[1]);
            if (base == nullptr || base->sym != Sym::Stack || base->off + code[k].ops[1].mem.disp.value != *framed) return 0;
            reloaded.push_back(code[k].ops[0].reg.value);
            continue;
        }
        at.push_back(k);
    }
    if (at.size() < 14) return 0;
    std::optional<Value> counter_init;
    std::size_t skipped = 0;
    if (const Decoded& z = code[at[3]]; at.size() == 15 && code[at[4]].insn.mnemonic == ZYDIS_MNEMONIC_SUB && is_reg(z.ops[0]) &&
                                        z.ops[0].size == 32 && is_reg(z.ops[1]) && z.insn.operand_count_visible == 2) {
        if (z.insn.mnemonic == ZYDIS_MNEMONIC_MOV) counter_init = regs.reg(z.ops[1].reg.value);
        else if (z.insn.mnemonic == ZYDIS_MNEMONIC_XOR && z.ops[1].reg.value == z.ops[0].reg.value) counter_init = Value{Sym::Imm, 0};
        if (counter_init) skipped = 1;
    }
    std::array<const Decoded*, 14> c{};
    for (std::size_t k = 0; k < c.size(); ++k) c[k] = &code[at[k + (k >= 3 ? skipped : 0)]];
    const std::size_t past = at[13 + skipped] + 1;
    if (c[0]->insn.mnemonic != ZYDIS_MNEMONIC_CMP || !is_reg(c[0]->ops[0]) || !is_reg(c[0]->ops[1])) return 0;
    const ZydisRegister d = c[0]->ops[0].reg.value, s = c[0]->ops[1].reg.value;
    const Value& dst = regs.reg(d);
    const Value& src = regs.reg(s);
    if (returned ? dst.sym != Sym::CallData || dst.off < 0 || src.sym != Sym::NodeBuffer || src.off < kNodeBufferParams
                 : dst.sym != Sym::NodeBuffer || dst.off < kNodeBufferParams)
        return 0;
    std::size_t lea = i;
    computed = framed.has_value();
    while (!returned && !computed && lea > 0 && !writes_gpr(code[lea - 1], s)) {
        const auto m = code[lea - 1].insn.meta.category;
        if (m == ZYDIS_CATEGORY_CALL && gpr_index(s) == gpr_index(ZYDIS_REGISTER_RAX)) {
            const auto names = body.call_symbols(code[lea - 1]);
            computed = std::any_of(names.begin(), names.end(), [&](std::string_view callee) { return own_text_argument_accessor(body.fn, callee).has_value(); });
        }
        if (computed) break;
        if (m == ZYDIS_CATEGORY_CALL || m == ZYDIS_CATEGORY_COND_BR || m == ZYDIS_CATEGORY_UNCOND_BR) return 0;
        --lea;
    }
    if (lea == 0) return 0;
    const Decoded& l = code[lea - 1];
    const ZydisDecodedOperand& from = l.ops[1];
    if (!returned && !computed && (l.insn.mnemonic != ZYDIS_MNEMONIC_LEA || from.type != ZYDIS_OPERAND_TYPE_MEMORY || from.mem.base != ZYDIS_REGISTER_RIP)) return 0;
    const ZydisDecodedOperand& in = c[4]->ops[1];
    const ZydisDecodedOperand& out = c[8]->ops[0];
    const ZydisDecodedOperand& end = c[13]->ops[0];
    if (c[1]->insn.mnemonic != ZYDIS_MNEMONIC_JZ || body.branch_target(*c[1]) != (past < code.size() ? std::optional<u32>(body.rva_of(code[past])) : std::nullopt) ||
        c[2]->insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(c[2]->ops[0]) || !same_gpr(c[2]->ops[1], d) ||
        c[3]->insn.mnemonic != ZYDIS_MNEMONIC_SUB || !same_gpr(c[3]->ops[0], c[2]->ops[0].reg.value) ||
        (!same_gpr(c[3]->ops[1], s) &&
         std::none_of(reloaded.begin(), reloaded.end(), [&](ZydisRegister r) { return same_gpr(c[3]->ops[1], r); })))
        return 0;
    const ZydisRegister p = c[2]->ops[0].reg.value;
    if (c[4]->insn.mnemonic != ZYDIS_MNEMONIC_MOVZX || !is_reg(c[4]->ops[0]) || in.type != ZYDIS_OPERAND_TYPE_MEMORY || in.size != 8 ||
        gpr_index(in.mem.base) != gpr_index(s) || in.mem.index != ZYDIS_REGISTER_NONE || in.mem.disp.value != 0)
        return 0;
    const ZydisRegister b = c[4]->ops[0].reg.value;
    if (c[5]->insn.mnemonic != ZYDIS_MNEMONIC_TEST || !same_gpr(c[5]->ops[0], b) || !same_gpr(c[5]->ops[1], b) ||
        c[6]->insn.mnemonic != ZYDIS_MNEMONIC_JZ || body.branch_target(*c[6]) != body.rva_of(*c[12]) ||
        c[7]->insn.mnemonic != ZYDIS_MNEMONIC_INC || !is_reg(c[7]->ops[0]))
        return 0;
    const ZydisRegister n = c[7]->ops[0].reg.value;
    const bool through_p = out.type == ZYDIS_OPERAND_TYPE_MEMORY && out.size == 8 && out.mem.disp.value == 0 && out.mem.scale <= 1 &&
                           ((gpr_index(out.mem.base) == gpr_index(p) && gpr_index(out.mem.index) == gpr_index(s)) ||
                            (gpr_index(out.mem.base) == gpr_index(s) && gpr_index(out.mem.index) == gpr_index(p)));
    if (c[8]->insn.mnemonic != ZYDIS_MNEMONIC_MOV || !through_p || !same_gpr(c[8]->ops[1], b) ||
        c[9]->insn.mnemonic != ZYDIS_MNEMONIC_INC || !same_gpr(c[9]->ops[0], s) ||
        c[10]->insn.mnemonic != ZYDIS_MNEMONIC_CMP || !same_gpr(c[10]->ops[0], n) || !is_imm(c[10]->ops[1]) ||
        c[10]->ops[1].imm.value.u != kTextLimit ||
        c[11]->insn.mnemonic != ZYDIS_MNEMONIC_JB || body.branch_target(*c[11]) != body.rva_of(*c[4]) ||
        c[12]->insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(c[12]->ops[0]) || !same_gpr(c[12]->ops[1], n))
        return 0;
    const ZydisRegister count = c[12]->ops[0].reg.value;
    const bool at_count = end.type == ZYDIS_OPERAND_TYPE_MEMORY && end.size == 8 && end.mem.disp.value == 0 && end.mem.scale <= 1 &&
                          ((gpr_index(end.mem.base) == gpr_index(count) && gpr_index(end.mem.index) == gpr_index(d)) ||
                           (gpr_index(end.mem.base) == gpr_index(d) && gpr_index(end.mem.index) == gpr_index(count)));
    const Value& counter = counter_init ? *counter_init : regs.reg(n);
    if (const Decoded& z = code[at[3]];
        counter_init && (gpr_index(z.ops[0].reg.value) != gpr_index(n) || same_gpr(c[2]->ops[0], z.ops[1].reg.value) ||
                         lift_kind_off("funcall_text_counter_init")))
        return 0;
    const ZydisDecodedOperand& nul = c[13]->ops[1];
    const auto written_in_copy = [&](ZydisRegister r) {
        for (const ZydisRegister w : {p, b, n, s, count})
            if (gpr_index(w) == gpr_index(r)) return true;
        return false;
    };
    const bool zero_nul = is_imm(nul) ? nul.imm.value.u == 0
                                      : is_reg(nul) && !written_in_copy(nul.reg.value) && regs.reg(nul.reg.value).sym == Sym::Imm &&
                                            regs.reg(nul.reg.value).imm == 0 && !lift_kind_off("funcall_text_zero_reg");
    // a reload may only touch s and the register `sub` reads, not d, p, n or the terminator
    for (const ZydisRegister r : reloaded)
        if (gpr_index(r) == gpr_index(d) || gpr_index(r) == gpr_index(p) || gpr_index(r) == gpr_index(n) || same_gpr(nul, r)) return 0;
    if (c[13]->insn.mnemonic != ZYDIS_MNEMONIC_MOV || !at_count || !zero_nul ||
        counter.sym != Sym::Imm || counter.imm != 0 || gpr_index(b) == gpr_index(s) || gpr_index(n) == gpr_index(s))
        return 0;
    text.clear();
    if (returned) {
        offset = dst.off;
        *returned = src.off - kNodeBufferParams;
        return past;
    }
    offset = dst.off - kNodeBufferParams;
    if (computed) return past;
    ZyanU64 rva = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&l.insn, &from, body.rva_of(l), &rva))) return 0;
    const auto image = body.index.module.bytes_at_rva(static_cast<u32>(rva));
    if (!image) return 0;
    while (text.size() < kTextLimit && text.size() < image->size() && (*image)[text.size()] != 0) text += static_cast<char>((*image)[text.size()]);
    if (text.size() < kTextLimit && text.size() == image->size()) return 0;   // ran off the section
    return past;
}

// A store indexed off a register that points into the parameter block: a byte copy param_text_copy did not read.
bool indexed_param_store(const Tracker& regs, const Decoded& d) {
    const ZydisDecodedOperand& dst = d.ops[0];
    if (dst.type != ZYDIS_OPERAND_TYPE_MEMORY || !(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) || dst.mem.index == ZYDIS_REGISTER_NONE)
        return false;
    for (const ZydisRegister r : {dst.mem.base, dst.mem.index})
        if (const Value& v = regs.reg(r); v.sym == Sym::NodeBuffer && v.off >= kNodeBufferParams) return true;
    return false;
}

}  // namespace

std::optional<std::size_t> own_text_argument_accessor(std::string_view body_fn, std::string_view callee) {
    constexpr std::string_view execute = "execute_node_", suffix = "_stringvalue";
    if (lift_kind_off("funcall_computed_text") || !body_fn.starts_with(execute)) return std::nullopt;
    // a guard the must-fail drops: with it off any accessor's text passes as this node's argument
    const std::string own = lift_kind_off("funcall_computed_text_own_accessor")
                                ? std::string("expression_")
                                : "expression_" + std::string(body_fn.substr(execute.size())) + "_params_";
    if (!callee.starts_with(own) || !callee.ends_with(suffix)) return std::nullopt;
    const std::size_t params = callee.rfind("_params_");
    if (params == std::string_view::npos) return std::nullopt;
    const std::string_view index = callee.substr(params + 8, callee.size() - suffix.size() - params - 8);
    if (index.empty() || index.size() > 3 || !std::all_of(index.begin(), index.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) return std::nullopt;
    std::size_t k = 0;
    for (const char ch : index) k = k * 10 + static_cast<std::size_t>(ch - '0');
    return k;
}

// flow_facts.py's FUNCALL: a call of a script function from the graph. The node buffer gets the called
// function's id at +8 and the marker 1 at +0, the arguments go into the parameter block at +16, and a
// pool thread starts at the function's start node with the node buffer as its completion sentinel.
bool recognize_funcall(const BodyCtx& body, FlowNodeRow& out) {
    Tracker regs(body);
    regs.vector_lanes = !lift_kind_off("funcall_vector_lanes");
    std::optional<u64> function;
    std::optional<u64> start;
    int starts = 0;
    bool marker = false, sentinel = false, region_closed = false, executes = false;
    FactValue args = FactValue::list();
    std::set<std::int64_t> unread_params;   // parameter-block offsets written by code the argument scan does not read
    FactValue copies = FactValue::list();
    std::set<std::string_view> copied_vars;
    std::set<std::int64_t> copied_params;
    std::array<std::optional<std::pair<std::int64_t, u8>>, 16> output_in{};   // gpr -> the block offset and width it loaded
    const bool read_copies = !lift_kind_off("funcall_output_copy");
    for (std::size_t i = 0; i < body.code.size(); ++i) {
        const Decoded& d = body.code[i];
        if (calls(body, d, "execute_thread")) executes = true;
        // past execute_thread, stock may copy the callee's output into a variable once the call returns:
        // r = [nb+16+o]; [data+v] = r with the widths equal, or into the caller's own block (its function's
        // output). Any other script-state write there (a partial or widened copy) refuses. Before it, script-state writes are the call's
        // own bookkeeping (++data->refcount__).
        if (const ZydisDecodedOperand& dst = d.ops[0]; executes && dst.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                                       (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) && dst.mem.base != ZYDIS_REGISTER_RSP &&
                                                       !lift_kind_off("funcall_output_copy_refused")) {
            const Value* base = regs.base_of(dst);
            if (base != nullptr && (base->sym == Sym::Graph || base->sym == Sym::GraphData || base->sym == Sym::ThreadData || base->sym == Sym::CallData)) {
                const ZydisDecodedOperand& src = d.ops[1];
                const int from = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && d.insn.operand_count_visible == 2 && is_reg(src) ? gpr_index(src.reg.value) : -1;
                const auto& loaded = from >= 0 ? output_in[from] : std::nullopt;
                const std::int64_t at = base->off + dst.mem.disp.value;
                if (!read_copies || !loaded || dst.size / 8 != loaded->second) return false;
                FactValue copy = FactValue::object();
                copy.add("offset", FactValue::integer(loaded->first)).add("size", FactValue::integer(loaded->second));
                if (base->sym == Sym::CallData && !lift_kind_off("call_output_param")) {
                    // the function this call sits in returns the callee's output as its own (a Set Function Output
                    // on the call's output pin)
                    if (at < 0 || !copied_params.insert(at).second) return false;
                    copy.add("fparam", FactValue::integer(at));
                } else {
                    const auto placed = base->sym == Sym::GraphData ? body.index.data_variable_at(at) : std::nullopt;
                    if (!placed || placed->within != 0 || placed->var->size != loaded->second || !copied_vars.insert(placed->var->name).second)
                        return false;
                    copy.add("var", placed->var->name);
                }
                copies.add(std::move(copy));
            }
        }
        if (executes && read_copies && d.insn.mnemonic == ZYDIS_MNEMONIC_CMP && !lift_kind_off("call_output_text")) {
            std::int64_t from = 0, into = 0;
            std::string text;
            bool computed = false;
            if (const std::size_t past = param_text_copy(body, regs, i, into, text, computed, &from); past != 0) {
                if (!copied_params.insert(into).second) return false;
                FactValue copy = FactValue::object();
                copy.add("offset", FactValue::integer(from)).add("size", FactValue::integer(kTextLimit + 1)).add("fparam", FactValue::integer(into));
                copies.add(std::move(copy));
                for (; i < past; ++i) regs.step(body.code[i]);
                --i;
                continue;
            }
        }
        if (executes) {
            const auto m = d.insn.meta.category;
            // a call clobbers the volatile registers, and a branch joins paths the copy did not load on
            if (m == ZYDIS_CATEGORY_CALL || m == ZYDIS_CATEGORY_COND_BR || m == ZYDIS_CATEGORY_UNCOND_BR || m == ZYDIS_CATEGORY_RET)
                output_in.fill(std::nullopt);
            for (int k = 0; k < d.insn.operand_count; ++k)
                if (const ZydisDecodedOperand& op = d.ops[k]; op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) &&
                                                             gpr_index(op.reg.value) >= 0)
                    output_in[gpr_index(op.reg.value)].reset();
            const ZydisDecodedOperand& src = d.ops[1];
            const Value* from = (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV || d.insn.mnemonic == ZYDIS_MNEMONIC_MOVZX) && d.insn.operand_count_visible == 2 &&
                                        is_reg(d.ops[0]) && gpr_index(d.ops[0].reg.value) >= 0 && src.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                                        src.mem.base != ZYDIS_REGISTER_RSP && src.mem.index == ZYDIS_REGISTER_NONE
                                    ? regs.base_of(src)
                                    : nullptr;
            if (from != nullptr && from->sym == Sym::NodeBuffer && from->off + src.mem.disp.value >= kNodeBufferParams)
                output_in[gpr_index(d.ops[0].reg.value)] = std::pair{from->off + src.mem.disp.value - kNodeBufferParams, static_cast<u8>(src.size / 8)};
        }
        if (std::int64_t offset = 0; !region_closed && marker && d.insn.mnemonic == ZYDIS_MNEMONIC_CMP) {
            std::string text;
            bool computed = false;
            if (const std::size_t past = param_text_copy(body, regs, i, offset, text, computed); past != 0 && !lift_kind_off("funcall_param_text")) {
                // apply_flow_facts keeps a computed text only where the lift has that accessor's root
                append_json_arg(args, offset, static_cast<u8>(kTextLimit + 1),
                                computed ? ArgParts{{"computed", FactValue::boolean(true)}} : ArgParts{{"text", FactValue::bytes(text)}});
                for (; i < past; ++i) regs.step(body.code[i]);
                --i;
                continue;
            }
            // the copy's `cmp d,s` guard on a parameter address, in a loop shape param_text_copy does not match
            if (const Value& dst = is_reg(d.ops[0]) && is_reg(d.ops[1]) ? regs.reg(d.ops[0].reg.value) : Value{};
                dst.sym == Sym::NodeBuffer && dst.off >= kNodeBufferParams)
                unread_params.insert(dst.off - kNodeBufferParams);
        }
        // an argument written that no shape here reads would leave the call short of it
        if (!region_closed && indexed_param_store(regs, d) && !lift_kind_off("funcall_unread_text_refused")) return false;
        // a float argument leaves through an xmm register into the parameter block
        const bool scalar_store = is_scalar_move(d.insn.mnemonic);
        const bool read_store = (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV || scalar_store) && d.insn.operand_count_visible == 2 &&
                                d.ops[0].type == ZYDIS_OPERAND_TYPE_MEMORY;
        if (!region_closed && marker && !read_store) {
            for (std::size_t k = 0; k < d.insn.operand_count; ++k) {
                const ZydisDecodedOperand& op = d.ops[k];
                if (op.type != ZYDIS_OPERAND_TYPE_MEMORY || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) || op.mem.base == ZYDIS_REGISTER_RSP)
                    continue;
                const Value* base = regs.base_of(op);
                if (base && base->sym == Sym::NodeBuffer && base->off + op.mem.disp.value >= kNodeBufferParams)
                    unread_params.insert(base->off + op.mem.disp.value - kNodeBufferParams);
            }
        }
        if (!region_closed && read_store) {
            const ZydisDecodedOperand& dst = d.ops[0];
            const ZydisDecodedOperand& src = d.ops[1];
            const Value* base = dst.mem.base == ZYDIS_REGISTER_RSP ? nullptr : regs.base_of(dst);
            if (base) {
                const Value value = is_imm(src) ? Value{Sym::Imm, masked(src.imm.value.u, dst.size)}
                                                : is_reg(src) ? regs.reg(src.reg.value) : Value{};
                const std::int64_t at = base->off + dst.mem.disp.value;
                const u8 size = static_cast<u8>(dst.size / 8);
                if (scalar_store && (base->sym != Sym::NodeBuffer || at < kNodeBufferParams)) {
                    regs.step(d);
                    continue;
                }
                if (base->sym == Sym::NodeBuffer) {
                    if (at == kNodeBufferFunction) {
                        if (value.sym != Sym::Imm || size != 8 || function) return false;
                        function = value.imm;
                    } else if (at == 0) {
                        if (value.sym != Sym::Imm || value.imm != 1 || size != 4) return false;
                        marker = true;
                    } else if (at >= kNodeBufferParams) {
                        if (!marker) return false;
                        const std::int64_t offset = at - kNodeBufferParams;
                        if (value.sym == Sym::Imm) append_json_arg(args, offset, size, {{"const", FactValue::bits(value.imm)}});
                        else if (value.sym == Sym::Var && value.member.empty())
                            append_json_arg(args, offset, size, {{"var", std::string(value.var)}});
                        else if (value.sym == Sym::Var && value.size == size)
                            append_json_arg(args, offset, size, {{"member", std::string(value.member)}, {"var", std::string(value.var)}});
                        else if (value.sym == Sym::FParam && value.size == size)
                            append_json_arg(args, offset, size, {{"fparam", FactValue::integer(static_cast<i64>(value.off))}});
                        // a value the tracker cannot name: the node's own params accessor, called or inlined;
                        // apply_flow_facts keeps it only where the lift has that accessor's root
                        else if (value.sym == Sym::Unknown && !lift_kind_off("funcall_computed_arg"))
                            append_json_arg(args, offset, size, {{"computed", FactValue::boolean(true)}});
                        else return false;
                    } else {
                        return false;
                    }
                } else if (base->sym == Sym::Unknown || base->sym == Sym::Imm) {
                    // the pool thread this node spawns
                    if (dst.mem.disp.value == kThreadCurrentNode) {
                        if (value.sym != Sym::Imm) return false;
                        start = value.imm;
                        ++starts;
                    } else if (dst.mem.disp.value == kThreadSentinel) {
                        if (value.sym != Sym::NodeBuffer || value.off != 0) return false;
                        sentinel = true;
                    } else if (dst.mem.disp.value == kThreadFunctionCallData && value.sym == Sym::NodeBuffer &&
                               value.off == kNodeBufferParams) {
                        region_closed = true;
                    }
                }
            }
        }
        regs.step(d);
    }
    if (!function || starts != 1 || !marker || !sentinel || !region_closed || !executes) return false;
    out.fields.emplace("function", FactValue::bits(*function));
    out.fields.emplace("start", FactValue::bits(*start));
    out.fields.emplace("args", std::move(args));
    if (!unread_params.empty() && !lift_kind_off("funcall_unread_text")) {
        FactValue offsets = FactValue::list();
        for (const std::int64_t o : unread_params) offsets.add(FactValue::integer(o));
        out.fields.emplace("unread_params", std::move(offsets));
    }
    if (!copies.items().empty()) out.fields.emplace("copies", std::move(copies));
    return true;
}

namespace {

using Regs = std::array<std::optional<u64>, 16>;

std::int64_t sign_extended(u64 v, u16 bits) {
    return bits >= 64 ? static_cast<std::int64_t>(v) : static_cast<std::int64_t>(v << (64 - bits)) >> (64 - bits);
}

// Runs a compare tree (mov/or/xor of constants and registers, cmp/test, direct jumps) on known register
// values from code[first] until an instruction at one of `stops`, or until ret when there are none.
// Anything else, a compare on an unknown value, or a walk longer than the code refuses. With
// `stack_restores`, a register reloaded from the stack (a callee-saved register restored inside an arm)
// becomes unknown instead.
std::optional<std::pair<Regs, std::size_t>> run_compare_tree(std::span<const Decoded> code, std::size_t first, Regs regs,
                                                             std::span<const u32> stops, bool stack_restores = false) {
    struct Flags {
        u64 a, b;
        u16 bits;
    };
    std::optional<Flags> flags;
    // at the destination's width: an immediate arrives sign-extended to 64 bits
    const auto read = [&](const ZydisDecodedOperand& op, u16 bits) -> std::optional<u64> {
        if (is_imm(op)) return masked(op.imm.value.u, bits);
        const int g = is_reg(op) ? gpr_index(op.reg.value) : -1;
        if (g < 0 || !regs[g]) return std::nullopt;
        return masked(*regs[g], bits);
    };
    std::size_t i = first;
    for (std::size_t steps = 0; steps <= code.size() && i < code.size(); ++steps) {
        const Decoded& d = code[i];
        if (std::find(stops.begin(), stops.end(), d.offset) != stops.end()) return std::pair{regs, i};
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const auto mnemonic = d.insn.mnemonic;
        const int g = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
        std::optional<u32> jump;
        if (mnemonic == ZYDIS_MNEMONIC_RET) {
            if (!stops.empty()) return std::nullopt;
            return std::pair{regs, i};
        } else if (stack_restores && mnemonic == ZYDIS_MNEMONIC_MOV && g >= 0 && src.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                   src.mem.base == ZYDIS_REGISTER_RSP) {
            regs[g] = std::nullopt;
        } else if ((mnemonic == ZYDIS_MNEMONIC_MOV || mnemonic == ZYDIS_MNEMONIC_OR || mnemonic == ZYDIS_MNEMONIC_XOR) && g >= 0 &&
                   (is_imm(src) || is_reg(src))) {
            if (dst.size < 32) return std::nullopt;
            std::optional<u64> value = read(src, dst.size);
            if (mnemonic == ZYDIS_MNEMONIC_XOR && is_reg(src) && src.reg.value == dst.reg.value) value = 0;
            else if (mnemonic == ZYDIS_MNEMONIC_OR && value == masked(~u64{0}, dst.size)) {}
            else if (mnemonic != ZYDIS_MNEMONIC_MOV) {
                const std::optional<u64> old = read(dst, dst.size);
                value = value && old ? std::optional<u64>{mnemonic == ZYDIS_MNEMONIC_OR ? *old | *value : *old ^ *value} : std::nullopt;
            }
            regs[g] = value ? std::optional<u64>{masked(*value, dst.size)} : std::nullopt;   // a 32-bit write zero-extends
            if (mnemonic != ZYDIS_MNEMONIC_MOV) flags.reset();
        } else if ((mnemonic == ZYDIS_MNEMONIC_CMP || mnemonic == ZYDIS_MNEMONIC_TEST) && g >= 0) {
            const std::optional<u64> a = read(dst, dst.size), b = read(src, dst.size);
            if (!a || !b) return std::nullopt;
            // test sets the flags of cmp(a & b, 0): ZF and SF of the result, CF and OF clear
            flags = mnemonic == ZYDIS_MNEMONIC_CMP ? Flags{*a, *b, dst.size} : Flags{*a & *b, 0, dst.size};
        } else if (d.insn.meta.category == ZYDIS_CATEGORY_COND_BR || mnemonic == ZYDIS_MNEMONIC_JMP) {
            ZyanU64 target = 0;
            if (dst.type != ZYDIS_OPERAND_TYPE_IMMEDIATE || !ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &dst, d.offset, &target)))
                return std::nullopt;
            bool taken = true;
            if (mnemonic != ZYDIS_MNEMONIC_JMP) {
                if (!flags) return std::nullopt;
                const std::int64_t sa = sign_extended(flags->a, flags->bits), sb = sign_extended(flags->b, flags->bits);
                switch (mnemonic) {
                case ZYDIS_MNEMONIC_JZ: taken = flags->a == flags->b; break;
                case ZYDIS_MNEMONIC_JNZ: taken = flags->a != flags->b; break;
                case ZYDIS_MNEMONIC_JNLE: taken = sa > sb; break;
                case ZYDIS_MNEMONIC_JLE: taken = sa <= sb; break;
                case ZYDIS_MNEMONIC_JL: taken = sa < sb; break;
                case ZYDIS_MNEMONIC_JNL: taken = sa >= sb; break;
                case ZYDIS_MNEMONIC_JB: taken = flags->a < flags->b; break;
                case ZYDIS_MNEMONIC_JNB: taken = flags->a >= flags->b; break;
                case ZYDIS_MNEMONIC_JBE: taken = flags->a <= flags->b; break;
                case ZYDIS_MNEMONIC_JNBE: taken = flags->a > flags->b; break;
                default: return std::nullopt;
                }
            }
            if (taken) jump = static_cast<u32>(target);
        } else if (mnemonic != ZYDIS_MNEMONIC_NOP) {
            return std::nullopt;
        }
        if (!jump) {
            ++i;
            continue;
        }
        const auto next = std::lower_bound(code.begin(), code.end(), *jump, [](const Decoded& c, u32 at) { return c.offset < at; });
        if (next == code.end() || next->offset != *jump) return std::nullopt;
        i = static_cast<std::size_t>(next - code.begin());
    }
    return std::nullopt;
}

// next_node(node, pin) read from the module's own next_node; -1 is no successor.
std::optional<u64> next_node_target(const ModuleIndex& index, u64 node, u64 pin) {
    const Result<std::span<const u8>> f = index.module.function_body("next_node");
    if (!f.has_value()) return std::nullopt;
    const std::vector<Decoded> code = decode(f.value());
    Regs regs{};
    regs[gpr_index(ZYDIS_REGISTER_RCX)] = node;
    regs[gpr_index(ZYDIS_REGISTER_RDX)] = pin;
    const auto end = run_compare_tree(code, 0, regs, {});
    if (!end) return std::nullopt;
    return end->first[gpr_index(ZYDIS_REGISTER_RAX)];
}

// The registers holding a constant where the current node id is loaded: in a loop stock hoists some of the
// compare tree's node ids into callee-saved registers before the loop starts.
Regs constants_at_load(const Tracker& regs) {
    Regs out{};
    if (lift_kind_off("next_tree_hoisted_ids")) return out;
    for (int g = 0; g < 16; ++g) {
        const Value& v = regs.reg(ZydisRegisterEncode(ZYDIS_REGCLASS_GPR64, static_cast<ZyanU8>(g)));
        if (v.sym == Sym::Imm) out[g] = v.imm;
    }
    return out;
}

// Stock may inline next_node(current, 0): code[load] reads the current node id into a register, a compare
// tree on it picks the successor, and code[store] writes that into the spawned thread. Walked with the
// body's own id, the tree must give what next_node gives for pin 0.
bool inlined_next_body(const BodyCtx& body, std::optional<std::size_t> load, std::optional<std::size_t> store, Regs regs) {
    if (!load || !store || *load >= *store || lift_kind_off("inlined_next_node")) return false;
    regs[gpr_index(body.code[*load].ops[0].reg.value)] = body.node_id;
    const u32 stop = body.code[*store].offset;
    const auto end = run_compare_tree(body.code, *load + 1, regs, std::span(&stop, 1));
    if (!end) return false;
    const int g = gpr_index(body.code[*store].ops[1].reg.value);
    const std::optional<u64> picked = g < 0 ? std::nullopt : end->first[g];
    return picked && picked == next_node_target(body.index, body.node_id, 0);
}

// The same inlined next_node(current, 0), as a fork compiles it: each arm of the tree stores its own
// successor into the slot and returns. Walked with the body's own id, the tree must reach one of
// `stores` holding what next_node gives for pin 0, and that arm must return -1 past its epilogue.
bool inlined_next_fork(const BodyCtx& body, std::size_t load, std::span<const u32> stores, Regs regs) {
    regs[gpr_index(body.code[load].ops[0].reg.value)] = body.node_id;
    const auto end = run_compare_tree(body.code, load + 1, regs, stores, true);
    if (!end) return false;
    const auto& [at_store, store] = *end;
    const int g = gpr_index(body.code[store].ops[1].reg.value);
    const std::optional<u64> picked = g < 0 ? std::nullopt : at_store[g];
    if (!picked || picked != next_node_target(body.index, body.node_id, 0)) return false;
    bool minus_one = false;
    for (std::size_t i = store + 1; i < body.code.size(); ++i) {
        const Decoded& d = body.code[i];
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const auto mnemonic = d.insn.mnemonic;
        if (mnemonic == ZYDIS_MNEMONIC_RET) return minus_one;
        if (mnemonic == ZYDIS_MNEMONIC_OR && is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RAX && is_imm(src) &&
            masked(src.imm.value.u, 64) == ~u64{0}) {
            minus_one = true;
            continue;
        }
        const bool restore =
            (mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(dst) && gpr_index(dst.reg.value) > 0 && src.type == ZYDIS_OPERAND_TYPE_MEMORY &&
             src.mem.base == ZYDIS_REGISTER_RSP) ||
            (mnemonic == ZYDIS_MNEMONIC_POP && gpr_index(dst.reg.value) > 0) ||
            (mnemonic == ZYDIS_MNEMONIC_ADD && is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RSP && is_imm(src));
        if (!restore) return false;
    }
    return false;
}

// The pool thread's current node: a 64-bit store of a register at its offset on a base the tracker cannot name.
bool stores_spawned_current_node(const Tracker& regs, const Decoded& d) {
    const ZydisDecodedOperand& dst = d.ops[0];
    if (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV || dst.type != ZYDIS_OPERAND_TYPE_MEMORY || dst.size != 64 || !is_reg(d.ops[1]))
        return false;
    const Value* base = regs.base_of(dst);
    return base && base->sym == Sym::Unknown && dst.mem.disp.value == kThreadCurrentNode;
}

bool loads_current_node(const Tracker& regs, const Decoded& d) {
    const ZydisDecodedOperand& src = d.ops[1];
    if (d.insn.mnemonic != ZYDIS_MNEMONIC_MOV || !is_reg(d.ops[0]) || d.ops[0].size != 64 || src.type != ZYDIS_OPERAND_TYPE_MEMORY)
        return false;
    const Value* base = regs.base_of(src);
    return base && base->sym == Sym::Thread && base->off + src.mem.disp.value == kThreadCurrentNode;
}

}  // namespace

bool arms_call_sentinel(const BodyCtx& body) {
    Tracker regs(body);
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_MEMORY && is_reg(d.ops[1]) &&
            dst.mem.disp.value == kThreadSentinel) {
            const Value* base = regs.base_of(dst);
            const Value& value = regs.reg(d.ops[1].reg.value);
            if (base && (base->sym == Sym::Unknown || base->sym == Sym::Imm) && value.sym == Sym::NodeBuffer && value.off == 0) return true;
        }
        regs.step(d);
    }
    return false;
}

// flow_facts.py's WHILE: on each step it spawns its body (pin 0) on a pool thread that shares the thread
// data and counts itself in the node's own `while_<id>_count__`, steps it, and spawns it again once the
// count is back to zero. The pool search must cover the whole pool.
bool recognize_while(const BodyCtx& body, FlowNodeRow& out) {
    Tracker regs(body);
    bool ends_check = false, allocates = false, next_body = false, shares_sentinel = false, executes = false;
    std::optional<std::int64_t> counter;
    std::optional<std::size_t> current_load, child_store;
    bool counter_tested = false;
    std::optional<u64> thread_count;
    Regs load_constants{};
    if (Result<std::span<const u8>> f = body.index.module.function_body("script_get_thread_count"); f.has_value())
        thread_count = returned_constant(decode(f.value()));
    if (!thread_count) return false;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const Value* base = regs.base_of(dst);
        const auto mnemonic = d.insn.mnemonic;
        const std::size_t at_index = static_cast<std::size_t>(&d - body.code.data());
        if (loads_current_node(regs, d)) {
            current_load = at_index;
            load_constants = constants_at_load(regs);
        }
        if (allocates && !child_store && stores_spawned_current_node(regs, d)) child_store = at_index;
        if (mnemonic == ZYDIS_MNEMONIC_CMP && base && is_imm(src) && src.imm.value.u == 0) {
            const std::int64_t at = base->off + dst.mem.disp.value;
            if (base->sym == Sym::Thread && at == kThreadEndTime && dst.size == 64) ends_check = true;
            if (base->sym == Sym::ThreadData && counter && at == *counter && dst.size == 32) counter_tested = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_INC && base && base->sym == Sym::ThreadData && dst.size == 32 &&
                   d.insn.operand_count_visible == 1) {
            const std::int64_t at = base->off + dst.mem.disp.value;
            if (counter && *counter != at) return false;
            counter = at;
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV && base && base->sym == Sym::Unknown && is_reg(src) &&
                   dst.mem.disp.value == kThreadSentinel && regs.reg(src.reg.value).sym == Sym::Sentinel) {
            shares_sentinel = true;
        } else if (calls(body, d, "allocate_thread")) {
            const Value& pool = regs.reg(ZYDIS_REGISTER_RDX);
            if (regs.reg(ZYDIS_REGISTER_RCX).sym != Sym::Graph || pool.sym != Sym::Imm || pool.imm != *thread_count) return false;
            allocates = true;
        } else if (calls(body, d, "next_node")) {
            const Value& pin = regs.reg(ZYDIS_REGISTER_RDX);
            if (regs.reg(ZYDIS_REGISTER_RCX).sym != Sym::CurrentNode || pin.sym != Sym::Imm || pin.imm != 0) return false;
            next_body = true;
        } else if (calls(body, d, "execute_thread")) {
            executes = true;
        }
        regs.step(d);
    }
    if (!next_body) next_body = inlined_next_body(body, current_load, child_store, load_constants);
    if (!ends_check || !allocates || !next_body || !shares_sentinel || !executes || !counter || !counter_tested) return false;
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return false;
    out.fields.emplace("counter", "while_" + std::string(body.fn.substr(prefix.size())) + "_count__");
    return true;
}

// The game's FOR LOOP: the node buffer holds the index, reset on the node's first step. While it is below
// the bound the body (pin 0) runs on a pool thread that shares the thread data, takes the index as its
// `iteratorcount` and counts itself in the node's `forloop_<id>_count__` through `forloop_sentinel`; the
// node steps it until that count is zero, then advances the index. Stock inlines the pool search, which
// must cover the whole pool. The bound is an immediate, or a register holding the `count` accessor that
// stock inlines once per step (the accessor itself is lifted as an expression root).
bool recognize_forloop(const BodyCtx& body, FlowNodeRow& out) {
    constexpr std::int64_t kThreadForLoopSentinel = 0x90;
    constexpr std::int64_t kThreadIteratorCount = 0xA8;
    Tracker regs(body);
    bool ends_check = false, whole_pool = false, next_body = false, executes = false, steps_index = false;
    bool index_passed = false, counter_shared = false, counter_tested = false;
    std::optional<u64> bound, thread_count;
    std::optional<std::int64_t> counter;
    ZydisRegister index_reg = ZYDIS_REGISTER_NONE;
    // which value each gpr holds: a 32/64-bit `mov r, r2` copies, any other write makes a new value, so
    // the bound may be compared through a copy of the accessor's result
    std::array<int, 16> held{};
    for (int g = 0; g < 16; ++g) held[g] = g;
    int next_value = 16;
    std::optional<int> count_value;
    std::optional<std::size_t> current_load, child_store;
    Regs load_constants{};
    if (Result<std::span<const u8>> f = body.index.module.function_body("script_get_thread_count"); f.has_value())
        thread_count = returned_constant(decode(f.value()));
    if (!thread_count) return false;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const Value* base = regs.base_of(dst);
        const std::int64_t at = base ? base->off + dst.mem.disp.value : 0;
        const auto mnemonic = d.insn.mnemonic;
        const std::size_t at_index = static_cast<std::size_t>(&d - body.code.data());
        if (loads_current_node(regs, d)) {
            current_load = at_index;
            load_constants = constants_at_load(regs);
        }
        if (whole_pool && !child_store && stores_spawned_current_node(regs, d)) child_store = at_index;
        const bool zero_src = (is_imm(src) && src.imm.value.u == 0) ||
                              (is_reg(src) && regs.reg(src.reg.value).sym == Sym::Imm && regs.reg(src.reg.value).imm == 0);
        if (mnemonic == ZYDIS_MNEMONIC_CMP && base && base->sym == Sym::Thread && at == kThreadEndTime && dst.size == 64 && zero_src) {
            ends_check = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && base && base->sym == Sym::NodeBuffer && at == 0 && dst.size == 32 && is_imm(src)) {
            if (bound && *bound != src.imm.value.u) return false;
            bound = src.imm.value.u;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && base && base->sym == Sym::NodeBuffer && at == 0 && dst.size == 32 && is_reg(src)) {
            const int g = gpr_index(src.reg.value);
            if (g < 0) return false;
            const int value = lift_kind_off("forloop_count_copy") ? g : held[g];
            if (count_value && *count_value != value) return false;
            count_value = value;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && is_reg(dst) && is_imm(src) && src.imm.value.u == *thread_count) {
            whole_pool = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && base && base->sym == Sym::ThreadData && counter && at == *counter &&
                   dst.size == 32 && zero_src) {
            counter_tested = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_INC && base && dst.size == 32 && d.insn.operand_count_visible == 1) {
            if (base->sym == Sym::NodeBuffer && at == 0) steps_index = true;
            if (base->sym == Sym::ThreadData) {
                if (counter && *counter != at) return false;
                counter = at;
            }
        } else if (mnemonic == ZYDIS_MNEMONIC_MOVSXD && is_reg(dst) && src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const Value* from = regs.base_of(src);
            if (from && from->sym == Sym::NodeBuffer && from->off + src.mem.disp.value == 0) index_reg = dst.reg.value;
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV && base && base->sym == Sym::Unknown && is_reg(src) && dst.size == 64) {
            const Value& stored = regs.reg(src.reg.value);
            if (dst.mem.disp.value == kThreadIteratorCount && src.reg.value == index_reg) index_passed = true;
            if (dst.mem.disp.value == kThreadForLoopSentinel && stored.sym == Sym::ThreadData) {
                if (counter && *counter != stored.off) return false;
                counter = stored.off;
                counter_shared = true;
            }
        } else if (calls(body, d, "next_node")) {
            const Value& pin = regs.reg(ZYDIS_REGISTER_RDX);
            if (regs.reg(ZYDIS_REGISTER_RCX).sym != Sym::CurrentNode || pin.sym != Sym::Imm || pin.imm != 0) return false;
            next_body = true;
        } else if (calls(body, d, "execute_thread")) {
            executes = true;
        }
        if (mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(dst) && is_reg(src) && dst.size >= 32 && gpr_index(dst.reg.value) >= 0 &&
            gpr_index(src.reg.value) >= 0) {
            held[gpr_index(dst.reg.value)] = held[gpr_index(src.reg.value)];
        } else if (mnemonic == ZYDIS_MNEMONIC_CALL) {
            for (const ZydisRegister r : {ZYDIS_REGISTER_RAX, ZYDIS_REGISTER_RCX, ZYDIS_REGISTER_RDX, ZYDIS_REGISTER_R8,
                                          ZYDIS_REGISTER_R9, ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11})
                held[gpr_index(r)] = next_value++;
        } else {
            for (int k = 0; k < d.insn.operand_count; ++k) {
                const ZydisDecodedOperand& op = d.ops[k];
                if (op.type == ZYDIS_OPERAND_TYPE_REGISTER && (op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE) != 0 &&
                    gpr_index(op.reg.value) >= 0)
                    held[gpr_index(op.reg.value)] = next_value++;
            }
        }
        regs.step(d);
    }
    if (!next_body) next_body = inlined_next_body(body, current_load, child_store, load_constants);
    if (!ends_check || bound.has_value() == count_value.has_value() || !whole_pool || !next_body || !executes ||
        !steps_index || !index_passed || !counter_shared || !counter_tested)
        return false;
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return false;
    if (bound) out.fields.emplace("bound", std::to_string(*bound));
    else out.fields.emplace("count", "accessor");
    out.fields.emplace("counter", "forloop_" + std::string(body.fn.substr(prefix.size())) + "_count__");
    return true;
}

// 1 returned: the exit a loop node leaves by when it is done.
bool loads_exit_one(const Decoded& d) {
    return d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_reg(d.ops[0]) && d.ops[0].reg.value == ZYDIS_REGISTER_EAX && is_imm(d.ops[1]) &&
           d.ops[1].imm.value.u == 1;
}

// The game's REPEAT: while its body thread runs (the node's `repeat_<id>_count__` above zero) it waits;
// then it leaves by exit 1 if the thread is ending, or forks the body (pin 0) again on a free pool slot
// that shares the thread data, keeps the function's call data and completion count, and is counted
// through `repeat_sentinel`. Stock inlines the pool search, which must cover the whole pool, or calls
// `allocate_thread` on this thread's graph.
// A Repeat with a count keeps the number of the next run in its node buffer (reset when the node is first
// reached), leaves by exit 1 once that number reaches the count, and hands each run its number in
// `iteratorcount`. The count is a constant or the node's own `value` accessor, called or compiled in, read again
// before every run.
bool recognize_repeat(const BodyCtx& body, FlowNodeRow& out) {
    constexpr std::int64_t kThreadNodeState = 0x18;
    constexpr std::int64_t kThreadRepeatSentinel = 0x98;
    constexpr std::int64_t kThreadIteratorCount = 0xA8;
    constexpr std::string_view prefix = "execute_node_";
    if (!body.fn.starts_with(prefix)) return false;
    const std::string id(body.fn.substr(prefix.size()));
    const bool called_pool = !lift_kind_off("repeat_called_pool");
    const bool any_call_is_pool = lift_kind_off("repeat_pool_call_is_allocator");
    const bool counts = !lift_kind_off("repeat_counted");
    bool tests_state = false, arms_state = false, resets_index = false, steps_index = false, index_passed = false;
    bool count_accessor = false, count_inlined = false;
    std::optional<u64> bound;
    std::optional<std::size_t> count_call;
    const bool inline_count = !lift_kind_off("repeat_inlined_count");
    ZydisRegister index_reg = ZYDIS_REGISTER_NONE;
    std::optional<u64> thread_count;
    if (Result<std::span<const u8>> f = body.index.module.function_body("script_get_thread_count"); f.has_value())
        thread_count = returned_constant(decode(f.value()));
    if (!thread_count || body.node_class) return false;
    Tracker regs(body);
    bool ends_check = false, whole_pool = false, next_body = false, shares_counter = false;
    std::optional<std::int64_t> counter;
    std::set<std::int64_t> tested;
    // the inlined next_node: where the current node is loaded and each store of a successor after it
    const bool inline_next = !lift_kind_off("repeat_inlined_next");
    std::optional<std::size_t> current_load;
    std::vector<u32> child_stores;
    Regs load_constants{};
    bool tree_constants = false;
    for (const Decoded& d : body.code) {
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const Value* base = regs.base_of(dst);
        const std::int64_t at = base ? base->off + dst.mem.disp.value : 0;
        const auto mnemonic = d.insn.mnemonic;
        const bool writes_memory = dst.type == ZYDIS_OPERAND_TYPE_MEMORY && (dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE);
        if (inline_next && !current_load && loads_current_node(regs, d)) {
            current_load = static_cast<std::size_t>(&d - body.code.data());
            load_constants = constants_at_load(regs);
        }
        if (current_load && stores_spawned_current_node(regs, d)) child_stores.push_back(d.offset);
        const std::size_t at_index = static_cast<std::size_t>(&d - body.code.data());
        const bool index_cell = base && base->sym == Sym::NodeBuffer && at == 0 && dst.size == 32;
        const Value held = is_reg(src) && inline_count ? regs.reg(src.reg.value) : Value{};
        const bool zero_src = (is_imm(src) && src.imm.value.u == 0) || (held.sym == Sym::Imm && held.imm == 0);
        const bool engine_call = mnemonic == ZYDIS_MNEMONIC_CALL && dst.type == ZYDIS_OPERAND_TYPE_MEMORY && dst.mem.base == ZYDIS_REGISTER_RIP;
        bool leaves_registers = false;
        // a body may keep its thread in one of these across a call of a function compiled with it
        static constexpr ZydisRegister kLeftAlone[] = {ZYDIS_REGISTER_R8, ZYDIS_REGISTER_R9, ZYDIS_REGISTER_R10, ZYDIS_REGISTER_R11};
        const Value before_call[] = {regs.reg(kLeftAlone[0]), regs.reg(kLeftAlone[1]), regs.reg(kLeftAlone[2]), regs.reg(kLeftAlone[3])};
        if (mnemonic == ZYDIS_MNEMONIC_CALL && counts && !count_call && calls(body, d, "expression_" + id + "_value")) {
            count_call = at_index;
            leaves_registers = !lift_kind_off("repeat_count_call_registers");
        } else if (engine_call && counts && inline_count && resets_index && !count_call && !bound && !count_accessor) {
            count_inlined = true;   // the accessor's own engine nodes; the lift must have that accessor's root
        } else if (mnemonic == ZYDIS_MNEMONIC_CALL && called_pool && !whole_pool &&
                   (any_call_is_pool || (calls(body, d, "allocate_thread") && regs.reg(ZYDIS_REGISTER_RCX).sym == Sym::Graph))) {
            whole_pool = leaves_registers = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_CALL) {
            if (!calls(body, d, "next_node") || regs.reg(ZYDIS_REGISTER_RCX).sym != Sym::CurrentNode) return false;
            const Value& pin = regs.reg(ZYDIS_REGISTER_RDX);
            if (pin.sym != Sym::Imm || pin.imm != 0) return false;
            next_body = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && index_cell && counts) {
            // the run's number against the count: below it the body forks, else the node leaves by exit 1
            if (at_index + 2 >= body.code.size() || (&d)[1].insn.mnemonic != ZYDIS_MNEMONIC_JL || !loads_exit_one((&d)[2])) return false;
            if (bound || count_accessor) return false;
            if (is_imm(src)) bound = src.imm.value.u;
            else if (is_reg(src) && src.reg.value == ZYDIS_REGISTER_EAX && count_call && *count_call + 1 == at_index) count_accessor = true;
            else if (count_inlined ? held.sym == Sym::Unknown : held.sym == Sym::Var && held.size == 4 && held.member.empty()) count_accessor = true;
            else return false;
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && zero_src && base) {
            if (base->sym == Sym::Thread && at == kThreadEndTime && dst.size == 64) ends_check = true;
            if (base->sym == Sym::Thread && at == kThreadNodeState && dst.size == 64) tests_state = true;
            if (base->sym == Sym::ThreadData && dst.size == 32) tested.insert(at);
        } else if (mnemonic == ZYDIS_MNEMONIC_CMP && is_reg(dst) && is_imm(src) && src.imm.value.u == *thread_count) {
            whole_pool = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_INC && base && base->sym == Sym::ThreadData && dst.size == 32 &&
                   d.insn.operand_count_visible == 1) {
            if (counter && *counter != at) return false;
            counter = at;
        } else if (mnemonic == ZYDIS_MNEMONIC_INC && index_cell && d.insn.operand_count_visible == 1) {
            steps_index = true;
        } else if (mnemonic == ZYDIS_MNEMONIC_MOVSXD && is_reg(dst) && src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const Value* from = regs.base_of(src);
            if (from && from->sym == Sym::NodeBuffer && from->off + src.mem.disp.value == 0) index_reg = dst.reg.value;
        } else if (mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(src) && is_reg(dst) && dst.size == 32 && src.imm.value.u != 1 &&
                   dst.reg.value == ZYDIS_REGISTER_EAX) {
            // the only exit taken by number is 1, the way out; past the current node's load an inlined
            // next_node's tree loads node ids there, and inlined_next_fork checks the exit it takes;
            // before the compare it is a number the count computes with
            const bool counting = count_inlined && !count_accessor;
            if (!current_load && !counting) return false;
            tree_constants = tree_constants || !counting;
        } else if (writes_memory && base) {
            // the new thread's fields only: never this thread's, nor graph data
            const bool arms = base->sym == Sym::Thread && at == kThreadNodeState && mnemonic == ZYDIS_MNEMONIC_MOV && dst.size == 64 &&
                              is_imm(src) && src.imm.value.u == 1;
            if (arms) arms_state = true;
            else if (base->sym == Sym::Thread || base->sym == Sym::GraphData || base->sym == Sym::Graph) return false;
            if (index_cell && mnemonic == ZYDIS_MNEMONIC_MOV && zero_src) resets_index = true;
            if (base->sym == Sym::Unknown && at == kThreadIteratorCount && dst.size == 64 && is_reg(src) && index_reg != ZYDIS_REGISTER_NONE &&
                src.reg.value == index_reg)
                index_passed = true;
            if (base->sym == Sym::Unknown && at == kThreadRepeatSentinel && is_reg(src)) {
                const Value& stored = regs.reg(src.reg.value);
                const bool cleared = stored.sym == Sym::Imm && stored.imm == 0;
                if (!cleared && (stored.sym != Sym::ThreadData || !counter || stored.off != *counter)) return false;
                shares_counter |= !cleared;
            }
        }
        regs.step(d);
        if (leaves_registers) {
            for (std::size_t k = 0; k < std::size(kLeftAlone); ++k) regs.keep(kLeftAlone[k], before_call[k]);
        }
    }
    if (next_body ? tree_constants : !(current_load && inlined_next_fork(body, *current_load, child_stores, load_constants)))
        return false;
    if (!ends_check || !whole_pool || !shares_counter || !counter || !tested.contains(*counter) || tested.size() != 1)
        return false;
    // every part of the count, or none of it
    const bool counted = bound || count_accessor;
    const bool stepped = steps_index || (counted && lift_kind_off("repeat_counted_steps_index"));
    if (count_call && !count_accessor) return false;
    for (const bool part : {tests_state, arms_state, resets_index, stepped, index_passed})
        if (part != counted) return false;
    if (bound) out.fields.emplace("bound", std::to_string(*bound));
    if (count_accessor) out.fields.emplace("count", "accessor");
    out.fields.emplace("counter", "repeat_" + id + "_count__");
    out.fields.emplace("counter_at", FactValue::bits(static_cast<u64>(*counter)));
    return true;
}

}  // namespace echo::script::flow
