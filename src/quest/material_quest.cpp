#include <echo/foundation/primitives.hpp>
#include <echo/quest/material_quest.hpp>

#include <echo/codecs/material_resource.hpp>
#include <echo/quest/keys.hpp>
#include <echo/quest/quest_source.hpp>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>

namespace echo::quest {
namespace {

constexpr u32 kSpirvMagic = 0x07230203u;
constexpr u32 kOpName = 5, kOpMemberName = 6, kOpTypeInt = 21, kOpTypeFloat = 22, kOpTypeVector = 23, kOpTypeMatrix = 24,
              kOpTypeArray = 28, kOpTypeStruct = 30, kOpConstant = 43, kOpFunction = 54, kOpMemberDecorate = 72;
constexpr u32 kDecorationOffset = 35;
constexpr int kMaxNesting = 16;

Diagnostic refusal(const char* code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = code;
    d.message = std::move(message);
    d.subject = "CGMaterialResourceAndroid";
    return d;
}

template <class T>
Result<T> refused(const char* code, std::string message) {
    return Result<T>(std::vector<Diagnostic>{refusal(code, std::move(message))});
}

u32 word(std::span<const u8> b, std::size_t at) {
    u32 v;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

std::string literal(std::span<const u8> b, std::size_t from, std::size_t end) {
    std::string s;
    for (std::size_t i = from; i < end && b[i] != 0; ++i) s.push_back(static_cast<char>(b[i]));
    return s;
}

struct Module {
    std::unordered_map<u32, std::string>                  names;
    std::unordered_map<u32, std::map<u32, std::string>>   member_names;
    std::unordered_map<u32, std::map<u32, u32>>           member_offsets;
    std::unordered_map<u32, std::vector<u32>>             struct_members;
    std::unordered_map<u32, u32>                          scalar_bytes;
    std::unordered_map<u32, std::pair<u32, u32>>          vectors;    // id -> (component type, count); matrices too
    std::unordered_map<u32, std::pair<u32, u32>>          arrays;     // id -> (element type, length constant id)
    std::unordered_map<u32, u32>                          constants;
};

// Types and decorations precede the first OpFunction, so the walk stops there.
Module read_module(std::span<const u8> b, std::size_t start) {
    Module m;
    std::size_t p = start + 20;
    while (p + 4 <= b.size()) {
        const u32 w = word(b, p), op = w & 0xFFFFu, count = w >> 16;
        if (count == 0 || p + 4ull * count > b.size() || op == kOpFunction) break;
        const std::size_t end = p + 4ull * count;
        if (op == kOpName && count >= 3) m.names[word(b, p + 4)] = literal(b, p + 8, end);
        else if (op == kOpMemberName && count >= 4) m.member_names[word(b, p + 4)][word(b, p + 8)] = literal(b, p + 12, end);
        else if (op == kOpMemberDecorate && count >= 5 && word(b, p + 12) == kDecorationOffset)
            m.member_offsets[word(b, p + 4)][word(b, p + 8)] = word(b, p + 16);
        else if (op == kOpTypeStruct && count >= 2)
            for (std::size_t q = p + 8; q < end; q += 4) m.struct_members[word(b, p + 4)].push_back(word(b, q));
        else if ((op == kOpTypeInt || op == kOpTypeFloat) && count >= 3) m.scalar_bytes[word(b, p + 4)] = word(b, p + 8) / 8;
        else if ((op == kOpTypeVector || op == kOpTypeMatrix) && count >= 4) m.vectors[word(b, p + 4)] = {word(b, p + 8), word(b, p + 12)};
        else if (op == kOpTypeArray && count >= 4) m.arrays[word(b, p + 4)] = {word(b, p + 8), word(b, p + 12)};
        else if (op == kOpConstant && count >= 4) m.constants[word(b, p + 8)] = word(b, p + 12);
        p = end;
    }
    return m;
}

u32 register_align(u32 at) { return (at + 15) / 16 * 16; }

bool starts_register(const Module& m, u32 type) {
    if (m.scalar_bytes.count(type)) return false;
    const auto v = m.vectors.find(type);
    return v == m.vectors.end() || m.vectors.count(v->second.first);   // a struct, an array or a matrix
}

// HLSL cbuffer packing: a struct, array or matrix starts a new 16-byte register; a scalar or vector moves to
// the next register only when it would straddle one. Sizes are not rounded up, so what follows a struct or an
// array may pack into its last register.
std::optional<u32> hlsl_size(const Module& m, u32 type, int depth) {
    if (depth > kMaxNesting) return std::nullopt;
    if (const auto s = m.scalar_bytes.find(type); s != m.scalar_bytes.end()) return s->second;
    if (const auto v = m.vectors.find(type); v != m.vectors.end()) {
        const std::optional<u32> part = hlsl_size(m, v->second.first, depth + 1);
        if (!part || v->second.second == 0) return std::nullopt;
        if (m.vectors.count(v->second.first)) return (v->second.second - 1) * register_align(*part) + *part;   // matrix columns
        return *part * v->second.second;
    }
    if (const auto a = m.arrays.find(type); a != m.arrays.end()) {
        const auto length = m.constants.find(a->second.second);
        const std::optional<u32> element = hlsl_size(m, a->second.first, depth + 1);
        if (length == m.constants.end() || length->second == 0 || !element) return std::nullopt;
        return (length->second - 1) * register_align(*element) + *element;
    }
    if (const auto members = m.struct_members.find(type); members != m.struct_members.end()) {
        u32 cursor = 0;
        for (const u32 child : members->second) {
            const std::optional<u32> size = hlsl_size(m, child, depth + 1);
            if (!size) return std::nullopt;
            if (starts_register(m, child) || cursor % 16 + *size > 16) cursor = register_align(cursor);
            cursor += *size;
        }
        return cursor;
    }
    return std::nullopt;
}

struct Leaf {
    u64 key;
    u32 quest, pc;
};

// `packed` turns false on a member type with no packing rule; the Quest offsets are still listed.
void flatten(const Module& m, u32 id, u32 base, u32 pc_base, const std::string& prefix, int depth, bool& packed,
             std::vector<Leaf>& out) {
    const auto types = m.struct_members.find(id);
    const auto offsets = m.member_offsets.find(id);
    if (types == m.struct_members.end() || offsets == m.member_offsets.end() || depth > kMaxNesting) return;
    const auto names = m.member_names.find(id);
    u32 cursor = 0;
    for (u32 i = 0; i < types->second.size(); ++i) {
        const u32 child = types->second[i];
        const std::optional<u32> size = hlsl_size(m, child, 0);
        u32 pc_at = cursor;
        if (!size) packed = false;
        else {
            if (starts_register(m, child) || cursor % 16 + *size > 16) pc_at = register_align(cursor);
            cursor = pc_at + *size;
        }
        const auto off = offsets->second.find(i);
        if (off == offsets->second.end()) continue;
        std::string name = names != m.member_names.end() && names->second.count(i) ? names->second.at(i) : std::string();
        const std::string path = prefix + name;
        if (m.struct_members.count(child) && m.member_offsets.count(child))
            flatten(m, child, base + off->second, pc_base + pc_at, path + ".", depth + 1, packed, out);
        else
            out.push_back({rad_hash_seeded(~0ull, path), base + off->second, pc_base + pc_at});
    }
}

}  // namespace

std::ptrdiff_t QuestMaterialLayout::slot(u64 key) const noexcept {
    const auto it = std::lower_bound(members.begin(), members.end(), key,
                                     [](const std::pair<u64, u32>& m, u64 k) { return m.first < k; });
    return it != members.end() && it->first == key ? it - members.begin() : -1;
}

const u32* QuestMaterialLayout::find(u64 key) const noexcept {
    const std::ptrdiff_t i = slot(key);
    return i < 0 ? nullptr : &members[std::size_t(i)].second;
}

std::size_t add_shaderset_layouts(QuestMaterialLayouts& out, std::span<const u8> gpu) {
    std::size_t found = 0;
    for (std::size_t at = 0; at + 20 <= gpu.size(); at += 4) {
        if (word(gpu, at) != kSpirvMagic) continue;
        const Module m = read_module(gpu, at);
        for (const auto& [id, name] : m.names) {
            if (name != "SGMaterialParams") continue;
            std::vector<Leaf> leaves;
            bool packed = true;
            flatten(m, id, 0, 0, "", 0, packed, leaves);
            if (leaves.empty()) continue;
            std::sort(leaves.begin(), leaves.end(), [](const Leaf& a, const Leaf& b) { return a.key != b.key ? a.key < b.key : a.quest < b.quest; });
            QuestMaterialLayout layout;
            for (const Leaf& leaf : leaves) {
                layout.members.emplace_back(leaf.key, leaf.quest);
                if (packed) layout.pc.push_back(leaf.pc);
            }
            ++found;
            const bool seen = std::any_of(out.layouts.begin(), out.layouts.end(), [&](const QuestMaterialLayout& l) {
                return l.members == layout.members && l.pc == layout.pc;
            });
            if (!seen) out.layouts.push_back(std::move(layout));
        }
    }
    return found;
}

Result<QuestMaterialLayouts> load_quest_material_layouts(const std::filesystem::path& dir) {
    for (const auto& part : dir)
        if (echo::path_utf8(part).rfind("CGMaterialResource", 0) == 0)
            return refused<QuestMaterialLayouts>("QUEST.MATERIAL.ISOLATION",
                                                 "layouts must come from shaderset streams, not from " + echo::path_utf8(part));
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec))
        if (e.path().extension() == ".bin") files.push_back(e.path());
    if (ec || files.empty())
        return refused<QuestMaterialLayouts>("QUEST.MATERIAL.NO_SHADERSETS", "no shaderset streams in " + echo::path_utf8(dir));
    std::sort(files.begin(), files.end());
    QuestMaterialLayouts layouts;
    for (const auto& f : files) {
        std::ifstream in(f, std::ios::binary);
        const std::vector<u8> bytes{std::istreambuf_iterator<char>(in), {}};
        add_shaderset_layouts(layouts, bytes);
    }
    return layouts;
}

