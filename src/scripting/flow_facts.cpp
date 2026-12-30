#include <echo/scripting/flow_facts.hpp>
#include <echo/scripting/script_module.hpp>
#include <echo/scripting/lift_switches.hpp>

#include "codegen_internal.hpp"
#include "flow_kinds/recognizer.hpp"

#include <echo/foundation/hex_key.hpp>
#include <echo/foundation/id_name.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cstring>
#include <limits>
#include <map>
#include <ostream>
#include <set>
#include <span>
#include <sstream>
#include <utility>

namespace echo::script {
namespace {

using namespace flow;

std::vector<Decoded> decode_function(const ScriptModule& m, std::string_view name) {
    Result<std::span<const u8>> body = m.function_body(name);
    return body.has_value() ? decode(body.value()) : std::vector<Decoded>{};
}

std::optional<u32> returned_count(const ScriptModule& m, std::string_view name) {
    const std::optional<u64> value = returned_constant(decode_function(m, name));
    return value ? std::optional<u32>(static_cast<u32>(*value)) : std::nullopt;
}

}  // namespace

// When every caller passes the same id, MSVC drops start_thread's id parameter and stores the immediate
// as currentnode (+0x10) inside it; the callers then pass nothing in rdx.
std::optional<u64> flow::specialised_entry(const ScriptModule& m) {
    std::set<std::optional<u64>> stored;
    std::optional<u64> rax;
    for (const Decoded& d : decode_function(m, "start_thread")) {
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_MOV:
        case ZYDIS_MNEMONIC_XOR:
        case ZYDIS_MNEMONIC_OR:
        case ZYDIS_MNEMONIC_AND:
        case ZYDIS_MNEMONIC_ADD:
        case ZYDIS_MNEMONIC_SUB: break;
        default: continue;
        }
        if (d.insn.operand_count_visible != 2) continue;
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        if (dst.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const bool slot = dst.mem.disp.value == 0x10 && ZydisRegisterGetClass(dst.mem.base) == ZYDIS_REGCLASS_GPR64 &&
                              dst.mem.base != ZYDIS_REGISTER_RSP;
            if (!slot || !(is_reg(src) || dst.size == 64)) continue;
            if (is_reg(src)) stored.insert(src.reg.value == ZYDIS_REGISTER_RAX ? rax : std::nullopt);
            else if (is_imm(src)) stored.insert(masked(src.imm.value.u, dst.size));
            else stored.insert(std::nullopt);
        } else if (is_reg(dst) && (dst.reg.value == ZYDIS_REGISTER_RAX || dst.reg.value == ZYDIS_REGISTER_EAX)) {
            rax = d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && is_imm(src) ? std::optional<u64>(masked(src.imm.value.u, dst.size))
                                                                       : std::nullopt;
        }
    }
    if (stored.size() != 1) return std::nullopt;
    return *stored.begin();
}

namespace {

// The id each start_thread call in an entry body passes in rdx. A register still holding the entry's
// own incoming argument means the callee was specialised and carries the id itself.
std::vector<std::optional<u64>> entries(const ScriptModule& m, std::string_view name, std::optional<u64> specialised) {
    std::vector<std::optional<u64>> out;
    const std::optional<u32> body_rva = m.symbol_rva(name);
    const std::optional<u32> start_thread = m.symbol_rva("start_thread");
    if (!body_rva || !start_thread) return out;

    enum class Origin { Param, Known, Unknown };
    struct Reg {
        Origin origin = Origin::Unknown;
        u64    value = 0;
    };
    std::array<Reg, 16> regs{};
    for (int r : {2, 3, 8, 9}) regs[r].origin = Origin::Param;  // rdx r8 r9: the entry's own arguments

    for (const Decoded& d : decode_function(m, name)) {
        const ZydisMnemonic mn = d.insn.mnemonic;
        if (mn == ZYDIS_MNEMONIC_CALL || mn == ZYDIS_MNEMONIC_JMP) {
            ZyanU64 target = 0;
            const bool direct = is_imm(d.ops[0]) &&
                                ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], *body_rva + d.offset, &target));
            if (direct && target == *start_thread) {
                const Reg& rdx = regs[2];
                out.push_back(rdx.origin == Origin::Known   ? std::optional<u64>(rdx.value)
                              : rdx.origin == Origin::Param ? specialised
                                                            : std::nullopt);
            }
            if (mn == ZYDIS_MNEMONIC_CALL) {
                for (int r : {0, 1, 2, 8, 9, 10, 11}) regs[r] = {};
            }
            continue;
        }
        const ZydisDecodedOperand& dst = d.ops[0];
        const int di = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
        if (di >= 0 && d.insn.operand_count_visible == 2) {
            const ZydisDecodedOperand& src = d.ops[1];
            if (mn == ZYDIS_MNEMONIC_MOV && is_imm(src)) {
                regs[di] = {Origin::Known, masked(src.imm.value.u, dst.size)};
                continue;
            }
            if (mn == ZYDIS_MNEMONIC_XOR && is_reg(src) && src.reg.value == dst.reg.value) {
                regs[di] = {Origin::Known, 0};
                continue;
            }
            if (mn == ZYDIS_MNEMONIC_MOV && is_reg(src) && gpr_index(src.reg.value) >= 0 && dst.size >= 32) {
                Reg copy = regs[gpr_index(src.reg.value)];
                if (copy.origin == Origin::Known) copy.value = masked(copy.value, dst.size);
                regs[di] = copy;
                continue;
            }
        }
        for (u8 k = 0; k < d.insn.operand_count; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            if (!is_reg(op) || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
            if (const int w = gpr_index(op.reg.value); w >= 0) regs[w] = {};
        }
    }
    return out;
}

std::vector<u64> readable(const std::vector<std::optional<u64>>& ids, std::string_view function, std::vector<std::string>& residue) {
    std::vector<u64> out;
    for (const std::optional<u64>& id : ids) {
        if (id) out.push_back(*id);
    }
    if (out.size() != ids.size()) residue.push_back("ENTRY_SHAPE: " + std::string(function));
    return out;
}

bool fully_decoded(const std::vector<Decoded>& code, std::size_t size) {
    return size == 0 || (!code.empty() && code.back().offset + code.back().insn.length == size);
}

// A node body's bytes. A shrink-wrapped body carries several chained .pdata rows, and function_body
// stops at the first; the proc's PROCSYM32 length spans them all.
std::optional<std::span<const u8>> procedure_bytes(const ScriptModule& m, std::string_view fn) {
    const Result<std::span<const u8>> first = m.function_body(fn);
    if (!first.has_value()) return std::nullopt;
    const auto len = m.proc_lengths().find(std::string(fn));
    const std::optional<u32> rva = m.symbol_rva(fn);
    if (len == m.proc_lengths().end() || !rva || len->second <= first.value().size()) return first.value();
    const std::optional<std::span<const u8>> section = m.bytes_at_rva(*rva);
    if (!section || section->size() < len->second) return first.value();
    return section->first(len->second);
}

}  // namespace

FlowHeader lift_flow_header(const ScriptModule& m) {
    FlowHeader h;
    h.thread_count = returned_count(m, "script_get_thread_count");
    h.thread_data_count = returned_count(m, "script_get_thread_data_count");
    const std::optional<u64> specialised = specialised_entry(m);
    h.autorun = readable(entries(m, "init_autorun", specialised), "init_autorun", h.residue);
    h.initialize = readable(entries(m, "init_run_initialize_threads", specialised), "init_run_initialize_threads", h.residue);
    h.run = init_run_entries(m).value_or(std::vector<u64>{});
    return h;
}

