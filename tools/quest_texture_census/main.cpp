// QUEST-Q4a format gate (QUEST_PLAN 4.3 criterion 1). Read-only on both extracts; writes names, ids
// and numbers only, to the app cache.
//
// For every CGTextureResource twin whose payload is in the GPU stream, the Quest level-0 blocks are
// decoded as ASTC under two hypotheses and compared with the PC level 0 decoded by DirectXTex:
//   rule   the footprint of the format table at the PC dims (8x8 for BC1-BC6H, 4x4 for BC7);
//   other  the other footprint at the dims with the same block count (4x4 at half size, 8x8 at
//          double size), the image at the larger size box-reduced by 2 before comparing.
// The stock twins are a format and decoder sanity check, not a quality target: Q4b encodes the PC
// pixels at a finer footprint than stock (texture_quest_encode.hpp), so stock quality is no bar.
// PASS when the rule decodes to the PC picture (>= 20 dB) on >= 90% of the twins of each ASTC
// footprint (explained twins left out), every twin under 20 dB is explained and, for the 8x8
// formats, the other gives < 15 dB on >= 95%. A twin under 20 dB is explained when its 8x8 block
// means also disagree (coarse < 20 dB): such a twin was authored from a different image on Quest.
// A wrong footprint (--mutate footprint) puts ~every twin under 15 dB and fails the 90% bar.
// Raw (unencoded) formats are compared byte for byte instead.
#include <echo/codecs/texture_resource.hpp>
#include <echo/quest/texture_quest_encode.hpp>
#include <echo/quest/texture_quest_format.hpp>

#include <DirectXTex.h>
#include <astcenc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "../../tests/scratch_guard.hpp"

namespace fs = std::filesystem;
namespace codecs = echo::codecs;
namespace quest = echo::quest;
using Bytes = std::vector<std::uint8_t>;