QuestMaterialLayouts load_quest_material_layouts(const QuestSource& source) {
    const u64 gpu_type = static_cast<u64>(rad_hash("CGShaderSetResourceWin10gpu"));
    QuestMaterialLayouts layouts;
    for (const AndroidKey key : source.keys()) {
        const std::optional<Win10Key> pc = to_win10(key);
        if (!pc || pc->type != gpu_type) continue;
        const Result<std::vector<u8>> bytes = source.read(key);
        if (bytes.ok()) add_shaderset_layouts(layouts, bytes.value());
    }
    return layouts;
}

Result<QuestMaterial> transform_material(std::span<const u8> pc, const QuestMaterialLayouts& layouts,
                                         const QuestMaterialRules& rules) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(pc.begin(), pc.end()), error))
        return refused<QuestMaterial>("QUEST.MATERIAL.DECODE", error);
    codecs::MaterialResource res = reader.resource();

    QuestMaterial out;
    std::vector<std::size_t> props;   // indices of valid handles, in PC blob order
    for (std::size_t i = 0; i < res.prop_handles.size(); ++i)
        if (res.prop_handles[i].second.valid()) props.push_back(i);
    out.keys_total = props.size();
    if (props.empty() || !rules.relayout) {
        out.bytes = codecs::encode_material_resource(res);
        return out;
    }
    std::sort(props.begin(), props.end(), [&](std::size_t a, std::size_t b) {
        const auto &x = res.prop_handles[a], &y = res.prop_handles[b];
        return x.second.offset != y.second.offset ? x.second.offset < y.second.offset : x.first < y.first;
    });

    struct Candidate { std::size_t index, named, extras; };
    std::vector<Candidate> ranked;
    for (std::size_t l = 0; l < layouts.layouts.size(); ++l) {
        std::size_t named = 0;
        for (const std::size_t i : props) named += layouts.layouts[l].find(res.prop_handles[i].first) != nullptr;
        if (named) ranked.push_back({l, named, layouts.layouts[l].members.size() - named});
    }
    if (ranked.empty())
        return refused<QuestMaterial>("QUEST.MATERIAL.NO_LAYOUT", "no Quest shader names any of its properties");
    std::stable_sort(ranked.begin(), ranked.end(), [&](const Candidate& a, const Candidate& b) {
        if (a.named != b.named) return a.named > b.named;
        return rules.fewest_extras && a.extras < b.extras;
    });

    // The first best-covering layout whose offsets keep the PC order and never move a property back.
    std::vector<u32> moved(res.prop_handles.size());
    const Candidate* chosen = nullptr;
    for (const Candidate& c : ranked) {
        if (c.named != ranked.front().named) break;
        const QuestMaterialLayout& layout = layouts.layouts[c.index];
        i64 shift = 0, last = -1;
        bool ordered = true;
        for (const std::size_t i : props) {
            const u32 from = res.prop_handles[i].second.offset;
            if (const u32* to = layout.find(res.prop_handles[i].first)) shift = i64(*to) - from;
            else if (!rules.shift_carry) shift = 0;
            const i64 at = i64(from) + shift;
            if (shift < 0 || at < last) ordered = false;
            last = at;
            moved[i] = static_cast<u32>(at);
        }
        if (ordered) {
            chosen = &c;
            break;
        }
    }
    if (!chosen)
        return refused<QuestMaterial>("QUEST.MATERIAL.NO_LAYOUT", "every covering Quest layout reorders its properties");

    const std::size_t pc_bytes = res.properties.size() * 4;
    std::size_t end = 0;
    for (const std::size_t i : props) end = (std::max)(end, std::size_t(moved[i]) + res.prop_handles[i].second.size);
    if (!rules.blob_end) end = (end + 15) / 16 * 16;
    std::vector<u32> blob(end / 4, 0);
    for (const std::size_t i : props) {
        const auto& h = res.prop_handles[i].second;
        if (std::size_t(h.offset) + h.size > pc_bytes || std::size_t(moved[i]) + h.size > blob.size() * 4)
            return refused<QuestMaterial>("QUEST.MATERIAL.DECODE", "a property runs past the constant blob");
        std::memcpy(reinterpret_cast<u8*>(blob.data()) + moved[i],
                    reinterpret_cast<const u8*>(res.properties.data()) + h.offset, h.size);
    }
    for (const std::size_t i : props) res.prop_handles[i].second.offset = moved[i];
    const u64 spare = res.desc[0].capacity - res.desc[0].count;
    res.properties = std::move(blob);
    res.desc[0].count = res.properties.size() * 4;
    res.desc[0].capacity = res.desc[0].count + (rules.capacity_delta ? spare : 0);
    res.desc[0].size = res.desc[0].capacity;

    out.bytes = codecs::encode_material_resource(res);
    out.layout = chosen->index;
    out.keys_named = chosen->named;
    return out;
}

}  // namespace echo::quest

