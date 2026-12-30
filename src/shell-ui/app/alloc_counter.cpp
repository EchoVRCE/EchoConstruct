#include "alloc_counter.hpp"

#include <cstdlib>
#include <malloc.h>
#include <new>

#include <imgui.h>

namespace echo::shell {
namespace {

constinit thread_local bool          t_counting = false;
constinit thread_local std::uint64_t t_count = 0;

ImGuiMemAllocFunc g_imgui_alloc = nullptr;
ImGuiMemFreeFunc  g_imgui_free = nullptr;
void*             g_imgui_user = nullptr;

void* counted_imgui_alloc(std::size_t size, void* user) {
    if (t_counting) ++t_count;
    return g_imgui_alloc(size, user);
}

void counted_imgui_free(void* ptr, void* user) { g_imgui_free(ptr, user); }

void* allocate(std::size_t size) {
    if (t_counting) ++t_count;
    return std::malloc(size == 0 ? 1 : size);
}

void* allocate_aligned(std::size_t size, std::align_val_t align) {
    if (t_counting) ++t_count;
    return _aligned_malloc(size == 0 ? 1 : size, static_cast<std::size_t>(align));
}

void* allocate_or_throw(std::size_t size) {
    if (void* p = allocate(size)) return p;
    throw std::bad_alloc();
}

void* allocate_aligned_or_throw(std::size_t size, std::align_val_t align) {
    if (void* p = allocate_aligned(size, align)) return p;
    throw std::bad_alloc();
}

}  // namespace

void alloc_count_begin() {
    if (ImGui::GetCurrentContext() != nullptr && g_imgui_alloc == nullptr) {
        ImGui::GetAllocatorFunctions(&g_imgui_alloc, &g_imgui_free, &g_imgui_user);
        ImGui::SetAllocatorFunctions(counted_imgui_alloc, counted_imgui_free, g_imgui_user);
    }
    t_count = 0;
    t_counting = true;
}

std::uint64_t alloc_count_peek() { return t_count; }

std::uint64_t alloc_count_end() {
    t_counting = false;
    if (g_imgui_alloc != nullptr) {
        ImGui::SetAllocatorFunctions(g_imgui_alloc, g_imgui_free, g_imgui_user);
        g_imgui_alloc = nullptr;
        g_imgui_free = nullptr;
    }
    return t_count;
}

}  // namespace echo::shell


void* operator new(std::size_t size) { return echo::shell::allocate_or_throw(size); }
void* operator new[](std::size_t size) { return echo::shell::allocate_or_throw(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return echo::shell::allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return echo::shell::allocate(size); }
void* operator new(std::size_t size, std::align_val_t align) { return echo::shell::allocate_aligned_or_throw(size, align); }
void* operator new[](std::size_t size, std::align_val_t align) { return echo::shell::allocate_aligned_or_throw(size, align); }
void* operator new(std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return echo::shell::allocate_aligned(size, align);
}
void* operator new[](std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    return echo::shell::allocate_aligned(size, align);
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete(void* p, std::align_val_t, const std::nothrow_t&) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::align_val_t, const std::nothrow_t&) noexcept { _aligned_free(p); }
