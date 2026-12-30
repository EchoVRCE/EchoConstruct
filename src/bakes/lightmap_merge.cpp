#include <echo/bakes/lightmap_merge.hpp>
#include <echo/bakes/bake.hpp>

#include <algorithm>
#include <cstring>

#include <echo/codecs/bc_decode.hpp>
#include <echo/codecs/block_compress.hpp>

#include "sha256.hpp"

namespace echo::bakes {

namespace {

constexpr u64 kSetTexels = u64{1024} * 1024;

bool g_ignore_pins_mutant = false;
bool g_relight_all_mutant = false;
bool g_probes_full_key_mutant = false;
bool g_covers_all_mutant = false;
bool g_stock_base_refused_mutant = false;
bool g_no_backdrop_mutant = false;
bool g_keep_deleted_backdrop_mutant = false;
bool g_memory_component_order_mutant = false;
bool g_global_stale_mutant = false;
bool g_maybe_outdated_mutant = false;
bool g_stock_page_full_size_mutant = false;
bool g_gather_refuses_mutant = false;

constexpr u64 kBlockBytes[5] = {16, 16, 16, 8, 8};

bool holds(std::span<const u64> sorted, u64 value) { return std::binary_search(sorted.begin(), sorted.end(), value); }

std::vector<u64> sorted_copy(std::span<const u64> values) {
    std::vector<u64> out(values.begin(), values.end());
    std::sort(out.begin(), out.end());
    return out;
}

constexpr char kBaseMagic[4] = {'E', 'M', 'L', 'B'};
constexpr u32 kBaseVersion = 1;

class Writer {
public:
    void raw(const void* data, std::size_t size) {
        const auto* p = static_cast<const u8*>(data);
        bytes.insert(bytes.end(), p, p + size);
    }
    void u32v(u32 v) { raw(&v, sizeof v); }
    template <class T>
    void vec(const std::vector<T>& v) {
        const u64 n = v.size();
        raw(&n, sizeof n);
        raw(v.data(), v.size() * sizeof(T));
    }
    std::vector<u8> bytes;
};

class Reader {
public:
    explicit Reader(std::span<const u8> b) : bytes_(b) {}
    bool raw(void* out, std::size_t size) {
        if (bytes_.size() - at_ < size) return false;
        std::memcpy(out, bytes_.data() + at_, size);
        at_ += size;
        return true;
    }
    template <class T>
    bool vec(std::vector<T>& v) {
        u64 n = 0;
        if (!raw(&n, sizeof n) || n > (bytes_.size() - at_) / sizeof(T)) return false;
        v.resize(static_cast<std::size_t>(n));
        return raw(v.data(), v.size() * sizeof(T));
    }
    bool done() const { return at_ == bytes_.size(); }

private:
    std::span<const u8> bytes_;
    std::size_t at_{};
};

}  // namespace

void set_rebake_mutant(std::string_view name) {
    g_ignore_pins_mutant = name == "ignore-pins";
    g_relight_all_mutant = name == "relight-all";
    g_probes_full_key_mutant = name == "probes-full-key";
    g_covers_all_mutant = name == "covers-all";
    g_stock_base_refused_mutant = name == "stock-base-refused";
    g_no_backdrop_mutant = name == "no-backdrop";
    g_keep_deleted_backdrop_mutant = name == "keep-deleted-backdrop";
    g_memory_component_order_mutant = name == "memory-component-order";
    g_global_stale_mutant = name == "global-stale";
    g_stock_page_full_size_mutant = name == "stock-page-full-size";
    g_gather_refuses_mutant = name == "gather-refuses";
    g_maybe_outdated_mutant = name == "maybe-outdated";
}

bool pins_ignored_by_mutant() { return g_ignore_pins_mutant; }
bool gather_heals_off_by_mutant() { return g_gather_refuses_mutant; }
bool stock_base_refused_by_mutant() { return g_stock_base_refused_mutant; }
bool backdrop_ignored_by_mutant() { return g_no_backdrop_mutant; }
bool deleted_backdrop_kept_by_mutant() { return g_keep_deleted_backdrop_mutant; }
bool component_order_ignored_by_mutant() { return g_memory_component_order_mutant; }

model::Sha256 partial_probes_key(const model::Sha256& probes, const model::Sha256& lighting) {
    if (g_probes_full_key_mutant) return probes;
    Sha256Stream s;
    static constexpr char kTag[] = "echo.bake.probes.partial";
    s.bytes(kTag, sizeof kTag - 1);
    s.bytes(probes.data(), probes.size());
    s.bytes(lighting.data(), lighting.size());
    return s.finish();
}

bool stock_page_holds(const StockLayout::Page& page, u32 set, u32 gi_slices) {
    return set < page.sets && page.gi_slices == gi_slices;
}

namespace {
constexpr u64 kSetSide = 1024;

u64 stock_slice_blocks(const StockLayout::Page& page, u32 slot) {
    return u64{(page.width[slot] + 3) / 4} * ((page.height[slot] + 3) / 4);
}
}  // namespace

bool stock_page_native(const StockLayout::Page& page) {
    return std::ranges::all_of(page.width, [](u32 w) { return w == kSetSide; })
           && std::ranges::all_of(page.height, [](u32 h) { return h == kSetSide; });
}

std::string take_stock_page_slot(u32 slot, u32 dxgi_format, std::span<const codecs::TextureImage> images, std::span<const u8> payload,
                                 StockLayout::Page& page, u32& slices) {
    static constexpr u32 kFormats[5] = {95, 83, 83, 80, 80};   // BC6H_UF16, BC5, BC5, BC4, BC4
    if (dxgi_format != kFormats[slot])
        return "is DXGI format " + std::to_string(dxgi_format) + ", not " + std::to_string(kFormats[slot]);
    std::vector<const codecs::TextureImage*> top;
    for (const codecs::TextureImage& image : images)
        if (image.level == 0) top.push_back(&image);
    std::sort(top.begin(), top.end(), [](const codecs::TextureImage* a, const codecs::TextureImage* b) { return a->slice < b->slice; });
    if (top.empty() || top[0]->width == 0 || top[0]->height == 0) return "has no full-size level";
    const u32 width = top[0]->width, height = top[0]->height;
    const u64 slice_bytes = u64{(width + 3) / 4} * ((height + 3) / 4) * kBlockBytes[slot];
    for (u32 s = 0; s < top.size(); ++s) {
        const codecs::TextureImage& image = *top[s];
        if (image.slice != s || image.width != width || image.height != height || image.depth != 1 || image.bytes != slice_bytes
            || image.offset + image.bytes > payload.size())
            return "has slice " + std::to_string(s) + " laid out unlike a " + std::to_string(width) + " x " + std::to_string(height)
                   + " array";
    }
    std::vector<u8>& blocks = page.blocks[slot];
    blocks.clear();
    blocks.reserve(top.size() * slice_bytes);
    for (const codecs::TextureImage* image : top)
        blocks.insert(blocks.end(), payload.begin() + image->offset, payload.begin() + image->offset + image->bytes);
    page.width[slot] = width;
    page.height[slot] = height;
    slices = static_cast<u32>(top.size());
    return {};
}

void decode_stock_block(const StockLayout::Page& page, u32 set, u64 block, StockBlock& out) {
    constexpr u64 kBlocksPerRow = kSetSide / 4;
    const u64 x0 = block % kBlocksPerRow * 4, y0 = block / kBlocksPerRow * 4;
    u16 rgb[5][16][3];
    u8 r[16], g[16];
    for (u32 slot = 0; slot < 5; ++slot) {
        const u64 slice_blocks = stock_slice_blocks(page, slot);
        const u64 width = g_stock_page_full_size_mutant ? kSetSide : page.width[slot];
        const u64 height = g_stock_page_full_size_mutant ? kSetSide : page.height[slot];
        const u64 row_blocks = (width + 3) / 4;
        u64 decoded = ~u64{0};
        for (u32 i = 0; i < 16; ++i) {
            const u64 x = (x0 + i % 4) * width / kSetSide, y = (y0 + i / 4) * height / kSetSide;
            u64 src = y / 4 * row_blocks + x / 4;
            if (g_stock_page_full_size_mutant) src %= slice_blocks;
            const u32 at = static_cast<u32>(y % 4 * 4 + x % 4);
            if (src != decoded) {
                decoded = src;
                if (slot == 0) {
                    for (u32 j = 0; j < page.gi_slices; ++j)
                        codecs::decode_bc6h_uf16_block(page.blocks[0].data() + ((u64{set} * page.gi_slices + j) * slice_blocks + src) * 16, rgb[j]);
                } else {
                    const u8* p = page.blocks[slot].data() + (u64{set} * slice_blocks + src) * kBlockBytes[slot];
                    codecs::decode_bc4_block(p, r);
                    if (slot <= 2) codecs::decode_bc4_block(p + 8, g);
                }
            }
            switch (slot) {
                case 0:
                    for (u32 j = 0; j < page.gi_slices; ++j) {
                        std::copy_n(rgb[j][at], 3, out.gi[j][i]);
                        out.gi[j][i][3] = 0x3C00;
                    }
                    break;
                case 1: out.ao0[i][0] = r[at], out.ao0[i][1] = g[at]; break;
                case 2: out.ao1[i][0] = r[at], out.ao1[i][1] = g[at]; break;
                case 3: out.dir_occ[i] = r[at]; break;
                default: out.pun_occ[i] = r[at]; break;
            }
        }
    }
}

void put_stock_texel(const StockBlock& b, u32 i, RawLighting& out, u32 set, u64 t) {
    for (u32 j = 0; j < out.set_slices[set]; ++j)
        std::copy_n(b.gi[j][i], 4, out.gi.data() + ((u64{set} * out.slices_per_set + j) * kSetTexels + t) * 4);
    const u64 at = u64{set} * kSetTexels + t;
    out.ao0[at * 2] = b.ao0[i][0];
    out.ao0[at * 2 + 1] = b.ao0[i][1];
    out.ao1[at * 2] = b.ao1[i][0];
    out.ao1[at * 2 + 1] = b.ao1[i][1];
    out.dir_occ[at] = b.dir_occ[i];
    out.pun_occ[at] = b.pun_occ[i];
}

void splice_stock_blocks(const StockLayout::Page& page, std::span<const u8> from_stock, std::span<const u64> sets,
                         std::span<const u8> set_slices, std::span<std::vector<u8>* const, 5> slots) {
    if (!stock_page_native(page)) return;   // a smaller page's texels were put and encoded with the rest
    u64 gi_at = 0;   // the page's GI slice that holds this set's first
    for (u64 p = 0; p < sets.size(); ++p) {
        const u64 set = sets[p];
        const u32 k = set_slices[set];
        if ((set + 1) * kSetBlocks <= from_stock.size() && stock_page_holds(page, static_cast<u32>(set), k)) {
            const u8* marks = from_stock.data() + set * kSetBlocks;
            for (u64 b = 0; b < kSetBlocks; ++b) {
                if (marks[b] == 0) continue;
                for (u32 j = 0; j < k; ++j)
                    std::copy_n(page.blocks[0].data() + ((set * k + j) * kSetBlocks + b) * 16, 16,
                                slots[0]->data() + ((gi_at + j) * kSetBlocks + b) * 16);
                for (u32 slot = 1; slot < 5; ++slot)
                    std::copy_n(page.blocks[slot].data() + (set * kSetBlocks + b) * kBlockBytes[slot], kBlockBytes[slot],
                                slots[slot]->data() + (p * kSetBlocks + b) * kBlockBytes[slot]);
            }
        }
        gi_at += k;
    }
}

std::vector<u8> rebake_targets(const BakeInputs& in, RebakeMode mode, std::span<const InstanceBakeState> states,
                               std::span<const u64> selected, std::span<const u64> base_nodeids,
                               std::span<const u64> pinned) {
    const std::vector<u64> pins = sorted_copy(pinned);
    const std::vector<u64> picked = sorted_copy(selected);
    const std::vector<u64> in_base = sorted_copy(base_nodeids);
    std::vector<ActorId> outdated = out_of_date_actors(states);
    if (g_maybe_outdated_mutant) {
        outdated.clear();
        for (const InstanceBakeState& s : states)
            if (s.state != SurfaceState::Current) outdated.push_back(s.actor);
        std::sort(outdated.begin(), outdated.end());
    }

    std::vector<u8> retrace(in.instances.size(), 0);
    for (std::size_t i = 0; i < in.instances.size(); ++i) {
        const BakeInstance& inst = in.instances[i];
        if (holds(pins, inst.nodeid) && !g_ignore_pins_mutant && !g_relight_all_mutant) continue;
        bool lit = g_relight_all_mutant;
        if (!lit) switch (mode) {
            case RebakeMode::Full: lit = true; break;
            case RebakeMode::OutOfDate:
                lit = g_global_stale_mutant ? !outdated.empty() : std::binary_search(outdated.begin(), outdated.end(), inst.actor);
                break;
            case RebakeMode::Selected: lit = holds(picked, inst.nodeid); break;
            case RebakeMode::NewOnly: lit = !holds(in_base, inst.nodeid); break;
        }
        retrace[i] = lit ? 1 : 0;
    }
    return retrace;
}

std::vector<u8> stock_base_targets(const BakeInputs& in, RebakeMode mode, std::span<const InstanceBakeState> states,
                                   std::span<const u64> selected, std::span<const u64> pinned) {
    std::vector<u64> stock_nodeids;
    for (const BakeInstance& inst : in.instances)
        if ((inst.flags & kNewInstance) == 0) stock_nodeids.push_back(inst.nodeid);
    return rebake_targets(in, mode, states, selected, stock_nodeids, pinned);
}

void keep_stock_except(BakeInputs& in, std::span<const u8> targets) {
    for (std::size_t i = 0; i < in.instances.size() && i < targets.size(); ++i)
        if (targets[i] == 0 && (in.instances[i].flags & kReceiver) != 0) in.instances[i].flags |= kKeepStock;
    in.stock_base = true;
}

LightingFingerprints partial_bake_from(const LightingFingerprints& now, const LightingFingerprints& before,
                                       const BakeInputs& in, std::span<const u8> retrace) {
    if (g_covers_all_mutant) return now;
    std::vector<u64> lit;
    for (std::size_t i = 0; i < in.instances.size() && i < retrace.size(); ++i)
        if (retrace[i] != 0) lit.push_back(in.instances[i].nodeid);
    std::sort(lit.begin(), lit.end());
    std::vector<u64> gathered;
    for (const BakeInstance& inst : in.instances) gathered.push_back(inst.nodeid);
    std::sort(gathered.begin(), gathered.end());
    // The bake never reads what the gather leaves out (a mover, a scripted model), so no re-light can finish it.
    const auto covered = [&](const InstanceFingerprint& f) {
        const u64 nodeid = static_cast<u64>(f.nodeid);
        return holds(lit, nodeid) || holds(now.kept, nodeid) || !holds(gathered, nodeid);
    };
    // surface_states lists by actor, the fingerprints by nodeid: match on the actor.
    const std::vector<ActorId> stale = out_of_date_actors(surface_states(now, before, {}));
    // A level-wide change (a light, the sun, materials, ...) hatches nothing, so it stays pending until every
    // object is re-lit: the result keeps `before`'s level fields and the status keeps asking for a full bake.
    const bool level_pending = level_lighting_changed(now, before);
    bool all_covered = true;
    for (const InstanceFingerprint& f : now.instances)
        if ((level_pending || std::binary_search(stale.begin(), stale.end(), f.actor)) && !covered(f)) all_covered = false;
    if (all_covered) return now;

    LightingFingerprints out = before;
    out.kept = now.kept;
    for (const InstanceFingerprint& f : now.instances) {
        if (!covered(f)) continue;
        const auto at = std::lower_bound(out.instances.begin(), out.instances.end(), f.nodeid,
                                         [](const InstanceFingerprint& x, ActorNameHash id) { return x.nodeid < id; });
        if (at != out.instances.end() && at->nodeid == f.nodeid) *at = f;
        else out.instances.insert(at, f);
    }
    return out;
}

model::Sha256 partial_lighting_key(const model::Sha256& full, const model::Sha256& base, const BakeInputs& in,
                                   std::span<const u8> retrace) {
    Sha256Stream s;
    static constexpr char kTag[] = "echo.bake.lighting.partial";
    s.bytes(kTag, sizeof kTag - 1);
    s.bytes(full.data(), full.size());
    s.bytes(base.data(), base.size());
    for (std::size_t i = 0; i < in.instances.size() && i < retrace.size(); ++i) {
        if (retrace[i] == 0) continue;
        const u64 nodeid = in.instances[i].nodeid;
        s.bytes(&nodeid, sizeof nodeid);
    }
    return s.finish();
}

std::vector<u8> serialise_lightmap_base(const LightmapBase& b) {
    Writer w;
    w.raw(kBaseMagic, sizeof kBaseMagic);
    w.u32v(kBaseVersion);
    w.raw(b.raw.key.data(), b.raw.key.size());
    w.u32v(b.raw.set_count);
    w.u32v(b.raw.slices_per_set);
    w.vec(b.raw.set_slices);
    w.vec(b.raw.gi);
    w.vec(b.raw.ao0);
    w.vec(b.raw.ao1);
    w.vec(b.raw.dir_occ);
    w.vec(b.raw.pun_occ);
    w.vec(b.raw.owners);
    w.vec(b.nodeids);
    return std::move(w.bytes);
}

std::optional<LightmapBase> deserialise_lightmap_base(std::span<const u8> bytes) {
    Reader r(bytes);
    char magic[4]{};
    u32 version = 0;
    LightmapBase b;
    RawLighting& raw = b.raw;
    if (!r.raw(magic, sizeof magic) || std::memcmp(magic, kBaseMagic, sizeof magic) != 0) return std::nullopt;
    if (!r.raw(&version, sizeof version) || version != kBaseVersion) return std::nullopt;
    if (!r.raw(raw.key.data(), raw.key.size()) || !r.raw(&raw.set_count, sizeof raw.set_count)
        || !r.raw(&raw.slices_per_set, sizeof raw.slices_per_set))
        return std::nullopt;
    if (!r.vec(raw.set_slices) || !r.vec(raw.gi) || !r.vec(raw.ao0) || !r.vec(raw.ao1) || !r.vec(raw.dir_occ)
        || !r.vec(raw.pun_occ) || !r.vec(raw.owners) || !r.vec(b.nodeids) || !r.done())
        return std::nullopt;
    const u64 sets = raw.set_count;
    if (raw.set_slices.size() != sets || raw.gi.size() != sets * raw.slices_per_set * kSetTexels * 4
        || raw.ao0.size() != sets * kSetTexels * 2 || raw.ao1.size() != sets * kSetTexels * 2
        || raw.dir_occ.size() != sets * kSetTexels || raw.pun_occ.size() != sets * kSetTexels
        || raw.owners.size() != sets * kSetTexels)
        return std::nullopt;
    for (const u32 owner : raw.owners)
        if (owner != kNoIndex && owner >= b.nodeids.size()) return std::nullopt;
    return b;
}

}  // namespace echo::bakes