namespace echo::quest {

Result<QuestMaterial> inverse_material(std::span<const u8> quest, const QuestMaterialLayouts& layouts, const QuestMaterialRules& rules) {
    codecs::MaterialReader reader;
    std::string error;
    if (!reader.decode(std::vector<u8>(quest.begin(), quest.end()), error))
        return refused<QuestMaterial>("QUEST.MATERIAL.DECODE", error);
    codecs::MaterialResource res = reader.resource();
    QuestMaterial out;
    std::vector<std::size_t> props;
    for (std::size_t i = 0; i < res.prop_handles.size(); ++i)
        if (res.prop_handles[i].second.valid()) props.push_back(i);
    out.keys_total = props.size();
    if (props.empty() || !rules.relayout) {
        out.bytes = codecs::encode_material_resource(res);
        return out;
    }
    std::sort(props.begin(), props.end(), [&](std::size_t a, std::size_t b) {
        const auto &x = res.prop_handles[a], &y = res.prop_handles[b];
        return x.second.offset != y.second.offset ? x.second.offset < y.second.offset : x.first < y.first;
    });
    // A layout places the material when every property it names sits at its Quest offset.
    struct Candidate { std::size_t index, named, extras; };
    std::vector<Candidate> ranked;
    for (std::size_t l = 0; l < layouts.layouts.size(); ++l) {
        const QuestMaterialLayout& layout = layouts.layouts[l];
        if (layout.pc.size() != layout.members.size()) continue;
        std::size_t named = 0;
        bool placed = true;
        for (const std::size_t i : props) {
            const u32* at = layout.find(res.prop_handles[i].first);
            if (!at) continue;
            if (*at != res.prop_handles[i].second.offset) placed = false;
            ++named;
        }
        if (placed && named) ranked.push_back({l, named, layout.members.size() - named});
    }
    if (ranked.empty())
        return refused<QuestMaterial>("QUEST.MATERIAL.NO_LAYOUT", "no Quest shader places its properties");
    std::stable_sort(ranked.begin(), ranked.end(), [&](const Candidate& a, const Candidate& b) {
        if (a.named != b.named) return a.named > b.named;
        return rules.fewest_extras && a.extras < b.extras;
    });
    std::vector<u32> moved(res.prop_handles.size());
    const Candidate* chosen = nullptr;
    for (const Candidate& c : ranked) {
        if (c.named != ranked.front().named) break;
        const QuestMaterialLayout& layout = layouts.layouts[c.index];
        i64 shift = 0, last = -1;
        bool ordered = true;
        for (const std::size_t i : props) {
            const u32 from = res.prop_handles[i].second.offset;
            if (const std::ptrdiff_t s = layout.slot(res.prop_handles[i].first); s >= 0) shift = i64(layout.pc[std::size_t(s)]) - from;
            else if (!rules.shift_carry) shift = 0;
            const i64 at = i64(from) + shift;
            if (shift > 0 || at < last) ordered = false;
            last = at;
            moved[i] = static_cast<u32>(at);
        }
        if (ordered) {
            chosen = &c;
            break;
        }
    }
    if (!chosen)
        return refused<QuestMaterial>("QUEST.MATERIAL.NO_LAYOUT", "every placing Quest layout reorders its properties under HLSL packing");
    const std::size_t quest_bytes = res.properties.size() * 4;
    std::size_t end = 0;
    for (const std::size_t i : props) end = (std::max)(end, std::size_t(moved[i]) + res.prop_handles[i].second.size);
    if (!rules.blob_end) end = (end + 15) / 16 * 16;
    std::vector<u32> blob((end + 3) / 4, 0);
    for (const std::size_t i : props) {
        const auto& h = res.prop_handles[i].second;
        if (std::size_t(h.offset) + h.size > quest_bytes || std::size_t(moved[i]) + h.size > blob.size() * 4)
            return refused<QuestMaterial>("QUEST.MATERIAL.DECODE", "a property runs past the constant blob");
        std::memcpy(reinterpret_cast<u8*>(blob.data()) + moved[i], reinterpret_cast<const u8*>(res.properties.data()) + h.offset, h.size);
    }
    for (const std::size_t i : props) res.prop_handles[i].second.offset = moved[i];
    const u64 spare = res.desc[0].capacity - res.desc[0].count;
    res.properties = std::move(blob);
    res.desc[0].count = res.properties.size() * 4;
    res.desc[0].capacity = res.desc[0].count + (rules.capacity_delta ? spare : 0);
    res.desc[0].size = res.desc[0].capacity;
    out.bytes = codecs::encode_material_resource(res);
    out.layout = chosen->index;
    out.keys_named = chosen->named;
    return out;
}

}  // namespace echo::quest