std::optional<std::vector<u64>> init_run_entries(const ScriptModule& m) {
    if (lift_kind_off("entry_init_run")) return std::nullopt;
    if (!m.symbol_rva("init_run")) return std::vector<u64>{};
    const Result<std::span<const u8>> body = m.function_body("init_run");
    if (!body.has_value()) return std::nullopt;
    const std::vector<Decoded> code = decode(body.value());
    if (!fully_decoded(code, body.value().size())) return std::nullopt;
    std::size_t transfers = 0;
    for (const Decoded& d : code) {
        const bool two = d.insn.operand_count_visible == 2;
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_RET:
        case ZYDIS_MNEMONIC_INT3:
        case ZYDIS_MNEMONIC_NOP: continue;
        case ZYDIS_MNEMONIC_CALL:
        case ZYDIS_MNEMONIC_JMP: ++transfers; continue;
        case ZYDIS_MNEMONIC_XOR:
            if (two && is_reg(d.ops[0]) && is_reg(d.ops[1]) && d.ops[0].reg.value == d.ops[1].reg.value) continue;
            return std::nullopt;
        case ZYDIS_MNEMONIC_MOV:
            if (two && is_reg(d.ops[0]) && is_imm(d.ops[1])) continue;
            return std::nullopt;
        default: return std::nullopt;
        }
    }
    // every call or jump must be a start_thread whose id is read
    std::vector<u64> ids;
    for (const std::optional<u64>& id : entries(m, "init_run", specialised_entry(m))) {
        if (!id) return std::nullopt;
        ids.push_back(*id);
    }
    if (ids.size() != transfers) return std::nullopt;
    return ids;
}

namespace {

// A body that does nothing but return a constant: ret, int3/nop padding, xor r,r and mov r,imm.
bool returns_only(const std::vector<Decoded>& code) {
    for (const Decoded& d : code) {
        switch (d.insn.mnemonic) {
        case ZYDIS_MNEMONIC_RET:
        case ZYDIS_MNEMONIC_INT3:
        case ZYDIS_MNEMONIC_NOP: continue;
        case ZYDIS_MNEMONIC_XOR:
            if (d.insn.operand_count_visible == 2 && is_reg(d.ops[0]) && is_reg(d.ops[1]) && d.ops[0].reg.value == d.ops[1].reg.value) continue;
            return false;
        case ZYDIS_MNEMONIC_MOV:
            if (d.insn.operand_count_visible == 2 && is_reg(d.ops[0]) && is_imm(d.ops[1])) continue;
            return false;
        default: return false;
        }
    }
    return true;
}

}  // namespace

std::vector<std::string> unmodelled_entries(const ScriptModule& m) {
    // event_handler, script_function_call and init_checkpoint are read whole by lift_flow_facts' tables.
    if (!m.symbol_rva("init_run") || init_run_entries(m)) return {};
    const Result<std::span<const u8>> body = m.function_body("init_run");
    if (!body.has_value()) return {"init_run code (init_run has no readable bounds)"};
    const std::vector<Decoded> code = decode(body.value());
    if (fully_decoded(code, body.value().size()) && returns_only(code)) return {};
    return {"init_run code (init_run)"};
}

void write_flow_header_rows(std::ostream& out, const FlowHeader& h) {
    // An id row's head is unique, and '\t' sorts below every character a head holds, so ordering the heads
    // orders the whole rows as text.
    struct Row {
        std::string        head;
        std::optional<u64> id;
    };
    std::vector<Row> rows;
    const auto count = [](std::optional<u32> n) { return n ? std::to_string(*n) : std::string("null"); };
    rows.push_back({"thread_count\t" + count(h.thread_count), std::nullopt});
    rows.push_back({"thread_data_count\t" + count(h.thread_data_count), std::nullopt});
    const auto ids = [&](const char* what, const std::vector<u64>& list) {
        for (std::size_t i = 0; i < list.size(); ++i) rows.push_back({what + std::to_string(i) + "\t", list[i]});
    };
    ids("autorun\t", h.autorun);
    ids("initialize\t", h.initialize);
    ids("run\t", h.run);
    for (std::size_t i = 0; i < h.checkpoints.size(); ++i) {
        std::ostringstream head;
        head << "checkpoint\t" << i << '\t' << foundation::HexKey(h.checkpoints[i].checkpoint, foundation::k0xHexShort) << '\t';
        rows.push_back({head.str(), h.checkpoints[i].node});
    }
    for (const std::string& r : h.residue) rows.push_back({"residue\t" + r, std::nullopt});
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.head < b.head; });
    for (const Row& r : rows) {
        out << r.head;
        if (r.id) out << foundation::HexKey(*r.id, foundation::k0xHexShort);
        out << '\n';
    }
}

FlowNodes flow::lift_nodes(const ModuleIndex& index) {
    const ScriptModule& m = index.module;
    std::vector<std::pair<std::string_view, u32>> bodies;
    for (const auto& [name, rva] : m.symbols()) {
        if (node_body_digits(name)) bodies.emplace_back(name, rva);
    }
    std::sort(bodies.begin(), bodies.end());

    FlowNodes out;
    std::size_t unbounded = 0, undecodable = 0;
    std::string first_profile;   // the first unrecognized body's, when it decoded
    for (const auto& [fn, rva] : bodies) {
        const std::string_view digits = node_body_digits(fn).value_or(std::string_view());
        u64 id = 0;
        const auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), id, 16);
        const std::optional<std::span<const u8>> whole = procedure_bytes(m, fn);
        if (ec != std::errc{} || end != digits.data() + digits.size() || !whole) {
            ++unbounded;
            out.unrecognized.emplace_back(fn);
            continue;
        }
        const std::span<const u8> bytes = *whole;
        std::vector<Decoded> code = decode(bytes);
        if (!fully_decoded(code, bytes.size())) {
            ++undecodable;
            out.unrecognized.emplace_back(fn);
            continue;
        }
        const auto cls = m.node_classes().find(id);
        const BodyCtx ctx{index, fn, id, rva, bytes, std::move(code), cls == m.node_classes().end() ? nullptr : &cls->second};
        bool claimed = false;
        for (const Recognizer& r : recognizers()) {
            if (!r.recognize) continue;
            FlowNodeRow row{std::string(fn), std::string(r.kind), {}};
            if (r.recognize(ctx, row)) {
                if (lift_kind_off(r.kind)) continue;
                out.nodes.push_back(std::move(row));
                claimed = true;
                break;
            }
        }
        if (!claimed) {
            if (out.unrecognized.empty()) first_profile = flow::body_profile(ctx);
            out.unrecognized.emplace_back(fn);
        }
    }
    if (!out.unrecognized.empty()) {
        out.reason = std::to_string(out.unrecognized.size()) + " of " + std::to_string(bodies.size()) +
                     " node bodies unrecognized (" + std::to_string(out.unrecognized.size() - unbounded - undecodable) +
                     " match no recognizer, " + std::to_string(unbounded) + " without body bounds, " +
                     std::to_string(undecodable) + " undecodable); first: " + out.unrecognized.front();
        if (!first_profile.empty()) out.reason += " [" + first_profile + "]";
    }
    return out;
}

