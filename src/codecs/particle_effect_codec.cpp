#include <echo/codecs/particle_effect_codec.hpp>

#include <codec_bytes/rad_table.hpp>

#include <algorithm>
#include <cstring>
#include <string>

namespace echo::codecs {

namespace {

using codec_bytes::RadTableDesc;

constexpr std::size_t kDescBytes = 56;
constexpr std::size_t kBlobDescBytes = 32;
constexpr u32 kRowAlign = 8;
constexpr u32 kPointAlign = 4;
constexpr u32 kNone = 0xFFFFFFFFu;
constexpr std::array<u32, 5> kTableStride{8, 8, 8, 32, 40};
constexpr const char* kTableNames[5] = {"D1", "D2", "D3", "D4", "D5"};

constexpr std::array<FxIndexField, 4> kIndexFields{{
    {FxIndexField::Owner::Emitter, 392, 1, EffectTable::Graphs},
    {FxIndexField::Owner::Renderer, 16, 5, EffectTable::Textures},
    {FxIndexField::Owner::MeshLink, 36, 1, EffectTable::Meshes},
    {FxIndexField::Owner::Record, 8, 1, EffectTable::Inputs},
}};

template <class T>
Result<T> refuse(std::string code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Blocking;
    d.code = std::move(code);
    d.message = std::move(message);
    d.subject = "CGParticleEffectResourceWin10";
    return Result<T>(std::vector<Diagnostic>{std::move(d)});
}

u32 load32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return v;
}

u64 load64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    return v;
}

void store32(u8* p, u32 v) { std::memcpy(p, &v, 4); }
void store64(u8* p, u64 v) { std::memcpy(p, &v, 8); }

std::size_t table_align(const FxTableState& s, u64 count, u32 elem_align) {
    return count == 0 ? 1 : std::max(s.alignment, elem_align);
}

std::size_t blob_align(const FxBlob& b) { return b.bytes.empty() ? 1 : std::max<u32>(b.alignment, 1); }

class Walk {
public:
    explicit Walk(std::span<const u8> bytes, std::size_t at) : bytes_(bytes), at_(at) {}

    std::size_t at() const { return at_; }
    const std::string& code() const { return code_; }
    const std::string& why() const { return why_; }

    bool table(const u8* desc_bytes, u32 stride, u32 elem_align, FxTable& out, const std::string& where) {
        RadTableDesc d;
        std::memcpy(&d, desc_bytes, kDescBytes);
        if (!codec_bytes::desc_is_plausible(d)) return fail("PARTICLE.CODEC.DESC", where + " is not a table descriptor");
        u64 entry = stride;
        if (d.capacity != 0 && (!codec_bytes::entry_size_of(d, entry) || entry != stride))
            return fail("PARTICLE.CODEC.DESC", where + " rows are not " + std::to_string(stride) + " B");
        out.state = {d.alignment, d.grow_chunk, d.capacity};
        out.stride = stride;
        return payload(table_align(out.state, d.count, elem_align), d.count * stride, out.rows, where);
    }

    bool blob(const u8* desc_bytes, FxBlob& out, const std::string& where) {
        if (load64(desc_bytes) != 0 || load64(desc_bytes + 16) != 0 || load32(desc_bytes + 28) != 1)
            return fail("PARTICLE.CODEC.DESC", where + " is not a memory block");
        out.alignment = load32(desc_bytes + 24);
        const u64 size = load64(desc_bytes + 8);
        return payload(size == 0 ? 1 : std::max<u32>(out.alignment, 1), size, out.bytes, where);
    }

private:
    bool fail(const char* code, std::string why) {
        code_ = code;
        why_ = std::move(why);
        return false;
    }

