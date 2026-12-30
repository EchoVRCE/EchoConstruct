#include <echo/quest/spv_reflect.hpp>

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace echo::quest::spv {
namespace {

constexpr u32 kMagic = 0x07230203u;
constexpr u32 kMaxBound = 1u << 20;
constexpr u32 kMaxMemberIndex = 1u << 16;
constexpr std::size_t kMaxLeaves = 1u << 16;
constexpr int kMaxDepth = 32;
constexpr u32 kWild = ~0u;   // a non-constant access-chain index: reaches every element

namespace op {
constexpr u32 Name = 5, MemberName = 6, EntryPoint = 15, Capability = 17, TypeBool = 20, TypeInt = 21, TypeFloat = 22,
              TypeVector = 23, TypeMatrix = 24, TypeImage = 25, TypeSampler = 26, TypeSampledImage = 27, TypeArray = 28,
              TypeRuntimeArray = 29, TypeStruct = 30, TypePointer = 32, Constant = 43, Function = 54, FunctionEnd = 56,
              FunctionCall = 57, Variable = 59, ImageTexelPointer = 60, Load = 61, Store = 62, CopyMemory = 63,
              CopyMemorySized = 64, AccessChain = 65, InBoundsAccessChain = 66, PtrAccessChain = 67, ArrayLength = 68,
              InBoundsPtrAccessChain = 70, Decorate = 71, MemberDecorate = 72, CopyObject = 83, SampledImage = 86,
              ImageWrite = 99, AtomicLoad = 227, AtomicStore = 228, AtomicFirstRmw = 229, AtomicLastRmw = 242,
              DecorateString = 5632;
}
namespace deco {
constexpr u32 Block = 2, BufferBlock = 3, RowMajor = 4, ArrayStride = 6, MatrixStride = 7, BuiltIn = 11, Flat = 14,
              NonWritable = 24, Location = 30, Binding = 33, DescriptorSet = 34, Offset = 35, UserSemantic = 5635;
}
namespace storage {
constexpr u32 UniformConstant = 0, Input = 1, Uniform = 2, Output = 3, Function = 7, PushConstant = 9, StorageBuffer = 12;
}

struct Type { u32 op = 0, a = 0, b = 0, c = 0; };   // a/b/c: the opcode's operands after the result id
struct IdInfo {
    i32 binding = -1, set = -1, location = -1, builtin = -1;
    u32 array_stride = 0;
    bool block = false, buffer_block = false, flat = false;
    std::string user_semantic;
};
struct MemberInfo { std::string name; u32 offset = 0, matrix_stride = 0; bool has_offset = false, row_major = false, non_writable = false; };
struct Access { u32 var = 0; std::vector<u32> chain; };
struct Variable { u32 id, type, storage; };

struct Module {
    std::vector<Type> types;
    std::unordered_map<u32, std::vector<u32>> struct_members;
    std::unordered_map<u32, std::string> names;
    std::unordered_map<u32, IdInfo> deco;
    std::unordered_map<u32, std::vector<MemberInfo>> members;
    std::unordered_map<u32, u32> constants;
    std::vector<Variable> variables;
    std::vector<u32> interface_ids;
    std::unordered_map<u32, Access> pointers;   // pointer id -> root variable and constant index chain
    std::unordered_map<u32, u32> image_values;  // loaded image id -> its variable
    std::vector<Access> reads;
    std::unordered_set<u32> written, used;

    const Type& type(u32 id) const {
        static const Type none{};
        return id < types.size() ? types[id] : none;
    }
    const IdInfo* info(u32 id) const {
        const auto it = deco.find(id);
        return it == deco.end() ? nullptr : &it->second;
    }
    std::string name(u32 id) const {
        const auto it = names.find(id);
        return it == names.end() ? std::string{} : it->second;
    }
};

Result<Reflection> refuse(std::string why) {
    return std::vector<Diagnostic>{{Severity::Blocking, "QSH.SPV.DECODE",
                                    "SPIR-V module refused: " + why + "; the module is truncated, corrupt or not SPIR-V",
                                    "spv_reflect", std::nullopt}};
}

bool read_string(std::span<const u32> o, std::size_t at, std::string& out) {
    out.clear();
    for (; at < o.size(); ++at)
        for (int i = 0; i < 4; ++i) {
            const char ch = static_cast<char>((o[at] >> (8 * i)) & 0xFFu);
            if (ch == 0) return true;
            out.push_back(ch);
        }
    return false;
}

void note_read(Module& m, u32 pointer) {
    const auto it = m.pointers.find(pointer);
    if (it == m.pointers.end()) return;
    m.reads.push_back(it->second);
    m.used.insert(it->second.var);
}

void note_write(Module& m, u32 pointer) {
    const auto it = m.pointers.find(pointer);
    if (it == m.pointers.end()) return;
    m.written.insert(it->second.var);
    m.used.insert(it->second.var);
}

void access_chain(Module& m, u32 result, u32 base, std::span<const u32> indices, bool element_operand) {
    const auto it = m.pointers.find(base);
    if (it == m.pointers.end()) return;
    Access a = it->second;
    if (element_operand && !a.chain.empty()) a.chain.back() = kWild;
    for (const u32 index : indices) {
        const auto c = m.constants.find(index);
        a.chain.push_back(c == m.constants.end() ? kWild : c->second);
    }
    m.used.insert(a.var);
    m.pointers[result] = std::move(a);
}

// One instruction. Returns an error text, empty when the instruction is acceptable.
std::string decode(Module& m, Reflection& r, bool& have_entry, u32 code, std::span<const u32> o) {
    const u32 bound = static_cast<u32>(m.types.size());
    auto need = [&](std::size_t n) { return o.size() >= n; };
    auto short_operands = [code] { return "opcode " + std::to_string(code) + " has too few operands"; };
    switch (code) {
    case op::Capability:
        if (!need(1)) return short_operands();
        r.capabilities.push_back(o[0]);
        return {};
    case op::EntryPoint: {
        if (!need(3)) return short_operands();
        std::string name;
        if (!read_string(o, 2, name)) return "OpEntryPoint name is not terminated";
        if (have_entry) return {};
        have_entry = true;
        r.stage = o[0] == 0 ? Stage::Vertex : o[0] == 4 ? Stage::Fragment : Stage::Other;
        r.entry = name;
        const std::size_t first_interface = 2 + (name.size() + 4) / 4;
        for (std::size_t i = first_interface; i < o.size(); ++i) m.interface_ids.push_back(o[i]);
        return {};
    }
    case op::Name: {
        if (!need(2)) return short_operands();
        std::string name;
        if (!read_string(o, 1, name)) return "OpName string is not terminated";
        m.names[o[0]] = std::move(name);
        return {};
    }
    case op::MemberName: {
        if (!need(3)) return short_operands();
        if (o[1] >= kMaxMemberIndex) return "OpMemberName member index out of range";
        std::string name;
        if (!read_string(o, 2, name)) return "OpMemberName string is not terminated";
        auto& infos = m.members[o[0]];
        if (infos.size() <= o[1]) infos.resize(o[1] + 1);
        infos[o[1]].name = std::move(name);
        return {};
    }
    case op::Decorate: {
        if (!need(2)) return short_operands();
        IdInfo& d = m.deco[o[0]];
        const bool value = need(3);
        const i32 v = value ? static_cast<i32>(o[2]) : -1;
        switch (o[1]) {
        case deco::Block: d.block = true; break;
        case deco::BufferBlock: d.buffer_block = true; break;
        case deco::Flat: d.flat = true; break;
        case deco::Binding: d.binding = v; break;
        case deco::DescriptorSet: d.set = v; break;
        case deco::Location: d.location = v; break;
        case deco::BuiltIn: d.builtin = v; break;
        case deco::ArrayStride: d.array_stride = value ? o[2] : 0; break;
        default: break;
        }
        return {};
    }
    case op::DecorateString: {
        if (!need(3)) return short_operands();
        std::string text;
        if (!read_string(o, 2, text)) return "OpDecorateString string is not terminated";
        if (o[1] == deco::UserSemantic) m.deco[o[0]].user_semantic = std::move(text);
        return {};
    }
    case op::MemberDecorate: {
        if (!need(3)) return short_operands();
        if (o[1] >= kMaxMemberIndex) return "OpMemberDecorate member index out of range";
        auto& infos = m.members[o[0]];
        if (infos.size() <= o[1]) infos.resize(o[1] + 1);
        MemberInfo& mi = infos[o[1]];
        if (o[2] == deco::Offset && need(4)) { mi.offset = o[3]; mi.has_offset = true; }
        else if (o[2] == deco::MatrixStride && need(4)) mi.matrix_stride = o[3];
        else if (o[2] == deco::RowMajor) mi.row_major = true;
        else if (o[2] == deco::NonWritable) mi.non_writable = true;
        return {};
    }
    case op::TypeBool: case op::TypeSampler:
    case op::TypeInt: case op::TypeFloat: case op::TypeVector: case op::TypeMatrix: case op::TypeImage:
    case op::TypeSampledImage: case op::TypeArray: case op::TypeRuntimeArray: case op::TypePointer: {
        const std::size_t want = code == op::TypeImage ? 8
                               : (code == op::TypeBool || code == op::TypeSampler) ? 1
                               : (code == op::TypeFloat || code == op::TypeSampledImage || code == op::TypeRuntimeArray) ? 2 : 3;
        if (!need(want)) return short_operands();
        if (o[0] >= bound) return "type id " + std::to_string(o[0]) + " is not below the id bound";
        Type& t = m.types[o[0]];
        t.op = code;
        if (code == op::TypeImage) { t.a = o[2]; t.b = o[4]; t.c = o[6]; }   // Dim, Arrayed, Sampled
        else {
            if (want > 1) t.a = o[1];
            if (want > 2) t.b = o[2];
        }
        return {};
    }
    case op::TypeStruct:
        if (!need(1)) return short_operands();
        if (o[0] >= bound) return "struct id " + std::to_string(o[0]) + " is not below the id bound";
        m.types[o[0]].op = code;
        m.struct_members[o[0]].assign(o.begin() + 1, o.end());
        return {};
    case op::Constant:
        if (!need(3)) return short_operands();
        m.constants[o[1]] = o[2];
        return {};
    case op::Variable:
        if (!need(3)) return short_operands();
        if (o[2] == storage::Function) return {};
        m.variables.push_back({o[1], o[0], o[2]});
        m.pointers[o[1]] = Access{o[1], {}};
        return {};
    case op::AccessChain: case op::InBoundsAccessChain:
        if (!need(3)) return short_operands();
        access_chain(m, o[1], o[2], o.subspan(3), false);
        return {};
    case op::PtrAccessChain: case op::InBoundsPtrAccessChain:
        if (!need(4)) return short_operands();
        access_chain(m, o[1], o[2], o.subspan(4), true);
        return {};
    case op::Load: {
        if (!need(3)) return short_operands();
        note_read(m, o[2]);
        const auto it = m.pointers.find(o[2]);
        if (it != m.pointers.end()) m.image_values[o[1]] = it->second.var;
        return {};
    }
    case op::Store:
        if (!need(2)) return short_operands();
        note_write(m, o[0]);
        return {};
    case op::CopyMemory: case op::CopyMemorySized:
        if (!need(2)) return short_operands();
        note_read(m, o[1]);
        note_write(m, o[0]);
        return {};
    case op::CopyObject: case op::SampledImage: {
        if (!need(3)) return short_operands();
        if (const auto p = m.pointers.find(o[2]); p != m.pointers.end()) {
            Access alias = p->second;
            m.pointers[o[1]] = std::move(alias);
        }
        if (const auto v = m.image_values.find(o[2]); v != m.image_values.end()) m.image_values[o[1]] = v->second;
        return {};
    }
    case op::ImageTexelPointer:
        if (!need(3)) return short_operands();
        if (const auto p = m.pointers.find(o[2]); p != m.pointers.end()) {
            Access alias = p->second;
            m.used.insert(alias.var);
            m.pointers[o[1]] = std::move(alias);
        }
        return {};
    case op::ImageWrite:
        if (!need(1)) return short_operands();
        if (const auto v = m.image_values.find(o[0]); v != m.image_values.end()) m.written.insert(v->second);
        return {};
    case op::AtomicLoad:
        if (!need(3)) return short_operands();
        note_read(m, o[2]);
        return {};
    case op::AtomicStore:
        if (!need(1)) return short_operands();
        note_write(m, o[0]);
        return {};
    case op::FunctionCall:
        if (!need(3)) return short_operands();
        for (std::size_t i = 3; i < o.size(); ++i) {   // a callee may read or write through any pointer argument
            note_read(m, o[i]);
            note_write(m, o[i]);
        }
        return {};
    case op::ArrayLength:
        if (!need(3)) return short_operands();
        if (const auto p = m.pointers.find(o[2]); p != m.pointers.end()) m.used.insert(p->second.var);
        return {};
    default:
        if (code >= op::AtomicFirstRmw && code <= op::AtomicLastRmw) {
            if (!need(3)) return short_operands();
            note_read(m, o[2]);
            note_write(m, o[2]);
        }
        return {};
    }
}

Scalar scalar_of(const Type& t) {
    if (t.op == op::TypeFloat) return t.a == 32 ? Scalar::F32 : t.a == 16 ? Scalar::F16 : Scalar::Other;
    if (t.op == op::TypeInt) return t.a != 32 ? Scalar::Other : t.b ? Scalar::I32 : Scalar::U32;
    if (t.op == op::TypeBool) return Scalar::Bool;
    return Scalar::Other;
}

bool packable(Scalar s) { return s == Scalar::F32 || s == Scalar::I32 || s == Scalar::U32 || s == Scalar::Bool; }

class Flattener {
public:
    Flattener(const Module& m, std::vector<Leaf>& out) : m_(m), out_(out) {}

    bool members(u32 struct_id, std::vector<u32>& chain, const std::string& prefix, u32 base, int depth) {
        if (depth > kMaxDepth) return false;
        const auto list = m_.struct_members.find(struct_id);
        if (list == m_.struct_members.end()) return false;
        const auto found = m_.members.find(struct_id);
        static const std::vector<MemberInfo> none;
        const auto& infos = found == m_.members.end() ? none : found->second;
        for (u32 k = 0; k < list->second.size(); ++k) {
            if (k >= infos.size() || !infos[k].has_offset) return false;
            const MemberInfo& mi = infos[k];
            chain.push_back(k);
            const bool ok = node(list->second[k], chain, prefix + (mi.name.empty() ? "_m" + std::to_string(k) : mi.name),
                                 base + mi.offset, mi, depth + 1);
            chain.pop_back();
            if (!ok) return false;
        }
        return true;
    }

private:
    bool node(u32 type_id, std::vector<u32>& chain, const std::string& path, u32 offset, const MemberInfo& mi, int depth) {
        if (depth > kMaxDepth) return false;
        const Type& t = m_.type(type_id);
        if (t.op == op::TypeStruct) return members(type_id, chain, path + ".", offset, depth);
        if (t.op == op::TypeRuntimeArray) return false;
        if (t.op != op::TypeArray) return leaf(type_id, chain, path, offset, mi, 0);
        const auto len = m_.constants.find(t.b);
        const IdInfo* d = m_.info(type_id);
        if (len == m_.constants.end() || len->second == 0 || !d || d->array_stride == 0) return false;
        const u32 elem_op = m_.type(t.a).op;
        if (elem_op != op::TypeStruct && elem_op != op::TypeArray) return leaf(t.a, chain, path, offset, mi, len->second);
        for (u32 e = 0; e < len->second; ++e) {
            if (out_.size() > kMaxLeaves) return false;
            chain.push_back(e);
            const bool ok = node(t.a, chain, path + "[" + std::to_string(e) + "]", offset + e * d->array_stride, mi, depth + 1);
            chain.pop_back();
            if (!ok) return false;
        }
        return true;
    }

    bool leaf(u32 type_id, const std::vector<u32>& chain, const std::string& path, u32 offset, const MemberInfo& mi, u32 array_len) {
        if (out_.size() >= kMaxLeaves) return false;
        const Type& t = m_.type(type_id);
        Leaf l{};
        l.rows = 1;
        l.cols = 1;
        if (t.op == op::TypeVector) {
            l.scalar = scalar_of(m_.type(t.a));
            l.rows = static_cast<u8>(std::min<u32>(t.b, 255));
        } else if (t.op == op::TypeMatrix) {
            const Type& column = m_.type(t.a);
            if (column.op != op::TypeVector) return false;
            l.scalar = scalar_of(m_.type(column.a));
            l.rows = static_cast<u8>(std::min<u32>(column.b, 255));
            l.cols = static_cast<u8>(std::min<u32>(t.b, 255));
            l.row_major = mi.row_major;
            l.matrix_stride = mi.matrix_stride;
        } else {
            l.scalar = scalar_of(t);
        }
        if (!packable(l.scalar) || l.rows == 0 || l.rows > 4 || l.cols == 0 || l.cols > 4) return false;
        l.path = path;
        l.index_chain = chain;
        l.key = mi.name.rfind("_pad", 0) == 0 ? 0 : static_cast<u64>(rad_hash(path));
        l.spv_offset = offset;
        l.array_len = array_len;
        out_.push_back(std::move(l));
        return true;
    }

    const Module& m_;
    std::vector<Leaf>& out_;
};

bool chain_less(const Access& x, const Access& y) { return x.var != y.var ? x.var < y.var : x.chain < y.chain; }
bool chain_equal(const Access& x, const Access& y) { return x.var == y.var && x.chain == y.chain; }

bool reaches(const std::vector<u32>& access, const std::vector<u32>& leaf) {
    const std::size_t n = std::min(access.size(), leaf.size());
    for (std::size_t i = 0; i < n; ++i)
        if (access[i] != kWild && access[i] != leaf[i]) return false;
    return true;
}

std::string strip_suffix(std::string s, std::string_view suffix) {
    if (s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0) s.resize(s.size() - suffix.size());
    return s;
}

std::string interface_name(std::string s) {
    for (const std::string_view prefix : {"in.var.", "out.var.", "in_var_", "out_var_"})
        if (s.rfind(prefix, 0) == 0) return s.substr(prefix.size());
    return s;
}

std::string builtin_semantic(i32 builtin) {
    switch (builtin) {
    case 0: case 15: return "SV_Position";
    case 1: return "PSIZE";
    case 3: return "SV_ClipDistance";
    case 4: return "SV_CullDistance";
    case 7: return "SV_PrimitiveID";
    case 9: return "SV_RenderTargetArrayIndex";
    case 10: return "SV_ViewportArrayIndex";
    case 17: return "SV_IsFrontFace";
    case 18: return "SV_SampleIndex";
    case 20: return "SV_Coverage";
    case 22: return "SV_Depth";
    case 42: return "SV_VertexID";
    case 43: return "SV_InstanceID";
    case 4440: return "SV_ViewID";
    default: return "BuiltIn" + std::to_string(builtin);
    }
}

Interface make_interface(const Module& m, const Variable& v) {
    Interface it{};
    it.var_id = v.id;
    const IdInfo* d = m.info(v.id);
    it.location = d ? d->location : -1;
    it.builtin = d ? d->builtin : -1;
    it.flat = d && d->flat;
    it.used = m.used.count(v.id) != 0;
    it.semantic = it.builtin >= 0 ? builtin_semantic(it.builtin)
                : d && !d->user_semantic.empty() ? d->user_semantic
                : interface_name(m.name(v.id));
    u32 t = m.type(v.type).b;
    u32 count = 1;
    while (m.type(t).op == op::TypeArray) {
        const auto len = m.constants.find(m.type(t).b);
        count *= len == m.constants.end() ? 1 : len->second;
        t = m.type(t).a;
    }
    const Type& ty = m.type(t);
    u32 components = 0;
    if (ty.op == op::TypeVector) { it.scalar = scalar_of(m.type(ty.a)); components = ty.b; }
    else if (ty.op == op::TypeMatrix) { it.scalar = scalar_of(m.type(m.type(ty.a).a)); components = ty.b * m.type(ty.a).b; }
    else if (ty.op == op::TypeStruct) { it.scalar = Scalar::Other; }
    else { it.scalar = scalar_of(ty); components = 1; }
    it.components = static_cast<u8>(std::min<u32>(components * count, 255));
    return it;
}

void classify(const Module& m, const Variable& v, Resource& res) {
    const u32 pointee = m.type(v.type).b;
    const Type& t = m.type(pointee);
    res.kind = ResKind::Unsupported;
    if (v.storage == storage::UniformConstant) {
        const Type& image = t.op == op::TypeSampledImage ? m.type(t.a) : t;
        if (image.op == op::TypeImage) {
            res.image_dim = static_cast<u8>(std::min<u32>(image.a, 255));
            res.image_arrayed = image.b != 0;
            if (image.c != 2) res.kind = ResKind::Texture;   // Sampled 2 is a storage image
        } else if (t.op == op::TypeSampler) {
            res.kind = ResKind::Sampler;
        }
        return;
    }
    if (t.op != op::TypeStruct || (v.storage != storage::Uniform && v.storage != storage::StorageBuffer)) return;
    const IdInfo* d = m.info(pointee);
    res.block_type = pointee;
    res.block_struct = m.name(pointee);
    const auto list = m.struct_members.find(pointee);
    const auto infos = m.members.find(pointee);
    const std::size_t count = list == m.struct_members.end() ? 0 : list->second.size();
    res.non_writable = count > 0 && infos != m.members.end() && infos->second.size() >= count &&
                       std::all_of(infos->second.begin(), infos->second.begin() + static_cast<std::ptrdiff_t>(count),
                                   [](const MemberInfo& mi) { return mi.non_writable; });
    if (!d) return;
    if (v.storage == storage::Uniform && d->block) {
        // DXC wraps the declared struct in a one-member block ("perframecb_decl"); paths start inside it.
        std::vector<u32> chain;
        u32 root = pointee, base = 0;
        if (count == 1 && infos != m.members.end() && !infos->second.empty() && infos->second[0].has_offset &&
            infos->second[0].name.ends_with("_decl") && m.type(list->second[0]).op == op::TypeStruct) {
            chain.push_back(0);
            root = list->second[0];
            base = infos->second[0].offset;
        }
        if (Flattener(m, res.leaves).members(root, chain, "", base, 0)) res.kind = ResKind::CBuffer;
        else res.leaves.clear();
    } else if ((v.storage == storage::Uniform && d->buffer_block) || (v.storage == storage::StorageBuffer && d->block)) {
        res.kind = ResKind::StorageBuffer;
    }
}

u32 align16(u32 v) { return (v + 15u) & ~15u; }

u64 element_positions(std::string_view path) {
    u64 bits = 0;
    u32 k = 0;
    std::size_t i = 0;
    while (i < path.size() && k < 64) {
        if (path[i] == '[') {
            bits |= 1ull << k++;
            i = path.find(']', i);
            if (i == std::string_view::npos) break;
            ++i;
        } else if (path[i] == '.') {
            ++i;
        } else {
            ++k;
            while (i < path.size() && path[i] != '.' && path[i] != '[') ++i;
        }
    }
    return bits;
}

// Leaves arrive in tree order (reflect's flattening), so each struct, array or element is a contiguous run of leaves
// sharing an index_chain prefix. Element runs are told apart from member runs by the "[i]" segments of the path.
class Packer {
public:
    Packer(std::vector<Leaf>& leaves, const PackRules& rules) : leaves_(leaves), rules_(rules) {
        elements_.reserve(leaves.size());
        for (const Leaf& l : leaves) elements_.push_back(element_positions(l.path));
    }

    u32 members(std::size_t b, std::size_t e, std::size_t depth, u32 cursor) {
        while (b < e) {
            const std::size_t g = run_end(b, e, depth);
            cursor = node(b, g, depth + 1, cursor);
            b = g;
        }
        return cursor;
    }

private:
    u32 index(std::size_t leaf, std::size_t depth) const {
        const auto& chain = leaves_[leaf].index_chain;
        return depth < chain.size() ? chain[depth] : kWild;
    }

    std::size_t run_end(std::size_t b, std::size_t e, std::size_t depth) const {
        std::size_t g = b + 1;
        while (g < e && index(g, depth) == index(b, depth) && index(b, depth) != kWild) ++g;
        return g;
    }

    u32 node(std::size_t b, std::size_t e, std::size_t depth, u32 cursor) {
        if (leaves_[b].index_chain.size() <= depth) return place(leaves_[b], cursor);
        const u32 start = align16(cursor);
        u32 end = start;
        if (depth < 64 && (elements_[b] >> depth & 1)) {
            const std::size_t first = run_end(b, e, depth);
            const u32 stride = align16(node(b, first, depth + 1, 0));
            while (b < e) {
                const std::size_t g = run_end(b, e, depth);
                end = node(b, g, depth + 1, start + index(b, depth) * stride);
                b = g;
            }
        } else {
            end = members(b, e, depth, start);
        }
        return rules_.tail_packing ? end : align16(end);
    }

    u32 place(Leaf& l, u32 cursor) const {
        const u32 rows = std::max<u32>(l.rows, 1), cols = std::max<u32>(l.cols, 1);
        const bool matrix = cols >= 2;
        const u32 element = matrix ? ((l.row_major ? rows : cols) - 1) * 16 + (l.row_major ? cols : rows) * 4 : rows * 4;
        u32 start = cursor;
        if (matrix || l.array_len > 0 || start % 16 + element > 16) start = align16(cursor);
        l.hlsl_offset = start;
        l.array_stride_hlsl = l.array_len ? align16(element) : 0;
        l.size = l.array_len ? (l.array_len - 1) * l.array_stride_hlsl + element : element;
        const u32 end = start + l.size;
        return rules_.tail_packing || l.array_len == 0 ? end : align16(end);
    }

    std::vector<Leaf>& leaves_;
    const PackRules& rules_;
    std::vector<u64> elements_;
};

}  // namespace

void pack_hlsl(Resource& cbuffer) { pack_hlsl(cbuffer, PackRules{}); }

void pack_hlsl(Resource& cbuffer, const PackRules& rules) {
    cbuffer.hlsl_size = cbuffer.leaves.empty() ? 0 : align16(Packer(cbuffer.leaves, rules).members(0, cbuffer.leaves.size(), 0, 0));
}

Result<Reflection> reflect(std::span<const u32> w) {
    if (w.size() < 5) return refuse("shorter than the 5-word header");
    if (w[0] != kMagic) return refuse("wrong magic word");
    if (w[3] == 0 || w[3] > kMaxBound) return refuse("id bound " + std::to_string(w[3]) + " is out of range");
    Module m;
    m.types.resize(w[3]);
    Reflection r{};
    r.stage = Stage::Other;
    bool have_entry = false;
    std::size_t i = 5;
    while (i < w.size()) {
        const u32 count = w[i] >> 16, code = w[i] & 0xFFFFu;
        if (count == 0) return refuse("word " + std::to_string(i) + " has a zero word count");
        if (i + count > w.size()) return refuse("the instruction at word " + std::to_string(i) + " overruns the module end");
        const std::string error = decode(m, r, have_entry, code, w.subspan(i + 1, count - 1));
        if (!error.empty()) return refuse("word " + std::to_string(i) + ": " + error);
        i += count;
    }
    r.closed = i == w.size();
    if (!have_entry) return refuse("no OpEntryPoint");

    std::sort(m.reads.begin(), m.reads.end(), chain_less);
    m.reads.erase(std::unique(m.reads.begin(), m.reads.end(), chain_equal), m.reads.end());
    const std::unordered_set<u32> interface_ids(m.interface_ids.begin(), m.interface_ids.end());

    for (const Variable& v : m.variables) {
        if (v.storage == storage::Input || v.storage == storage::Output) {
            if (interface_ids.count(v.id)) (v.storage == storage::Input ? r.inputs : r.outputs).push_back(make_interface(m, v));
            continue;
        }
        if (v.storage != storage::UniformConstant && v.storage != storage::Uniform && v.storage != storage::StorageBuffer &&
            v.storage != storage::PushConstant)
            continue;
        Resource res{};
        res.var_id = v.id;
        res.name = strip_suffix(m.name(v.id), "_decl");
        const IdInfo* d = m.info(v.id);
        res.set = d && d->set >= 0 ? static_cast<u32>(d->set) : kUndecorated;
        res.binding = d && d->binding >= 0 ? static_cast<u32>(d->binding) : kUndecorated;
        res.written = m.written.count(v.id) != 0;
        classify(m, v, res);
        // The engine's declaration macros append these to the logical name that 6.1 and the shader inputs use.
        if (res.kind == ResKind::CBuffer) res.name = strip_suffix(std::move(res.name), "_cb");
        if (res.kind == ResKind::Sampler) res.name = strip_suffix(std::move(res.name), "_sampler");
        res.name_key = static_cast<u64>(rad_hash(res.name));

        Access probe{v.id, {}};
        const auto first = std::lower_bound(m.reads.begin(), m.reads.end(), probe, chain_less);
        const auto last = std::find_if(first, m.reads.end(), [&](const Access& a) { return a.var != v.id; });
        res.read = first != last;
        for (auto a = first; a != last; ++a)
            for (Leaf& l : res.leaves)
                if (!l.read && reaches(a->chain, l.index_chain)) l.read = true;
        if (res.kind == ResKind::CBuffer) pack_hlsl(res);
        r.resources.push_back(std::move(res));
    }
    return r;
}

}  // namespace echo::quest::spv
