#include <echo/quest/quest_compiler.hpp>

#include <echo/foundation/worker_pool.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3dcompiler.h>
#include <d3d12shader.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>

static_assert(echo::quest::kQuestFxcFlags == (D3DCOMPILE_PACK_MATRIX_ROW_MAJOR | D3DCOMPILE_OPTIMIZATION_LEVEL1));
static_assert(echo::quest::kSvcMatrixRows == D3D_SVC_MATRIX_ROWS && echo::quest::kSvcMatrixColumns == D3D_SVC_MATRIX_COLUMNS);

namespace echo::quest {
namespace {

thread_local ThreadRole t_role = ThreadRole::Other;

bool guard_default() {
#ifndef NDEBUG
    return true;
#else
    char* value = nullptr;
    std::size_t len = 0;
    const bool on = _dupenv_s(&value, &len, "ECHO_LOCK_GUARD") == 0 && value && value[0] == '1';
    std::free(value);
    return on;
#endif
}

std::atomic<bool>& guard_flag() {
    static std::atomic<bool> on{guard_default()};
    return on;
}

Diagnostic blocking(const char* code, std::string message) {
    return Diagnostic{Severity::Blocking, code, std::move(message), "quest PS compiler", std::nullopt};
}

template <class T>
struct ComPtr {
    T* p = nullptr;
    ~ComPtr() { if (p) p->Release(); }
    T** put() { return &p; }
    T* operator->() const { return p; }
};

u32 leaf_size(const D3D12_SHADER_TYPE_DESC& t) {
    u32 element = 0;
    if (t.Class == D3D_SVC_MATRIX_ROWS) element = (t.Rows - 1) * 16 + t.Columns * 4;
    else if (t.Class == D3D_SVC_MATRIX_COLUMNS) element = (t.Columns - 1) * 16 + t.Rows * 4;
    else element = t.Rows * t.Columns * 4;
    return t.Elements > 1 ? (t.Elements - 1) * ((element + 15) & ~15u) + element : element;
}

u32 struct_extent(ID3D12ShaderReflectionType* type) {
    D3D12_SHADER_TYPE_DESC td{};
    type->GetDesc(&td);
    u32 end = 0;
    for (UINT m = 0; m < td.Members; ++m) {
        ID3D12ShaderReflectionType* member = type->GetMemberTypeByIndex(m);
        D3D12_SHADER_TYPE_DESC md{};
        member->GetDesc(&md);
        u32 size = 0;
        if (md.Class == D3D_SVC_STRUCT) {
            const u32 one = struct_extent(member);
            size = md.Elements > 1 ? (md.Elements - 1) * ((one + 15) & ~15u) + one : one;
        } else {
            size = leaf_size(md);
        }
        end = std::max(end, md.Offset + size);
    }
    return end;
}

// Leaves depth-first, arrays of structs expanded per element, so each index_chain matches C1's.
void flatten(ID3D12ShaderReflectionType* type, std::vector<u32>& chain, const std::string& name, u32 base, std::vector<CompiledVar>& out) {
    D3D12_SHADER_TYPE_DESC td{};
    type->GetDesc(&td);
    if (td.Class != D3D_SVC_STRUCT) {
        out.push_back({chain, name, base, leaf_size(td), static_cast<u8>(td.Class), static_cast<u8>(td.Rows), static_cast<u8>(td.Columns), td.Elements});
        return;
    }
    const u32 elements = td.Elements ? td.Elements : 1;
    const u32 stride = (struct_extent(type) + 15) & ~15u;
    for (u32 e = 0; e < elements; ++e) {
        if (td.Elements) chain.push_back(e);
        for (UINT m = 0; m < td.Members; ++m) {
            ID3D12ShaderReflectionType* member = type->GetMemberTypeByIndex(m);
            D3D12_SHADER_TYPE_DESC md{};
            member->GetDesc(&md);
            chain.push_back(m);
            flatten(member, chain, name + "." + type->GetMemberTypeName(m), base + e * stride + md.Offset, out);
            chain.pop_back();
        }
        if (td.Elements) chain.pop_back();
    }
}

std::string file_version(HMODULE module) {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(module, path, MAX_PATH)) return "unknown";
    DWORD handle = 0;
    const DWORD size = GetFileVersionInfoSizeW(path, &handle);
    if (!size) return "unknown";
    std::vector<u8> info(size);
    VS_FIXEDFILEINFO* fixed = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path, 0, size, info.data()) || !VerQueryValueW(info.data(), L"\\", reinterpret_cast<void**>(&fixed), &len) || !fixed)
        return "unknown";
    char text[64];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u", HIWORD(fixed->dwFileVersionMS), LOWORD(fixed->dwFileVersionMS),
                  HIWORD(fixed->dwFileVersionLS), LOWORD(fixed->dwFileVersionLS));
    return text;
}

constexpr char kWarmPs[] = "float4 main() : SV_Target0 { return 0; }";

class FxcCompiler final : public IQuestCompiler {
public:
    FxcCompiler(pD3DCompile compile, decltype(&D3DReflect) reflect, std::string identity)
        : compile_(compile), reflect_(reflect), identity_(std::move(identity)) {}

    std::string_view identity() const override { return identity_; }

    void warm() override { (void)compile_ps(kWarmPs, "main"); }

