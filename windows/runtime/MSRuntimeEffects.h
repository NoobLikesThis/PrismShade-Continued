#pragma once

// The render bridge inside PrismShadeRuntime: the same engine and menu the
// client dxgi proxy carries, run from the runtime's Present detour so a client
// that refuses unsigned graphics DLLs still gets the effects. Depth comes from
// the candidate the capture worker already scored.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cstdint>
#include <d3d11.h>
#include <dxgi.h>

namespace prismshade::windows {

void runtime_effects_present(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                             ID3D11Texture2D *color, ID3D11Texture2D *depth, std::uint64_t frame);
void runtime_effects_stop();

}  // namespace prismshade::windows
