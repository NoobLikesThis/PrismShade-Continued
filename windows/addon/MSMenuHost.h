#pragma once

// The contract between the proxy that owns the game's device and the
// Dazed.addon that draws the menu. The proxy passes the engine it already
// runs; the addon owns ImGui, the input subclass and the menu state.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <d3d11.h>

#include <cstdint>

class MSEffectRuntime;

namespace dazed::menu {

// Keeps the host's global overlay hotkey equal to the chord the menu currently
// wants: the overlay key in Keybind mode, zero in Button mode or while the
// Keybinds card waits for a new chord.
void set_host_overlay_hotkey(std::uint32_t chord);

}

struct DazedMenuHost {
   HWND window = nullptr;
   ID3D11Device *device = nullptr;
   ID3D11DeviceContext *context = nullptr;
   MSEffectRuntime *runtime = nullptr;
   const wchar_t *addon_directory = nullptr;
   const wchar_t *config_path = nullptr;
};

extern "C" {

__declspec(dllexport) bool DazedMenuInit(const DazedMenuHost *host);
__declspec(dllexport) void DazedMenuShutdown();
__declspec(dllexport) void DazedMenuRender(ID3D11Texture2D *backbuffer);
__declspec(dllexport) void DazedMenuReleaseTargets();
__declspec(dllexport) bool DazedMenuHasContent();
__declspec(dllexport) bool DazedMenuOpen();
__declspec(dllexport) void DazedMenuToggle();

}