    Result<std::vector<u8>> compile_ps(std::string_view hlsl, std::string_view entry) override {
        require_no_driver_lock("IQuestCompiler::compile_ps");
        const std::string entry_z(entry);
        ComPtr<ID3DBlob> code, errors;
        const HRESULT hr = compile_(hlsl.data(), hlsl.size(), "qps", nullptr, nullptr, entry_z.c_str(), "ps_5_1",
                                    kQuestFxcFlags, 0, code.put(), errors.put());
        if (FAILED(hr) || !code.p) {
            std::string text = errors.p ? std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "";
            std::string first;
            std::size_t at = 0;
            for (int line = 0; line < 4 && at < text.size(); ++line) {
                const std::size_t stop = std::min(text.find('\n', at), text.size());
                first += (line ? " | " : "") + text.substr(at, stop - at);
                at = stop + 1;
            }
            char hr_text[16];
            std::snprintf(hr_text, sizeof hr_text, "0x%08lX", static_cast<unsigned long>(hr));
            return std::vector{blocking("QSH.COMPILE.FAIL", std::string("FXC ps_5_1 ") + hr_text + ": " + first)};
        }
        const auto* bytes = static_cast<const u8*>(code->GetBufferPointer());
        return std::vector<u8>(bytes, bytes + code->GetBufferSize());
    }

    Result<CompiledReflection> reflect(std::span<const u8> dxbc) override {
        ComPtr<ID3D12ShaderReflection> r;
        if (FAILED(reflect_(dxbc.data(), dxbc.size(), __uuidof(ID3D12ShaderReflection), reinterpret_cast<void**>(r.put()))))
            return std::vector{blocking("QSH.COMPILE.FAIL", "D3DReflect refused the compiled DXBC")};
        D3D12_SHADER_DESC desc{};
        r->GetDesc(&desc);
        CompiledReflection out;
        out.input_params = desc.InputParameters;
        out.output_params = desc.OutputParameters;
        for (UINT b = 0; b < desc.BoundResources; ++b) {
            D3D12_SHADER_INPUT_BIND_DESC bd{};
            r->GetResourceBindingDesc(b, &bd);
            out.bindings.push_back({bd.Name, static_cast<u8>(bd.Type), static_cast<u8>(bd.Dimension), bd.BindPoint, bd.Space, bd.BindCount});
        }
        for (UINT c = 0; c < desc.ConstantBuffers; ++c) {
            ID3D12ShaderReflectionConstantBuffer* cb = r->GetConstantBufferByIndex(c);
            D3D12_SHADER_BUFFER_DESC cd{};
            cb->GetDesc(&cd);
            CompiledCBuffer ccb{cd.Name, 0, 0, cd.Size, {}};
            D3D12_SHADER_INPUT_BIND_DESC bd{};
            if (SUCCEEDED(r->GetResourceBindingDescByName(cd.Name, &bd))) { ccb.bind_point = bd.BindPoint; ccb.space = bd.Space; }
            for (UINT v = 0; v < cd.Variables; ++v) {
                ID3D12ShaderReflectionVariable* var = cb->GetVariableByIndex(v);
                D3D12_SHADER_VARIABLE_DESC vd{};
                var->GetDesc(&vd);
                std::vector<u32> chain{v};
                flatten(var->GetType(), chain, vd.Name, vd.StartOffset, ccb.vars);
            }
            out.cbuffers.push_back(std::move(ccb));
        }
        return out;
    }

private:
    pD3DCompile compile_;
    decltype(&D3DReflect) reflect_;
    std::string identity_;
};

}  // namespace

void set_thread_role(ThreadRole role) noexcept {
    t_role = role;
    if (role == ThreadRole::QuestWorker) set_driver_lock_check(&check_driver_lock_acquire);
}
ThreadRole thread_role() noexcept { return t_role; }
bool this_thread_holds_driver_lock() noexcept { return holds_marked_lock(); }
void set_lock_guard(bool on) noexcept { guard_flag() = on; }
bool lock_guard_on() noexcept { return guard_flag(); }

void require_no_driver_lock(const char* where) {
    if (lock_guard_on() && this_thread_holds_driver_lock())
        throw LockGuardViolation(std::string(where) + " ran while this thread holds the GPU driver lock");
}

void check_driver_lock_acquire(const char* where) {
    if (lock_guard_on() && t_role == ThreadRole::QuestWorker)
        throw LockGuardViolation(std::string(where) + ": a Quest compile worker tried to take the GPU driver lock");
}

Diagnostic driver_lock_refusal(const std::string& what) {
    return Diagnostic{Severity::Blocking, "QSH.THREAD.DRIVER_LOCK", what, "quest compile queue", std::nullopt};
}

Result<std::unique_ptr<IQuestCompiler>> load_fxc_compiler() {
    HMODULE dll = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dll) return std::vector{blocking("QSH.COMPILER.ABSENT", "d3dcompiler_47.dll is not in System32; Quest-only shaders draw MaterialOnly")};
    HMODULE pinned = nullptr;
    // A returning FXC frame must never land in unmapped code, whatever the teardown order.
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(dll), &pinned);
    const auto compile = reinterpret_cast<pD3DCompile>(GetProcAddress(dll, "D3DCompile"));
    const auto reflect = reinterpret_cast<decltype(&D3DReflect)>(GetProcAddress(dll, "D3DReflect"));
    if (!compile || !reflect) return std::vector{blocking("QSH.COMPILER.ABSENT", "d3dcompiler_47.dll has no D3DCompile/D3DReflect export")};
    char flags[16];
    std::snprintf(flags, sizeof flags, "0x%X", kQuestFxcFlags);
    std::unique_ptr<IQuestCompiler> out = std::make_unique<FxcCompiler>(compile, reflect, "d3dcompiler_47 " + file_version(dll) + " ps_5_1 flags=" + flags);
    return out;
}

}  // namespace echo::quest
