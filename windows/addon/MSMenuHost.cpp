#include "MSMenuHost.h"

#include "MSMenu.h"
#include "MSMenuModel.h"
#include "MSMenuShell.h"
#include "MSCompat.h"

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <cstring>
#include <cstdio>

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND window, UINT message, WPARAM wparam,
                                                             LPARAM lparam);

namespace {

using Microsoft::WRL::ComPtr;

PrismShadeMenuHost g_host;
WNDPROC g_original_window_proc = nullptr;
bool g_initialized = false;
bool g_imgui_ready = false;
bool g_overlay_key_down = false;
// Recursive: the window procedure can run while a render already holds this -
// a plain mutex throws std::system_error("resource deadlock would occur") and
// the overlay dies on it.
constexpr int kOverlayHotkeyId = 0x5053;   // 'PS': one id, one window
std::recursive_mutex g_imgui_mutex;
HWND g_hotkey_window = nullptr;
UINT g_hotkey_key = 0;
UINT g_hotkey_modifiers = 0;
bool g_hotkey_registered = false;
ULONGLONG g_hotkey_retry_at = 0;

// 4-slot RTV cache avoids recreating an RTV every frame across InteropPresenter's
// 3 rotating ui11 ring textures (previously 120-240 CreateRenderTargetView/sec).
struct CachedMenuRtv {
   ComPtr<ID3D11Texture2D> source;
   ComPtr<ID3D11RenderTargetView> view;
   UINT width = 0;
   UINT height = 0;
};
constexpr std::size_t kMenuRtvCacheSize = 4;
CachedMenuRtv g_rtv_cache[kMenuRtvCacheSize];
std::size_t g_rtv_next_evict = 0;
std::atomic<bool> g_last_draw_has_content{true};

void clear_rtv_cache() {
   for (auto &entry : g_rtv_cache) {
      entry.view.Reset();
      entry.source.Reset();
      entry.width = 0;
      entry.height = 0;
   }
   g_rtv_next_evict = 0;
}

CachedMenuRtv *find_or_create_rtv(ID3D11Texture2D *backbuffer) {
   for (auto &entry : g_rtv_cache) {
      if (entry.source.Get() == backbuffer && entry.view != nullptr) {
         return &entry;
      }
   }
   std::size_t slot = g_rtv_next_evict;
   for (std::size_t i = 0; i < kMenuRtvCacheSize; ++i) {
      if (g_rtv_cache[i].source == nullptr) {
         slot = i;
         break;
      }
   }
   CachedMenuRtv &entry = g_rtv_cache[slot];
   entry.view.Reset();
   entry.source.Reset();
   entry.width = 0;
   entry.height = 0;
   if (FAILED(g_host.device->CreateRenderTargetView(backbuffer, nullptr,
                                                    entry.view.ReleaseAndGetAddressOf()))) {
      entry.view.Reset();
      return nullptr;
   }
   D3D11_TEXTURE2D_DESC desc = {};
   backbuffer->GetDesc(&desc);
   entry.source = backbuffer;
   entry.width = desc.Width;
   entry.height = desc.Height;
   g_rtv_next_evict = (slot + 1) % kMenuRtvCacheSize;
   return &entry;
}

prismshade::menu::KeyChord overlay_chord() {
   char buffer[64] = {};
   std::size_t size = sizeof(buffer);
   prismshade::menu::KeyChord chord;
   if (prism::get_config_value(prism::compat::runtime(), "INPUT", "KeyOverlay", buffer, &size)
       && prismshade::menu::parse_key_chord(std::string_view(buffer, size), chord) && chord.key != 0) {
      return chord;
   }
   // The same fallback the menu shows on its Keybinds card.
   return prismshade::menu::key_action_info(
      static_cast<std::size_t>(prismshade::menu::KeyAction::overlay)).fallback;
}

// The key code alone is not the chord: a configured Ctrl+Shift+F8 must not
// fire on a bare F8. Modifier state is read when the key arrives, the way
// PrismShade's own shortcut matching reads it.
bool overlay_key_matches(UINT key) {
   if (g_hotkey_key == 0 || key != g_hotkey_key) {
      return false;
   }

   const UINT required = g_hotkey_modifiers & ~static_cast<UINT>(MOD_NOREPEAT);
   UINT down = 0;
   if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) down |= MOD_CONTROL;
   if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) down |= MOD_SHIFT;
   if ((GetKeyState(VK_MENU) & 0x8000) != 0) down |= MOD_ALT;
   if (((GetKeyState(VK_LWIN) | GetKeyState(VK_RWIN)) & 0x8000) != 0) down |= MOD_WIN;
   return down == required;
}

bool menu_open() {
   return prismshade::menu::ui_open();
}

