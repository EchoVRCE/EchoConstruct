#pragma once

// --gpu-debug: an opt-in diagnostic mode for testers hitting GPU resets. It turns on the D3D12 debug layer and
// GPU-based validation (DRED is always on) and writes <app data>\gpu-debug-<time>.log: the adapter and driver,
// every debug-layer message, and the DRED breadcrumbs and page fault when the device is lost. Nothing here
// runs unless the flag is given.

#include <echo/foundation/gpu_error_log.hpp>

#include <d3d12sdklayers.h>

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

namespace echo::gpusafe {

inline constexpr std::string_view kGpuDebugFlag = "--gpu-debug";

inline bool gpu_debug_requested(std::span<const std::string> args) {
    return std::ranges::find(args, kGpuDebugFlag) != args.end();
}

inline std::filesystem::path gpu_debug_log_path(const std::filesystem::path& app_data, std::time_t when) {
    char stamp[32] = "unknown-time";
    std::tm local{};
    if (localtime_s(&local, &when) == 0) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local);
    return app_data / ("gpu-debug-" + std::string(stamp) + ".log");
}

class GpuDebugLog {
public:
    GpuDebugLog() = default;
    GpuDebugLog(const GpuDebugLog&) = delete;
    GpuDebugLog& operator=(const GpuDebugLog&) = delete;
    ~GpuDebugLog() { close(); }

    bool open(const std::filesystem::path& file, std::string_view version) {
        std::error_code ignored;
        std::filesystem::create_directories(file.parent_path(), ignored);
        out_.open(file, std::ios::trunc);
        if (!out_) return false;
        file_ = file;
        char stamp[32] = "?";
        const std::time_t now = std::time(nullptr);
        std::tm local{};
        if (localtime_s(&local, &now) == 0) std::strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local);
        out_ << "gpu_debug\ton\n" << "time\t" << stamp << "\n" << "version\t" << version << "\n";
        out_.flush();
        return static_cast<bool>(out_);
    }

    bool is_open() const { return out_.is_open(); }
    const std::filesystem::path& file() const { return file_; }

    // Process-wide, like DRED: only devices created after this call get the layer.
    void enable_debug_layer() {
        detail::Released<ID3D12Debug> debug;
        if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug.p)))) {
            line("debug_layer\tunavailable (install the Windows optional feature \"Graphics Tools\")");
            return;
        }
        debug.p->EnableDebugLayer();
        line("debug_layer\ton");
        detail::Released<ID3D12Debug1> debug1;
        if (SUCCEEDED(debug.p->QueryInterface(IID_PPV_ARGS(&debug1.p)))) {
            debug1.p->SetEnableGPUBasedValidation(TRUE);
            line("gpu_based_validation\ton (rendering is much slower in this mode)");
        } else {
            line("gpu_based_validation\tunavailable");
        }
    }

    // The adapter, driver and feature support, then debug-layer messages as they happen. Where the OS has no
    // message callback, stored messages are written at device loss and on close instead.
    void attach(ID3D12Device* device) {
        if (!is_open()) return;
        if (device == nullptr) {
            line("adapter\tno device");
            return;
        }
        {
            const std::lock_guard lock(mutex_);
            detail::write_adapter(out_, device);
            detail::write_support(out_, device);
            out_.flush();
        }
        if (FAILED(device->QueryInterface(IID_PPV_ARGS(&queue_)))) {
            line("debug_messages\tnone: the debug layer is not active on this device");
            return;
        }
        ID3D12InfoQueue1* queue1 = nullptr;
        if (SUCCEEDED(queue_->QueryInterface(IID_PPV_ARGS(&queue1)))) {
            if (SUCCEEDED(queue1->RegisterMessageCallback(&GpuDebugLog::on_message, D3D12_MESSAGE_CALLBACK_FLAG_NONE, this,
                                                          &callback_cookie_))) {
                callback_queue_ = queue1;
                line("debug_messages\tlive");
                return;
            }
            queue1->Release();
        }
        line("debug_messages\tstored (written at device loss and on close)");
    }

    void device_lost(ID3D12Device* device, HRESULT reason) {
        if (!is_open()) return;
        char code[16];
        std::snprintf(code, sizeof code, "0x%08X", static_cast<unsigned>(reason));
        line(std::string("device_lost\t") + code + "\t" + device_lost_name(reason) + "\t" + device_lost_meaning(reason));
        write_stored_messages();
        if (device != nullptr) {
            const std::lock_guard lock(mutex_);
            detail::write_dred(out_, device);
            out_.flush();
        }
    }

    void close() {
        if (callback_queue_ != nullptr) {
            callback_queue_->UnregisterMessageCallback(callback_cookie_);
            callback_queue_->Release();
            callback_queue_ = nullptr;
        }
        write_stored_messages();
        if (queue_ != nullptr) {
            queue_->Release();
            queue_ = nullptr;
        }
        const std::lock_guard lock(mutex_);
        if (out_.is_open()) out_.close();
    }

private:
    static const char* severity_name(D3D12_MESSAGE_SEVERITY severity) {
        switch (severity) {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "corruption";
        case D3D12_MESSAGE_SEVERITY_ERROR: return "error";
        case D3D12_MESSAGE_SEVERITY_WARNING: return "warning";
        case D3D12_MESSAGE_SEVERITY_INFO: return "info";
        default: return "message";
        }
    }

    static void __stdcall on_message(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id,
                                     LPCSTR description, void* context) {
        static_cast<GpuDebugLog*>(context)->message(severity, id, description);
    }

    void message(D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, const char* description) {
        line(std::string("d3d12_") + severity_name(severity) + "\t" + std::to_string(static_cast<int>(id)) + "\t"
             + (description ? description : ""));
    }

    // Only for a queue without the live callback; the callback path never stores twice.
    void write_stored_messages() {
        if (queue_ == nullptr || callback_queue_ != nullptr) return;
        const UINT64 count = queue_->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T size = 0;
            if (FAILED(queue_->GetMessage(i, nullptr, &size)) || size == 0) continue;
            std::vector<std::uint64_t> bytes((size + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
            auto* stored = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            if (SUCCEEDED(queue_->GetMessage(i, stored, &size))) message(stored->Severity, stored->ID, stored->pDescription);
        }
        queue_->ClearStoredMessages();
    }

    void line(const std::string& text) {
        const std::lock_guard lock(mutex_);
        if (!out_.is_open()) return;
        out_ << text << "\n";
        out_.flush();
    }

    std::mutex            mutex_;
    std::ofstream         out_;
    std::filesystem::path file_;
    ID3D12InfoQueue*      queue_ = nullptr;
    ID3D12InfoQueue1*     callback_queue_ = nullptr;
    DWORD                 callback_cookie_ = 0;
};

}  // namespace echo::gpusafe
