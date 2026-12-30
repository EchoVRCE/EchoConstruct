#pragma once

// The one renderer header that names D3D12. The shell shares the renderer's device and queue
// (PreviewRenderer::device()/queue()), owns the swapchain and the viewport texture, and hands the
// texture to render_to(). preview.hpp stays graphics-API free; only the shell includes this.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>

#include <echo_contracts.hpp>

namespace echo::render {

// Create the viewport texture with kViewportTextureFormat (or its TYPELESS family) and its RTV with
// kViewportRtvFormat: the resolve writes sRGB-encoded bytes through the _SRGB view, and a plain
// UNORM SRV then samples exactly the bytes a capture() would read back.
inline constexpr DXGI_FORMAT kViewportTextureFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
inline constexpr DXGI_FORMAT kViewportRtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;

// The texture must be in D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE when render_to() is called and
// is returned in that state. render_to() records PSR -> RENDER_TARGET, the frame, RENDER_TARGET ->
// PSR, and submits on the renderer's queue, so work the shell submits after it on the same queue
// sees the finished frame without a fence.
struct RenderTargetView {
    ID3D12Resource*             texture{};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    u32                         width{};
    u32                         height{};
};

}  // namespace echo::render