std::vector<std::string> body_references(const ScriptModule& m, std::string_view fn) {
    const std::optional<u32> rva = m.symbol_rva(fn);
    const std::optional<std::span<const u8>> bytes = procedure_bytes(m, fn);
    if (!rva || !bytes) return {};
    std::unordered_map<u32, std::vector<std::string_view>> names_at;
    for (const auto& [name, at] : m.symbols()) names_at[at].push_back(name);
    for (const auto& [name, at] : m.data_symbols()) names_at[at].push_back(name);
    std::vector<std::string> out;
    std::set<std::string_view> seen;
    for (const Decoded& d : decode(*bytes)) {
        for (u8 k = 0; k < d.insn.operand_count_visible; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            const bool direct = d.insn.meta.branch_type != ZYDIS_BRANCH_TYPE_NONE && is_imm(op);
            if (!direct && !(op.type == ZYDIS_OPERAND_TYPE_MEMORY && op.mem.base == ZYDIS_REGISTER_RIP)) continue;
            ZyanU64 target = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &op, *rva + d.offset, &target))) continue;
            const auto it = names_at.find(static_cast<u32>(target));
            if (it == names_at.end()) continue;
            for (const std::string_view s : it->second) {
                if (seen.insert(s).second) out.emplace_back(s);
            }
        }
    }
    return out;
}

FlowNodes lift_flow_nodes(const ScriptModule& m) {
    const ModuleIndex index(m);
    return lift_nodes(index);
}

namespace {

// allocate_graph's stores into the zeroed EXECUTION_DATA block, replayed over a small register file:
// a register holds the graph, the data block (plus an offset), a known value, or nothing known.
class DefaultsReader {
public:
    DefaultsReader(const ScriptModule& m, const ModuleIndex& index, FlowFacts& out) : m_(m), index_(index), out_(out) {}

    void run() {
        const std::optional<std::string_view> proc = allocate_proc();
        if (!proc) return;
        regs_[1] = {Kind::Graph, 0};
        regs_[4] = {Kind::Stack, kFrameBase};
        walk(*proc);
        if (out_.defaults_residue.empty()) collect();
    }

private:
    static constexpr std::string_view kInitializeGraph = "initialize_graph";

    // Stack addresses are absolute keys from an arbitrary base, so a frame copied into r11 or rbp
    // before the stack is adjusted names the same slots as rsp.
    static constexpr u64 kFrameBase = u64{1} << 40;

    enum class Kind : u8 { Unknown, Graph, Data, Known, Stack, Rdata, DataLessRdata };
    struct Reg {
        Kind kind = Kind::Unknown;
        u64  value = 0;   // Data: the offset into the block; Known: the value; Stack: the address key; Rdata: the RVA
        u64  rdata = 0;   // DataLessRdata: (data + value) - rdata, the distance a text copy loop adds to its walker
    };
    struct Vec {
        bool              known = false;
        std::array<u8, 16> bytes{};
    };

    // init_allocate is allocate_graph or a jmp to it.
    std::optional<std::string_view> allocate_proc() {
        for (const std::string_view name : {std::string_view("allocate_graph"), std::string_view("init_allocate")}) {
            const std::optional<u32> rva = m_.symbol_rva(name);
            if (!rva) continue;
            const std::optional<std::span<const u8>> at = m_.bytes_at_rva(*rva);
            if (!at || at->size() < 5 || (*at)[0] != 0xE9) return name;
            i32 rel = 0;
            std::memcpy(&rel, at->data() + 1, 4);
            const u32 target = *rva + 5 + static_cast<u32>(rel);
            for (const std::string_view s : index_.symbols_at(target)) {
                if (m_.proc_lengths().count(std::string(s))) return s;
            }
            residue(std::string(name) + " jumps to a procedure with no symbol");
            return std::nullopt;
        }
        residue("the module has no init_allocate");
        return std::nullopt;
    }

    void residue(const std::string& why) {
        if (out_.defaults_residue.empty()) out_.defaults_residue.push_back("VAR_DEFAULTS: " + why);
    }

    void walk(std::string_view proc) {
        const std::optional<std::span<const u8>> bytes = procedure_bytes(m_, proc);
        const std::optional<u32> rva = m_.symbol_rva(proc);
        if (!bytes || !rva) return residue(std::string(proc) + " has no readable bounds");
        const std::vector<Decoded> code = decode(*bytes);
        if (!fully_decoded(code, bytes->size())) return residue(std::string(proc) + " does not decode");
        for (const Decoded& d : code) {
            step(d, *rva + d.offset);
            if (!out_.defaults_residue.empty()) return;
        }
    }