    bool payload(std::size_t align, u64 size, std::vector<u8>& out, const std::string& where) {
        const std::size_t start = codec_bytes::align_up(at_, align);
        if (start > bytes_.size() || bytes_.size() - start < size)
            return fail("PARTICLE.CODEC.TRUNCATED", where + " runs past the end of the file");
        for (std::size_t i = at_; i < start; ++i)
            if (bytes_[i] != 0) return fail("PARTICLE.CODEC.PAD_NONZERO", where + " is preceded by non-zero padding");
        out.assign(bytes_.begin() + start, bytes_.begin() + start + size);
        at_ = start + size;
        return true;
    }

    std::span<const u8> bytes_;
    std::size_t at_;
    std::string code_, why_;
};

class Writer {
public:
    std::vector<u8> out;

    // Streams the rows, then writes the table's descriptor at `slot_at` in the output.
    void table(std::size_t slot_at, const FxTable& t, u32 elem_align) {
        payload(table_align(t.state, t.count(), elem_align), t.rows);
        RadTableDesc d;
        d.capacity = std::max(t.state.capacity, t.count());
        d.size = d.capacity * t.stride;
        d.alignment = t.state.alignment;
        d.flags = 1;
        d.grow_chunk = t.state.grow_chunk;
        d.count = t.count();
        std::memcpy(out.data() + slot_at, &d, kDescBytes);
    }

    void blob(std::size_t slot_at, const FxBlob& b) {
        payload(blob_align(b), b.bytes);
        u8* slot = out.data() + slot_at;
        std::memset(slot, 0, kBlobDescBytes);
        store64(slot + 8, b.bytes.size());
        store32(slot + 24, b.alignment);
        store32(slot + 28, 1);
    }

private:
    void payload(std::size_t align, std::span<const u8> bytes) {
        out.resize(codec_bytes::align_up(out.size(), align), 0);
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
};

u64 renderer_rows(const ParticleEffect& e) {
    u64 n = 0;
    for (const FxEmitter& em : e.emitters) n += em.child(EmitterChild::Renderers).count();
    return n;
}

// fn(slot, target) for every known index slot in `count` rows of `stride` bytes owned by `owner`.
template <class Byte, class Fn>
void each_slot(Byte* rows, u64 count, u32 stride, FxIndexField::Owner owner, Fn&& fn) {
    for (const FxIndexField& f : kIndexFields) {
        if (f.owner != owner) continue;
        for (u64 r = 0; r < count; ++r)
            for (u32 s = 0; s < f.slots; ++s) fn(rows + r * stride + f.at + 4 * s, f.target);
    }
}

template <class EmitterT, class Fn>
void each_emitter_slot(EmitterT& em, Fn&& fn) {
    each_slot(em.row.data(), 1, kEmitterRowBytes, FxIndexField::Owner::Emitter, fn);
    auto& renderers = em.child(EmitterChild::Renderers);
    each_slot(renderers.rows.data(), renderers.count(), renderers.stride, FxIndexField::Owner::Renderer, fn);
    auto& links = em.child(EmitterChild::MeshLinks);
    each_slot(links.rows.data(), links.count(), links.stride, FxIndexField::Owner::MeshLink, fn);
}

template <class TableT, class Fn>
void each_record_slot(TableT& records, Fn&& fn) {
    each_slot(records.rows.data(), records.count(), records.stride, FxIndexField::Owner::Record, fn);
}

// The first source's state, with capacity = count once the row count differs from that source's.
FxTableState composed_state(const FxTableState& first, u64 count, u64 first_count) {
    FxTableState s = first;
    if (count != first_count) s.capacity = count;
    return s;
}

}  // namespace

