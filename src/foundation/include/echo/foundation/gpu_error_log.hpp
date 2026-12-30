#pragma once

// The gpu-error log: written to <app data>\gpu-error.log when the graphics device is lost, so a tester's
// report names the GPU, the driver, what the GPU supports and why the device went away.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

namespace echo::gpusafe {

inline const char* device_lost_name(HRESULT reason) {
    switch (reason) {
    case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
    case DXGI_ERROR_DEVICE_HUNG: return "DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
    case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
    default: return "unrecognised reason";
    }
}

inline const char* device_lost_meaning(HRESULT reason) {
    switch (reason) {
    case DXGI_ERROR_INVALID_CALL:
        return "the editor made a graphics call this GPU's driver rejected. This is an editor bug, not a driver reset.";
    case DXGI_ERROR_DEVICE_HUNG: return "the GPU stopped responding to the editor's commands.";
    case DXGI_ERROR_DEVICE_RESET: return "the graphics driver reset the GPU.";
    case DXGI_ERROR_DEVICE_REMOVED: return "the GPU was removed, or its driver was updated or restarted.";
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "the graphics driver failed internally.";
    case E_OUTOFMEMORY: return "the GPU ran out of memory.";
    default: return "the device was lost for a reason this editor does not recognise.";
    }
}

namespace detail {

template <class Interface>
struct Released {
    Interface* p = nullptr;
    ~Released() {
        if (p) p->Release();
    }
};

inline std::string utf8(const wchar_t* text) {
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string out(static_cast<std::size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

inline void write_adapter(std::ofstream& out, ID3D12Device* device) {
    Released<IDXGIFactory4> factory;
    Released<IDXGIAdapter1> adapter;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory.p)))
        || FAILED(factory.p->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&adapter.p)))) {
        out << "adapter\tunavailable\n";
        return;
    }
    DXGI_ADAPTER_DESC1 desc{};
    adapter.p->GetDesc1(&desc);
    char ids[96];
    std::snprintf(ids, sizeof ids, "vendor 0x%04X device 0x%04X revision %u, %llu MB dedicated", desc.VendorId,
                  desc.DeviceId, desc.Revision, static_cast<unsigned long long>(desc.DedicatedVideoMemory >> 20));
    out << "adapter\t" << utf8(desc.Description) << "\t" << ids << "\n";
    LARGE_INTEGER umd{};
    if (SUCCEEDED(adapter.p->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd))) {
        char version[48];
        std::snprintf(version, sizeof version, "%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart),
                      HIWORD(umd.LowPart), LOWORD(umd.LowPart));
        out << "driver\t" << version << "\n";
    } else {
        out << "driver\tunavailable\n";
    }
}

inline void write_support(std::ofstream& out, ID3D12Device* device) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D12_FEATURE_DATA_FEATURE_LEVELS level{static_cast<UINT>(std::size(levels)), levels};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &level, sizeof level))) {
        const unsigned max = level.MaxSupportedFeatureLevel;
        out << "feature_level\t" << (max >> 12) << "_" << ((max >> 8) & 0xF) << "\n";
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options))) {
        out << "resource_binding_tier\t" << options.ResourceBindingTier << "\n"
            << "resource_heap_tier\t" << options.ResourceHeapTier << "\n"
            << "tiled_resources_tier\t" << options.TiledResourcesTier << "\n"
            << "typed_uav_load_additional_formats\t" << (options.TypedUAVLoadAdditionalFormats ? 1 : 0) << "\n";
    } else {
        out << "options\tunavailable\n";
    }
    for (D3D_SHADER_MODEL model : {D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5, D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3,
                                   D3D_SHADER_MODEL_6_2, D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0, D3D_SHADER_MODEL_5_1}) {
        D3D12_FEATURE_DATA_SHADER_MODEL shader{model};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader, sizeof shader))) {
            out << "shader_model\t" << (shader.HighestShaderModel >> 4) << "." << (shader.HighestShaderModel & 0xF) << "\n";
            break;
        }
    }
}

inline const char* breadcrumb_op_name(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
    case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
    case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
    case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
    case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
    case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
    case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
    case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
    case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
    case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
    case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
    case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
    case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION: return "BeginSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION: return "EndSubmission";
    case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT: return "AtomicCopyBufferUINT";
    case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION: return "SetProtectedResourceSession";
    default: return nullptr;
    }
}

// Names come from SetName and markers; a path in one is cut to its last component, so no user path reaches the log.
inline std::string loggable_name(std::string text) {
    const std::size_t slash = text.find_last_of("/\\");
    if (slash != std::string::npos) text.erase(0, slash + 1);
    for (char& c : text)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    constexpr std::size_t kLongest = 160;
    if (text.size() > kLongest) text.resize(kLongest);
    return text.empty() ? "?" : text;
}

inline std::string op_text(const D3D12_AUTO_BREADCRUMB_OP* history, UINT index) {
    const char* name = breadcrumb_op_name(history[index]);
    return "op " + std::to_string(index) + " " + (name ? name : "kind " + std::to_string(static_cast<int>(history[index])));
}

