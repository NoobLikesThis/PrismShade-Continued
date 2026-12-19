#pragma once

// The proxy's present-time half: owns the effect runtime and the menu add-on,
// and draws both onto the client's back buffer before the swap chain presents
// it. It replaces what PrismShade used to do inside the client.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cstdint>
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>

namespace prismshade::windows {

// Initialises the engine on the device the overlay just created. Called once,
// between the swapchain being created and the first frame being drawn - the
// point PrismShade held, and the only point where no frame is in flight.
bool proxy_effects_init(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context);

// Called once per Present, on the render thread. `depth` is the scene depth the
// proxy scored this frame, or null when it has not found one.
void proxy_effects_present(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                           ID3D11Texture2D *depth, std::uint64_t frame);

// Runs the effect chain into `target` (a private post-FX texture owned by the
// overlay) with `depth` bound, without drawing the menu or presenting. Used by
// frame generation so the chain runs once per client frame and the final pass
// cross-fades already-effected frames.
void proxy_effects_render_to(ID3D11Texture2D *target, ID3D11Texture2D *depth, std::uint64_t frame);

// True while an enabled effect samples the DEPTH semantic.
bool proxy_effects_uses_depth();

void proxy_effects_release_targets();

void proxy_effects_shutdown();

// Draws only the menu, on the back buffer the overlay composed. The overlay calls
// this from its own frame, so the UI does not depend on the engine's per-frame
// entry being reached.
void proxy_effects_menu(ID3D11Texture2D *backbuffer);

}  // namespace prismshade::windows