Result<ParticleEffect> decode_particle_effect(std::span<const u8> cpu, std::span<const u8> gpu) {
    const std::size_t root_bytes = g_mutant_effect_no_root_fields ? kEffectRootFieldsAt : kEffectRootBytes;
    if (cpu.size() < root_bytes) return refuse<ParticleEffect>("PARTICLE.CODEC.TRUNCATED", "the file is shorter than its root struct");

    ParticleEffect e;
    if (!g_mutant_effect_no_root_fields) {
        std::memcpy(e.root_fields.data(), cpu.data() + kEffectRootFieldsAt, e.root_fields.size());
        if (load32(e.root_fields.data() + 28) != cpu.size())
            return refuse<ParticleEffect>("PARTICLE.CODEC.SIZE_FIELD", "the root's CPU size field is not the file's size");
        if (load64(e.root_fields.data() + 32) != gpu.size())
            return refuse<ParticleEffect>("PARTICLE.CODEC.SIZE_FIELD", "the root's GPU size field is not the GPU half's size");
    }

    Walk w(cpu, root_bytes);
    FxTable emitter_rows;
    if (!w.table(cpu.data(), kEmitterRowBytes, kRowAlign, emitter_rows, "D0")) return refuse<ParticleEffect>(w.code(), w.why());
    e.emitter_table = emitter_rows.state;
    e.emitters.resize(emitter_rows.count());
    for (std::size_t i = 0; i < e.emitters.size(); ++i) {
        FxEmitter& em = e.emitters[i];
        std::memcpy(em.row.data(), emitter_rows.rows.data() + i * kEmitterRowBytes, kEmitterRowBytes);
        const std::string where = "emitter " + std::to_string(i);
        bool ok = w.blob(em.row.data() + kEmitterBlobAt, em.blob, where + "'s memory block");
        for (std::size_t c = 0; ok && c < kEmitterChildAt.size(); ++c)
            ok = w.table(em.row.data() + kEmitterChildAt[c], kEmitterChildStride[c], kRowAlign, em.children[c],
                         where + "'s table at +" + std::to_string(kEmitterChildAt[c]));
        if (!ok) return refuse<ParticleEffect>(w.code(), w.why());
    }

    for (std::size_t t = 0; t < e.tables.size(); ++t)
        if (!w.table(cpu.data() + (t + 1) * kDescBytes, kTableStride[t], kRowAlign, e.tables[t], kTableNames[t]))
            return refuse<ParticleEffect>(w.code(), w.why());

    FxTable curve_rows;
    if (!w.table(cpu.data() + 6 * kDescBytes, kCurveRowBytes, kRowAlign, curve_rows, "D6")) return refuse<ParticleEffect>(w.code(), w.why());
    e.curve_table = curve_rows.state;
    e.curves.resize(curve_rows.count());
    for (std::size_t i = 0; i < e.curves.size(); ++i) {
        FxCurve& c = e.curves[i];
        std::memcpy(c.row.data(), curve_rows.rows.data() + i * kCurveRowBytes, kCurveRowBytes);
        if (!w.table(c.row.data(), kCurvePointBytes, kPointAlign, c.points, "D6 row " + std::to_string(i) + "'s points"))
            return refuse<ParticleEffect>(w.code(), w.why());
    }

    if (w.at() != cpu.size())
        return refuse<ParticleEffect>("PARTICLE.CODEC.UNCLOSED", std::to_string(cpu.size() - w.at()) + " B are left after the walk");

    const u64 renderers = renderer_rows(e);
    if (gpu.size() != renderers * kEffectGpuRecordBytes)
        return refuse<ParticleEffect>("PARTICLE.CODEC.GPU", "the GPU half is " + std::to_string(gpu.size()) + " B for " +
                                                                std::to_string(renderers) + " renderer rows (32 B each)");
    e.gpu.resize(renderers);
    if (!gpu.empty()) std::memcpy(e.gpu.data(), gpu.data(), gpu.size());
    return Result<ParticleEffect>(std::move(e));
}