namespace {

bool read_file(const fs::path& p, Bytes& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

struct Twin {
    std::string name;
    fs::path pc_res, pc_gpu, q_res, q_gpu;
};

struct Outcome {
    std::uint32_t dxgi = 0, w = 0, h = 0;
    double rule_db = 0, other_db = 0, coarse_db = 0, visible_db = 0;
    std::string error;
    bool raw = false, raw_equal = false, raw_swizzled = false;
};

// RGBA8 image.
struct Rgba {
    std::uint32_t w = 0, h = 0;
    Bytes px;
};

Rgba box_half(const Rgba& in) {
    Rgba out{std::max(1u, (in.w + 1) / 2), std::max(1u, (in.h + 1) / 2), {}};
    out.px.resize(std::size_t(out.w) * out.h * 4);
    for (std::uint32_t y = 0; y < out.h; ++y)
        for (std::uint32_t x = 0; x < out.w; ++x)
            for (int c = 0; c < 4; ++c) {
                unsigned sum = 0, n = 0;
                for (std::uint32_t dy = 0; dy < 2; ++dy)
                    for (std::uint32_t dx = 0; dx < 2; ++dx) {
                        const std::uint32_t sx = 2 * x + dx, sy = 2 * y + dy;
                        if (sx < in.w && sy < in.h) sum += in.px[(std::size_t(sy) * in.w + sx) * 4 + c], ++n;
                    }
                out.px[(std::size_t(y) * out.w + x) * 4 + c] = static_cast<std::uint8_t>((sum + n / 2) / n);
            }
    return out;
}

// The channels a PC format carries: BC4 holds R, BC5 R and G, BC1/BC6H colour, the rest RGBA.
std::vector<int> channels_of(std::uint32_t dxgi) {
    switch (dxgi) {
        case 80: return {0};
        case 83: return {0, 1};
        case 71: case 72: case 95: return {0, 1, 2};
        default: return {0, 1, 2, 3};
    }
}

double psnr(const Rgba& a, const Rgba& b, const std::vector<int>& ch) {
    if (a.w != b.w || a.h != b.h) return 0;
    double se = 0;
    for (std::size_t i = 0; i < std::size_t(a.w) * a.h; ++i)
        for (const int c : ch) {
            const double d = double(a.px[i * 4 + c]) - double(b.px[i * 4 + c]);
            se += d * d;
        }
    const double mse = se / (double(a.w) * a.h * ch.size());
    return mse == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 / mse);
}

bool bc_decode(const codecs::TextureResource& pc, Rgba& out, std::string& error) {
    const codecs::TextureImage& im = pc.images.front();
    const auto fmt = static_cast<DXGI_FORMAT>(pc.dxgi_format);
    out = {im.width, im.height, Bytes(std::size_t(im.width) * im.height * 4)};
    const std::uint8_t* src = pc.image_data(0);
    if (!DirectX::IsCompressed(fmt)) {
        if (fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM) {
            error = "uncompressed PC format " + std::to_string(pc.dxgi_format);
            return false;
        }
        for (std::size_t i = 0; i < std::size_t(im.width) * im.height; ++i) {
            out.px[i * 4 + 0] = src[i * 4 + 2];
            out.px[i * 4 + 1] = src[i * 4 + 1];
            out.px[i * 4 + 2] = src[i * 4 + 0];
            out.px[i * 4 + 3] = src[i * 4 + 3];
        }
        return true;
    }
    DirectX::Image img{};
    img.width = im.width;
    img.height = im.height;
    img.format = fmt;
    std::size_t row = 0, slice = 0;
    if (FAILED(DirectX::ComputePitch(fmt, im.width, im.height, row, slice))) { error = "pitch"; return false; }
    img.rowPitch = row;
    img.slicePitch = slice;
    img.pixels = const_cast<std::uint8_t*>(src);
    // Same-space target: an _SRGB source decodes to _SRGB bytes with no conversion.
    const DXGI_FORMAT target = codecs::dxgi_format_is_srgb(pc.dxgi_format) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                                                           : DXGI_FORMAT_R8G8B8A8_UNORM;
    DirectX::ScratchImage scratch;
    if (FAILED(DirectX::Decompress(img, target, scratch))) { error = "DirectXTex Decompress failed"; return false; }
    const DirectX::Image* d = scratch.GetImage(0, 0, 0);
    for (std::uint32_t y = 0; y < im.height; ++y)
        std::memcpy(&out.px[std::size_t(y) * im.width * 4], d->pixels + y * d->rowPitch, std::size_t(im.width) * 4);
    return true;
}

class AstcDecoder {
public:
    ~AstcDecoder() {
        for (auto& [key, ctx] : contexts_) astcenc_context_free(ctx);
    }
    bool decode(std::span<const std::uint8_t> blocks, std::uint32_t bw, std::uint32_t bh, bool srgb, std::uint32_t w,
                std::uint32_t h, Rgba& out, std::string& error) {
        astcenc_context* ctx = context(bw, bh, srgb, error);
        if (!ctx) return false;
        out = {w, h, Bytes(std::size_t(w) * h * 4)};
        void* slices[1] = {out.px.data()};
        astcenc_image img{};
        img.dim_x = w;
        img.dim_y = h;
        img.dim_z = 1;
        img.data_type = ASTCENC_TYPE_U8;
        img.data = slices;
        const astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
        const astcenc_error e = astcenc_decompress_image(ctx, blocks.data(), blocks.size(), &img, &swz, 0);
        astcenc_decompress_reset(ctx);
        if (e != ASTCENC_SUCCESS) { error = astcenc_get_error_string(e); return false; }
        return true;
    }

private:
    astcenc_context* context(std::uint32_t bw, std::uint32_t bh, bool srgb, std::string& error) {
        const std::uint32_t key = bw << 16 | bh << 1 | (srgb ? 1 : 0);
        if (const auto it = contexts_.find(key); it != contexts_.end()) return it->second;
        astcenc_config cfg{};
        astcenc_error e = astcenc_config_init(srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR, bw, bh, 1,
                                              ASTCENC_PRE_FASTEST, ASTCENC_FLG_DECOMPRESS_ONLY, &cfg);
        astcenc_context* ctx = nullptr;
        if (e == ASTCENC_SUCCESS) e = astcenc_context_alloc(&cfg, 1, &ctx, nullptr);
        if (e != ASTCENC_SUCCESS) { error = astcenc_get_error_string(e); return nullptr; }
        contexts_[key] = ctx;
        return ctx;
    }
    std::map<std::uint32_t, astcenc_context*> contexts_;
};

constexpr double kRuleBarDb = 20.0, kFloorDb = 20.0, kCoarseBarDb = 20.0, kOtherBarDb = 15.0;

// PSNR over the texels the reference shows (alpha > 0): an encoder may rewrite the colour under alpha 0.
double psnr_visible(const Rgba& a, const Rgba& b, const std::vector<int>& ch) {
    if (a.w != b.w || a.h != b.h || ch.size() < 4) return psnr(a, b, ch);
    double se = 0;
    std::size_t n = 0;
    for (std::size_t i = 0; i < std::size_t(a.w) * a.h; ++i) {
        if (b.px[i * 4 + 3] == 0) continue;
        for (const int c : ch) {
            const double d = double(a.px[i * 4 + c]) - double(b.px[i * 4 + c]);
            se += d * d;
        }
        n += ch.size();
    }
    if (n == 0) return 99.0;
    return se == 0 ? 99.0 : 10.0 * std::log10(255.0 * 255.0 * double(n) / se);
}

Rgba block_means_8x8(const Rgba& im) { return box_half(box_half(box_half(im))); }

Outcome judge(const Twin& t, AstcDecoder& astc, bool wrong_footprint) {
    Outcome o;
    Bytes pr, pg, qg;
    if (!read_file(t.pc_res, pr) || !read_file(t.pc_gpu, pg) || !read_file(t.q_gpu, qg)) { o.error = "unreadable"; return o; }
    codecs::TextureReader reader;
    if (!reader.decode(pr, pg, o.error)) return o;
    const codecs::TextureResource& pc = reader.resource();
    o.dxgi = pc.dxgi_format;
    auto qt = quest::transform_texture(pc);
    if (!qt.ok()) { o.error = std::string(qt.diagnostics()[0].code); return o; }
    auto slices = quest::slice_quest_payload(qt.value(), qg);
    if (!slices.ok()) { o.error = "QUEST.TEXTURE.EXTENTS"; return o; }
    const std::span<const std::uint8_t> q0 = slices.value().front();
    const codecs::TextureImage& im = pc.images.front();
    o.w = im.width;
    o.h = im.height;
    const auto rules = quest::quest_format_rules();
    const auto rule = std::find_if(rules.begin(), rules.end(), [&](const auto& f) { return f.pc_dxgi == pc.dxgi_format; });
    if (rule->block_w == 1) {
        o.raw = true;
        const std::uint8_t* src = pc.image_data(0);
        o.raw_equal = std::equal(q0.begin(), q0.end(), src);
        if (rule->bytes_per_block == 4) {
            bool swz = true;
            for (std::size_t i = 0; swz && i + 3 < q0.size(); i += 4)
                swz = q0[i] == src[i + 2] && q0[i + 1] == src[i + 1] && q0[i + 2] == src[i] && q0[i + 3] == src[i + 3];
            o.raw_swizzled = swz;
        }
        return o;
    }
    Rgba ref;
    if (!bc_decode(pc, ref, o.error)) return o;
    const bool srgb = pc.is_srgb != 0;
    const std::vector<int> ch = channels_of(pc.dxgi_format);
    Rgba dec;
    if (!astc.decode(q0, rule->block_w, rule->block_h, srgb, im.width, im.height, dec, o.error)) return o;
    o.rule_db = psnr(dec, ref, ch);
    o.coarse_db = psnr(block_means_8x8(dec), block_means_8x8(ref), ch);
    o.visible_db = psnr_visible(dec, ref, ch);
    if (rule->block_w == 8) {
        if (!astc.decode(q0, 4, 4, srgb, std::max(1u, (im.width + 1) / 2), std::max(1u, (im.height + 1) / 2), dec, o.error))
            return o;
        o.other_db = psnr(dec, box_half(ref), ch);
    } else {
        if (!astc.decode(q0, 8, 8, srgb, im.width * 2, im.height * 2, dec, o.error)) return o;
        o.other_db = psnr(box_half(dec), ref, ch);
    }
    if (wrong_footprint) std::swap(o.rule_db, o.other_db);
    return o;
}

fs::path sidecar_dir(const fs::path& bucket, const fs::path& probe_name) {
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(bucket, ec))
        if (e.is_directory() && e.path().filename().string().rfind("0x", 0) == 0 && fs::exists(e.path() / probe_name))
            return e.path();
    return {};
}

