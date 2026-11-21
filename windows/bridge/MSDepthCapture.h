#pragma once

#include "../platform/MSWin32.h"

namespace prismshade::windows {

DWORD capture_start();
DWORD capture_stop();
// Supplies the five D3D11/DXGI hook target addresses resolved by the injector.
// When provided, capture_start skips creating a probe window/device in this
// process.  Call before capture_start.
void capture_provide_hook_targets(const unsigned long long *targets);
// RWX page the injector committed within rel32 range of Present, used for the
// atomic patch's trampoline.  0 = the runtime finds its own page.
void capture_provide_trampoline(unsigned long long base, unsigned long long size);
// Live IDXGISwapChain object found externally.  When set, Present is hooked by
// swapping the object's method table for a copy, never by patching code.
void capture_provide_swapchain(unsigned long long object);
// Every live object whose table equals dxgi's swapchain vtable.  The first is
// the one the scanner chose; the rest are adopted as they are found.
void capture_provide_swapchains(const unsigned long long *objects, unsigned count);
// IDXGIFactory objects whose CreateSwapChain slots live in dxgi.  Each new
// chain is adopted inside the detour before its first Present.
void capture_provide_factories(const unsigned long long *objects, unsigned count);

// dxgi!CreateDXGIFactory1 resolved in the target's own build (0 = none).
void capture_provide_factory_target(unsigned long long address);

// Called by the manual-map entry before capture_start().  Entry code runs on a
// thread the mapper hijacked and re-stacked, so anything that creates a
// device must be kept off it: see the probe guard in capture_start().
void capture_mark_injected_entry();

// Live bring-up: the injector owns an unsigned long word that capture_start()
// stamps at each expensive step, so a fault can be localized with no file I/O.
void capture_set_progress(volatile unsigned long *word);
// NtQueryVirtualMemory stub delivered by the injector (0 = none).  Calls made
// through it reach the kernel without entering a hooked ntdll export.
void capture_set_nt_stub(unsigned long long address);
// Live bring-up: publishers stay off (their threads are fatal from injected code).
void capture_set_bringup(bool bringUp);
// How many of the five hook sites to install (0..5).  Bring-up bisection only:
// a wrong slot or a patch the client refuses shows up as a fault on first use.
void capture_set_hook_limit(int limit);
// Bring-up bisect: capture_start returns ERROR_SUCCESS after this milestone.
//   1 = after the syscall shim, 2 = after MinHook init, 3 = after the self-probe,
//   4 = fully ready but with no hooks installed.  0 runs the whole path.
void capture_set_stop_stage(int stage);
// Detour bisect: 1 = stamp and call the original only, 2 = plus the COM
// lookups, 3 = plus readback and colour, 4 = the whole observation body.
void capture_set_body_stage(int stage);
// Stamps the injector's progress word from code that runs before capture_start
// has been entered (hook installation in particular).
void capture_progress_stage(unsigned long step);

}