void toggle_menu() {
   if (prism::compat::runtime() != nullptr) {
      prismshade::menu::on_open_overlay(prism::compat::runtime(), true, prism::api::input_source::keyboard);
      prism::log::message(prism::log::level::info,
         menu_open() ? "PrismShade menu: hotkey opened the menu." : "PrismShade menu: hotkey closed the menu.");
   }
}

LRESULT CALLBACK menu_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
   WNDPROC original = nullptr;
   {
      std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
      original = g_original_window_proc;

      if (g_initialized && g_imgui_ready) {
         // The overlay window is click-through and never holds focus, so WM_KEYDOWN
         // never arrives. A registered hotkey does, whatever has the focus.
         if (message == WM_HOTKEY && wparam == kOverlayHotkeyId) {
            // WM_HOTKEY packs LOWORD=modifiers and HIWORD=virtual-key.
            const UINT mods = static_cast<UINT>(lparam & 0xFFFF) & ~static_cast<UINT>(MOD_NOREPEAT);
            const UINT vk = static_cast<UINT>((lparam >> 16) & 0xFFFF);
            // lparam 0 is the synthetic hotkey seam the smoke test uses; a real
            // message must match the chord currently registered, so a message
            // queued before a chord change cannot toggle the menu. Matching does
            // not depend on RegisterHotKey succeeding: if it failed, Windows sends
            // no real WM_HOTKEY for that chord anyway.
            const bool current = lparam == 0 || (vk == g_hotkey_key
               && mods == (g_hotkey_modifiers & ~static_cast<UINT>(MOD_NOREPEAT)));
            if (current) {
               g_overlay_key_down = true;
               toggle_menu();
            }
            return 0;
         }
         const bool toggle_message = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
         const bool release_message = message == WM_KEYUP || message == WM_SYSKEYUP;

         if (release_message && static_cast<UINT>(wparam) == g_hotkey_key) {
            g_overlay_key_down = false;
         }

         if (toggle_message && overlay_key_matches(static_cast<UINT>(wparam))) {
            if (!g_overlay_key_down) {
               g_overlay_key_down = true;
               toggle_menu();
            }

            return 0;
         }

         const bool is_open = menu_open();

         if (is_open) {
            if (ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) {
               return 0;
            }

            const bool mouse_message = message >= WM_MOUSEFIRST && message <= WM_MOUSELAST;
            const bool key_message = message >= WM_KEYFIRST && message <= WM_KEYLAST;

            if (mouse_message || key_message) {
               return 0;
            }
         }
      }
   }

   if (original != nullptr && original != &menu_window_proc) {
      return CallWindowProcW(original, window, message, wparam, lparam);
   }

   return DefWindowProcW(window, message, wparam, lparam);
}

void load_fonts() {
   ImGuiIO &io = ImGui::GetIO();
   const char *path = "C:\\Windows\\Fonts\\segoeui.ttf";
   const char *bold_path = "C:\\Windows\\Fonts\\seguisb.ttf";
   ImFont *base = nullptr;

   if (std::filesystem::exists(path)) {
      ImFontConfig base_cfg;
      base_cfg.OversampleH = 2;
      base_cfg.OversampleV = 2;
      base = io.Fonts->AddFontFromFileTTF(path, 15.5f, &base_cfg);
   }

   if (base == nullptr) {
      base = io.Fonts->AddFontDefault();
   }

   if (g_host.addon_directory != nullptr) {
      std::filesystem::path icons = std::filesystem::path(g_host.addon_directory) / "fonts"
         / "fontawesome-webfont.ttf";
      std::error_code icons_ec;
      if (std::filesystem::exists(icons, icons_ec) && !icons_ec) {
         static const ImWchar ranges[] = {0xF000, 0xF8FF, 0};
         ImFontConfig config;
         config.MergeMode = true;
         config.PixelSnapH = true;
         config.GlyphRanges = ranges;
         const std::string icons_utf8 = icons.u8string();
         io.Fonts->AddFontFromFileTTF(icons_utf8.c_str(), 15.0f, &config);
      }
   }

   ImFont *bold = nullptr;
   if (std::filesystem::exists(bold_path)) {
      ImFontConfig bold_cfg;
      bold_cfg.OversampleH = 2;
      bold_cfg.OversampleV = 2;
      bold = io.Fonts->AddFontFromFileTTF(bold_path, 15.5f, &bold_cfg);
   }
   prismshade::menu::shell_set_bold_font(bold != nullptr ? bold : base);

   const char *display_path = "C:\\Windows\\Fonts\\segoeuib.ttf";
   const char *display_src = std::filesystem::exists(display_path) ? display_path : bold_path;
   ImFont *display = nullptr;
   if (std::filesystem::exists(display_src)) {
      ImFontConfig disp_cfg;
      disp_cfg.OversampleH = 2;
      disp_cfg.OversampleV = 2;
      display = io.Fonts->AddFontFromFileTTF(display_src, 24.0f, &disp_cfg);
   }
   prismshade::menu::shell_set_display_font(display != nullptr ? display : (bold != nullptr ? bold : base));
}

}  // namespace