std::string env(const char* name) {
    char* v = nullptr;
    std::size_t n = 0;
    std::string s;
    if (_dupenv_s(&v, &n, name) == 0 && v) s = v;
    std::free(v);
    return s;
}

// QUEST-Q4b measurement modes, read-only on the PC extract; they write names and numbers only.
//   --measure N  N GPU-stream textures per role, level 0 encoded at 8x8/6x6/5x5/4x4 under the medium
//                and thorough presets and judged by the detail gate (quest_detail_gates) -> q4b_measure.tsv
//   --encode N   the encode policy over the first N fully resident single-image textures (0: all), timed,
//                then again on the warm cache -> q4b_report.tsv (the export report's rows)
using Clock = std::chrono::steady_clock;

bool decode_level(const codecs::TextureResource& pc, std::size_t index, quest::QuestSourceTexture& t, std::string& error) {
    const codecs::TextureImage& im = pc.images[index];
    quest::QuestSourceLevel lv{im.width, im.height, {}, {}};
    const std::size_t texels = std::size_t(im.width) * im.height;
    const auto fmt = static_cast<DXGI_FORMAT>(pc.dxgi_format);
    const std::uint8_t* src = pc.image_data(index);
    const bool hdr = t.role == quest::TextureRole::Hdr;
    if (!DirectX::IsCompressed(fmt)) {
        lv.rgba8.resize(texels * 4);
        if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
            for (std::size_t i = 0; i < texels; ++i) {
                lv.rgba8[i * 4 + 0] = src[i * 4 + 2];
                lv.rgba8[i * 4 + 1] = src[i * 4 + 1];
                lv.rgba8[i * 4 + 2] = src[i * 4 + 0];
                lv.rgba8[i * 4 + 3] = src[i * 4 + 3];
            }
        } else if (fmt == DXGI_FORMAT_R8_UNORM) {
            for (std::size_t i = 0; i < texels; ++i) lv.rgba8[i * 4] = src[i], lv.rgba8[i * 4 + 3] = 255;
        } else if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            lv.rgba8.clear();
            lv.rgba16f.resize(texels * 4);
            std::memcpy(lv.rgba16f.data(), src, texels * 8);
        } else if (fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
            lv.rgba8.clear();
            lv.rgba16f.resize(texels * 4);
            for (std::size_t i = 0; i < texels; ++i) {
                std::uint32_t bits;
                std::memcpy(&bits, src + i * 4, 4);
                quest::unpack_r11g11b10f(bits, &lv.rgba16f[i * 4]);
                lv.rgba16f[i * 4 + 3] = 0x3C00;
            }
        } else {
            error = "uncompressed PC format " + std::to_string(pc.dxgi_format);
            return false;
        }
        t.levels.push_back(std::move(lv));
        return true;
    }
    DirectX::Image img{};
    img.width = im.width;
    img.height = im.height;
    img.format = fmt;
    std::size_t row = 0, slice = 0;
    if (FAILED(DirectX::ComputePitch(fmt, im.width, im.height, row, slice))) { error = "pitch"; return false; }
    img.rowPitch = row;
    img.slicePitch = slice;
    img.pixels = const_cast<std::uint8_t*>(src);
    const DXGI_FORMAT target = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT
                               : codecs::dxgi_format_is_srgb(pc.dxgi_format) ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                                                                              : DXGI_FORMAT_R8G8B8A8_UNORM;
    DirectX::ScratchImage scratch;
    if (FAILED(DirectX::Decompress(img, target, scratch))) { error = "DirectXTex Decompress failed"; return false; }
    const DirectX::Image* d = scratch.GetImage(0, 0, 0);
    const std::size_t row_bytes = std::size_t(im.width) * (hdr ? 8 : 4);
    auto* dst = hdr ? reinterpret_cast<std::uint8_t*>((lv.rgba16f.resize(texels * 4), lv.rgba16f.data()))
                    : (lv.rgba8.resize(texels * 4), lv.rgba8.data());
    for (std::uint32_t y = 0; y < im.height; ++y) std::memcpy(dst + y * row_bytes, d->pixels + y * d->rowPitch, row_bytes);
    t.levels.push_back(std::move(lv));
    return true;
}

