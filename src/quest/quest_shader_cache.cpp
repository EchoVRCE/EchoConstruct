#include <echo/foundation/primitives.hpp>
#include <echo/quest/quest_shader_cache.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <process.h>

#include <miniz.h>

#include <echo/foundation/app_data.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>

namespace echo::quest {
namespace {

constexpr u32 kFileMagic = 0x32485351u;   // 'QSH2' little-endian
constexpr u32 kFileVersion = 1;

std::span<const u8> bytes_of(std::string_view s) { return {reinterpret_cast<const u8*>(s.data()), s.size()}; }

std::string hex(std::span<const u8> b) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(b.size() * 2);
    for (const u8 v : b) { out += digits[v >> 4]; out += digits[v & 15]; }
    return out;
}

class Writer {
public:
    void u32v(u32 v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<u8>(v >> (8 * i))); }
    void u64v(u64 v) { u32v(static_cast<u32>(v)); u32v(static_cast<u32>(v >> 32)); }
    void u8v(u8 v) { out.push_back(v); }
    void f32v(f32 v) { u32 bits; std::memcpy(&bits, &v, 4); u32v(bits); }
    void bytes(std::span<const u8> b) { u32v(static_cast<u32>(b.size())); out.insert(out.end(), b.begin(), b.end()); }
    void str(const std::string& s) { bytes(bytes_of(s)); }
    std::vector<u8> out;
};

class Reader {
public:
    explicit Reader(std::span<const u8> b) : b_(b) {}
    bool ok() const { return ok_; }
    u32 u32v() {
        if (!need(4)) return 0;
        u32 v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<u32>(b_[at_ + i]) << (8 * i);
        at_ += 4;
        return v;
    }
    u64 u64v() { const u64 lo = u32v(); return lo | static_cast<u64>(u32v()) << 32; }
    u8 u8v() { if (!need(1)) return 0; return b_[at_++]; }
    f32 f32v() { const u32 bits = u32v(); f32 v; std::memcpy(&v, &bits, 4); return v; }
    std::span<const u8> bytes() {
        const u32 n = u32v();
        if (!need(n)) return {};
        const auto out = b_.subspan(at_, n);
        at_ += n;
        return out;
    }
    std::string str() { const auto b = bytes(); return {reinterpret_cast<const char*>(b.data()), b.size()}; }
    u32 count(u32 min_bytes_each) {   // a vector length that the remaining bytes can hold
        const u32 n = u32v();
        if (ok_ && static_cast<u64>(n) * min_bytes_each > b_.size() - at_) ok_ = false;
        return ok_ ? n : 0;
    }
    std::size_t at() const { return at_; }

private:
    bool need(std::size_t n) {
        if (ok_ && b_.size() - at_ >= n) return true;
        ok_ = false;
        return false;
    }
    std::span<const u8> b_;
    std::size_t at_ = 0;
    bool ok_ = true;
};

void write_plan(Writer& w, const BindPlan& p) {
    w.u32v(p.version);
    w.u32v(static_cast<u32>(p.cbs.size()));
    for (const auto& cb : p.cbs) {
        w.u8v(cb.slot); w.str(cb.name); w.u32v(cb.size); w.u64v(cb.layout_hash);
        w.u32v(static_cast<u32>(cb.leaves.size()));
        for (const spv::Leaf& l : cb.leaves) {
            w.str(l.path);
            w.u32v(static_cast<u32>(l.index_chain.size()));
            for (const u32 i : l.index_chain) w.u32v(i);
            w.u64v(l.key); w.u32v(l.spv_offset); w.u32v(l.hlsl_offset); w.u32v(l.size);
            w.u8v(static_cast<u8>(l.scalar)); w.u8v(l.rows); w.u8v(l.cols); w.u8v(l.row_major);
            w.u32v(l.matrix_stride); w.u32v(l.array_len); w.u32v(l.array_stride_hlsl); w.u8v(l.read);
        }
    }
    w.u32v(static_cast<u32>(p.textures.size()));
    for (const auto& t : p.textures) {
        w.u8v(t.reg); w.u64v(t.name_key); w.str(t.name); w.u32v(t.spv_binding); w.u8v(t.dim);
        w.u8v(t.arrayed); w.u8v(t.engine_named); w.u8v(t.read);
    }
    w.u32v(static_cast<u32>(p.buffers.size()));
    for (const auto& b : p.buffers) { w.u8v(b.reg); w.str(b.block_struct); w.u32v(b.record_size); }
    w.u32v(p.sampler_mask);
    w.u32v(static_cast<u32>(p.synthesized_inputs.size()));
    for (const auto& s : p.synthesized_inputs) w.str(s);
    w.u8v(p.writes_target1);
}

