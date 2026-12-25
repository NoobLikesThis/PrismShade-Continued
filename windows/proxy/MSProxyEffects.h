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
// Same engine/menu setup for the D3D11->D3D12 presenter bridge, where the
// overlay renders into shared ring targets and has no D3D11 swapchain. The
// window is passed explicitly for the menu's input hooks and dimensions come
// from the ring target.
bool proxy_effects_init_window(HWND window, ID3D11Device *device, ID3D11DeviceContext *context,
                               std::uint32_t width, std::uint32_t height);

// Called once per Present, on the render thread. `depth` is the scene depth the
// proxy scored this frame, or null when it has not found one.
void proxy_effects_present(IDXGISwapChain *swapchain, ID3D11Device *device, ID3D11DeviceContext *context,
                           ID3D11Texture2D *depth, std::uint64_t frame);

// Runs the effect chain into `target` (a private post-FX texture owned by the
// overlay) with `depth` bound, without drawing the menu or presenting. Used by
// frame generation so the chain runs once per client frame and the final pass
// cross-fades already-effected frames.
void proxy_effects_render_to(ID3D11Texture2D *target, ID3D11Texture2D *depth, std::uint64_t frame);

// Runs the already-loaded effect chain on the shared scene textures published
// through the under-UI scene service. Never triggers a load or compile; returns
// the number of techniques rendered, or 0 while the engine is not ready.
int proxy_effects_render_scene(void *colour, void *depth, void *motion, std::uint64_t frame);

// True while an enabled effect samples the DEPTH semantic.
bool proxy_effects_uses_depth();
// True while an enabled effect samples the MOTION semantic.
bool proxy_effects_uses_motion();
// Bitmask of Hardware DXR layers consumed by enabled effects (1=RAYTRACE, 2=RAYTRACE_GI).
std::uint32_t proxy_effects_uses_raytrace_mask();
// True while an enabled effect samples RAYTRACE or RAYTRACE_GI.
bool proxy_effects_uses_raytrace();

// The add-on's under-UI preference, forwarded from PrismShadeMenuUnderUiEnabled
// when the add-on is loaded and it exports the getter; false otherwise.
bool proxy_effects_under_ui();

// Add-on feature preferences, forwarded from their menu getters when the add-on
// exports them. Steady effects and real depth default off; following the game
// camera defaults on, so a missing getter keeps the old behaviour.
bool proxy_effects_steady_effects();
bool proxy_effects_real_depth();
bool proxy_effects_follow_game_camera();

void proxy_effects_release_targets();

void proxy_effects_shutdown();

// Draws only the menu, on the back buffer the overlay composed. The overlay calls
// this from its own frame, so the UI does not depend on the engine's per-frame
// entry being reached.
void proxy_effects_menu(ID3D11Texture2D *backbuffer);

}  // namespace prismshade::windows