// The event stack and the latest marker in force at op `index`, from the list's breadcrumb contexts:
// "Depth prepass > batch 12 material ...".
inline std::string op_context(const D3D12_AUTO_BREADCRUMB_NODE1& node, UINT index) {
    std::vector<const wchar_t*> text_at(index + 1, nullptr);
    for (UINT c = 0; c < node.BreadcrumbContextsCount; ++c) {
        const D3D12_DRED_BREADCRUMB_CONTEXT& context = node.pBreadcrumbContexts[c];
        if (context.BreadcrumbIndex <= index) text_at[context.BreadcrumbIndex] = context.pContextString;
    }
    std::vector<std::string> events;
    std::string              marker;
    for (UINT i = 0; i <= index; ++i) {
        const std::string text = text_at[i] ? loggable_name(utf8(text_at[i])) : std::string();
        switch (node.pCommandHistory[i]) {
        case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT:
            events.push_back(text.empty() ? "?" : text);
            marker.clear();
            break;
        case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT:
            if (i < index && !events.empty()) events.pop_back();
            marker.clear();
            break;
        case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: marker = text; break;
        default: break;
        }
    }
    if (!marker.empty()) events.push_back(marker);
    std::string out;
    for (const std::string& e : events) out += (out.empty() ? "" : " > ") + e;
    return out.empty() ? "no marker" : out;
}

inline void write_allocations(std::ostream& out, const char* key, const D3D12_DRED_ALLOCATION_NODE1* node) {
    constexpr unsigned kListedAllocations = 16;
    for (unsigned n = 0; node && n < kListedAllocations; node = node->pNext, ++n) {
        const std::string name = node->ObjectNameW ? utf8(node->ObjectNameW) : node->ObjectNameA ? node->ObjectNameA : "";
        out << key << "\t" << loggable_name(name) << "\tallocation type " << static_cast<int>(node->AllocationType) << "\n";
    }
}

inline void write_breadcrumbs(std::ostream& out, const D3D12_AUTO_BREADCRUMB_NODE1* head) {
    constexpr unsigned kListedLists = 16;
    unsigned lists = 0, unfinished = 0;
    for (const D3D12_AUTO_BREADCRUMB_NODE1* node = head; node; node = node->pNext) {
        ++lists;
        const UINT done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;
        if (done >= node->BreadcrumbCount) continue;
        if (++unfinished > kListedLists) continue;
        const std::string list = loggable_name(node->pCommandListDebugNameA ? node->pCommandListDebugNameA : "");
        const int next_op = node->pCommandHistory ? static_cast<int>(node->pCommandHistory[done]) : -1;
        char line[96];
        std::snprintf(line, sizeof line, "stopped at op %u of %u, next op %d", done, node->BreadcrumbCount, next_op);
        out << "dred_list\t" << list << "\t"
            << loggable_name(node->pCommandQueueDebugNameA ? node->pCommandQueueDebugNameA : "") << "\t" << line << "\n";
        if (!node->pCommandHistory) continue;
        if (done > 0)
            out << "dred_last_done\t" << list << "\t" << op_text(node->pCommandHistory, done - 1) << "\t"
                << op_context(*node, done - 1) << "\n";
        out << "dred_failing\t" << list << "\t" << op_text(node->pCommandHistory, done) << "\t" << op_context(*node, done)
            << "\n";
    }
    out << "dred\t" << lists << " command lists recorded, " << unfinished << " unfinished\n";
}

inline void write_page_fault(std::ostream& out, const D3D12_DRED_PAGE_FAULT_OUTPUT1& fault) {
    if (fault.PageFaultVA != 0) {
        char va[32];
        std::snprintf(va, sizeof va, "0x%llX", static_cast<unsigned long long>(fault.PageFaultVA));
        out << "dred_page_fault\t" << va << "\n";
        if (!fault.pHeadExistingAllocationNode && !fault.pHeadRecentFreedAllocationNode)
            out << "dred_page_fault_owner\tno live or recently freed allocation holds this address\n";
        write_allocations(out, "dred_page_fault_owner", fault.pHeadExistingAllocationNode);
        write_allocations(out, "dred_page_fault_freed_owner", fault.pHeadRecentFreedAllocationNode);
    }
}

inline void write_dred(std::ostream& out, ID3D12Device* device) {
    Released<ID3D12DeviceRemovedExtendedData1> dred;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred.p))) || FAILED(dred.p->GetAutoBreadcrumbsOutput1(&crumbs))) {
        out << "dred\tno breadcrumbs (the device was not removed, or DRED is off)\n";
        return;
    }
    write_breadcrumbs(out, crumbs.pHeadAutoBreadcrumbNode);
    D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
    if (SUCCEEDED(dred.p->GetPageFaultAllocationOutput1(&fault))) write_page_fault(out, fault);
}

}  // namespace detail

// Overwrites `file`. `context` is free text appended as-is (the product version, what the editor was doing).
inline bool write_gpu_error_log(const std::filesystem::path& file, ID3D12Device* device, HRESULT reason,
                                const std::string& context) {
    std::error_code ignored;
    std::filesystem::create_directories(file.parent_path(), ignored);
    std::ofstream out(file, std::ios::trunc);
    if (!out) return false;
    char stamp[32] = "?";
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_s(&local, &now) == 0) std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
    char code[16];
    std::snprintf(code, sizeof code, "0x%08X", static_cast<unsigned>(reason));
    out << "time\t" << stamp << "\n"
        << "reason\t" << code << "\t" << device_lost_name(reason) << "\t" << device_lost_meaning(reason) << "\n";
    if (device) {
        detail::write_adapter(out, device);
        detail::write_support(out, device);
        detail::write_dred(out, device);
    } else {
        out << "adapter\tno device\n";
    }
    out << context;
    if (!context.empty() && context.back() != '\n') out << "\n";
    out.flush();
    return static_cast<bool>(out);
}

}  // namespace echo::gpusafe