bool read_plan(Reader& r, BindPlan& p) {
    p.version = r.u32v();
    if (p.version != kQuestBindPlanVersion) return false;
    p.cbs.resize(r.count(4 * 4));
    for (auto& cb : p.cbs) {
        cb.slot = r.u8v(); cb.name = r.str(); cb.size = r.u32v(); cb.layout_hash = r.u64v();
        cb.leaves.resize(r.count(48));
        for (spv::Leaf& l : cb.leaves) {
            l.path = r.str();
            l.index_chain.resize(r.count(4));
            for (u32& i : l.index_chain) i = r.u32v();
            l.key = r.u64v(); l.spv_offset = r.u32v(); l.hlsl_offset = r.u32v(); l.size = r.u32v();
            l.scalar = static_cast<spv::Scalar>(r.u8v()); l.rows = r.u8v(); l.cols = r.u8v(); l.row_major = r.u8v() != 0;
            l.matrix_stride = r.u32v(); l.array_len = r.u32v(); l.array_stride_hlsl = r.u32v(); l.read = r.u8v() != 0;
        }
    }
    p.textures.resize(r.count(16));
    for (auto& t : p.textures) {
        t.reg = r.u8v(); t.name_key = r.u64v(); t.name = r.str(); t.spv_binding = r.u32v(); t.dim = r.u8v();
        t.arrayed = r.u8v() != 0; t.engine_named = r.u8v() != 0; t.read = r.u8v() != 0;
    }
    p.buffers.resize(r.count(9));
    for (auto& b : p.buffers) { b.reg = r.u8v(); b.block_struct = r.str(); b.record_size = r.u32v(); }
    p.sampler_mask = r.u32v();
    p.synthesized_inputs.resize(r.count(4));
    for (auto& s : p.synthesized_inputs) s = r.str();
    p.writes_target1 = r.u8v() != 0;
    return r.ok();
}

Diagnostic corrupt(const std::filesystem::path& file, const char* why) {
    return Diagnostic{Severity::Info, "QSH.CACHE.CORRUPT", echo::path_utf8(file) + ": " + why + "; deleted and rebuilt", "quest shader cache", std::nullopt};
}

}  // namespace

std::array<u8, 32> sha256_parts(std::span<const std::span<const u8>> parts) {
    std::array<u8, 32> out{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) != 0) std::abort();
    for (const auto& part : parts)
        BCryptHashData(hash, const_cast<PUCHAR>(part.data()), static_cast<ULONG>(part.size()), 0);
    BCryptFinishHash(hash, out.data(), static_cast<ULONG>(out.size()), 0);
    BCryptDestroyHash(hash);
    return out;
}

QuestShaderCache::QuestShaderCache(std::filesystem::path root) : root_(std::move(root)) {}

std::filesystem::path QuestShaderCache::default_root() {
    wchar_t* value = nullptr;
    std::size_t len = 0;
    std::filesystem::path out;
    if (_wdupenv_s(&value, &len, L"LOCALAPPDATA") == 0 && value && value[0])
        out = std::filesystem::path(value) / L"EchoConstruct" / L"cache" / L"quest_shaders";
    std::free(value);
    return app_data_place(L"cache/quest_shaders", out);
}

ProgramKey QuestShaderCache::key_of(std::span<const u32> fs_module, std::string_view compiler_identity) {
    static const std::array<u8, 32> qvsout = [] {
        const std::span<const u8> text = bytes_of(quest_vs_out_text());
        return sha256_parts(std::span(&text, 1));
    }();
    const u32 versions[2] = {kQuestBindPlanVersion, kQuestTranslatorVersion};
    const std::string_view identity = qsh_test_seams().key_ignores_identity ? std::string_view() : compiler_identity;
    const std::span<const u8> parts[] = {
        bytes_of("QSH2"),
        {reinterpret_cast<const u8*>(fs_module.data()), fs_module.size_bytes()},
        {reinterpret_cast<const u8*>(versions), sizeof versions},
        bytes_of(kSpirvCrossTag),
        bytes_of(identity),
        qvsout,
    };
    return sha256_parts(parts);
}