    // allocate_graph ends in initialize_graph, inlined, called or tail-jumped (cd2750e793189d75), and
    // initialize_graph writes the defaults.
    bool enters_initialize_graph(const Decoded& d, u32 rva) const {
        if (d.ops[0].type != ZYDIS_OPERAND_TYPE_IMMEDIATE) return false;
        ZyanU64 target = 0;
        if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&d.insn, &d.ops[0], rva, &target))) return false;
        const auto names = index_.symbols_at(static_cast<u32>(target));
        return std::find(names.begin(), names.end(), std::string_view(kInitializeGraph)) != names.end();
    }

    void enter_initialize_graph(bool returns) {
        if (++entered_ > 1) return residue("initialize_graph is entered twice");
        const auto regs = regs_;
        const auto stack = stack_;
        stack_.clear();
        regs_[4] = {Kind::Stack, kFrameBase};
        walk(kInitializeGraph);
        if (!returns) return;
        for (int r : {3, 4, 5, 6, 7, 12, 13, 14, 15}) regs_[r] = regs[r];   // callee-saved
        for (int r : {0, 1, 2, 8, 9, 10, 11}) regs_[r] = {};
        for (Vec& x : xmm_) x = {};
        stack_ = stack;
    }

    static int xmm_index(ZydisRegister r) {
        return r >= ZYDIS_REGISTER_XMM0 && r <= ZYDIS_REGISTER_XMM15 ? r - ZYDIS_REGISTER_XMM0 : -1;
    }

    const Reg* base_of(const ZydisDecodedOperand& op) const {
        const int b = gpr_index(op.mem.base);
        return b >= 0 && op.mem.index == ZYDIS_REGISTER_NONE ? &regs_[b] : nullptr;
    }

    // A stack slot through any register holding a frame address: rsp, or a copy of it.
    bool is_stack(const ZydisDecodedOperand& op) const {
        const Reg* base = base_of(op);
        return base && base->kind == Kind::Stack;
    }
    i64 stack_key(const ZydisDecodedOperand& op) const {
        return static_cast<i64>(base_of(op)->value) + op.mem.disp.value;
    }

    // The EXECUTION_DATA member holding block offset `at`, if any.
    const DataVariable* member_at(i64 at) const {
        for (const DataVariable& v : index_.data_edges.data_variables) {
            if (at >= v.off && at < v.off + v.size) return &v;
        }
        return nullptr;
    }

    // A string_t assignment from a text: `[d + t]` with d = (data + k) - text and t walking the text
    // copies its first 63 characters and a terminator into data + k.
    void copy_text(i64 at, u64 text_rva) {
        const std::optional<std::span<const u8>> text = m_.bytes_at_rva(static_cast<u32>(text_rva));
        if (!text) return residue("a text copy into data+" + std::to_string(at) + " reads an unmapped text");
        std::vector<u8> bytes;
        for (std::size_t i = 0; i < text->size() && i < 63 && (*text)[i] != 0; ++i) bytes.push_back((*text)[i]);
        bytes.push_back(0);
        store_data(at, bytes, static_cast<u16>(bytes.size()));
        if (const DataVariable* v = member_at(at)) text_members_.insert(v->off);
    }

    // An array store through an index register (shuffle state, fill loops): the member is the one the
    // displacement anchors in. A node's runtime state is whatever the node computes; a variable's bytes
    // must stay readable.
    void store_indexed(i64 anchor, const ZydisDecodedOperand& src, u16 width) {
        const auto bytes = source_bytes(src, width);
        const bool zero = bytes && std::all_of(bytes->begin(), bytes->end(), [](u8 c) { return c == 0; });
        const DataVariable* v = member_at(anchor);
        if (!v) {
            // allocate_graph's byte loop zeroing the whole block anchors one before it.
            if (zero) return;
            return residue("an indexed store of a non-zero value into data+" + std::to_string(anchor) + ", which is no member");
        }
        if (v->name.starts_with("variable_")) {
            const auto first = data_.lower_bound(v->off);
            const bool member_zero = std::all_of(first, data_.lower_bound(v->off + v->size), [](const auto& e) { return e.second == 0; });
            if (zero && text_members_.count(v->off)) return;   // the copied text's terminator
            if (!zero || !member_zero) return residue("an indexed store of a non-zero value into " + v->name);
            return;
        }
        data_.erase(data_.lower_bound(v->off), data_.lower_bound(v->off + v->size));
        for (i64 i = v->off; i < v->off + v->size; ++i) unknown_.insert(i);
    }

    std::optional<std::vector<u8>> stack_bytes(i64 disp, u16 width) const {
        std::vector<u8> out(width);
        for (u16 i = 0; i < width; ++i) {
            const auto it = stack_.find(disp + i);
            if (it == stack_.end()) return std::nullopt;
            out[i] = it->second;
        }
        return out;
    }

    std::optional<std::vector<u8>> rdata_bytes(const Decoded& d, const ZydisDecodedOperand& op, u32 rva, u16 width) const {
        const u32 target = rva + d.insn.length + static_cast<u32>(op.mem.disp.value);
        const std::optional<std::span<const u8>> at = m_.bytes_at_rva(target);
        if (!at || at->size() < width) return std::nullopt;
        return std::vector<u8>(at->begin(), at->begin() + width);
    }

    // The bytes a register or immediate source holds at `width` bytes; nullopt when not known.
    std::optional<std::vector<u8>> source_bytes(const ZydisDecodedOperand& src, u16 width) const {
        u64 v = 0;
        if (is_imm(src)) {
            v = src.imm.value.u;
        } else if (is_reg(src) && gpr_index(src.reg.value) >= 0) {
            const Reg& r = regs_[gpr_index(src.reg.value)];
            if (r.kind != Kind::Known) return std::nullopt;
            v = r.value;
        } else if (is_reg(src) && xmm_index(src.reg.value) >= 0) {
            const Vec& x = xmm_[xmm_index(src.reg.value)];
            if (!x.known || width > 16) return std::nullopt;
            return std::vector<u8>(x.bytes.begin(), x.bytes.begin() + width);
        } else {
            return std::nullopt;
        }
        if (width > 8) return std::nullopt;
        std::vector<u8> out(width);
        std::memcpy(out.data(), &v, width);
        return out;
    }

    // An unknown value is only refused where it lands in a variable (collect).
    void store_data(i64 at, const std::optional<std::vector<u8>>& bytes, u16 width) {
        for (u16 i = 0; i < width; ++i) {
            if (bytes) {
                data_[at + i] = (*bytes)[i];
                unknown_.erase(at + i);
            } else {
                unknown_.insert(at + i);
            }
        }
    }

    void step(const Decoded& d, u32 rva) {
        const ZydisMnemonic mn = d.insn.mnemonic;
        if ((mn == ZYDIS_MNEMONIC_CALL || mn == ZYDIS_MNEMONIC_JMP) && enters_initialize_graph(d, rva)) {
            return enter_initialize_graph(mn == ZYDIS_MNEMONIC_CALL);
        }
        if ((mn == ZYDIS_MNEMONIC_PUSH || mn == ZYDIS_MNEMONIC_POP) && regs_[4].kind == Kind::Stack) {
            Reg& rsp = regs_[4];
            if (mn == ZYDIS_MNEMONIC_PUSH) {
                rsp.value -= 8;
                for (u64 i = 0; i < 8; ++i) stack_.erase(static_cast<i64>(rsp.value + i));
            } else {
                rsp.value += 8;
                if (const int w = is_reg(d.ops[0]) ? gpr_index(d.ops[0].reg.value) : -1; w >= 0 && w != 4) regs_[w] = {};
            }
            return;
        }
        if (mn == ZYDIS_MNEMONIC_CALL) {
            for (int r : {0, 1, 2, 8, 9, 10, 11}) regs_[r] = {};
            for (Vec& x : xmm_) x = {};
            return;
        }
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const bool two = d.insn.operand_count_visible == 2;
        const u16 width = static_cast<u16>(dst.size / 8);
        const bool moves = mn == ZYDIS_MNEMONIC_MOV || mn == ZYDIS_MNEMONIC_MOVSS || mn == ZYDIS_MNEMONIC_MOVSD ||
                           mn == ZYDIS_MNEMONIC_MOVUPS || mn == ZYDIS_MNEMONIC_MOVAPS || mn == ZYDIS_MNEMONIC_MOVDQU ||
                           mn == ZYDIS_MNEMONIC_MOVDQA || mn == ZYDIS_MNEMONIC_MOVQ || mn == ZYDIS_MNEMONIC_MOVD;

        if (two && dst.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const Reg* base = base_of(dst);
            if (is_stack(dst)) {
                if (const auto b = moves ? source_bytes(src, width) : std::nullopt) {
                    for (u16 i = 0; i < width; ++i) stack_[stack_key(dst) + i] = (*b)[i];
                } else {
                    for (u16 i = 0; i < width; ++i) stack_.erase(stack_key(dst) + i);
                }
                return;
            }
            if (base && base->kind == Kind::Data) {
                const auto bytes = moves ? source_bytes(src, width) : std::nullopt;
                return store_data(static_cast<i64>(base->value) + dst.mem.disp.value, bytes, width);
            }
            const int b = gpr_index(dst.mem.base), x = gpr_index(dst.mem.index);
            if (b >= 0 && x >= 0 && width == 1 && is_reg(src)) {
                const Reg& rb = regs_[b];
                const Reg& rx = regs_[x];
                const Reg* delta = rb.kind == Kind::DataLessRdata && rx.kind == Kind::Rdata ? &rb
                                 : rx.kind == Kind::DataLessRdata && rb.kind == Kind::Rdata ? &rx : nullptr;
                if (delta) {
                    const Reg& walker = delta == &rb ? rx : rb;
                    return copy_text(static_cast<i64>(delta->value + walker.value - delta->rdata) + dst.mem.disp.value, walker.value);
                }
            }
            if (b >= 0 && regs_[b].kind == Kind::Data) {
                return store_indexed(static_cast<i64>(regs_[b].value) + dst.mem.disp.value, src, width);
            }
            if (x >= 0 && regs_[x].kind == Kind::Data) {
                return store_indexed(static_cast<i64>(regs_[x].value) + dst.mem.disp.value, src, width);
            }
            return;
        }

        if (two && is_reg(dst) && xmm_index(dst.reg.value) >= 0) {
            Vec& x = xmm_[xmm_index(dst.reg.value)];
            if ((mn == ZYDIS_MNEMONIC_XORPS || mn == ZYDIS_MNEMONIC_PXOR || mn == ZYDIS_MNEMONIC_XORPD) && is_reg(src) &&
                src.reg.value == dst.reg.value) {
                x = {true, {}};
            } else if (moves && src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.mem.base == ZYDIS_REGISTER_RIP) {
                const u16 w = static_cast<u16>(src.size / 8);
                const auto b = rdata_bytes(d, src, rva, w);
                x = {};
                if (b && w <= 16) {
                    x.known = true;
                    std::copy(b->begin(), b->end(), x.bytes.begin());
                }
            } else {
                x = {};
            }
            return;
        }

        const int di = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
        if (di >= 0 && two && !(dst.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) return;   // cmp, test
        if (di >= 0 && two) {
            Reg next{};
            if (mn == ZYDIS_MNEMONIC_MOV && is_imm(src)) {
                next = {Kind::Known, masked(src.imm.value.u, dst.size)};
            } else if (mn == ZYDIS_MNEMONIC_XOR && is_reg(src) && src.reg.value == dst.reg.value) {
                next = {Kind::Known, 0};
            } else if (mn == ZYDIS_MNEMONIC_MOV && is_reg(src) && gpr_index(src.reg.value) >= 0) {
                next = regs_[gpr_index(src.reg.value)];
                if (next.kind == Kind::Known) next.value = masked(next.value, dst.size);
                else if (dst.size != 64) next = {};
            } else if (mn == ZYDIS_MNEMONIC_MOV && src.type == ZYDIS_OPERAND_TYPE_MEMORY && dst.size == 64) {
                const Reg* base = base_of(src);
                if (base && base->kind == Kind::Graph && src.mem.disp.value == kGraphDataDisp) {
                    next = {Kind::Data, 0};
                } else if (is_stack(src)) {
                    if (const auto b = stack_bytes(stack_key(src), 8)) {
                        u64 v = 0;
                        std::memcpy(&v, b->data(), 8);
                        next = {Kind::Known, v};
                    }
                }
            } else if (mn == ZYDIS_MNEMONIC_LEA && src.type == ZYDIS_OPERAND_TYPE_MEMORY && src.mem.base == ZYDIS_REGISTER_RIP) {
                next = {Kind::Rdata, rva + d.insn.length + static_cast<u64>(src.mem.disp.value)};
            } else if (mn == ZYDIS_MNEMONIC_SUB && is_reg(src) && gpr_index(src.reg.value) >= 0 && dst.size == 64 &&
                       regs_[di].kind == Kind::Data && regs_[gpr_index(src.reg.value)].kind == Kind::Rdata) {
                next = {Kind::DataLessRdata, regs_[di].value, regs_[gpr_index(src.reg.value)].value};
            } else if (mn == ZYDIS_MNEMONIC_LEA && src.type == ZYDIS_OPERAND_TYPE_MEMORY) {
                const Reg* base = base_of(src);
                if (base && (base->kind == Kind::Data || base->kind == Kind::Stack)) {
                    next = {base->kind, base->value + static_cast<u64>(src.mem.disp.value)};
                }
            } else if ((mn == ZYDIS_MNEMONIC_ADD || mn == ZYDIS_MNEMONIC_SUB) && is_imm(src) &&
                       (regs_[di].kind == Kind::Data || regs_[di].kind == Kind::Stack)) {
                const u64 k = src.imm.value.u;
                next = {regs_[di].kind, mn == ZYDIS_MNEMONIC_ADD ? regs_[di].value + k : regs_[di].value - k};
            }
            regs_[di] = next;
            if (di == 4 && next.kind != Kind::Stack) stack_.clear();   // the frame is lost
            return;
        }
        for (u8 k = 0; k < d.insn.operand_count; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            if (!is_reg(op) || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
            if (const int w = gpr_index(op.reg.value); w >= 0) {
                regs_[w] = {};
                if (w == 4) stack_.clear();
            }
            if (const int w = xmm_index(op.reg.value); w >= 0) xmm_[w] = {};
        }
    }

    // Each variable a store touched, whole: the block is zeroed before the stores.
    void collect() {
        std::set<i64> placed;
        for (const DataVariable& v : index_.data_edges.data_variables) {
            const auto unknown = unknown_.lower_bound(v.off);
            if (v.name.starts_with("variable_") && unknown != unknown_.end() && *unknown < v.off + v.size) {
                return residue("allocate_graph stores a value it computes into " + v.name);
            }
            const auto first = data_.lower_bound(v.off);
            if (first == data_.end() || first->first >= v.off + v.size) continue;
            std::vector<u8> bytes(static_cast<std::size_t>(v.size), 0);
            for (auto it = first; it != data_.end() && it->first < v.off + v.size; ++it) {
                bytes[static_cast<std::size_t>(it->first - v.off)] = it->second;
                placed.insert(it->first);
            }
            out_.variable_defaults[v.name] = std::move(bytes);
        }
        for (const auto& [at, byte] : data_) {
            if (byte != 0 && !placed.count(at)) return residue("a non-zero store into data+" + std::to_string(at) + ", which is no member");
        }
    }

    const ScriptModule& m_;
    const ModuleIndex&  index_;
    FlowFacts&          out_;
    std::array<Reg, 16> regs_{};
    std::array<Vec, 16> xmm_{};
    std::map<i64, u8>   stack_;
    std::map<i64, u8>   data_;
    std::set<i64>       unknown_;
    std::set<i64>       text_members_;
    int                 entered_ = 0;
};

// script_set_variable(graph, name, type, value, delegate, id) stores into a variable when
// `name == N || id == K` (recon SCRIPT_CR_FORMAT, script_set_variable). The function is the one
// setup_bindings puts in slot 16, as the engine finds it. A name compare and an id compare that both
// lead to the same body are one variable's keys. MSVC drops an id compare whose key an earlier compare
// in the same type block already ruled out, so only the variable stock reaches by that key keeps it.
class IdKeyReader {
public:
    // `every_key` also follows a key the compiler loaded into a register before a branch (a type with three or more
    // object variables). The graph lift still leaves those keys out: its shipped verdicts are for that C++.
    IdKeyReader(const ScriptModule& m, const ModuleIndex& index, FlowFacts& out, bool every_key)
        : m_(m), index_(index), out_(out), every_key_(every_key) {}

    void run() {
        const std::optional<std::span<const u8>> bytes = set_variable_bytes();
        if (!bytes) return;
        const std::vector<Decoded> code = decode(*bytes);
        if (!fully_decoded(code, bytes->size())) return residue("script_set_variable does not decode");
        name_regs_.set(2);
        for (std::size_t i = 0; i < code.size(); ++i) {
            if (!step(code, i)) return;
        }
        for (const auto& [body, id] : ids_) {
            const auto name = names_.find(body);
            if (name == names_.end()) return residue("an id compare against " + foundation::id_name(id, foundation::IdKind::Field) + " has no name compare beside it");
            const auto [at, fresh] = out_.variable_id_keys.emplace(name->second, id);
            if (!fresh && at->second != id) return residue(foundation::id_name(name->second, foundation::IdKind::Field) + " is accepted under two id keys");
            out_.id_key_types[name->second].insert(types_[body]);
        }
        std::erase_if(out_.id_key_types, [](const auto& entry) {
            return entry.second.contains(0) || lift_kind_off("flow_id_key_of_type");
        });
        // With id keys a row can match two variables of one type (its name one, its id another, or any
        // name with id 0), and the earlier compare wins. The compiler tests a type's variables in
        // ascending signed name hash, which is the order codegen emits; a type whose keyed chain runs
        // otherwise is refused.
        std::map<u64, std::string_view> type_of;
        for (const DataVariable& v : index_.data_edges.data_variables) {
            const std::size_t cut = v.name.rfind('_');
            if (!v.name.starts_with("variable_") || cut == std::string::npos) continue;
            const std::string_view word = std::string_view(v.name).substr(0, cut);
            const std::string tail = v.name.substr(cut + 1);
            if (tail.empty() || tail.size() > 16 || tail.find_first_not_of("0123456789abcdef") != std::string::npos) continue;
            type_of.emplace(std::stoull(tail, nullptr, 16), word);
        }
        // MSVC may turn the unkeyed compares into a switch; their order among themselves changes nothing,
        // so each keyed variable only has to sit after every smaller name of its type and before every larger.
        std::set<u64> keyed;
        std::set<std::string_view> keyed_types;
        for (const auto& [body, id] : ids_) {
            const auto type = type_of.find(names_.at(body));
            if (type == type_of.end()) {
                out_.variable_id_keys.clear();
                return residue("the id-keyed name " + foundation::id_name(names_.at(body), foundation::IdKind::Field) + " is no variable member");
            }
            keyed.insert(names_.at(body));
            keyed_types.insert(type->second);
        }
        std::map<std::string_view, std::vector<i64>> chain;
        // A name compared again later in the chain is never reached: its first compare already took the row.
        std::set<u64> tested;
        for (const u64 name : name_order_) {
            const auto type = type_of.find(name);
            if (type == type_of.end() || !keyed_types.count(type->second)) continue;
            if (!tested.insert(name).second && !lift_kind_off("flow_keyed_retest_dead")) continue;
            chain[type->second].push_back(static_cast<i64>(name));
        }
        for (const auto& [type, names] : chain) {
            std::vector<i64> smallest_after(names.size() + 1, std::numeric_limits<i64>::max());
            for (std::size_t k = names.size(); k-- > 0;) smallest_after[k] = (std::min)(smallest_after[k + 1], names[k]);
            i64 largest_before = std::numeric_limits<i64>::min();
            bool any_before = false;
            for (std::size_t k = 0; k < names.size(); ++k) {
                const bool misplaced = (any_before && largest_before >= names[k]) || smallest_after[k + 1] <= names[k];
                if (keyed.count(static_cast<u64>(names[k])) && misplaced) {
                    out_.variable_id_keys.clear();
                    return residue(std::string(type) + "'s keyed chain is not in ascending signed name hash");
                }
                largest_before = any_before ? (std::max)(largest_before, names[k]) : names[k];
                any_before = true;
            }
        }
    }

private:
    static constexpr u64 kSetVariableSlot = 16 * 8;
    static constexpr i64 kIdArgument = 0x30;   // the sixth argument, above the return address and the home area

    void residue(const std::string& why) {
        if (out_.id_keys_residue.empty()) out_.id_keys_residue.push_back("ID_KEYS: " + why);
    }

    std::optional<std::span<const u8>> set_variable_bytes() {
        const std::optional<u32> setup = m_.symbol_rva("setup_bindings");
        const std::optional<std::span<const u8>> setup_bytes = procedure_bytes(m_, "setup_bindings");
        if (!setup || !setup_bytes) return residue("the module has no readable setup_bindings"), std::nullopt;
        std::array<std::optional<u32>, 16> lea{};
        std::optional<u32> target;
        for (const Decoded& d : decode(*setup_bytes)) {
            const ZydisDecodedOperand& dst = d.ops[0];
            const ZydisDecodedOperand& src = d.ops[1];
            if (d.insn.mnemonic == ZYDIS_MNEMONIC_LEA && is_reg(dst) && gpr_index(dst.reg.value) >= 0) {
                lea[gpr_index(dst.reg.value)] =
                    src.mem.base == ZYDIS_REGISTER_RIP
                        ? std::optional<u32>(*setup + d.offset + d.insn.length + static_cast<u32>(src.mem.disp.value))
                        : std::nullopt;
            } else if (d.insn.mnemonic == ZYDIS_MNEMONIC_MOV && dst.type == ZYDIS_OPERAND_TYPE_MEMORY &&
                       dst.mem.base == ZYDIS_REGISTER_RCX && dst.mem.index == ZYDIS_REGISTER_NONE &&
                       dst.mem.disp.value == static_cast<i64>(kSetVariableSlot) && is_reg(src) && gpr_index(src.reg.value) >= 0) {
                target = lea[gpr_index(src.reg.value)];
            }
        }
        if (!target) return residue("setup_bindings binds no script_set_variable"), std::nullopt;
        // The PDB's proc at that address gives the length; a leaf like this one has no .pdata entry,
        // but one with a frame does.
        std::optional<u32> length;
        for (const auto& [name, rva] : m_.symbols()) {
            const auto len = m_.proc_lengths().find(name);
            if (rva == *target && len != m_.proc_lengths().end()) length = len->second;
        }
        if (const auto bound = m_.function_bounds().find(*target); !length && bound != m_.function_bounds().end()) {
            length = bound->second - *target;
        }
        // The PDB files the typed export's proc under the same name as the untyped one, so neither may
        // sit at this address: the procedure then ends where the next known one starts.
        if (!length) {
            u32 next = ~0u;
            for (const auto& [name, rva] : m_.symbols()) {
                if (rva > *target) next = (std::min)(next, rva);
            }
            for (const auto& [begin, end] : m_.function_bounds()) {
                if (begin > *target) next = (std::min)(next, begin);
            }
            if (next != ~0u) length = next - *target;
        }
        const std::optional<std::span<const u8>> at = m_.bytes_at_rva(*target);
        if (!length || !at || at->size() < *length) {
            return residue("slot 16's procedure at " + std::to_string(*target) + " has no PDB proc or .pdata bounds"), std::nullopt;
        }
        return at->first(*length);
    }

    enum class Role : u8 { None, Name, Id, Constant };
    struct Operand {
        Role role = Role::None;
        u64  value = 0;
    };

    Operand operand(const ZydisDecodedOperand& op) const {
        if (is_imm(op)) return {Role::Constant, op.imm.is_signed ? static_cast<u64>(op.imm.value.s) : op.imm.value.u};
        if (op.type == ZYDIS_OPERAND_TYPE_MEMORY) {
            const bool id_slot = op.mem.base == ZYDIS_REGISTER_RSP && op.mem.index == ZYDIS_REGISTER_NONE &&
                                 op.mem.disp.value == kIdArgument + frame_ && op.size == 64;
            return {id_slot ? Role::Id : Role::None, 0};
        }
        const int r = is_reg(op) ? gpr_index(op.reg.value) : -1;
        if (r < 0 || op.size != 64) return {};
        if (name_regs_.test(r)) return {Role::Name, 0};
        if (id_regs_.test(r)) return {Role::Id, 0};
        if (known_[r]) return {Role::Constant, *known_[r]};
        return {};
    }

    void forget(int r) {
        name_regs_.reset(r);
        id_regs_.reset(r);
        known_[r].reset();
    }

    bool step(const std::vector<Decoded>& code, std::size_t i) {
        const Decoded& d = code[i];
        const ZydisMnemonic mn = d.insn.mnemonic;
        // Code after a ret or jmp is only reached by a branch, and every branch in the chain leaves
        // before a body touches the arguments: the arguments are as they arrived there. (Read linearly,
        // a key loaded into rdx for the last compare of one type would hide the name from the next.)
        // The stack frame is the one the branch left with: a chain behind a stack adjustment reads the id at a
        // deeper offset in every type block, not only the first.
        if (i > 0 && (code[i - 1].insn.mnemonic == ZYDIS_MNEMONIC_RET || code[i - 1].insn.mnemonic == ZYDIS_MNEMONIC_JMP)) {
            name_regs_.reset();
            name_regs_.set(2);
            id_regs_.reset();
            known_ = {};
            const auto entered = branch_frames_.find(d.offset);
            frame_ = entered == branch_frames_.end() ? 0 : entered->second;
            if (const auto held = branch_registers_.find(d.offset); every_key_ && held != branch_registers_.end()) {
                name_regs_ = held->second.name;
                id_regs_ = held->second.id;
                known_ = held->second.known;
            }
        }
        const ZydisDecodedOperand& dst = d.ops[0];
        const ZydisDecodedOperand& src = d.ops[1];
        const ZydisInstructionCategory category = d.insn.meta.category;
        if ((category == ZYDIS_CATEGORY_COND_BR || category == ZYDIS_CATEGORY_UNCOND_BR) && is_imm(dst)) {
            const u32 target = d.offset + d.insn.length + static_cast<u32>(dst.imm.value.s);
            branch_frames_.emplace(target, frame_);
            const auto [held, first] = branch_registers_.emplace(target, Registers{name_regs_, id_regs_, known_});
            if (!first) held->second.keep_common({name_regs_, id_regs_, known_});
        }
        if (mn == ZYDIS_MNEMONIC_CMP || mn == ZYDIS_MNEMONIC_TEST) {
            Operand a = operand(dst), b = operand(src);
            if (is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_R8 && mn == ZYDIS_MNEMONIC_CMP) {   // the type
                const bool block_follows = i + 1 < code.size() && code[i + 1].insn.mnemonic == ZYDIS_MNEMONIC_JNZ;
                type_ = block_follows && b.role == Role::Constant ? b.value : 0;
                return true;
            }
            if (mn == ZYDIS_MNEMONIC_TEST) {
                if (!is_reg(dst) || !is_reg(src) || dst.reg.value != src.reg.value) a = {};
                b = {Role::Constant, 0};
            }
            if (b.role == Role::Name || b.role == Role::Id) std::swap(a, b);
            if ((a.role != Role::Name && a.role != Role::Id) || b.role != Role::Constant) {
                if (a.role == Role::Id || b.role == Role::Id) return residue("the id is compared with a value not known"), false;
                return true;
            }
            const Decoded* jump = i + 1 < code.size() ? &code[i + 1] : nullptr;
            const ZydisMnemonic jmn = jump ? jump->insn.mnemonic : ZYDIS_MNEMONIC_INVALID;
            if (jmn != ZYDIS_MNEMONIC_JZ && jmn != ZYDIS_MNEMONIC_JNZ) {
                if (a.role == Role::Id) return residue("an id compare is not followed by je or jne"), false;
                return true;
            }
            const u32 next = jump->offset + jump->insn.length;
            const u32 body = jmn == ZYDIS_MNEMONIC_JZ ? next + static_cast<u32>(jump->ops[0].imm.value.s) : next;
            auto& keyed = a.role == Role::Name ? names_ : ids_;
            const auto [at, fresh] = keyed.emplace(body, b.value);
            if (!fresh && at->second != b.value) return residue("two compares lead to one body at +" + std::to_string(body)), false;
            if (fresh && a.role == Role::Name) name_order_.push_back(b.value);
            types_.emplace(body, type_);
            return true;
        }
        if (mn == ZYDIS_MNEMONIC_CALL) {
            for (int r : {0, 1, 2, 8, 9, 10, 11}) forget(r);
            return true;
        }
        if (is_reg(dst) && dst.reg.value == ZYDIS_REGISTER_RSP && is_imm(src)) {
            if (mn == ZYDIS_MNEMONIC_SUB) frame_ += static_cast<i64>(src.imm.value.u);
            if (mn == ZYDIS_MNEMONIC_ADD) frame_ -= static_cast<i64>(src.imm.value.u);
            return true;
        }
        if (mn == ZYDIS_MNEMONIC_PUSH) frame_ += 8;
        if (mn == ZYDIS_MNEMONIC_POP) frame_ -= 8;
        const int di = is_reg(dst) ? gpr_index(dst.reg.value) : -1;
        if (di >= 0 && mn == ZYDIS_MNEMONIC_MOV && dst.size == 64) {
            const Operand from = operand(src);
            forget(di);
            if (from.role == Role::Name) name_regs_.set(di);
            if (from.role == Role::Id) id_regs_.set(di);
            if (from.role == Role::Constant) known_[di] = from.value;
            return true;
        }
        for (u8 k = 0; k < d.insn.operand_count; ++k) {
            const ZydisDecodedOperand& op = d.ops[k];
            if (!is_reg(op) || !(op.actions & ZYDIS_OPERAND_ACTION_MASK_WRITE)) continue;
            if (const int w = gpr_index(op.reg.value); w >= 0 && w != 4) forget(w);
        }
        return true;
    }

    const ScriptModule& m_;
    const ModuleIndex&  index_;
    FlowFacts&          out_;
    const bool          every_key_;
    std::bitset<16>     name_regs_, id_regs_;
    std::array<std::optional<u64>, 16> known_{};
    i64                 frame_ = 0;
    struct Registers {
        std::bitset<16>                    name, id;
        std::array<std::optional<u64>, 16> known{};
        void keep_common(const Registers& other) {
            name &= other.name;
            id &= other.id;
            for (std::size_t r = 0; r < known.size(); ++r)
                if (known[r] != other.known[r]) known[r].reset();
        }
    };
    std::map<u32, Registers> branch_registers_;   // branch target offset -> what the registers held on the way there
    std::map<u32, u64>  names_, ids_;   // body offset -> the key compared on the way there
    std::map<u32, u64>  types_;         // body offset -> the typehash its block tests, 0 where not read
    u64                 type_ = 0;
    std::vector<u64>    name_order_;     // each variable's name key, in the order the chain tests them
    std::map<u32, i64>  branch_frames_;  // branch target offset -> the frame depth the branch left with
};

void read_variables(const ScriptModule& m, const ModuleIndex& index, FlowFacts& f, bool every_key) {
    DefaultsReader(m, index, f).run();
    IdKeyReader(m, index, f, every_key).run();
    for (const DataVariable& v : index.data_edges.data_variables) {
        if (v.name.starts_with("variable_")) f.data_variables.push_back(v.name);
    }
}

}  // namespace