namespace prismshade::menu {

void set_host_overlay_hotkey(std::uint32_t chord) {
   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
   const UINT key = static_cast<UINT>(chord & 0xFFFFu);
   const UINT modifiers = static_cast<UINT>((chord >> 16) & 0xFFFFu) | MOD_NOREPEAT;
   const HWND window = g_host.window;
   if (window == g_hotkey_window && key == g_hotkey_key && modifiers == g_hotkey_modifiers) {
      return;
   }
   if (g_hotkey_registered && g_hotkey_window != nullptr) {
      UnregisterHotKey(g_hotkey_window, kOverlayHotkeyId);
   }
   g_hotkey_registered = false;
   g_hotkey_retry_at = 0;
   g_hotkey_window = window;
   g_hotkey_key = key;
   g_hotkey_modifiers = modifiers;
   if (window == nullptr || key == 0) {
      return;
   }
   g_hotkey_registered = RegisterHotKey(window, kOverlayHotkeyId, modifiers, key) != FALSE;
   prism::log::message(prism::log::level::info, g_hotkey_registered
      ? "PrismShade menu: overlay key registered as a hotkey."
      : "PrismShade menu: the overlay hotkey could not be registered.");
}

// Another process may hold the chord briefly (a second launcher, a preview
// host, another overlay instance). Keep trying once a second so the key comes
// back as soon as the conflict goes away instead of staying dead for the session.
void retry_hotkey_registration() {
   if (g_hotkey_registered || g_hotkey_window == nullptr || g_hotkey_key == 0) {
      return;
   }
   const ULONGLONG now = GetTickCount64();
   if (g_hotkey_retry_at != 0 && now - g_hotkey_retry_at < 1000) {
      return;
   }
   g_hotkey_retry_at = now;
   if (RegisterHotKey(g_hotkey_window, kOverlayHotkeyId, g_hotkey_modifiers, g_hotkey_key) != FALSE) {
      g_hotkey_registered = true;
      prism::log::message(prism::log::level::info, "PrismShade menu: overlay key registered as a hotkey after retry.");
   }
}

}  // namespace prismshade::menu

#if defined(_DEBUG) || defined(PRISMSHADE_MENU_STATE_FILE)
// A state file the harness can read while the overlay runs: shared for read, so
// nothing has to hold a handle open and nothing has to guess. Debug builds, or
// a release built with PRISMSHADE_MENU_STATE_FILE, write it; a shipped release
// leaves no file and no per-frame disk writes behind.
static void menu_state(const char *text) {
   wchar_t folder[MAX_PATH] = {};
   if (GetTempPathW(MAX_PATH, folder) == 0) return;
   const std::wstring path = std::wstring(folder) + L"prismshade-menu-state.txt";
   HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE) return;
   DWORD written = 0;
   WriteFile(file, text, (DWORD)std::strlen(text), &written, nullptr);
   CloseHandle(file);
}
#else
static void menu_state(const char *) {}
#endif
extern "C" __declspec(dllexport) bool PrismShadeMenuInit(const PrismShadeMenuHost *host) {
   if (host == nullptr || host->window == nullptr || host->device == nullptr || host->context == nullptr
       || host->runtime == nullptr) {
      return false;
   }

   g_host = *host;

   std::filesystem::path addon_directory = host->addon_directory != nullptr ? host->addon_directory
                                                                            : std::filesystem::path();
   std::filesystem::path config_path = host->config_path != nullptr ? host->config_path : std::filesystem::path();

   prism::compat::attach(g_host.window, g_host.device, g_host.context, g_host.runtime, config_path);

   prismshade::menu::initialize(addon_directory);

   IMGUI_CHECKVERSION();
   ImGui::CreateContext();
   ImGuiIO &io = ImGui::GetIO();
   io.IniFilename = nullptr;
   io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
   load_fonts();

   const bool win32_ready = ImGui_ImplWin32_Init(g_host.window);
   const bool dx11_ready = win32_ready && ImGui_ImplDX11_Init(g_host.device, g_host.context);

   if (!win32_ready || !dx11_ready) {
      // Shutdown asserts and then dereferences a backend that never
      // initialised, so only the parts that came up are torn down.
      if (dx11_ready) {
         ImGui_ImplDX11_Shutdown();
      }

      if (win32_ready) {
         ImGui_ImplWin32_Shutdown();
      }

      ImGui::DestroyContext();
      prism::compat::detach();
      return false;
   }

   g_imgui_ready = true;
   g_initialized = true;
   menu_state("init ok");

   // Install the subclass before registering so an early WM_HOTKEY is not lost.
   g_original_window_proc = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(g_host.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&menu_window_proc)));
   // Registered here rather than polled: the window is click-through, so a global
   // key is the only way the overlay can hear the overlay key. The full chord
   // (key and modifiers) comes from the same INPUT/KeyOverlay config the menu reads,
   // and the menu keeps it in step when the chord or open mode changes.
   g_overlay_key_down = false;
   const prismshade::menu::KeyChord chord = overlay_chord();
   prismshade::menu::set_host_overlay_hotkey(prismshade::menu::overlay_input_chord(chord));

   prismshade::menu::initialize_runtime(prism::compat::runtime());

   prism::log::message(prism::log::level::info, "PrismShade menu hosted by the PrismShade engine.");

   return true;
}