struct Candidate {
    std::string name;
    fs::path res, gpu;
    std::uint32_t dxgi = 0, width = 0, height = 0;
};

// GPU-stream textures of every bucket under `root` (or `root` itself as a bucket), sorted by name.
std::vector<Candidate> gpu_stream_textures(const fs::path& root) {
    std::vector<fs::path> buckets{root};
    std::error_code ec;
    for (const auto& b : fs::directory_iterator(root, ec))
        if (b.is_directory()) buckets.push_back(b.path());
    std::vector<Candidate> out;
    for (const fs::path& bucket : buckets) {
        const fs::path dir = bucket / "CGTextureResourceWin10";
        if (!fs::is_directory(dir, ec)) continue;
        fs::path gpu;
        for (const auto& e : fs::directory_iterator(dir, ec)) {
            if (fs::file_size(e.path(), ec) != codecs::TextureResource::kPayloadStart) continue;
            if (gpu.empty()) gpu = sidecar_dir(bucket, e.path().filename());
            Bytes head;
            if (gpu.empty() || !read_file(e.path(), head) || head.size() < 220) continue;
            Candidate c{e.path().stem().string(), e.path(), gpu / e.path().filename()};
            std::memcpy(&c.width, head.data() + 196, 4);
            std::memcpy(&c.height, head.data() + 200, 4);
            std::memcpy(&c.dxgi, head.data() + 216, 4);
            out.push_back(std::move(c));
        }
    }
    std::sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) { return a.name < b.name; });
    return out;
}