FlowFacts lift_flow_facts(const ScriptModule& m) {
    const ModuleIndex index(m);
    FlowFacts f;
    f.header = lift_flow_header(m);
    f.nodes = lift_nodes(index);
    lift_tables(index, f);
    read_variables(m, index, f, false);
    return f;
}

std::optional<u64> FlowFacts::id_key_of(std::string_view member) const {
    const std::size_t cut = member.rfind('_');
    const std::size_t from = std::string_view("variable_").size();
    if (!member.starts_with("variable_") || cut < from) return std::nullopt;
    const u64  name = std::strtoull(std::string(member.substr(cut + 1)).c_str(), nullptr, 16);
    const auto key = variable_id_keys.find(name);
    if (key == variable_id_keys.end()) return std::nullopt;
    const auto types = id_key_types.find(name);
    const std::optional<VarKind> kind = var_kind_from_name(member.substr(from, cut - from));
    if (types != id_key_types.end() && kind && !types->second.contains(detail::var_typehash(*kind))) return std::nullopt;
    return key->second;
}

ModuleVariables lift_variables(const ScriptModule& m) {
    const ModuleIndex index(m);
    FlowFacts         f;
    read_variables(m, index, f, true);
    ModuleVariables out;
    for (const std::vector<std::string>* why : {&f.defaults_residue, &f.id_keys_residue}) {
        if (why->empty()) continue;
        out.residue = why->front();
        return out;
    }
    std::unordered_map<std::string_view, std::size_t> row_of;
    for (const std::string& member : f.data_variables) {
        ModuleVariable v{.member = member};
        v.id = f.id_key_of(member);
        if (const auto start = f.variable_defaults.find(member); start != f.variable_defaults.end()) v.start = start->second;
        row_of.emplace(member, out.rows.size());
        out.rows.push_back(std::move(v));
    }
    for (const VariableWriteRow& w : index.data_edges.variable_writes)
        if (const auto at = row_of.find(w.var); at != row_of.end()) out.rows[at->second].written = true;
    for (const VariableEdgeRow& r : index.data_edges.variable_edges)
        if (const auto at = row_of.find(r.var); at != row_of.end()) out.rows[at->second].reads.emplace_back(r.dst_class, r.dst_port.value_or(""));
    return out;
}