extern "C" __declspec(dllexport) void PrismShadeMenuShutdown() {
   {
      std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
      if (!g_initialized) {
         return;
      }
   }

   prismshade::menu::destroy_runtime(prism::compat::runtime());
   prismshade::menu::shutdown();

   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
   if (!g_initialized) {
      return;
   }

   prismshade::menu::set_host_overlay_hotkey(0);
   g_overlay_key_down = false;
   if (g_original_window_proc != nullptr && g_original_window_proc != &menu_window_proc
       && IsWindow(g_host.window)) {
      SetWindowLongPtrW(g_host.window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_original_window_proc));
   }

   g_original_window_proc = nullptr;
   clear_rtv_cache();
   g_last_draw_has_content.store(false, std::memory_order_release);

   if (g_imgui_ready) {
      ImGui_ImplDX11_Shutdown();
      ImGui_ImplWin32_Shutdown();
      ImGui::DestroyContext();
      g_imgui_ready = false;
   }

   g_initialized = false;
   prism::compat::detach();
}

extern "C" __declspec(dllexport) void PrismShadeMenuRender(ID3D11Texture2D *backbuffer) {
   static int frames = 0;
   if (++frames % 60 == 1) {
      char text[96];
      std::snprintf(text, sizeof(text), "render open=%d frames=%d ready=%d", menu_open() ? 1 : 0,
         frames, g_initialized && g_imgui_ready ? 1 : 0);
      menu_state(text);
   }
   if (backbuffer == nullptr) {
      return;
   }

   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
   if (!g_initialized || !g_imgui_ready) {
      return;
   }

   prismshade::menu::retry_hotkey_registration();

   ImGui_ImplDX11_NewFrame();
   ImGui_ImplWin32_NewFrame();
   ImGui::GetIO().MouseDrawCursor = menu_open();
   ImGui::NewFrame();

   prismshade::menu::draw_overlay(prism::compat::runtime());

   ImGui::Render();

   ImDrawData *draw_data = ImGui::GetDrawData();
   const bool has_content = draw_data != nullptr && draw_data->TotalVtxCount > 0;
   g_last_draw_has_content.store(has_content, std::memory_order_release);
   if (!has_content) {
      return;
   }

   CachedMenuRtv *cached = find_or_create_rtv(backbuffer);
   if (cached == nullptr) {
      return;
   }

   ID3D11RenderTargetView *previous_view = nullptr;
   ID3D11DepthStencilView *previous_depth = nullptr;
   g_host.context->OMGetRenderTargets(1, &previous_view, &previous_depth);

   UINT viewport_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
   D3D11_VIEWPORT previous_viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
   g_host.context->RSGetViewports(&viewport_count, previous_viewports);

   ID3D11RenderTargetView *target = cached->view.Get();
   g_host.context->OMSetRenderTargets(1, &target, nullptr);

   D3D11_VIEWPORT viewport = {};
   viewport.Width = static_cast<float>(cached->width);
   viewport.Height = static_cast<float>(cached->height);
   viewport.MaxDepth = 1.0f;
   g_host.context->RSSetViewports(1, &viewport);

   ImGui_ImplDX11_RenderDrawData(draw_data);

   g_host.context->OMSetRenderTargets(1, &previous_view, previous_depth);

   if (previous_view != nullptr) {
      previous_view->Release();
   }

   if (previous_depth != nullptr) {
      previous_depth->Release();
   }

   if (viewport_count > 0) {
      g_host.context->RSSetViewports(viewport_count, previous_viewports);
   }
}

extern "C" __declspec(dllexport) void PrismShadeMenuReleaseTargets() {
   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);
   clear_rtv_cache();
}

extern "C" __declspec(dllexport) bool PrismShadeMenuHasContent() {
   return g_last_draw_has_content.load(std::memory_order_acquire);
}

extern "C" __declspec(dllexport) bool PrismShadeMenuOpen() {
   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);

   return menu_open();
}

extern "C" __declspec(dllexport) void PrismShadeMenuToggle() {
   std::lock_guard<std::recursive_mutex> lock(g_imgui_mutex);

   toggle_menu();
}
