#pragma once

#include <echo/scripting/pe_section_writer.hpp>
#include <echo/scripting/script_module.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>

// The image laid out at its RVAs in executable memory. next_node and the generated lookup read no
// memory outside their own section and call nothing, so no relocation or import is needed.
class MappedImage {
public:
    explicit MappedImage(std::span<const echo::u8> image) {
        const auto sections = echo::script::pe_sections(image);
        if (!sections || sections->empty()) return;
        std::size_t extent = sections->front().raw_offset;
        for (const auto& s : *sections) extent = std::max<std::size_t>(extent, s.virtual_address + std::max(s.virtual_size, s.raw_size));
        size_ = (extent + 0xFFF) & ~std::size_t{0xFFF};
        base_ = static_cast<echo::u8*>(VirtualAlloc(nullptr, size_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!base_) return;
        for (const auto& s : *sections) {
            const std::size_t n = std::min<std::size_t>(s.raw_size, image.size() - std::min<std::size_t>(s.raw_offset, image.size()));
            std::memcpy(base_ + s.virtual_address, image.data() + s.raw_offset, std::min<std::size_t>(n, size_ - s.virtual_address));
        }
        DWORD old = 0;
        VirtualProtect(base_, size_, PAGE_EXECUTE_READ, &old);
        FlushInstructionCache(GetCurrentProcess(), base_, size_);
    }
    ~MappedImage() { if (base_) VirtualFree(base_, 0, MEM_RELEASE); }
    MappedImage(const MappedImage&) = delete;
    MappedImage& operator=(const MappedImage&) = delete;

    using NextNode = long long (*)(long long node, unsigned long long pin);
    NextNode at(echo::u32 rva) const { return base_ && rva < size_ ? reinterpret_cast<NextNode>(base_ + rva) : nullptr; }

private:
    echo::u8*         base_{};
    std::size_t size_{};
};