FactValue FactValue::bits(u64 value) {
    FactValue v;
    v.kind_ = Kind::Bits;
    v.number_ = value;
    return v;
}

FactValue FactValue::integer(i64 value) {
    FactValue v;
    v.kind_ = Kind::Int;
    v.number_ = static_cast<u64>(value);
    return v;
}

FactValue FactValue::boolean(bool value) {
    FactValue v;
    v.kind_ = Kind::Bool;
    v.number_ = value ? 1 : 0;
    return v;
}

FactValue FactValue::bytes(std::string_view raw) {
    FactValue v(raw);
    v.kind_ = Kind::Bytes;
    return v;
}

FactValue FactValue::list() {
    FactValue v;
    v.kind_ = Kind::List;
    return v;
}

FactValue FactValue::run() {
    FactValue v;
    v.kind_ = Kind::Run;
    return v;
}

FactValue FactValue::object() {
    FactValue v;
    v.kind_ = Kind::Object;
    return v;
}

FactValue& FactValue::add(FactValue item) {
    items_.push_back(std::move(item));
    return *this;
}

FactValue& FactValue::add(std::string key, FactValue value) {
    keys_.push_back(std::move(key));
    items_.push_back(std::move(value));
    return *this;
}

const std::string& FactValue::text() const noexcept {
    static const std::string none;
    return kind_ == Kind::Text ? text_ : none;
}