std::pair<std::vector<u8>, std::vector<u8>> encode_particle_effect(const ParticleEffect& e) {
    Writer w;
    w.out.assign(kEffectRootBytes, 0);

    FxTable emitter_rows{e.emitter_table, kEmitterRowBytes, std::vector<u8>(e.emitters.size() * kEmitterRowBytes)};
    for (std::size_t i = 0; i < e.emitters.size(); ++i)
        std::memcpy(emitter_rows.rows.data() + i * kEmitterRowBytes, e.emitters[i].row.data(), kEmitterRowBytes);
    w.table(0, emitter_rows, kRowAlign);
    const std::size_t emitters_at = w.out.size() - emitter_rows.rows.size();
    for (std::size_t i = 0; i < e.emitters.size(); ++i) {
        const FxEmitter& em = e.emitters[i];
        const std::size_t row_at = emitters_at + i * kEmitterRowBytes;
        w.blob(row_at + kEmitterBlobAt, em.blob);
        for (std::size_t c = 0; c < kEmitterChildAt.size(); ++c) w.table(row_at + kEmitterChildAt[c], em.children[c], kRowAlign);
    }

    for (std::size_t t = 0; t < e.tables.size(); ++t) w.table((t + 1) * kDescBytes, e.tables[t], kRowAlign);

    FxTable curve_rows{e.curve_table, kCurveRowBytes, std::vector<u8>(e.curves.size() * kCurveRowBytes)};
    for (std::size_t i = 0; i < e.curves.size(); ++i)
        std::memcpy(curve_rows.rows.data() + i * kCurveRowBytes, e.curves[i].row.data(), kCurveRowBytes);
    w.table(6 * kDescBytes, curve_rows, kRowAlign);
    const std::size_t curves_at = w.out.size() - curve_rows.rows.size();
    for (std::size_t i = 0; i < e.curves.size(); ++i) w.table(curves_at + i * kCurveRowBytes, e.curves[i].points, kPointAlign);

    std::vector<u8> gpu(e.gpu.size() * kEffectGpuRecordBytes);
    if (!gpu.empty()) std::memcpy(gpu.data(), e.gpu.data(), gpu.size());

    std::memcpy(w.out.data() + kEffectRootFieldsAt, e.root_fields.data(), e.root_fields.size());
    store32(w.out.data() + kEffectRootFieldsAt + 28, static_cast<u32>(w.out.size()));
    store64(w.out.data() + kEffectRootFieldsAt + 32, gpu.size());
    return {std::move(w.out), std::move(gpu)};
}

std::span<const FxIndexField> effect_index_fields() { return kIndexFields; }

std::array<u64, 5> effect_rows_referenced(const ParticleEffect& e) {
    std::array<std::vector<bool>, 5> hit;
    for (std::size_t t = 0; t < hit.size(); ++t) hit[t].assign(e.tables[t].count(), false);
    auto mark = [&](const u8* slot, EffectTable target) {
        const u32 v = load32(slot);
        std::vector<bool>& h = hit[static_cast<u8>(target)];
        if (v != kNone && v < h.size()) h[v] = true;
    };
    for (const FxEmitter& em : e.emitters) each_emitter_slot(em, mark);
    each_record_slot(e.table(EffectTable::Records), mark);
    std::array<u64, 5> out{};
    for (std::size_t t = 0; t < hit.size(); ++t) out[t] = static_cast<u64>(std::count(hit[t].begin(), hit[t].end(), true));
    return out;
}

EmitterPart extract_emitter(const ParticleEffect& e, u32 emitter) {
    EmitterPart part;
    if (emitter >= e.emitters.size()) return part;
    part.emitter = e.emitters[emitter];
    std::size_t first = 0;
    for (u32 i = 0; i < emitter; ++i) first += e.emitters[i].child(EmitterChild::Renderers).count();
    const std::size_t n = part.emitter.child(EmitterChild::Renderers).count();
    part.gpu.assign(e.gpu.begin() + first, e.gpu.begin() + first + n);
    return part;
}

