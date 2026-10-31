#pragma once

// Manual‑map injector for PrismShade Windows.
// Provides the manual sub‑command for prismshade‑injector.exe and the
// runtime exports that the manual‑map runtime DLL must provide.
//
// The API is intentionally small: a `manual_map` helper that the
// injector can invoke and two runtime functions.

namespace prismshade::windows {

// Exported from PrismShadeRuntime.dll
extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_manual_begin(void *);
extern "C" __declspec(dllexport) DWORD WINAPI prism_runtime_manual_end(void *);

// Helper that the injector calls to deliver the manual map.
bool manual_map(HANDLE process, const std::filesystem::path &dllPath, bool start);

}