std::filesystem::path QuestShaderCache::path_of(const ProgramKey& key) const {
    const std::string name = hex(key);
    return root_ / name.substr(0, 2) / (name + ".qsh");
}

std::vector<u8> serialize_program(const QuestProgram& p) {
    Writer w;
    w.u32v(kFileMagic);
    w.u32v(kFileVersion);
    w.out.insert(w.out.end(), p.key.begin(), p.key.end());
    w.bytes(p.dxbc);
    write_plan(w, p.plan);
    w.f32v(p.compile_ms);
    w.u32v(static_cast<u32>(mz_crc32(MZ_CRC32_INIT, w.out.data(), w.out.size())));
    return std::move(w.out);
}

std::optional<QuestProgram> parse_program(std::span<const u8> file) {
    if (file.size() < 4 + 4 + 32 + 4 + 4) return std::nullopt;
    const std::size_t body = file.size() - 4;
    u32 crc = 0;
    std::memcpy(&crc, file.data() + body, 4);
    if (crc != static_cast<u32>(mz_crc32(MZ_CRC32_INIT, file.data(), body))) return std::nullopt;
    Reader r(file.first(body));
    if (r.u32v() != kFileMagic || r.u32v() != kFileVersion) return std::nullopt;
    QuestProgram p;
    for (u8& k : p.key) k = r.u8v();
    const auto dxbc = r.bytes();
    p.dxbc.assign(dxbc.begin(), dxbc.end());
    if (!read_plan(r, p.plan)) return std::nullopt;
    p.compile_ms = r.f32v();
    if (!r.ok() || r.at() != body) return std::nullopt;
    return p;
}

std::optional<QuestProgram> QuestShaderCache::load(const ProgramKey& key, std::vector<Diagnostic>* notes) {
    require_no_driver_lock("QuestShaderCache::load");
    if (root_.empty()) return std::nullopt;
    const std::filesystem::path file = path_of(key);
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    if (!in) return std::nullopt;
    std::vector<u8> bytes(static_cast<std::size_t>(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    const bool read = static_cast<bool>(in);
    in.close();
    std::optional<QuestProgram> p = read ? parse_program(bytes) : std::nullopt;
    if (p && p->key != key) p.reset();
    if (!p) {
        std::error_code ec;
        std::filesystem::remove(file, ec);
        if (notes) notes->push_back(corrupt(file, read ? "truncated, bad CRC, wrong version or wrong key" : "unreadable"));
        return std::nullopt;
    }
    ++loads_;
    return p;
}

bool QuestShaderCache::store(const QuestProgram& p) {
    require_no_driver_lock("QuestShaderCache::store");
    if (root_.empty()) return false;
    const std::filesystem::path file = path_of(p.key);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::filesystem::path tmp = file;
    tmp += L".tmp-" + std::to_wstring(_getpid());
    const std::vector<u8> bytes = serialize_program(p);
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) { out.close(); std::filesystem::remove(tmp, ec); return false; }
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) { std::filesystem::remove(tmp, ec); return false; }
    ++stores_;
    return true;
}

namespace {
std::filesystem::path marker_path(const std::filesystem::path& root, std::string_view content_key, std::string_view identity) {
    const std::span<const u8> parts[] = {bytes_of(content_key), bytes_of("|"), bytes_of(identity)};
    return root / L"warm" / (hex(sha256_parts(parts)) + ".mark");
}
}  // namespace

bool QuestShaderCache::warm_marker(std::string_view content_key, std::string_view compiler_identity) const {
    if (root_.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(marker_path(root_, content_key, compiler_identity), ec);
}

void QuestShaderCache::set_warm_marker(std::string_view content_key, std::string_view compiler_identity) {
    if (root_.empty()) return;
    const std::filesystem::path file = marker_path(root_, content_key, compiler_identity);
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << content_key << '\n' << compiler_identity << '\n';
}

}  // namespace echo::quest