std::optional<u64> FactValue::bits_value() const noexcept {
    return kind_ == Kind::Bits ? std::optional<u64>(number_) : std::nullopt;
}

std::optional<i64> FactValue::int_value() const noexcept {
    return kind_ == Kind::Int ? std::optional<i64>(static_cast<i64>(number_)) : std::nullopt;
}

std::optional<std::string_view> FactValue::bytes_value() const noexcept {
    return kind_ == Kind::Bytes ? std::optional<std::string_view>(text_) : std::nullopt;
}

bool FactValue::is_true() const noexcept { return kind_ == Kind::Bool && number_ != 0; }

const std::vector<FactValue>& FactValue::items() const noexcept { return items_; }

const FactValue* FactValue::member(std::string_view key) const noexcept {
    for (std::size_t i = 0; i < keys_.size(); ++i) {
        if (keys_[i] == key) return &items_[i];
    }
    return nullptr;
}

void FactValue::write(std::ostream& out, bool quoted) const {
    const char* quote = quoted ? "\"" : "";
    switch (kind_) {
    case Kind::Text: out << quote << text_ << quote; break;
    case Kind::Bits: out << quote << foundation::HexKey(number_, foundation::k0xHexShort) << quote; break;
    case Kind::Int: out << std::to_string(static_cast<i64>(number_)); break;
    case Kind::Bool: out << (number_ != 0 ? "true" : "false"); break;
    case Kind::Bytes: {
        out << quote;
        const auto* data = reinterpret_cast<const u8*>(text_.data());
        // HexKey holds at most 32 bytes; consecutive chunks spell the same digits as one run
        for (std::size_t at = 0; at < text_.size(); at += 32) {
            out << *foundation::HexKey::bytes(std::span<const u8>(data + at, std::min<std::size_t>(32, text_.size() - at)));
        }
        out << quote;
        break;
    }
    case Kind::List:
    case Kind::Run:
        if (kind_ == Kind::List) out << '[';
        for (std::size_t i = 0; i < items_.size(); ++i) {
            if (i) out << ',';
            items_[i].write(out, kind_ == Kind::List);
        }
        if (kind_ == Kind::List) out << ']';
        break;
    case Kind::Object:
        out << '{';
        for (std::size_t i = 0; i < items_.size(); ++i) {
            out << (i ? ",\"" : "\"") << keys_[i] << "\":";
            items_[i].write(out, true);
        }
        out << '}';
        break;
    }
}

std::ostream& operator<<(std::ostream& out, const FactValue& value) {
    value.write(out, false);
    return out;
}

void write_flow_node_rows(std::ostream& out, const FlowNodes& n) {
    // A body is claimed once, so heads are unique, and '\t' sorts below every character of a name or a kind:
    // ordering the heads orders the whole rows as text.
    struct Row {
        std::string        head;
        const FlowNodeRow* node;
    };
    std::vector<Row> rows;
    rows.reserve(n.nodes.size() + n.unrecognized.size());
    for (const FlowNodeRow& node : n.nodes) rows.push_back({"node\t" + node.fn + "\t" + node.kind, &node});
    for (const std::string& fn : n.unrecognized) rows.push_back({"unrecognized\t" + fn, nullptr});
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.head < b.head; });
    for (const Row& r : rows) {
        out << r.head;
        if (r.node != nullptr) {
            for (const auto& [key, value] : r.node->fields) out << '\t' << key << '=' << value;
        }
        out << '\n';
    }
}

std::vector<FlowKind> flow_node_kinds() {
    std::vector<FlowKind> kinds;
    for (const Recognizer& r : recognizers()) kinds.push_back({r.kind, r.recognize != nullptr});
    return kinds;
}

}  // namespace echo::script