Result<ParticleEffect> compose_effect(std::span<const EmitterPick> picks) {
    if (picks.empty()) return refuse<ParticleEffect>("PARTICLE.PART.EMPTY", "no emitters to compose");

    std::vector<const ParticleEffect*> sources;
    std::vector<std::size_t> source_of(picks.size());
    for (std::size_t i = 0; i < picks.size(); ++i) {
        const EmitterPick& p = picks[i];
        if (p.source == nullptr || p.emitter >= p.source->emitters.size())
            return refuse<ParticleEffect>("PARTICLE.PART.INDEX", "pick " + std::to_string(i) + " names no emitter");
        const auto it = std::find(sources.begin(), sources.end(), p.source);
        source_of[i] = static_cast<std::size_t>(it - sources.begin());
        if (it == sources.end()) sources.push_back(p.source);
    }

    std::vector<std::array<u32, 5>> base(sources.size());
    std::array<u64, 5> rows{};
    u64 curves = 0;
    for (std::size_t s = 0; s < sources.size(); ++s) {
        const ParticleEffect& src = *sources[s];
        const std::array<u64, 5> reached = effect_rows_referenced(src);
        for (std::size_t t = 0; t < rows.size(); ++t) {
            if (rows[t] != 0 && reached[t] != src.tables[t].count())
                return refuse<ParticleEffect>("PARTICLE.PART.REFS_UNMODELLED", std::string(kTableNames[t]) + " of source " + std::to_string(s) +
                                                                                   " has rows that no known index field reaches");
            base[s][t] = static_cast<u32>(rows[t]);
            rows[t] += src.tables[t].count();
        }
        if (curves != 0 && !src.curves.empty())
            return refuse<ParticleEffect>("PARTICLE.PART.REFS_UNMODELLED", "D6 of source " + std::to_string(s) + " has rows that no known index field reaches");
        curves += src.curves.size();
    }

    auto shift_by = [](const std::array<u32, 5>& b) {
        return [&b](u8* slot, EffectTable target) {
            const u32 v = load32(slot);
            if (v != kNone) store32(slot, v + b[static_cast<u8>(target)]);
        };
    };

    const ParticleEffect& first = *sources.front();
    ParticleEffect out;
    out.root_fields = first.root_fields;
    for (std::size_t t = 0; t < out.tables.size(); ++t) {
        out.tables[t].stride = kTableStride[t];
        out.tables[t].state = composed_state(first.tables[t].state, rows[t], first.tables[t].count());
        out.tables[t].rows.reserve(rows[t] * kTableStride[t]);
    }
    for (std::size_t s = 0; s < sources.size(); ++s) {
        const ParticleEffect& src = *sources[s];
        FxTable records = src.table(EffectTable::Records);
        each_record_slot(records, shift_by(base[s]));
        for (std::size_t t = 0; t < out.tables.size(); ++t) {
            const std::vector<u8>& from = t == static_cast<u8>(EffectTable::Records) ? records.rows : src.tables[t].rows;
            out.tables[t].rows.insert(out.tables[t].rows.end(), from.begin(), from.end());
        }
        out.curves.insert(out.curves.end(), src.curves.begin(), src.curves.end());
    }
    out.curve_table = composed_state(first.curve_table, curves, first.curves.size());

    out.emitter_table = composed_state(first.emitter_table, picks.size(), first.emitters.size());
    out.emitters.reserve(picks.size());
    for (std::size_t i = 0; i < picks.size(); ++i) {
        EmitterPart part = extract_emitter(*picks[i].source, picks[i].emitter);
        each_emitter_slot(part.emitter, shift_by(base[source_of[i]]));
        out.emitters.push_back(std::move(part.emitter));
        out.gpu.insert(out.gpu.end(), part.gpu.begin(), part.gpu.end());
    }
    return Result<ParticleEffect>(std::move(out));
}

Result<ParticleEffect> insert_emitter(const ParticleEffect& into, const ParticleEffect& from, u32 emitter, u32 at) {
    if (at > into.emitters.size()) return refuse<ParticleEffect>("PARTICLE.PART.INDEX", "insert position past the last emitter");
    std::vector<EmitterPick> picks;
    picks.reserve(into.emitters.size() + 1);
    for (u32 i = 0; i <= into.emitters.size(); ++i) {
        if (i == at) picks.push_back({&from, emitter});
        if (i < into.emitters.size()) picks.push_back({&into, i});
    }
    return compose_effect(picks);
}

}  // namespace echo::codecs