// The decoded PC texture: level 0 only, or every level when it is one fully resident image chain.
bool load_source(const Candidate& c, bool all_levels, quest::QuestSourceTexture& t, std::string& error) {
    Bytes pr, pg;
    if (!read_file(c.res, pr) || !read_file(c.gpu, pg)) { error = "unreadable"; return false; }
    codecs::TextureReader reader;
    if (!reader.decode(pr, pg, error)) return false;
    const codecs::TextureResource& pc = reader.resource();
    if (all_levels && (pc.array_size > 1 || pc.is_volume || pc.images.size() != pc.total_mips)) {
        error = "not one resident chain";
        return false;
    }
    t.name = c.name;
    t.pc_dxgi = pc.dxgi_format;
    t.srgb = codecs::dxgi_format_is_srgb(pc.dxgi_format);
    t.role = quest::texture_role_of(pc.dxgi_format);
    for (std::size_t i = 0; i < (all_levels ? pc.images.size() : 1); ++i)
        if (!decode_level(pc, i, t, error)) return false;
    return true;
}

double seconds_since(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

int run_measure(const fs::path& pc_root, const fs::path& out_dir, std::size_t per_role) {
    const auto all = gpu_stream_textures(pc_root);
    std::map<quest::TextureRole, std::vector<const Candidate*>> by_role;
    for (const Candidate& c : all)
        if (c.width >= 128 && c.height >= 128 && c.width <= 2048 && c.height <= 2048)
            by_role[quest::texture_role_of(c.dxgi)].push_back(&c);
    std::vector<const Candidate*> sample;
    for (auto& [role, list] : by_role)
        for (std::size_t k = 0; k < per_role && k < list.size(); ++k) sample.push_back(list[k * list.size() / std::min(per_role, list.size())]);
    const quest::Footprint fps[] = {{8, 8}, {6, 6}, {5, 5}, {4, 4}};
    const quest::AstcPreset presets[] = {quest::AstcPreset::Medium, quest::AstcPreset::Thorough};
    struct Cell { quest::TextureRole role; quest::Footprint fp; int preset; quest::GateMeasure m; double s; std::string error; };
    std::vector<std::vector<Cell>> cells(sample.size());
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    for (unsigned t = 0; t < 8; ++t)
        pool.emplace_back([&] {
            for (std::size_t i; (i = next++) < sample.size();) {
                quest::QuestSourceTexture src;
                std::string error;
                if (!load_source(*sample[i], false, src, error)) { cells[i].push_back({{}, {}, -1, {}, 0, error}); continue; }
                for (int p = 0; p < 2; ++p)
                    for (const quest::Footprint fp : fps) {
                        const auto t0 = Clock::now();
                        auto m = quest::measure_footprint(src, fp, presets[p]);
                        cells[i].push_back({src.role, fp, p, m.ok() ? m.value() : quest::GateMeasure{}, seconds_since(t0),
                                            m.ok() ? "" : std::string(m.diagnostics()[0].code)});
                    }
            }
        });
    for (auto& t : pool) t.join();

    std::error_code ec;
    fs::create_directories(out_dir, ec);
    std::ofstream tsv(out_dir / "q4b_measure.tsv");
    tsv << "texture\tpc_dxgi\twidth\theight\trole\tfootprint\tpreset\tpsnr_db\tworst_tile_db\tmean_angle\tworst_tile_angle\tpass\tseconds\terror\n";
    struct Sum { std::size_t n = 0, pass = 0; double psnr = 0, min_psnr = 99, tile = 0, min_tile = 99, angle = 0, max_angle = 0, max_tile_angle = 0, s = 0; };
    std::map<std::tuple<int, int, int>, Sum> sums;
    std::size_t errors = 0;
    for (std::size_t i = 0; i < sample.size(); ++i)
        for (const Cell& c : cells[i]) {
            char line[400];
            std::snprintf(line, sizeof line, "%s\t%u\t%u\t%u\t%s\t%s\t%s\t%.2f\t%.2f\t%.3f\t%.3f\t%d\t%.3f\t%s\n", sample[i]->name.c_str(),
                          sample[i]->dxgi, sample[i]->width, sample[i]->height, std::string(quest::texture_role_name(c.role)).c_str(),
                          quest::footprint_name(c.fp).c_str(), c.preset == 1 ? "thorough" : "medium", c.m.psnr_db, c.m.worst_tile_db,
                          c.m.mean_angle_deg, c.m.worst_tile_angle_deg, c.m.pass, c.s, c.error.c_str());
            tsv << line;
            if (!c.error.empty()) { ++errors; continue; }
            Sum& s = sums[{int(c.role), c.fp.w, c.preset}];
            ++s.n;
            s.pass += c.m.pass;
            s.psnr += c.m.psnr_db, s.min_psnr = std::min(s.min_psnr, c.m.psnr_db);
            s.tile += c.m.worst_tile_db, s.min_tile = std::min(s.min_tile, c.m.worst_tile_db);
            s.angle += c.m.mean_angle_deg, s.max_angle = std::max(s.max_angle, c.m.mean_angle_deg);
            s.max_tile_angle = std::max(s.max_tile_angle, c.m.worst_tile_angle_deg);
            s.s += c.s;
        }
    std::printf("measured %zu textures (%zu errors) -> %s\n", sample.size(), errors, (out_dir / "q4b_measure.tsv").string().c_str());
    std::printf("role\tfootprint\tpreset\tn\tpass\tmean_psnr\tmin_psnr\tmean_tile\tmin_tile\tmean_angle\tmax_angle\tmax_tile_angle\tseconds\n");
    for (const auto& [k, s] : sums)
        std::printf("%s\t%dx%d\t%s\t%zu\t%zu\t%.2f\t%.2f\t%.2f\t%.2f\t%.3f\t%.3f\t%.3f\t%.2f\n",
                    std::string(quest::texture_role_name(quest::TextureRole(std::get<0>(k)))).c_str(), std::get<1>(k), std::get<1>(k),
                    std::get<2>(k) ? "thorough" : "medium", s.n, s.pass, s.psnr / s.n, s.min_psnr, s.tile / s.n, s.min_tile,
                    s.angle / s.n, s.max_angle, s.max_tile_angle, s.s);
    return errors ? 1 : 0;
}

int run_encode(const fs::path& pc_root, const fs::path& out_dir, std::size_t limit, quest::AstcPreset preset) {
    const auto all = gpu_stream_textures(pc_root);
    std::error_code ec;
    const fs::path cache_dir = out_dir / "q4b_encode_cache";
    if (!echo::test::claim_scratch(cache_dir, {pc_root})) return 2;
    quest::QuestEncodeCache cache(cache_dir);
    quest::QuestEncodeOptions options;
    options.preset = preset;
    options.cache = &cache;
    std::ofstream report(out_dir / "q4b_report.tsv");
    report << quest::quest_texture_report_header();
    std::map<std::string, std::size_t> chosen;
    std::size_t textures = 0, skipped = 0, refused = 0, warm_encodes = 0;
    double texels = 0, cold_s = 0, warm_s = 0, load_s = 0;
    constexpr std::size_t kBatch = 64;
    for (std::size_t at = 0; at < all.size() && (limit == 0 || textures < limit);) {
        const auto t_load = Clock::now();
        std::vector<quest::QuestSourceTexture> batch;
        for (; at < all.size() && batch.size() < kBatch && (limit == 0 || textures + batch.size() < limit); ++at) {
            quest::QuestSourceTexture src;
            std::string error;
            if (load_source(all[at], true, src, error)) batch.push_back(std::move(src));
            else ++skipped;
        }
        load_s += seconds_since(t_load);
        auto t0 = Clock::now();
        const auto cold = quest::encode_textures_for_quest(batch, options, 8);
        cold_s += seconds_since(t0);
        t0 = Clock::now();
        const auto warm = quest::encode_textures_for_quest(batch, options, 8);
        warm_s += seconds_since(t0);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            for (const auto& lv : batch[i].levels) texels += double(lv.width) * lv.height;
            if (!cold[i].ok()) {
                ++refused;
                report << batch[i].name << "\t" << batch[i].pc_dxgi << "\trefused\t" << cold[i].diagnostics()[0].code << "\n";
                continue;
            }
            const auto& e = cold[i].value();
            ++chosen[std::string(quest::texture_role_name(batch[i].role)) + " " + quest::footprint_name(e.footprint) +
                     " word " + std::to_string(e.quest_format)];
            report << quest::quest_texture_report_row(batch[i], e);
            if (warm[i].ok()) warm_encodes += warm[i].value().encodes;
        }
        textures += batch.size();
    }
    std::printf("encoded %zu textures (%.1f Mtexels, every level; %zu skipped: arrays, volumes or streamed levels; %zu refused)\n",
                textures, texels / 1e6, skipped, refused);
    std::printf("preset %s: cold %.1f s, warm cache %.2f s (%zu re-encodes), decode %.1f s\n",
                preset == quest::AstcPreset::Thorough ? "thorough" : "medium", cold_s, warm_s, warm_encodes, load_s);
    for (const auto& [k, n] : chosen) std::printf("  %-14s %zu\n", k.c_str(), n);
    std::printf("report -> %s\n", (out_dir / "q4b_report.tsv").string().c_str());
    fs::remove_all(cache_dir, ec);
    return refused || warm_encodes ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    fs::path pc_root = env("ECHO_CORPUS"), q_root = env("ECHO_QUEST_CORPUS");
    fs::path out_dir = fs::path(env("LOCALAPPDATA")) / "EchoConstruct" / "cache" / "quest";
    std::string mutate, measure, encode, preset = "medium";
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--pc") pc_root = argv[i + 1];
        else if (a == "--quest") q_root = argv[i + 1];
        else if (a == "--out") out_dir = argv[i + 1];
        else if (a == "--mutate") mutate = argv[i + 1];
        else if (a == "--measure") measure = argv[i + 1];
        else if (a == "--encode") encode = argv[i + 1];
        else if (a == "--preset") preset = argv[i + 1];
    }
    if (!measure.empty() || !encode.empty()) {
        if (pc_root.empty() || (preset != "medium" && preset != "thorough")) {
            std::printf("usage: quest_texture_census --pc EXTRACT (--measure N | --encode N [--preset medium|thorough]) [--out DIR]\n");
            return 2;
        }
        if (!measure.empty()) return run_measure(pc_root, out_dir, std::stoul(measure));
        return run_encode(pc_root, out_dir, std::stoul(encode),
                          preset == "thorough" ? quest::AstcPreset::Thorough : quest::AstcPreset::Medium);
    }
    const bool wrong_footprint = mutate == "footprint";
    if (pc_root.empty() || q_root.empty() || !(mutate.empty() || wrong_footprint)) {
        std::printf("usage: quest_texture_census --pc EXTRACT --quest EXTRACT [--out DIR] [--mutate footprint]\n");
        return 2;
    }

    std::vector<Twin> twins;
    std::error_code ec;
    for (const auto& b : fs::directory_iterator(q_root, ec)) {
        const fs::path qb = b.path(), pb = pc_root / qb.filename();
        const fs::path qdir = qb / "CGTextureResourceAndroid", pdir = pb / "CGTextureResourceWin10";
        if (!fs::is_directory(qdir) || !fs::is_directory(pdir)) continue;
        fs::path qgpu, pgpu;
        for (const auto& e : fs::directory_iterator(qdir, ec)) {
            const fs::path name = e.path().filename();
            if (!fs::exists(pdir / name)) continue;
            if (qgpu.empty()) qgpu = sidecar_dir(qb, name), pgpu = sidecar_dir(pb, name);
            if (fs::file_size(pdir / name) != codecs::TextureResource::kPayloadStart) continue;   // inline payload
            twins.push_back({name.stem().string(), pdir / name, pgpu / name, e.path(), qgpu / name});
        }
    }

    std::vector<Outcome> outcomes(twins.size());
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> pool;
    const unsigned threads = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    for (unsigned t = 0; t < threads; ++t)
        pool.emplace_back([&] {
            AstcDecoder astc;
            for (std::size_t i; (i = next++) < twins.size();) outcomes[i] = judge(twins[i], astc, wrong_footprint);
        });
    for (auto& t : pool) t.join();

    // The decoder must be deterministic: the first twins again, on a fresh decoder.
    std::size_t repeat_mismatch = 0;
    {
        AstcDecoder astc;
        for (std::size_t i = 0; i < std::min<std::size_t>(32, twins.size()); ++i) {
            const Outcome again = judge(twins[i], astc, wrong_footprint);
            if (again.rule_db != outcomes[i].rule_db || again.other_db != outcomes[i].other_db) ++repeat_mismatch;
        }
    }

    fs::create_directories(out_dir, ec);
    std::ofstream tsv(out_dir / "texture_gate.tsv");
    tsv << "texture\tpc_dxgi\twidth\theight\trule_db\tother_db\tcoarse_db\traw_equal\traw_swizzled\terror\n";
    struct Row {
        std::size_t n = 0, rule_ok = 0, other_low = 0, raw_equal = 0, raw_swz = 0, errors = 0, unexplained = 0;
        std::vector<std::size_t> explained;
    };
    std::map<std::uint32_t, Row> per_format;
    double min_coarse_above_floor = 99.0;
    for (std::size_t i = 0; i < twins.size(); ++i) {
        const Outcome& o = outcomes[i];
        char line[512];
        std::snprintf(line, sizeof line, "%s\t%u\t%u\t%u\t%.2f\t%.2f\t%.2f\t%d\t%d\t%s\n", twins[i].name.c_str(), o.dxgi, o.w,
                      o.h, o.rule_db, o.other_db, o.coarse_db, o.raw_equal, o.raw_swizzled, o.error.c_str());
        tsv << line;
        Row& r = per_format[o.dxgi];
        ++r.n;
        if (!o.error.empty()) ++r.errors;
        else if (o.raw) r.raw_equal += o.raw_equal, r.raw_swz += o.raw_swizzled;
        else {
            r.rule_ok += o.rule_db >= kRuleBarDb;
            r.other_low += o.other_db < kOtherBarDb;
            if (o.rule_db >= kFloorDb) min_coarse_above_floor = std::min(min_coarse_above_floor, o.coarse_db);
            else if (o.coarse_db < kCoarseBarDb) r.explained.push_back(i);
            else ++r.unexplained;
        }
    }

    bool pass = !twins.empty() && repeat_mismatch == 0;
    std::printf("format gate over %zu GPU-stream twins (%s)%s\n", twins.size(), (out_dir / "texture_gate.tsv").string().c_str(),
                wrong_footprint ? " MUTATED: wrong footprint" : "");
    std::printf("  pc_dxgi  twins  errors  rule>=20dB  other<15dB  <20dB_explained  <20dB_unexplained  raw_equal  raw_swizzled  verdict\n");
    const auto rules = quest::quest_format_rules();
    // The 90% bar asks whether a footprint fits, so it pools the PC formats that share it: 4 BC5 twins
    // alone cannot carry a percentage. The floor and the discrimination arm stay per PC format.
    struct Footprint { std::size_t n = 0, rule_ok = 0; };
    std::map<std::uint32_t, Footprint> per_footprint;
    for (const auto& [dxgi, r] : per_format) {
        const auto rule = std::find_if(rules.begin(), rules.end(), [&](const auto& f) { return f.pc_dxgi == dxgi; });
        const bool raw = rule != rules.end() && rule->block_w == 1;
        // The hypotheses only compete for the 8x8 formats (2 bits per texel: 8x8 at full size or 4x4
        // at half size). A 4x4 format has the PC size at full resolution, so its other arm is shown only.
        const bool discriminate = rule != rules.end() && rule->block_w == 8;
        bool ok;
        if (raw) ok = r.raw_equal + r.raw_swz + r.errors == r.n && (r.raw_equal > 0) != (r.raw_swz > 0);
        else {
            ok = r.errors == 0 && r.unexplained == 0 && (!discriminate || r.other_low * 100 >= 95 * r.n);
            Footprint& f = per_footprint[rule == rules.end() ? 0 : rule->block_w << 8 | rule->block_h];
            f.n += r.n - r.explained.size();
            f.rule_ok += r.rule_ok;
        }
        pass = pass && ok;
        std::printf("  %7u  %5zu  %6zu  %10zu  %10zu  %15zu  %17zu  %9zu  %12zu  %s\n", dxgi, r.n, r.errors, r.rule_ok,
                    r.other_low, r.explained.size(), r.unexplained, r.raw_equal, r.raw_swz, ok ? "PASS" : "STOP");
        for (const std::size_t i : r.explained)
            std::printf("           explained: %s %ux%u rule %.2f dB, visible texels %.2f dB, 8x8 block means %.2f dB, other %.2f dB\n",
                        twins[i].name.c_str(), outcomes[i].w, outcomes[i].h, outcomes[i].rule_db, outcomes[i].visible_db,
                        outcomes[i].coarse_db, outcomes[i].other_db);
    }
    for (const auto& [dims, f] : per_footprint) {
        const bool ok = f.rule_ok * 100 >= 90 * f.n;
        pass = pass && ok;
        std::printf("  ASTC %ux%u: %zu of %zu twins >= 20 dB, decoder sanity (explained outliers left out): %s\n", dims >> 8, dims & 0xFF,
                    f.rule_ok, f.n, ok ? "PASS" : "STOP");
    }
    std::printf("lowest 8x8 block-mean PSNR among twins at >= 20 dB: %.2f dB\n", min_coarse_above_floor);
    std::printf("decoder repeat: %zu of %zu differ\n", repeat_mismatch, std::min<std::size_t>(32, twins.size()));
    std::printf("GATE %s\n", pass ? "PASS" : "STOP");
    return pass ? 0 : 1;
}
